// The guest's memory as the host's GPU reaches it.
//
// Video memory and the guest's are files that the guest's CPUs write whenever
// they like, without a word. The GPU can have them in two ways, measured on an
// Arc B580 (PCIe 3.0, 8 lanes) with 256 MiB of nodes of 64 bytes, each of which
// says which is next, by 16384 invocations:
//
//                                     where it is       copied to the GPU's memory
//   nodes at random                   25 to 88 M/s      1400 to 2900 M/s
//   rows of pixels, read              6.0 GB/s          92 GB/s
//   rows of pixels, written           5.9 GB/s          (more than can be told)
//
// To copy is 5.7 GB/s by the CPU and 5.6 by the GPU, and to look whether a copy
// is still right, 14 to 25 GB/s (memcmp() of the CPU's). To give the GPU 2 MiB
// where they are takes 60 us, and 2.2 ms if nobody ever touched them, as they
// come to be there then. A round trip with nothing to do is 56 to 80 us. So:
//
//   - All is reached where it is first (VK_EXT_external_memory_host), 2 MiB at a
//     time, and only what shaders ask for: a thread stops at what isn't in the
//     table, and it's there for the next.
//   - What's written stays there: rows go as fast as they'd be copied back, and
//     nobody else's bytes beside them are touched.
//   - What's only read is copied once it has been read for as long as copying
//     would have taken: at worst it costs twice of what it had to.
//   - A copy is good until somebody else may have written and says so (a flush, a
//     barrier, a new batch). Then it's compared, again only once that's worth it.
//
// The table's form is in gpu.h. Its entries are what page tables say, looked at
// again before every dispatch. Anything odd about a page (compression that its
// entry doesn't know of, an address that's no multiple) keeps it out of here:
// the CPU does it then, and says what's to be said.
#define _GNU_SOURCE
#include "gpu_table.h"
#include "render.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum {
  /** Of 2 MiB, all of these. */
  WHOLE = 2 << 20,
  ROWS = 512,
  /** Address spaces, regions of one that are in its table at most, and those of them that may be written. */
  SPACES = 8,
  REGIONS = 4096,
  WRITTEN_MOST = 1024,
  /** Regions whose rows are one buffer. */
  CHUNK = 64,
  /** Pieces of memory that are the GPU's too at most, and a table to find them by; and those of which there's a copy. */
  PIECES = 4096,
  PLACES = 4 * PIECES,
  COPIES_MOST = 256,
  /** Pages that nobody had touched yet, and which come to be there as they're given to the GPU: so many at most. */
  STIRRED_MOST = 1 << 18,
  /** Regions of the GPU's own memory at most. */
  OWNED_MOST = 72,
  SLOTS_LEAST = 1024,
  SLOTS_MOST = 1 << 16,
};
/** 2 MiB of the host's addresses, or what of them is mapped. */
struct piece {
  u8 *host;
  u64 bytes;
  struct gpu_buffer there;
  /** The GPU doesn't take it. */
  bool refused;
  /** Shaders write to it: there's no copy of it. */
  bool written;
  /** Its copy in the GPU's memory, and what's in that, on this side. While `epoch` is the table's, it's as good as what it's of. */
  struct gpu_buffer copy, same;
  u64 epoch;
  /** Pages of it that weren't the same any more when that was looked at last. */
  u64 changed[ROWS / 64];
};
struct region {
  /** The guest's address / 2 MiB, + 1. */
  u32 number;
  /** Shaders write to it; its place among the marks then. */
  bool writes;
  u16 mark;
  /** Some page mustn't be compressed. */
  bool plain;
  /** Its slot in the hash table; ONES: it has none yet. */
  u32 slot;
  struct region_look look;
  /** Its entries when it was looked up: 512, or one. And for each page 0, or its piece + 1, which page of that, and whether it may be written. */
  u64 was[ROWS];
  struct {
    u16 piece, page;
  } to[ROWS];
};
enum { MAY_WRITE = 0x8000 };
struct space_table {
  struct space space;
  bool there;
  u64 used;
  struct region *regions[REGIONS];
  u32 n;
  struct gpu_buffer rows[REGIONS / CHUNK];
  /** The hash table: as the GPU has it, and as it's here. */
  struct gpu_buffer hash;
  struct gpu_region *slots;
  u32 slots_n;
  /** Marks of what was written: the GPU's, and a copy of them here; which region is whose. */
  struct gpu_buffer marks, marks_here;
  u32 marks_n;
  u32 marked[WRITTEN_MOST];
  /** The region that was found last. */
  u32 found;
  /** Slots that lead to memory of the GPU's own. */
  u32 owned[OWNED_MOST], owned_n;
};
struct gpu_table {
  struct card *c;
  struct gpu_device *d;
  struct piece *pieces;
  u32 pieces_n;
  /** By their numbers: where in `pieces`, + 1. */
  u16 places[PLACES];
  bool full;
  u64 stirred;
  u32 age;
  u64 now, epoch;
  struct space_table *spaces[SPACES];
  struct space_table *last;
  /** Whether the space's table leads to copies: those that were found good in this epoch. How many there are. */
  bool copies;
  u32 copies_n;
  /** It leads to something that's only read where it is. */
  bool direct;
  /** How long shaders have read memory where it is, in ns: in this epoch, and since pieces were last copied for the first time. */
  u64 spent, spent_in_all;
  /** For tests: whatever's read is copied at once. */
  bool eager;
  /** The epoch that `spent` and `copies` are of. */
  u64 told;
  u64 copied, compared;
};

struct gpu_table *gpu_table_new(struct card *c, struct gpu_device *d) {
  struct gpu_table *t = calloc(1, sizeof *t);
  if (t == NULL) return NULL;
  t->pieces = calloc(PIECES, sizeof *t->pieces);
  if (t->pieces == NULL) {
    free(t);
    return NULL;
  }
  t->c = c;
  t->d = d;
  t->age = guest_age(c);
  t->epoch = 1;
  return t;
}

static void space_drop(struct gpu_table *t, struct space_table **at) {
  struct space_table *const s = *at;
  *at = NULL;
  if (s == NULL) return;
  if (t->last == s) t->last = NULL;
  for (u32 i = 0; i < s->n; i++) free(s->regions[i]);
  for (u32 i = 0; i < COUNT(s->rows); i++) gpu_buffer_free(t->d, &s->rows[i]);
  gpu_buffer_free(t->d, &s->hash);
  gpu_buffer_free(t->d, &s->marks);
  gpu_buffer_free(t->d, &s->marks_here);
  free(s->slots);
  free(s);
}
/** All of it goes: some of the memory is gone, or it's too much. */
static void drop_all(struct gpu_table *t) {
  for (u32 i = 0; i < SPACES; i++) space_drop(t, &t->spaces[i]);
  for (u32 i = 0; i < t->pieces_n; i++) {
    gpu_buffer_free(t->d, &t->pieces[i].there);
    gpu_buffer_free(t->d, &t->pieces[i].copy);
    gpu_buffer_free(t->d, &t->pieces[i].same);
  }
  t->pieces_n = t->copies_n = 0;
  t->copies = false;
  memset(t->places, 0, sizeof t->places);
}
void gpu_table_free(struct gpu_table *t) {
  if (t == NULL) return;
  drop_all(t);
  free(t->pieces);
  free(t);
}

// ---------------------------------------------------------------- pieces

/** Pages of it that are in memory yet. */
static u32 touched(const u8 *at, u64 bytes) {
  u8 there[WHOLE / PAGE];
  if (mincore((void *)at, bytes, there) != 0) return 0;
  u32 n = 0;
  for (u64 i = 0; i < bytes / PAGE; i++) n += there[i] & 1;
  return n;
}
static bool in_piece(const struct piece *p, const u8 *host) { return host >= p->host && host < p->host + p->bytes; }
/** The number + 1 of the piece that a page of the host's is in; 0: the GPU can't have it (now). */
static u32 piece_of(struct gpu_table *t, const u8 *host) {
  const u64 number = (u64)(uintptr_t)host / WHOLE;
  u32 place = (u32)(number * 0x9e3779b1u >> 7) % PLACES;
  for (; t->places[place] != 0; place = (place + 1) % PLACES) {
    const struct piece *p = &t->pieces[t->places[place] - 1];
    if (in_piece(p, host)) return p->refused ? 0 : t->places[place];
  }
  u64 bytes;
  u8 *const mapping = mem_mapping(t->c, host, &bytes);
  if (mapping == NULL) return 0;
  if (t->pieces_n == PIECES) {
    t->full = true;
    return 0;
  }
  u8 *from = (u8 *)(uintptr_t)(number * WHOLE), *end = from + WHOLE;
  if (from < mapping) from = mapping;
  if (end > mapping + bytes) end = mapping + bytes;
  // (What nobody ever touched has nothing in it: whoever is first there is the CPU, and then it's asked again.)
  const u32 pages = (u32)((u64)(end - from) / PAGE), n = touched(from, (u64)(end - from));
  if (n == 0 || t->stirred + (pages - n) > STIRRED_MOST) return 0;
  struct piece *const p = &t->pieces[t->pieces_n];
  *p = (struct piece){.host = from, .bytes = (u64)(end - from)};
  t->stirred += pages - n;
  p->refused = !gpu_buffer_import(t->d, &p->there, from, p->bytes);
  t->places[place] = (u16)++t->pieces_n;
  return p->refused ? 0 : t->pieces_n;
}

// --------------------------------------------------------------- regions

static bool slot_find(struct space_table *s, struct region *r) {
  u32 at = r->number * 0x9e3779b1u >> 12;
  for (u32 n = 0; n < GPU_PROBES; n++, at++) {
    struct gpu_region *g = &s->slots[at & (s->slots_n - 1)];
    if (g->region != 0) continue;
    g->region = r->number;
    r->slot = at & (s->slots_n - 1);
    return true;
  }
  r->slot = ONES;
  return false;
}
/** Makes the hash table at least so large, and larger until all find a place. What's in it is to be written anew. */
static bool hash_new(struct gpu_table *t, struct space_table *s, u32 n) {
  for (; n <= SLOTS_MOST; n *= 2) {
    free(s->slots);
    s->slots = calloc(n, sizeof *s->slots);
    if (s->slots == NULL) return false;
    s->slots_n = n;
    s->owned_n = 0;
    bool good = true;
    for (u32 i = 0; i < s->n; i++) good &= slot_find(s, s->regions[i]);
    if (!good) continue;
    gpu_buffer_free(t->d, &s->hash);
    if (!gpu_buffer_new(t->d, &s->hash, n * sizeof *s->slots, GPU_NEAR)) return false;
    memcpy(s->hash.map, s->slots, n * sizeof *s->slots);
    return true;
  }
  return false;
}
/** Where region i has its rows: 512 entries. */
static u64 *rows_of(const struct space_table *s, u32 i) { return (u64 *)s->rows[i / CHUNK].map + i % CHUNK * ROWS; }

/** What the page tables say of it now. */
static void region_read(struct gpu_table *t, struct region *r) {
  const u64 va = (u64)(r->number - 1) * WHOLE;
  const bool large = r->look.pages == NULL;
  r->plain = false;
  if (large) r->was[0] = r->look.large;
  else memcpy(r->was, r->look.pages, sizeof r->was);
  u32 piece = 0;
  for (u32 i = 0; i < ROWS; i++) {
    bool writable, plain;
    u8 *const host = entry_look(t->c, r->was[large ? 0 : i], va + i * (u64)PAGE, large, &writable, &plain);
    r->to[i].piece = 0;
    if (host == NULL) continue;
    // (Most lie one after the other.)
    if (piece == 0 || !in_piece(&t->pieces[piece - 1], host)) piece = piece_of(t, host);
    if (piece == 0) continue;
    r->plain |= plain;
    r->to[i].piece = (u16)piece;
    r->to[i].page = (u16)((u64)(host - t->pieces[piece - 1].host) / PAGE | (writable ? MAY_WRITE : 0));
    if (r->writes) t->pieces[piece - 1].written = true;
  }
}
/** Its entries, as the GPU reads them. */
static void region_tell(struct gpu_table *t, struct space_table *s, u32 n) {
  const struct region *const r = s->regions[n];
  struct gpu_region *const g = &s->slots[r->slot];
  u64 row[ROWS];
  bool any = false, whole = true;
  for (u32 i = 0; i < ROWS; i++) {
    const u32 piece = r->to[i].piece, page = r->to[i].page & (MAY_WRITE - 1);
    row[i] = 0;
    if (piece != 0) {
      const struct piece *const p = &t->pieces[piece - 1];
      const bool copy = t->copies && !p->written && p->epoch == t->epoch;
      const u64 at = copy ? p->copy.at : p->there.at;
      t->direct |= !copy && !r->writes && !p->written;
      row[i] = (at + page * (u64)PAGE) | GPU_THERE | (r->writes && (r->to[i].page & MAY_WRITE) ? GPU_WRITES : 0);
      any = true;
    }
    whole &= row[i] != 0 && row[i] == row[0] + i * (u64)PAGE;
  }
  *g = (struct gpu_region){.region = r->number, .marks = r->writes ? s->marks.at + r->mark * (ROWS * 4ull) : 0};
  if (whole) g->to = row[0];
  else if (any) {
    g->pages = s->rows[n / CHUNK].at + n % CHUNK * (ROWS * 8ull);
    memcpy(rows_of(s, n), row, sizeof row);
  }
  memcpy((struct gpu_region *)s->hash.map + r->slot, g, sizeof *g);
}
/** Whether anything of it is compressed that mustn't be. */
static bool compressed(struct gpu_table *t, const struct region *r) {
  if (r->look.pages == NULL) return vram_any_compressed(t->c, r->was[0] & 0xfffffffe00000ull, WHOLE);
  for (u32 i = 0; i < ROWS; i++)
    if (r->to[i].piece != 0 && (r->was[i] & 0x800) != 0 && vram_any_compressed(t->c, r->was[i] & 0xffffffffff000ull, PAGE)) return true;
  return false;
}
/** Whether the page tables, and what's known of its pages, are as when it was looked up. */
static bool region_holds(struct gpu_table *t, const struct region *r) {
  for (u32 i = 0; i < r->look.above_n; i++)
    if (__atomic_load_n(r->look.above[i], __ATOMIC_RELAXED) != r->look.was[i]) return false;
  if (r->look.pages != NULL && memcmp(r->look.pages, r->was, sizeof r->was) != 0) return false;
  return !r->plain || !compressed(t, r);
}

// ---------------------------------------------------------------- spaces

static struct space_table *space_of(struct gpu_table *t, const struct space *space) {
  struct space_table *s = t->last;
  if (s != NULL && s->space.root == space->root && s->space.asid == space->asid) return s;
  u32 oldest = 0;
  for (u32 i = 0; i < SPACES; i++) {
    s = t->spaces[i];
    if (s != NULL && s->space.root == space->root && s->space.asid == space->asid) return s;
    if (t->spaces[oldest] != NULL && (s == NULL || s->used < t->spaces[oldest]->used)) oldest = i;
  }
  space_drop(t, &t->spaces[oldest]);
  s = calloc(1, sizeof *s);
  if (s == NULL) return NULL;
  t->spaces[oldest] = s;
  s->space = *space;
  if (hash_new(t, s, SLOTS_LEAST)) return s;
  space_drop(t, &t->spaces[oldest]);
  return NULL;
}
static bool region_new(struct gpu_table *t, struct space_table *s, u32 number) {
  if (s->n == REGIONS) {
    t->full = true;
    return false;
  }
  struct gpu_buffer *const rows = &s->rows[s->n / CHUNK];
  if (rows->at == 0 && !gpu_buffer_new(t->d, rows, CHUNK * ROWS * 8, GPU_NEAR)) return false;
  struct region *const r = calloc(1, sizeof *r);
  if (r == NULL) return false;
  r->number = number;
  s->regions[s->n++] = r;
  if (!slot_find(s, r) && !hash_new(t, s, s->slots_n * 2)) {
    // (No table's large enough for how they lie: that's for the CPU, and it begins anew.)
    t->full = true;
    return false;
  }
  return true;
}
static u32 region_at(struct space_table *s, u32 number) {
  if (s->found < s->n && s->regions[s->found]->number == number) return s->found;
  for (u32 i = 0; i < s->n; i++)
    if (s->regions[i]->number == number) return s->found = i;
  return ONES;
}
/** (The last row is for memory that nobody asks of.) */
static bool marks_there(struct gpu_table *t, struct space_table *s) {
  if (s->marks.at != 0) return true;
  if (!gpu_buffer_new(t->d, &s->marks, (WRITTEN_MOST + 1) * ROWS * 4, GPU_NEAR) || !gpu_buffer_new(t->d, &s->marks_here, WRITTEN_MOST * ROWS * 4, GPU_FAR))
    return false;
  memset(s->marks.map, 0, (WRITTEN_MOST + 1) * ROWS * 4);
  return true;
}
/** Shaders may write there from now on. */
static bool region_writes(struct gpu_table *t, struct space_table *s, u32 n) {
  struct region *const r = s->regions[n];
  if (s->marks_n == WRITTEN_MOST) {
    t->full = true;
    return false;
  }
  if (!marks_there(t, s)) return false;
  r->writes = true;
  r->mark = (u16)s->marks_n;
  s->marked[s->marks_n++] = n;
  return true;
}
bool gpu_table_want(struct gpu_table *t, const struct space *space, u64 va, bool write) {
  if (t->age != guest_age(t->c)) return false;
  struct space_table *const s = space_of(t, space);
  if (s == NULL) return false;
  const u32 number = (u32)((va & 0xffffffffffffull) / WHOLE) + 1, page = (u32)(va % WHOLE / PAGE);
  u32 n = region_at(s, number);
  if (n == ONES) {
    const u32 slots = s->slots_n;
    if (!region_new(t, s, number)) return false;
    n = s->n - 1;
    space_look(t->c, &s->space, va, &s->regions[n]->look);
    // (Those that moved with the table are to be told again.)
    for (u32 i = 0; i < n && s->slots_n != slots; i++) region_tell(t, s, i);
  }
  struct region *const r = s->regions[n];
  const bool more = write && !r->writes;
  if (more && !region_writes(t, s, n)) return false;
  space_look(t->c, &s->space, va, &r->look);
  region_read(t, r);
  region_tell(t, s, n);
  // What's written now, and there's a copy of, may be in other regions, too.
  for (u32 i = 0; i < s->n && more && t->copies; i++) region_tell(t, s, i);
  return r->to[page].piece != 0 && (!write || (r->to[page].page & MAY_WRITE) != 0);
}

// ---------------------------------------------------------------- copies

/** What it takes to compare 2 MiB with its copy, and to make one, in ns (measured; see above). */
enum { COMPARING = 150000, COPYING = 600000 };
void gpu_table_epoch(struct gpu_table *t) { t->epoch++; }
u64 gpu_table_epoch_is(const struct gpu_table *t) { return t->epoch; }
void gpu_table_eager(struct gpu_table *t) { t->eager = true; }
u64 gpu_table_copied(const struct gpu_table *t) { return t->copied; }
void gpu_table_spent(struct gpu_table *t, u64 ns) {
  if (!t->direct) return;
  t->spent += ns;
  t->spent_in_all += ns;
}
/** Pieces whose copies are to be made, or looked at: what's in memory goes to this side of the copy, by all workers. */
static struct {
  struct piece *piece[PIECES];
  u32 n;
  _Atomic u32 next;
} due;
static void look_at(struct worker *w, void *arg) {
  for (u32 n; (n = atomic_fetch_add(&due.next, 1)) < due.n && pool_goes_on(w);) {
    struct piece *const p = due.piece[n];
    u8 *const same = p->same.map;
    const bool new = p->epoch == 0;
    memset(p->changed, 0, sizeof p->changed);
    for (u64 at = 0; at < p->bytes; at += PAGE) {
      if (!new && memcmp(same + at, p->host + at, PAGE) == 0) continue;
      memcpy(same + at, p->host + at, PAGE);
      p->changed[at / PAGE / 64] |= BIT64(at / PAGE % 64);
    }
    // (Whoever is called off halfway hasn't said so: then it's none that's good.)
    p->epoch = ONES;
  }
}
/** Pages that have changed are copied by the GPU, as many as lie together in one go. */
static void copy_changed(struct gpu_table *t, struct piece *p) {
  for (u64 at = 0; at < p->bytes;) {
    if ((p->changed[at / PAGE / 64] >> at / PAGE % 64 & 1) == 0) {
      at += PAGE;
      continue;
    }
    const u64 from = at;
    while (at < p->bytes && (p->changed[at / PAGE / 64] >> at / PAGE % 64 & 1) != 0) at += PAGE;
    gpu_copy(t->d, &p->same, from, &p->copy, from, at - from);
    t->copied += at - from;
  }
}
/** All that's due is made to be what memory has now. false: it isn't, for now. */
static bool copy_now(struct gpu_table *t, struct worker *w) {
  for (u32 n = 0; n < due.n; n++) {
    struct piece *const p = due.piece[n];
    if (p->copy.at != 0) {
      t->compared += p->bytes;
      continue;
    }
    if (gpu_buffer_new(t->d, &p->copy, p->bytes, GPU_NEAR) && gpu_buffer_new(t->d, &p->same, p->bytes, GPU_FAR)) {
      t->copies_n++;
      p->epoch = 0;
      continue;
    }
    gpu_buffer_free(t->d, &p->copy);
    gpu_buffer_free(t->d, &p->same);
    due.piece[n--] = due.piece[--due.n];
  }
  atomic_store(&due.next, 0);
  if (due.n > 1) pool_all(w, look_at, NULL);
  else look_at(w, NULL);
  if (!pool_goes_on(w)) {
    // (Which of them were looked at isn't known: all are made anew.)
    for (u32 n = 0; n < due.n; n++) due.piece[n]->epoch = 0;
    return false;
  }
  bool any = false;
  for (u32 n = 0; n < due.n; n++)
    for (u32 k = 0; k < ROWS / 64; k++) any |= due.piece[n]->changed[k] != 0;
  if (any) {
    if (!gpu_begin(t->d)) return false;
    gpu_together(t->d);
    for (u32 n = 0; n < due.n; n++) copy_changed(t, due.piece[n]);
    if (gpu_submit(t->d) == 0) return false;
  }
  for (u32 n = 0; n < due.n; n++) due.piece[n]->epoch = t->epoch;
  return true;
}
/** Whether it's time to have copies of what's only read, or to look again whether those there are still hold: if so, that's done. */
static void weigh(struct gpu_table *t, struct worker *w, struct space_table *s) {
  if (t->spent < COMPARING && !t->eager) return;
  // What there is to do: pieces that aren't written, of regions that aren't.
  static u64 seen[PIECES];
  static u32 count;
  count++;
  u32 old = 0, new = 0, made = 0;
  for (int turn = 0; turn < 2; turn++) {
    due.n = 0;
    const bool makes = t->eager || t->spent_in_all >= (u64)new * COPYING;
    if (turn == 1 && (old + (makes ? new : 0) == 0 || (!t->eager && t->spent < (u64)old * COMPARING))) return;
    for (u32 i = 0; i < s->n; i++) {
      const struct region *const r = s->regions[i];
      for (u32 k = 0, last = 0; k < ROWS && !r->writes; k++) {
        const u32 n = r->to[k].piece;
        if (n == 0 || n == last) continue;
        last = n;
        struct piece *const p = &t->pieces[n - 1];
        if (p->written || p->epoch == t->epoch || seen[n - 1] == count * 2ull + (u32)turn) continue;
        seen[n - 1] = count * 2ull + (u32)turn;
        const bool there = p->copy.at != 0;
        if (turn == 0) {
          old += there;
          new += !there && t->copies_n + new < COPIES_MOST;
        } else if (there || (makes && made++ < new)) due.piece[due.n++] = p;
      }
    }
    if (turn == 0) continue;
    if (due.n == 0 || !copy_now(t, w)) return;
    if (makes) t->spent_in_all = 0;
    t->copies = true;
    t->spent = 0;
    t->direct = false;
    for (u32 i = 0; i < s->n; i++) region_tell(t, s, i);
  }
}
/** Copies of another epoch aren't used any more. */
static void copies_hold(struct gpu_table *t, struct space_table *s) {
  if (t->told == t->epoch) return;
  t->told = t->epoch;
  t->spent = 0;
  if (!t->copies) return;
  t->copies = false;
  for (u32 i = 0; i < s->n; i++) region_tell(t, s, i);
}
static void slot_tell(const struct space_table *s, u32 slot) { memcpy((struct gpu_region *)s->hash.map + slot, &s->slots[slot], sizeof *s->slots); }
static void disown(struct space_table *s) {
  while (s->owned_n > 0) {
    const u32 slot = s->owned[--s->owned_n];
    s->slots[slot] = (struct gpu_region){0};
    slot_tell(s, slot);
  }
}
bool gpu_table_own(struct gpu_table *t, u64 va, const struct gpu_buffer *b, struct gpu_push *push) {
  struct space_table *const s = t->last;
  if (s == NULL || va % WHOLE != 0 || b->size > OWNED_MOST * (u64)WHOLE || !marks_there(t, s)) return false;
  for (u64 n = 0; n < b->size;) {
    struct region r = {.number = (u32)((va + n) / WHOLE) + 1};
    if (slot_find(s, &r)) {
      s->slots[r.slot].to = (b->at + n) | GPU_THERE | GPU_WRITES;
      s->slots[r.slot].marks = s->marks.at + WRITTEN_MOST * (ROWS * 4ull);
      slot_tell(s, r.slot);
      s->owned[s->owned_n++] = r.slot;
      n += WHOLE;
      continue;
    }
    // (There's no place for it: a larger table, and all of it anew.)
    if (!hash_new(t, s, s->slots_n * 2)) return false;
    for (u32 i = 0; i < s->n; i++) region_tell(t, s, i);
    n = 0;
  }
  push->table = s->hash.at;
  push->regions = s->slots_n - 1;
  return true;
}
void gpu_table_settle(struct gpu_table *t) {
  if (!t->full && t->age == guest_age(t->c)) return;
  drop_all(t);
  t->age = guest_age(t->c);
  t->full = false;
}
bool gpu_table_ready(struct gpu_table *t, struct worker *w, const struct space *space, struct gpu_push *push) {
  gpu_table_settle(t);
  struct space_table *const s = space_of(t, space);
  if (s == NULL) return false;
  s->used = ++t->now;
  disown(s);
  const bool other = t->last != s;
  t->last = s;
  for (u32 i = 0; i < s->n; i++) {
    struct region *const r = s->regions[i];
    if (!region_holds(t, r)) {
      space_look(t->c, &s->space, (u64)(r->number - 1) * WHOLE, &r->look);
      region_read(t, r);
      region_tell(t, s, i);
    } else if (other) region_tell(t, s, i);
  }
  copies_hold(t, s);
  if (t->direct) weigh(t, w, s);
  push->table = s->hash.at;
  push->regions = s->slots_n - 1;
  return true;
}
void gpu_table_list(const struct gpu_table *t, u64 va, u32 n, u64 *to) {
  const struct space_table *const s = t->last;
  for (u32 i = 0; i < n; i++) {
    const u32 number = (u32)(va / WHOLE) + i + 1;
    to[i] = 0;
    for (u32 at = number * 0x9e3779b1u >> 12, k = 0; s != NULL && k < GPU_PROBES; k++, at++) {
      const struct gpu_region *const r = &s->slots[at & (s->slots_n - 1)];
      if (r->region != number) continue;
      to[i] = r->pages != 0 ? r->pages | GPU_PAGES : r->to & ~(u64)GPU_WRITES;
      break;
    }
  }
}
void gpu_table_after(struct gpu_table *t) {
  struct space_table *const s = t->last;
  if (s != NULL && s->marks_n > 0) gpu_copy(t->d, &s->marks, 0, &s->marks_here, 0, s->marks_n * (ROWS * 4ull));
}
void gpu_table_written(struct gpu_table *t, who_t who) {
  struct space_table *const s = t->last;
  if (s == NULL) return;
  for (u32 m = 0; m < s->marks_n; m++) {
    const u32 *const marks = (const u32 *)s->marks_here.map + m * ROWS;
    u32 any = 0;
    for (u32 i = 0; i < ROWS; i++) any |= marks[i];
    if (any == 0) continue;
    const u64 va = (u64)(s->regions[s->marked[m]]->number - 1) * WHOLE;
    for (u32 i = 0; i < ROWS; i++) {
      if (marks[i] == 0) continue;
      u64 left;
      space_at(t->c, &s->space, va + i * (u64)PAGE, &left, NULL, true, who);
    }
    memset((u32 *)s->marks.map + m * ROWS, 0, ROWS * 4);
  }
}

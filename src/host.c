#include "host.h"
#include "engines.h"
#include "native.h"
#include "render.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * What a guest never has: one of these places, 64 MiB each. In them are the words for ends of batches, and what goes ahead of a queue's first
 * batch, 64 KiB each.
 */
static const u64 PLACES[] = {0x5b5a00000000ull, 0x3c7100000000ull, 0x6d1200000000ull};
enum { PLACE = 64 * MIB, SPACES = 64, CONTEXTS = 1024 };
#define NOBODYS (~0ull)
/** Marks of xe's PAT, by index (xe_pat.c, xe2_pat_table). */
static const u16 PAT[] = {0xc, 0xe, 0xf, 0x3c, 0x32, 0x3e, 0x41c, 0x33, 0x30, 0x20c, 0x230, 0x61c, 0x23c, 0, 0x200, 0x614};

/** Pages that follow each other, here and there. */
struct extent {
  u64 va, bytes, from;
  u8 what;
  bool readonly;
  u16 pat;
};
struct extents {
  struct extent *all;
  u32 n, room, tables;
  /** Of each level one that leads nowhere, as it was found; ONES: none was. */
  u64 nowhere[5];
  /** Tables that were read, in that order. */
  u64 *read;
  /** And what was in them. */
  u8 *had;
  u32 read_n, read_room;
  /** The page of tables of 32 entries that was read last, and what's in it. */
  u64 small_of, small[512];
};
/** For so many of a context's first batches what they tell it is followed, as far as so many commands: it takes the CPU a while. */
/** Words that a ring may tell a context between two batches: what goes ahead of one has a page of 64 KiB. */
enum { MOST_HEARD = NATIVE_PAGES / 4 - 8 };
enum { TOLD_BATCHES = 64, TOLD_COMMANDS = 16384 };
/** Fewer than that the CPU reads as quickly. */
enum { FEW_TABLES = 8 };
enum { MOST_TABLES = 1 << 17, MOST_EXTENTS = 1 << 22 };
struct mirror {
  /** NOBODYS: it goes with its last context. */
  u64 root;
  /** When the tables were as `is` has them. */
  u64 seen;
  struct native_space s;
  u64 place;
  struct extents is;
  /** Memory of the guest's went: it's all looked at again, even if the tables are as they were. */
  bool again;
  u64 used;
  u32 contexts;
};
struct hosted {
  /** What the context's image has, and where that is. */
  u32 mark, lrca;
  u8 class;
  struct mirror *m;
  struct native_queue q;
  struct native_buffer ahead;
  u64 used, batches;
  /** What its ring told it since its last batch. */
  u32 *heard, heard_n, heard_room;
  /** Of those that are stopped, and what its last batch was on. */
  struct hosted *next;
  enum engine on;
};
/** What brings pages here: an address space with all of video memory in it, and a copy engine's queue. */
struct fetching {
  bool there, never;
  struct native_space s;
  struct native_queue q;
  struct native_buffer pages, batch;
  u64 began, times, ns, brought;
  /** While it's made: where the next command goes, the last one's rows, the page after its last one, and how much there is. */
  u32 *w, *rows;
  u64 next, to;
};
/**
 * The page tables an engine's next batch goes by, brought all at once: those the last walk through its space read, in that order. Only that engine
 * waits for them.
 */
struct asked {
  struct fetching f;
  u64 root, *list;
  u32 n, room;
  /** It waits for them, or they're here and it hasn't come for them yet. */
  bool waits;
};
struct host {
  struct native n;
  struct native_buffer vram;
  struct mirror *spaces[SPACES];
  struct hosted *contexts[CONTEXTS];
  /** What each engine is at. */
  struct hosted *at[ENGINES];
  struct hosted *ending;
  struct extents next;
  struct fetching fetch;
  struct asked asked[ENGINES];
  struct native_piece *pieces;
  u32 pieces_room;
  u32 marks;
  /** What a batch says is followed: the card hears that from the batch. */
  bool follows;
  /** Draws, dispatches and copies out of rings, which the CPU did. */
  u64 by_cpu;
  u64 ahead;
  /** What was brought for the walk there is now, if anything was, and how far it has come in that. */
  const struct asked *by;
  u32 by_at;
  u64 alone, same;
  u64 clock, batches, here, hung, mapped, looked, ns_looking, ns_waiting, since[ENGINES];
};

// ------------------------------------------------------------ video memory

bool host_open(struct card *c, u64 bytes) {
  struct host *h = c->host = calloc(1, sizeof *h);
  if (h == NULL) bug("no memory");
  if (!native_open(&h->n, c->o.native) || !native_buffer_new(&h->n, &h->vram, bytes, true)) {
    fprintf(stderr, "b580: %s\n", h->n.why);
    return false;
  }
  u64 ticks, ns;
  const u64 here = now_ns(c);
  if (native_clock(&h->n, &ticks, &ns)) h->ahead = ticks - here * 192 / 10000;
  fprintf(stderr, "batches are carried out by the host's card, %s: %04x, %llu GiB of whose %.1f are the guest's\n", c->o.native, h->n.device,
          (unsigned long long)bytes / GIB, (double)h->n.vram / GIB);
  return true;
}
u8 *host_vram(struct card *c) { return c->host->vram.cpu; }
int host_file(struct card *c, u64 *offset) { return *offset = c->host->vram.offset, c->host->n.fd; }
u64 host_ticks_ahead(struct card *c) { return c->host != NULL ? c->host->ahead : 0; }

// ------------------------------------------- video memory, brought by the card

enum { VIDEO_AT = 40, PAGES_AT = 41, BATCH_AT = 42, FENCES_AT = 43 };
/** A buffer that has so much room at least, at its place. */
static bool room_for(struct host *h, struct fetching *f, struct native_buffer *b, u64 bytes, int at) {
  if (b->bytes >= bytes) return true;
  const struct native_piece none = {.what = NATIVE_NOTHING, .va = 1ull << at, .bytes = b->bytes};
  if (b->bytes != 0) native_map(&f->s, &none, 1), native_buffer_free(&h->n, b);
  bytes = (bytes + bytes / 2 + NATIVE_PAGES - 1) & ~(NATIVE_PAGES - 1);
  if (!native_buffer_new(&h->n, b, bytes, false)) return false;
  return native_map(&f->s, &(struct native_piece){NATIVE_BUFFER, NATIVE_SNOOPED, false, b->handle, 0, 1ull << at, bytes}, 1);
}
static bool fetch_new(struct host *h, struct fetching *f) {
  // (By an entry with compression on what's compressed is read as it was before that; what isn't, as it is. So does Linux, xe_migrate.c.
  const struct native_piece video = {NATIVE_BUFFER, 9, true, h->vram.handle, 0, 1ull << VIDEO_AT, h->vram.bytes};
  return native_space_new(&h->n, &f->s, 1ull << FENCES_AT, false) && native_map(&f->s, &video, 1) && native_queue_new(&f->s, &f->q, NATIVE_COPY);
}
/** For so many pages at the most. false: it can't be (told), now or ever. */
static bool bring_new(struct card *c, struct fetching *f, u64 pages) {
  struct host *const h = c->host;
  if (f->never) return false;
  if (!f->there) f->there = fetch_new(h, f), f->never = !f->there;
  if (f->never || !room_for(h, f, &f->pages, pages * PAGE, PAGES_AT) || !room_for(h, f, &f->batch, pages * 40 + 64, BATCH_AT)) {
    say(c, UNKNOWN, "the host's card brings nothing out of its memory: %s. The CPU reads it, which is slow", h->n.why);
    f->never = true;
    return false;
  }
  f->w = (u32 *)(void *)f->batch.cpu;
  f->rows = NULL;
  f->next = ~0ull;
  f->to = 0;
  return true;
}
/** One more page; gives where it will be. XY_FAST_COPY_BLT, of rows of a page each: pages that follow each other are one. */
static const u8 *bring(struct fetching *f, u64 from) {
  if (from == f->next && *f->rows >> 16 < 16384) *f->rows += 1 << 16;
  else {
    const u64 a = (1ull << PAGES_AT) + f->to, b = (1ull << VIDEO_AT) + from;
    const u32 copy[10] = {0x50800008, 3 << 24 | PAGE, 0, 1 << 16 | PAGE / 4, (u32)a, (u32)(a >> 32), 0, PAGE, (u32)b, (u32)(b >> 32)};
    memcpy(f->w, copy, sizeof copy);
    f->rows = f->w + 3;
    f->w += 10;
  }
  f->next = from + PAGE;
  f->to += PAGE;
  return f->pages.cpu + f->to - PAGE;
}
static bool bring_all(struct card *c, struct fetching *f) {
  if (f->to == 0) return true;
  *f->w = 0x05000000;
  f->began = now_ns(c);
  f->brought += f->to;
  if (native_give(&f->q, 1ull << BATCH_AT)) return true;
  say(c, UNKNOWN, "the host's card doesn't bring what's in its memory: %s", c->host->n.why);
  f->never = true;
  return false;
}
static bool brought(struct card *c, struct fetching *f, bool wait) {
  if (!f->q.busy) return true;
  enum native_end r;
  do {
    if (wait) native_wait(&f->q, 100 * MS);
    r = native_look(&f->q);
  } while (r == NATIVE_BUSY && wait);
  if (r == NATIVE_BUSY) return false;
  if (r != NATIVE_DONE) {
    say(c, UNKNOWN, "the host's card doesn't bring what's in its memory any more: %s", c->host->n.why);
    f->never = true;
  }
  f->times++;
  f->ns += now_ns(c) - f->began;
  return true;
}

// ------------------------------------------------------------------ tables

static void add(struct extents *x, struct extent e) {
  struct extent *const last = x->n > 0 ? &x->all[x->n - 1] : NULL;
  if (last != NULL && last->va + last->bytes == e.va && last->what == e.what && last->pat == e.pat && last->readonly == e.readonly &&
      (e.what == NATIVE_NULL || last->from + last->bytes == e.from)) {
    last->bytes += e.bytes;
    return;
  }
  if (x->n == x->room) {
    x->room = x->room == 0 ? 1024 : x->room * 2;
    x->all = realloc(x->all, x->room * sizeof *x->all);
    if (x->all == NULL) bug("no memory");
  }
  x->all[x->n++] = e;
}
static u16 pat_there(struct card *c, u64 e, int level, bool ours) {
  const u32 value = gt_pat(c, e, level);
  // (xe has the machine's memory snooped, and not compressed.)
  // But what isn't to stay in the L3 mustn't: a CPU writes there while the card reads, and nobody would have it forgotten.
  const bool kept = (value >> 4 & 3) == 0;
  if (ours && ((value & 3) == 0 || (value & BIT(9)))) return kept ? NATIVE_SNOOPED : NATIVE_UNCACHED;
  // (What's for the display stays in the L3 until the driver has that flushed, by a register that's here: so it doesn't go there at all.)
  if ((value >> 4 & 3) == 1) return value & BIT(9) ? 12 : 3;
  for (u16 i = 0; i < COUNT(PAT); i++)
    if (PAT[i] == value && value != 0) return i;
  if (ours) return kept ? NATIVE_SNOOPED : NATIVE_UNCACHED;
  return value & BIT(9) ? (kept ? 9 : 12) : kept ? NATIVE_PLAIN : 3;
}
/** An entry that leads to memory. */
static void leaf(struct card *c, struct extents *x, u64 va, u64 e, int level) {
  const u64 bytes = (u64)PAGE << (9 * level), to = e & (level == 0 ? 0xffffffffff000ull : 0xfffffffffe000ull) & ~(bytes - 1);
  struct extent n = {.va = va, .bytes = bytes, .from = to, .readonly = !(e & 2)};
  // (What reads as 0 is what the host's card has wherever nothing is mapped.)
  if (e & 0x200) return;
  if (e & 0x800) {
    if (to + bytes > VRAM) return;
    n.what = NATIVE_BUFFER;
    n.pat = pat_there(c, e, level, false);
  } else {
    // (In pieces, as the machine's memory needn't be in one here.)
    n.what = NATIVE_OURS;
    n.pat = pat_there(c, e, level, true);
    for (u64 k = 0; k < bytes; k += PAGE) {
      bool writable = false;
      const u8 *at = guest_look(c, to + k, PAGE, &writable);
      if (at == NULL) continue;
      add(x, (struct extent){va + k, PAGE, (u64)(uintptr_t)at, NATIVE_OURS, n.readonly || !writable, n.pat});
    }
    return;
  }
  add(x, n);
}
/**
 * Whether the tables for the engine's next batch are here; the first time, they're asked for. A walk finds them there where it comes by them, in
 * the same order but for what's new. What isn't among them it reads from the card's memory; and all, if there are few.
 */
static bool tables_here(struct card *c, enum engine id, const struct mirror *m) {
  struct asked *const a = &c->host->asked[id];
  // (It may still be at what a context wanted that's gone.)
  if (!brought(c, &a->f, false)) return false;
  if (a->waits && a->root == m->root && !a->f.never) return true;
  a->waits = false;
  a->n = 0;
  const u32 n = m->is.read_n;
  if (n < FEW_TABLES || !bring_new(c, &a->f, n)) return true;
  if (n > a->room) {
    a->room = n + n / 2;
    a->list = realloc(a->list, a->room * sizeof *a->list);
    if (a->list == NULL) bug("no memory");
  }
  memcpy(a->list, m->is.read, n * sizeof *a->list);
  for (u32 i = 0; i < n; i++) bring(&a->f, a->list[i]);
  if (!bring_all(c, &a->f)) return true;
  a->n = n;
  a->root = m->root;
  return !(a->waits = true);
}
static void table_out(struct card *c, struct extents *x, u64 *to, u64 table) {
  struct host *const h = c->host;
  h->looked++;
  if (x->read_n == x->read_room) {
    x->read_room = x->read_room == 0 ? 256 : x->read_room * 2;
    x->read = realloc(x->read, x->read_room * sizeof *x->read);
    x->had = realloc(x->had, x->read_room * PAGE);
    if (x->read == NULL || x->had == NULL) bug("no memory");
  }
  x->read[x->read_n++] = table;
  for (u32 i = h->by_at; h->by != NULL && i < h->by->n && i < h->by_at + 64; i++)
    if (h->by->list[i] == table) {
      memcpy(to, h->by->f.pages.cpu + (u64)i * PAGE, PAGE);
      h->by_at = i + 1;
      goto here;
    }
  h->alone++;
  mem_out(c, to, h->vram.cpu + table, PAGE);
here:
  memcpy(x->had + (u64)(x->read_n - 1) * PAGE, to, PAGE);
}
/** false: there are more tables than anybody has, or they lead to themselves. */
static bool tables(struct card *c, struct extents *x, u64 table, u64 va, int level) {
  u64 t[512] __attribute__((aligned(64)));
  if (level == 4) {
    x->tables = x->read_n = 0;
    x->small_of = ~0ull;
    memset(x->nowhere, 0xff, sizeof x->nowhere);
  }
  if (table + PAGE > VRAM_CCS || table == x->nowhere[level]) return true;
  if (++x->tables > MOST_TABLES || x->n > MOST_EXTENTS) return false;
  table_out(c, x, t, table);
  // One page, or one table, 512 times: drivers have that wherever there's nothing, all the way down, so that what comes there hurts nobody.
  u64 differ = 0;
  for (u32 i = 1; i < 512; i++) differ |= t[i] ^ t[0];
  if (differ == 0 && level < 4) return x->nowhere[level] = table, true;
  // (Of the top one, addresses of 48 bits reach the first entry alone, and Windows leaves in the others what was there.)
  for (u32 i = 0; i < (level == 4 ? 1u : 512u); i++) {
    const u64 e = t[i], at = va + ((u64)i << (12 + 9 * level));
    if (!(e & 1)) continue;
    if (level == 0 || (e & 0x80)) {
      if (level <= 2) leaf(c, x, at, e, level);
    } else if (level == 1 && (e & 0x40)) {
      // 32 entries of 64 KiB, four such tables or more to a page.
      const u64 of = e & 0xfffffffffff00ull;
      if (of + 32 * 8 > VRAM_CCS) continue;
      const u64 page = of & ~(u64)(PAGE - 1);
      if (x->small_of != page) table_out(c, x, x->small, page), x->small_of = page;
      const u64 *const small = x->small + of % PAGE / 8;
      for (u32 k = 0; k < 32; k++)
        if (small[k] & 1)
          for (u32 p = 0; p < 16; p++) leaf(c, x, at + k * 65536ull + p * PAGE, (small[k] & ~0xf000ull) | p * PAGE, 0);
    } else if (!tables(c, x, e & 0xffffffffff000ull, at, level - 1)) return false;
  }
  return true;
}
static void piece(struct host *h, u32 *n, const struct extent *x, u64 from, u64 to, bool there) {
  // (Video memory by whole pages of its own: what differs in one is all of it.)
  if (x->what == NATIVE_BUFFER) from &= ~(h->n.grain - 1), to = (to + h->n.grain - 1) & ~(h->n.grain - 1);
  if (*n == h->pieces_room) {
    h->pieces_room = h->pieces_room == 0 ? 1024 : h->pieces_room * 2;
    h->pieces = realloc(h->pieces, h->pieces_room * sizeof *h->pieces);
    if (h->pieces == NULL) bug("no memory");
  }
  h->pieces[(*n)++] =
      there ? (struct native_piece){x->what, x->pat, x->readonly, x->what == NATIVE_BUFFER ? h->vram.handle : 0,
                                    x->what == NATIVE_NULL ? 0 : x->from + (from - x->va), from, to - from}
            : (struct native_piece){.what = NATIVE_NOTHING, .va = from, .bytes = to - from};
}
/** What of `a` isn't the same in `b`: as what's mapped (there), or as what isn't any more. Both are in the order of their addresses. */
static void differs(struct host *h, u32 *n, const struct extents *a, const struct extents *b, bool there) {
  u32 k = 0;
  for (u32 i = 0; i < a->n; i++) {
    const struct extent *const x = &a->all[i];
    // (Since when it differs; ONES of 64 bits: it doesn't.)
    u64 since = ~0ull;
    for (u64 at = x->va, end = x->va + x->bytes, next; at < end; at = next) {
      while (k < b->n && b->all[k].va + b->all[k].bytes <= at) k++;
      const struct extent *const y = k < b->n ? &b->all[k] : NULL;
      bool same = false;
      if (y == NULL || y->va >= end) next = end;
      else if (y->va > at) next = y->va;
      else {
        next = y->va + y->bytes < end ? y->va + y->bytes : end;
        same = x->what == y->what && x->pat == y->pat && x->readonly == y->readonly && (x->what == NATIVE_NULL || x->from - x->va == y->from - y->va);
      }
      if (same && since != ~0ull) piece(h, n, x, since, at, there), since = ~0ull;
      if (!same && since == ~0ull) since = at;
    }
    if (since != ~0ull) piece(h, n, x, since, x->va + x->bytes, there);
  }
}
/** Whether xe can map it. */
static bool possible(struct card *c, const struct mirror *m, const struct extents *x) {
  for (u32 i = 0; i < x->n; i++) {
    const struct extent *e = &x->all[i];
    if (e->what == NATIVE_BUFFER && ((e->va | e->from | e->bytes) & (c->host->n.grain - 1)) != 0) {
      say(c, UNKNOWN, "%llx leads to video memory at %llx, %llu KiB of it: the host's card has that in pages of %llu KiB alone",
          (unsigned long long)e->va, (unsigned long long)e->from, (unsigned long long)e->bytes / 1024, (unsigned long long)c->host->n.grain / 1024);
      return false;
    }
    if (e->va < m->place + PLACE && e->va + e->bytes > m->place) {
      say(c, UNKNOWN, "the guest has memory at %llx, where what the host's card needs is", (unsigned long long)e->va);
      return false;
    }
  }
  return true;
}
/** What the guest's tables say is so there, from the next batch on. */
static bool follow(struct card *c, struct mirror *m, struct asked *a) {
  struct host *const h = c->host;
  const u64 began = now_ns(c), n_here = a->n;
  a->waits = false;
  a->n = 0;
  // (Another engine may have gone by later ones since they were asked for: back to these is no way to go.)
  const bool late = n_here != 0 && a->f.began < m->seen;
  if (n_here != 0 && !m->again &&
      (late || (n_here == m->is.read_n && memcmp(a->list, m->is.read, n_here * sizeof *a->list) == 0 && memcmp(m->is.had, a->f.pages.cpu, n_here * PAGE) == 0))) {
    if (!late) m->seen = a->f.began;
    h->ns_looking += now_ns(c) - began;
    h->same++;
    return true;
  }
  if (!late) a->n = (u32)n_here;
  m->seen = a->n != 0 ? a->f.began : began;
  h->next.n = 0;
  h->by = a;
  h->by_at = 0;
  bool good = tables(c, &h->next, m->root, 0, 4);
  h->by = NULL;
  a->n = 0;
  if (!good) say(c, WRONG, "the page tables at %llx have no end", (unsigned long long)m->root);
  good = good && possible(c, m, &h->next);
  if (good) {
    // What's not so any more, and then what's new. The rest stays, as other engines may be at work there.
    u32 n = 0;
    differs(h, &n, &m->is, &h->next, false);
    differs(h, &n, &h->next, &m->is, true);
    h->mapped += n;
    good = n == 0 || native_map(&m->s, h->pieces, n);
    if (!good) say(c, UNKNOWN, "the host's card doesn't get the guest's address space: %s", h->n.why);
    m->again = !good;
    const struct extents swap = m->is;
    m->is = h->next;
    h->next = swap;
  }
  h->ns_looking += now_ns(c) - began;
  return good;
}

// ---------------------------------------------------------- spaces, contexts

static void space_free(struct mirror *m) {
  native_space_free(&m->s);
  free(m->is.all);
  free(m->is.read);
  free(m->is.had);
  free(m);
}
static void context_free(struct host *h, struct hosted *x) {
  struct mirror *const m = x->m;
  const struct native_piece none = {.what = NATIVE_NOTHING, .va = m->place + (1 + x->q.slot) * NATIVE_PAGES, .bytes = NATIVE_PAGES};
  native_queue_free(&x->q);
  if (x->ahead.bytes != 0) {
    native_map(&m->s, &none, 1);
    native_buffer_free(&h->n, &x->ahead);
  }
  free(x->heard);
  free(x);
  if (--m->contexts == 0 && m->root == NOBODYS) space_free(m);
}
static void context_gone(struct host *h, struct hosted *x) {
  for (u32 i = 0; i < CONTEXTS; i++)
    if (h->contexts[i] == x) h->contexts[i] = NULL;
  for (enum engine i = 0; i < ENGINES; i++)
    if (h->at[i] == x) h->at[i] = NULL, x->on = i;
  if (!x->q.busy) return context_free(h, x);
  native_queue_stop(&x->q);
  x->next = h->ending;
  h->ending = x;
}
static void space_gone(struct host *h, struct mirror *m) {
  for (u32 i = 0; i < SPACES; i++)
    if (h->spaces[i] == m) h->spaces[i] = NULL;
  m->contexts++;
  for (u32 i = 0; i < CONTEXTS; i++)
    if (h->contexts[i] != NULL && h->contexts[i]->m == m) context_gone(h, h->contexts[i]);
  m->root = NOBODYS;
  if (--m->contexts == 0) space_free(m);
}
bool host_ended(struct card *c) {
  struct host *const h = c->host;
  if (h == NULL) return true;
  for (struct hosted **p = &h->ending; *p != NULL;) {
    struct hosted *const x = *p;
    if (native_queue_gone(&x->q)) *p = x->next, context_free(h, x);
    else p = &x->next;
  }
  return h->ending == NULL;
}
bool host_resets(struct card *c) { return c->host != NULL && c->host->ending != NULL && !host_ended(c); }
bool host_ending(const struct card *c, enum engine e) {
  if (c->host != NULL)
    for (const struct hosted *x = c->host->ending; x != NULL; x = x->next)
      if (x->on == e) return true;
  return false;
}
static bool at_work(const struct host *h, const struct mirror *m, const struct hosted *x) {
  for (u32 i = 0; i < ENGINES; i++)
    if (h->at[i] != NULL && (h->at[i] == x || h->at[i]->m == m)) return true;
  return false;
}
static struct mirror *space_of(struct card *c, u64 root) {
  struct host *const h = c->host;
  u32 place = SPACES, oldest = SPACES;
  for (u32 i = 0; i < SPACES; i++) {
    if (h->spaces[i] == NULL) place = i;
    else if (h->spaces[i]->root == root) return h->spaces[i]->used = ++h->clock, h->spaces[i];
    else if (!at_work(h, h->spaces[i], NULL) && (oldest == SPACES || h->spaces[i]->used < h->spaces[oldest]->used)) oldest = i;
  }
  if (place == SPACES) {
    if (oldest == SPACES) return NULL;
    space_gone(h, h->spaces[place = oldest]);
  }
  struct mirror *m = calloc(1, sizeof *m);
  if (m == NULL) bug("no memory");
  *m = (struct mirror){.root = root, .used = ++h->clock};
  h->next.n = 0;
  tables(c, &h->next, root, 0, 4);
  for (u32 i = 0; i < COUNT(PLACES); i++) {
    m->place = PLACES[i];
    bool there = false;
    for (u32 k = 0; k < h->next.n; k++) there |= h->next.all[k].va < m->place + PLACE && h->next.all[k].va + h->next.all[k].bytes > m->place;
    if (!there) break;
  }
  if (!native_space_new(&h->n, &m->s, m->place, true)) {
    say(c, UNKNOWN, "the host's card has no address space for the guest: %s", h->n.why);
    free(m);
    return NULL;
  }
  return h->spaces[place] = m;
}
static struct hosted *find(struct host *h, const struct engine_state *e) {
  if (e->hosted == 0) return NULL;
  for (u32 i = 0; i < CONTEXTS; i++)
    if (h->contexts[i] != NULL && h->contexts[i]->mark == e->hosted) return h->contexts[i];
  return NULL;
}
/** The context's queue, with what it's to be told first ahead; NULL: it isn't to be had (told). */
static struct hosted *context_new(struct card *c, struct engine_state *e, struct mirror *m) {
  struct host *const h = c->host;
  u32 place = CONTEXTS, oldest = CONTEXTS;
  for (u32 i = 0; i < CONTEXTS; i++)
    if (h->contexts[i] == NULL) place = i;
    else if (!at_work(h, NULL, h->contexts[i]) && (oldest == CONTEXTS || h->contexts[i]->used < h->contexts[oldest]->used)) oldest = i;
  if (place == CONTEXTS) context_gone(h, h->contexts[place = oldest]);
  struct hosted *x = calloc(1, sizeof *x);
  if (x == NULL) bug("no memory");
  *x = (struct hosted){.mark = ++h->marks, .lrca = e->lrca, .class = e->info->guc_class, .m = m};
  m->contexts++;
  h->contexts[place] = x;
  if (native_queue_new(&m->s, &x->q, is_render(e) ? NATIVE_RENDER : is_compute(e) ? NATIVE_COMPUTE : NATIVE_COPY)) {
    if (native_buffer_new(&h->n, &x->ahead, NATIVE_PAGES, false)) {
      const struct native_piece there = {
          NATIVE_BUFFER, NATIVE_SNOOPED, false, x->ahead.handle, 0, m->place + (1 + x->q.slot) * NATIVE_PAGES, NATIVE_PAGES};
      if (native_map(&m->s, &there, 1)) return x;
    }
  }
  say(c, UNKNOWN, "the host's card has no queue for the context at %08x: %s", e->lrca, h->n.why);
  context_gone(h, x);
  return NULL;
}

// ----------------------------------------------------------------- batches

/** Whether there's anything in it for a GPU: something that's drawn, dispatched or copied. What isn't understood is. */
static bool has_work(struct card *c, struct engine_state *e, u64 at) {
  for (u32 n = 0, w[3]; n < 8192; n++) {
    if (!engine_read(c, e, (struct place){at, false}, w, 4, "a look ahead")) return false;
    const u32 client = w[0] >> 29, op = FIELD(w[0], 28, 23), many = command_length(w[0]);
    if (many == 0) return true;
    if (client == 0) {
      if (op == 0x0a) return false;
      if (op == 0x31) {
        if (many != 3 || !(w[0] & BIT(8)) || (w[0] & BIT(22)) || !engine_read(c, e, (struct place){at, false}, w, 12, "a look ahead")) return true;
        at = ((u64)w[2] << 32 | w[1]) & 0xfffffffffffcull;
        continue;
      }
    } else if (client != 3) return true;
    else {
      // 3DPRIMITIVE and its like (7b00 to 7bff), COMPUTE_WALKER (7208).
      const u32 kind = w[0] >> 16;
      if (kind >> 8 == 0x7b || kind == 0x7208) return true;
    }
    at += many * 4;
  }
  return true;
}
bool host_takes(struct card *c, struct engine_state *e, u64 batch) {
  struct host *const h = c->host;
  if (h == NULL || is_media(e)) return false;
  if (h->at[e->id] != NULL || h->asked[e->id].waits) return true;
  const struct hosted *const x = find(h, e);
  if (x != NULL && x->lrca == e->lrca && x->class == e->info->guc_class && x->m->root == e->space.root) return true;
  // (A driver makes contexts of a copy of another one's image. What that one was told by batches that went to the host's card isn't in it.)
  if (x != NULL && x->lrca != e->lrca && x->batches > TOLD_BATCHES)
    say(c, UNKNOWN, "%s: the context at %08x is a copy of the one at %08x, whose state the host's card has: it begins with what that one had after its first batches",
        e->info->name, e->lrca, x->lrca);
  e->hosted = 0;
  if (has_work(c, e, batch)) return true;
  h->here++;
  return false;
}
/**
 * Follows what a batch tells its context, without doing anything, as only the real card has its state otherwise. Drivers make new contexts of
 * the image of one that has run (Windows' has its first one tell the card all there is, and copies that), and one whose queue is lost begins
 * anew by it, too.
 */
static void told(struct card *c, struct engine_state *e, u64 at) {
  static u32 w[WORDS];
  for (u32 n = 0; n < TOLD_COMMANDS; n++) {
    const struct place from = {at, false};
    if (!engine_read(c, e, from, w, 4, "a look ahead")) return;
    const u32 client = w[0] >> 29, op = FIELD(w[0], 28, 23), many = command_length(w[0]);
    if (many == 0 || many > WORDS) return;
    const bool state = client == 3 && !is_copy(e) && w[0] >> 24 != 0x7a && w[0] >> 24 != 0x7b;
    if (many > 1 && (state || (client == 0 && (op == 0x22 || op == 0x31))) && !engine_read(c, e, from, w, many * 4, "a look ahead")) return;
    if (state) render_told(c, e->id, w, many);
    else if (client == 0 && op == 0x22) mi_command(c, e, w, many);
    else if (client == 0 && op == 0x0a) return;
    else if (client == 0 && op == 0x31) {
      if (many != 3 || !(w[0] & BIT(8)) || (w[0] & BIT(22))) return;
      at = ((u64)w[2] << 32 | w[1]) & 0xfffffffffffcull;
      continue;
    }
    at += many * 4;
  }
}
void host_not(struct card *c) { if (c->host != NULL) c->host->by_cpu++; }
void host_heard(struct card *c, struct engine_state *e, const u32 *words, u32 n) {
  struct host *const h = c->host;
  struct hosted *const x = h != NULL && !h->follows && !is_media(e) ? find(h, e) : NULL;
  if (x == NULL) return;
  if (x->heard_n + n > x->heard_room) {
    if (x->heard_n + n > MOST_HEARD) {
      say(c, UNKNOWN, "%s: the context at %08x is told more by its ring than the host's card is handed on", e->info->name, e->lrca);
      return;
    }
    x->heard_room = (x->heard_n + n) * 2 < MOST_HEARD ? (x->heard_n + n) * 2 : MOST_HEARD;
    x->heard = realloc(x->heard, x->heard_room * sizeof *x->heard);
    if (x->heard == NULL) bug("no memory");
  }
  memcpy(x->heard + x->heard_n, words, n * 4);
  x->heard_n += n;
}
/** That, and a jump to the batch it was before. */
static u64 heard_and(struct hosted *x, u64 batch) {
  if (x->heard_n == 0) return batch;
  u32 *const w = (u32 *)(void *)x->ahead.cpu;
  u32 n = x->heard_n;
  memcpy(w, x->heard, n * 4);
  w[n++] = 0x18800101, w[n++] = (u32)batch, w[n++] = (u32)(batch >> 32);
  x->heard_n = 0;
  return x->m->place + (1 + x->q.slot) * NATIVE_PAGES;
}
/** What the context was told goes ahead of its first batch there, and a jump to that. */
static u64 ahead_of(struct card *c, struct engine_state *e, struct hosted *x, u64 batch) {
  u32 *const w = (u32 *)(void *)x->ahead.cpu;
  const u32 room = NATIVE_PAGES / 4 - 300;
  u32 n = is_copy(e) ? 0 : render_state_commands(c, e->id, w, room);
  n += engine_reg_commands(c, e, w + n, room - n);
  w[n++] = 0x18800101, w[n++] = (u32)batch, w[n++] = (u32)(batch >> 32);
  return x->m->place + (1 + x->q.slot) * NATIVE_PAGES;
}
enum result host_batch(struct card *c, struct engine_state *e, u64 batch) {
  struct host *const h = c->host;
  struct hosted *x = h->at[e->id];
  if (x == NULL) {
    struct mirror *const m = space_of(c, e->space.root);
    if (m != NULL && !tables_here(c, e->id, m)) return engine_wait(c, e);
    if (m == NULL || !follow(c, m, &h->asked[e->id])) return engine_bad(c, e, "starts a batch the host's card can't have");
    x = find(h, e);
    u64 from = batch;
    if (x == NULL) {
      if ((x = context_new(c, e, m)) == NULL) return engine_bad(c, e, "starts a batch the host's card can't have");
      from = ahead_of(c, e, x, batch);
    } else from = heard_and(x, batch);
    x->used = ++h->clock;
    h->follows = true;
    if (x->batches++ < TOLD_BATCHES) told(c, e, batch);
    h->follows = false;
    e->hosted = x->mark;
    if (!native_give(&x->q, from)) {
      say(c, UNKNOWN, "%s: the host's card doesn't take a batch: %s", e->info->name, h->n.why);
      context_gone(h, x);
      return engine_bad(c, e, "starts a batch the host's card doesn't take");
    }
    h->at[e->id] = x;
    h->since[e->id] = now_ns(c);
    h->batches++;
    if (c->o.trace) trace(c, "%s: the batch at %llx is with the host's card", e->info->name, (unsigned long long)batch);
  }
  const enum native_end r = native_look(&x->q);
  if (r == NATIVE_BUSY) return engine_wait(c, e);
  h->at[e->id] = NULL;
  h->ns_waiting += now_ns(c) - h->since[e->id];
  if (r == NATIVE_DONE) return DONE;
  h->hung++;
  context_gone(h, x);
  return engine_bad(c, e, "starts a batch in which the host's card hung, or came to an address where nothing is");
}
bool host_busy(struct card *c, const struct engine_state *e) { return c->host != NULL && c->host->at[e->id] != NULL; }
bool host_waits(struct card *c, const struct engine_state *e) { return host_busy(c, e) || (c->host != NULL && c->host->asked[e->id].waits); }
int host_wakes(struct card *c) { return c->host != NULL ? c->host->n.wakes : -1; }
bool host_said(struct card *c) {
  const struct host *const h = c->host;
  if (h == NULL) return false;
  for (enum engine id = 0; id < ENGINES; id++)
    if ((h->at[id] != NULL && native_said(&h->at[id]->q)) || (h->asked[id].waits && native_said(&h->asked[id].f.q))) return true;
  return false;
}
void host_stop(struct card *c, struct engine_state *e) {
  struct host *const h = c->host;
  if (h == NULL) return;
  h->asked[e->id].waits = false;
  if (h->at[e->id] != NULL) context_gone(h, h->at[e->id]);
}
void host_reset(struct card *c) {
  struct host *const h = c->host;
  if (h == NULL) return;
  for (u32 i = 0; i < SPACES; i++)
    if (h->spaces[i] != NULL) space_gone(h, h->spaces[i]);
}
void host_guest_goes(struct card *c) {
  struct host *const h = c->host;
  if (h == NULL) return;
  // (All of it: before the next batch what's still there is mapped again.)
  for (u32 i = 0; i < SPACES; i++) {
    struct mirror *const m = h->spaces[i];
    if (m == NULL) continue;
    u32 n = 0, kept = 0;
    for (u32 k = 0; k < m->is.n; k++) {
      const struct extent x = m->is.all[k];
      if (x.what == NATIVE_OURS) piece(h, &n, &x, x.va, x.va + x.bytes, false);
      else m->is.all[kept++] = x;
    }
    m->is.n = kept;
    m->again = true;
    if (n != 0 && !native_map(&m->s, h->pieces, n)) say(c, UNKNOWN, "the host's card keeps memory of the guest's that's gone: %s", h->n.why);
  }
}
// ----------------------------------------------------------------- pictures

bool host_fetch(struct card *c, const u8 ***at, const u32 *n, u32 lists) {
  struct host *const h = c->host;
  u64 all = 0;
  for (u32 i = 0; i < lists; i++) all += n[i];
  if (all == 0) return true;
  if (!bring_new(c, &h->fetch, all)) return false;
  const u8 *const video = h->vram.cpu;
  for (u32 i = 0; i < lists; i++)
    for (u32 k = 0; k < n[i]; k++)
      if (at[i][k] >= video && at[i][k] < video + h->vram.bytes) at[i][k] = bring(&h->fetch, (u64)(at[i][k] - video));
  return bring_all(c, &h->fetch);
}
bool host_fetched(struct card *c, bool wait) { return brought(c, &c->host->fetch, wait); }
void host_summary(struct card *c) {
  const struct host *const h = c->host;
  if (h == NULL) return;
  fprintf(stderr, "the host's card had %llu batches, in %.1f ms each from being given to being done, and hung in %llu; %llu without work were done here\n",
          (unsigned long long)h->batches, h->batches > 0 ? (double)h->ns_waiting / (double)h->batches / 1e6 : 0, (unsigned long long)h->hung,
          (unsigned long long)h->here);
  if (h->by_cpu > 0) fprintf(stderr, "%llu draws, dispatches and copies weren't in batches of programs', and were done by the CPU\n", (unsigned long long)h->by_cpu);
  u64 times = 0, ns = 0;
  for (enum engine id = 0; id < ENGINES; id++) times += h->asked[id].f.times, ns += h->asked[id].f.ns;
  fprintf(stderr, "going through page tables took %.3f ms each time, after %.3f in which the card brought them, %.0f pages of them, %.0f read by the CPU, "
                  "and %llu times they were as before; %llu mappings in all\n",
          h->batches > 0 ? (double)h->ns_looking / (double)h->batches / 1e6 : 0, times > 0 ? (double)ns / (double)times / 1e6 : 0, h->batches > 0 ? (double)h->looked / (double)h->batches : 0,
          h->batches > 0 ? (double)h->alone / (double)h->batches : 0, (unsigned long long)h->same,
          (unsigned long long)h->mapped);
  const struct fetching *const f = &h->fetch;
  if (f->times > 0)
    fprintf(stderr, "it brought %llu pictures for the monitor, %.1f MiB each, in %.1f ms\n", (unsigned long long)f->times,
            (double)f->brought / (double)f->times / MIB, (double)f->ns / (double)f->times / 1e6);
}

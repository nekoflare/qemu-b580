// The tables by which the card's parts reach memory: the GGTT, and the
// address spaces of contexts. Both have TLBs, which keep entries as they were
// when they were used, until somebody has them forgotten: a driver that
// changes an entry and tells nobody gets the old page here, too, and hears of
// it. And what's known of video memory's pages besides what's in them: which
// are still in the L2, where the display doesn't look, and which are
// compressed. After Linux's xe_ggtt.c, xe_pt.c, xe_pat.c, regs/xe_gtt_defs.h.
#define _GNU_SOURCE
#include "gt.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { ENTRIES = 1 << 20, UNDRAINED = 1100, TOLD = 256 };
struct tables {
  u64 *ggtt;
  /** Entries that were written and may not have arrived yet, and what they were before; and a bit for each entry: it's one. */
  struct {
    u32 page;
    u64 was;
  } undrained[UNDRAINED];
  u32 n_undrained;
  u8 *late;
  /** Entries written since GMD_ID was. */
  u32 since_gmd_id;
  /** The GGTT's TLB: what an entry was when it was used, if its `seen` is `age`. */
  u64 *kept;
  u32 *seen, age;

  /** The last things address spaces' TLBs were told to forget, which each of them looks at when it next has something to do with it. */
  struct {
    u32 asid;
    u64 va, size;
  } told[TOLD];
  u32 n_told;

  /** For each page of video memory: 0, or what `dirty` was when it was written; and whether it's compressed. */
  u32 *written;
  /** By how it's cached: as anything (0), or as what's for the display (1, "transient"). They change when the L2 is flushed. */
  u32 dirty[2];
  /** A bit for each 256 bytes of a page, which is as much as is compressed at a time. */
  u16 *compressed;
};

/** Memory that takes some only where it's used. */
static void *zeroes(u64 n) {
  void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) bug("no memory");
  return p;
}
void tables_new(struct card *c) {
  struct tables *m = c->tables = calloc(1, sizeof *m);
  // (It's in video memory, where BAR 2 has it, too: whoever writes over that part changes entries.)
  m->ggtt = (u64 *)(void *)mem_table(c);
  m->late = zeroes(ENTRIES / 8);
  m->kept = zeroes(ENTRIES * sizeof(u64));
  m->seen = zeroes(ENTRIES * sizeof(u32));
  m->age = 1;
  m->written = zeroes(VRAM / PAGE * sizeof(u32));
  m->dirty[0] = 2;
  m->dirty[1] = 3;
  m->compressed = zeroes(VRAM / PAGE * sizeof(u16));
}

// ------------------------------------------------- the L2, and compression

/** The fields of a PAT entry (xe_pat.c: XE2_COMP_EN, XE2_L3_POLICY, XE2_COH_MODE). */
enum { POLICY_WB, POLICY_XD, POLICY_XA, POLICY_UC };
static u32 pat_entry(struct card *c, u32 index) {
  const struct reg *r = reg_find(c, index < 8 ? 0x4800 + index * 4 : 0x4848 + (index - 8) * 4);
  return r != NULL ? peek(c, r->at) : 0;
}
void l2_flushed(struct card *c, bool all) {
  struct tables *m = c->tables;
  // (0: never. The two are never the same.)
  if (all) m->dirty[0] += 2;
  m->dirty[1] += 2;
}
/** Blocks of 256 bytes of [at, at + n) that are in that page. */
static u16 blocks(u64 page, u64 at, u64 n) {
  const u64 from = at > page * PAGE ? at - page * PAGE : 0, last = at + n - 1 - page * PAGE;
  return (u16)((0xffffu << (from / 256)) & (0xffffu >> (15 - (last < PAGE ? last / 256 : 15))));
}
void vram_compressed(struct card *c, u64 at, u64 n, bool is) {
  u16 *all = c->tables->compressed;
  if (at >= VRAM || n > VRAM - at || n == 0) return;
  if (!is && at == 0 && n == VRAM) {
    madvise(all, VRAM / PAGE * sizeof *all, MADV_DONTNEED);
    return;
  }
  for (u64 p = at / PAGE; p <= (at + n - 1) / PAGE; p++) {
    const u16 old = __atomic_load_n(&all[p], __ATOMIC_RELAXED), those = blocks(p, at, n);
    // (Whoever draws may be several, each at blocks of its own of the same page.)
    if (is && (old & those) != those) __atomic_fetch_or(&all[p], those, __ATOMIC_RELAXED);
    if (!is && (old & those) != 0) __atomic_fetch_and(&all[p], (u16)~those, __ATOMIC_RELAXED);
  }
}
bool vram_is_compressed(struct card *c, u64 at) { return at < VRAM && (__atomic_load_n(&c->tables->compressed[at / PAGE], __ATOMIC_RELAXED) >> at % PAGE / 256 & 1) != 0; }
bool vram_any_compressed(struct card *c, u64 at, u64 n) {
  const u16 *all = c->tables->compressed;
  if (at >= VRAM || n > VRAM - at) return true;
  u32 any = 0;
  for (u64 p = at / PAGE; p < (at + n) / PAGE; p++) any |= __atomic_load_n(&all[p], __ATOMIC_RELAXED);
  return any != 0;
}
/** An engine writes n bytes there, by a PAT entry of that value. (0: some, at most to the end of the page.) */
static void wrote(struct card *c, u64 at, u64 n, u32 pat) {
  struct tables *m = c->tables;
  const u32 policy = FIELD(pat, 5, 4);
  const u32 mark = policy == POLICY_UC ? 0 : m->dirty[policy == POLICY_XD];
  for (u64 p = at / PAGE; p <= (at + (n != 0 ? n - 1 : 0)) / PAGE; p++) __atomic_store_n(&m->written[p], mark, __ATOMIC_RELAXED);
  // (Whoever is told of a mistake wants it to be one: of what may have been written, only what's sure counts as compressed.)
  if (FIELD(pat, 9, 9)) vram_compressed(c, at, n != 0 ? n : 1, true);
  else vram_compressed(c, at, n != 0 ? n : PAGE - at % PAGE, false);
}

// ----------------------------------------------------------------- the GGTT

static bool is_late(const struct tables *m, u32 page) { return (m->late[page / 8] >> page % 8) & 1; }
void ggtt_drained(struct card *c, bool by_gmd_id) {
  struct tables *m = c->tables;
  for (u32 i = 0; i < m->n_undrained; i++) m->late[m->undrained[i].page / 8] = 0;
  m->n_undrained = 0;
  if (by_gmd_id) m->since_gmd_id = 0;
}
u64 ggtt_entry_read(struct card *c, u32 page) {
  // (A read pushes the writes before it, as on any bus of PCI's.)
  ggtt_drained(c, false);
  return c->tables->ggtt[page % ENTRIES];
}
u64 ggtt_peek(struct card *c, u32 page) { return c->tables->ggtt[page % ENTRIES]; }
void ggtt_entry_write(struct card *c, u32 page, u64 entry) {
  struct tables *m = c->tables;
  page %= ENTRIES;
  const u64 was = m->ggtt[page];
  if (++m->since_gmd_id == UNDRAINED + 1)
    say(c, WRONG,
        "more than 1100 entries of the GGTT are written with no write to GMD_ID (d8c) between: the card doesn't keep up, and loses some "
        "(Wa_22019338487: write 0 there after every 1100 at most)");
  if (was == entry) return;
  const char *shown = display_uses(c, page);
  // (A picture has thousands of them: only the first of several in a row is said.)
  static u32 last_shown;
  if (shown != NULL && page != last_shown + 1)
    say(c, WRONG, "the GGTT's entry of %08x is changed, which %s shows: the picture goes wrong, or the display stops", page * PAGE, shown);
  if (shown != NULL) last_shown = page;
  if (!is_late(m, page)) {
    if (m->n_undrained == UNDRAINED) ggtt_drained(c, false);
    m->undrained[m->n_undrained].page = page;
    m->undrained[m->n_undrained++].was = was;
    m->late[page / 8] |= (u8)(1 << page % 8);
  }
  m->ggtt[page] = entry;
}
void ggtt_set(struct card *c, u32 page, u64 entry) {
  ggtt_drained(c, false);
  c->tables->ggtt[page % ENTRIES] = entry;
  c->tables->seen[page % ENTRIES] = 0;
}
void tlb_forget_ggtt(struct card *c) {
  struct tables *m = c->tables;
  if (++m->age == 0) {
    madvise(m->seen, ENTRIES * sizeof(u32), MADV_DONTNEED);
    m->age = 1;
  }
}
static u8 *ggtt_lead(struct card *c, u32 at, u64 e, bool write, who_t who) {
  const u64 to = e & 0xffffffffff000ull;
  if (!(e & 1)) {
    say(c, WRONG, "%s %s the GGTT at %08x: nothing's there", who, write ? "writes" : "reads", at & ~(PAGE - 1));
    return NULL;
  }
  return e & 2 ? vram(c, to, PAGE, who) : guest(c, to, PAGE, write, who);
}
u8 *ggtt_page(struct card *c, u32 at, bool write, who_t who) {
  struct tables *m = c->tables;
  const u32 page = at / PAGE;
  u64 e = m->ggtt[page];
  if (m->n_undrained != 0 && is_late(m, page)) {
    say(c, WRONG,
        "%s uses the GGTT at %08x, whose entry was written with nothing after it that makes sure it's there (a read of any register, or a "
        "write of VF_CAP_REG or GMD_ID): it still sees what was there before", who, page * PAGE);
    for (u32 i = 0; i < m->n_undrained; i++)
      if (m->undrained[i].page == page) e = m->undrained[i].was;
  }
  if (m->seen[page] == m->age) {
    if (m->kept[page] != e)
      say(c, WRONG,
          "%s uses the GGTT at %08x, whose entry is %llx now, by what the TLB still has of it, %llx: have the GGTT's TLB forget it after a "
          "change (PVC_GUC_TLB_INV_DESC0 and 1, or GuC's action 7000)", who, page * PAGE, (unsigned long long)e,
          (unsigned long long)m->kept[page]);
    e = m->kept[page];
  } else if (e & 1) {
    m->kept[page] = e;
    m->seen[page] = m->age;
  }
  u8 *p = ggtt_lead(c, at, e, write, who);
  // (Which L3 policy its PAT entry has, 53:52, is the first four's.)
  if (p != NULL && write && (e & 2)) wrote(c, (e & 0xffffffffff000ull) + at % PAGE, 0, pat_entry(c, FIELD(e, 53, 52)) & ~BIT(9));
  return p;
}
const u8 *ggtt_shown(struct card *c, u32 at, who_t who) { return entry_shown(c, at, c->tables->ggtt[at / PAGE], who); }
const u8 *entry_shown(struct card *c, u32 at, u64 e, who_t who) {
  struct tables *m = c->tables;
  u8 *p = ggtt_lead(c, at, e, false, who);
  if (p == NULL || !(e & 2)) return p;
  const u32 mark = __atomic_load_n(&m->written[(e & 0xffffffffff000ull) / PAGE], __ATOMIC_RELAXED);
  if (mark != 0 && (mark == m->dirty[0] || mark == m->dirty[1]))
    say(c, WRONG,
        "%s shows video memory at %llx, which an engine wrote and which is still in the L2: the display doesn't look there, and shows some of "
        "what was there before (%s)", who, (unsigned long long)(e & 0xfffffffe00000ull),
        mark == m->dirty[1] ? "it's written as transient: XE2_TDF_CTRL (b418) flushes that before a flip"
                            : "flush it at the end of the batch, or by XE2_GLOBAL_INVAL (b404)");
  return p;
}
static bool ggtt_copy(struct card *c, u32 at, u8 *bytes, u64 n, bool write, who_t who) {
  while (n > 0) {
    const u32 skip = at % PAGE;
    const u64 part = n < PAGE - skip ? n : PAGE - skip;
    u8 *p = ggtt_page(c, at, write, who);
    if (p == NULL) return false;
    if (write)
      memcpy(p + skip, bytes, part);
    else
      mem_out(c, bytes, p + skip, part);
    at += (u32)part;
    bytes += part;
    n -= part;
  }
  return true;
}
bool ggtt_read(struct card *c, u32 at, void *to, u64 n, who_t who) { return ggtt_copy(c, at, to, n, false, who); }
bool ggtt_look(struct card *c, u32 at, void *to, u64 n) {
  for (u64 done = 0, part; done < n; done += part) {
    const u32 a = at + (u32)done, skip = a % PAGE;
    const u64 e = ggtt_peek(c, a / PAGE);
    const u8 *p = e & 1 ? ggtt_lead(c, a, e, false, "whoever looks on") : NULL;
    if (p == NULL) return false;
    part = n - done < PAGE - skip ? n - done : PAGE - skip;
    mem_out(c, (u8 *)to + done, p + skip, part);
  }
  return true;
}
bool ggtt_write(struct card *c, u32 at, const void *from, u64 n, who_t who) {
  return ggtt_copy(c, at, (u8 *)from, n, true, who);
}

// ----------------------------------------------------------- address spaces

/** Where an address leads, and the entries that said so. */
struct way {
  u64 root, page;
  u32 asid;
  /** What had been told when it was last looked at (n_told). */
  u32 since;
  bool there;
  /** It's been said that it's an old one. */
  bool told;
  /** The last entry's level, itself, and its PAT entry's index and value. */
  u8 level, pat;
  u32 pat_value;
  u64 entry;
  const u64 *at[5];
  u64 was[5];
};
enum { WAYS = 8192 };
/** Each of the host's threads that works for the card has a TLB of its own. */
struct tlb {
  struct card *of;
  struct way way[WAYS];
};
static _Thread_local struct tlb *mine;
static struct tlb *my_tlb(struct card *c) {
  if (mine != NULL && mine->of == c) return mine;
  if (mine == NULL) mine = zeroes(sizeof *mine);
  memset(mine, 0, sizeof *mine);
  mine->of = c;
  return mine;
}
/** Addresses have 48 bits, whose uppermost may be repeated above them, as CPUs want it ("canonical"). */
static u64 plain(u64 va) { return va >> 47 == 0x1ffff ? va & 0xffffffffffffull : va; }
void tlb_forget(struct card *c, u32 asid, u64 va, u64 size) {
  struct tables *m = c->tables;
  va = plain(va);
  if (m == NULL || size == 0) return;
  const u32 n = m->n_told;
  m->told[n % TOLD].asid = asid;
  m->told[n % TOLD].va = va;
  m->told[n % TOLD].size = size;
  __atomic_store_n(&m->n_told, n + 1, __ATOMIC_RELEASE);
}
/** Whether it has been told to forget this one since it was last looked at. */
static bool forgotten(const struct tables *m, struct way *w) {
  const u32 n = __atomic_load_n(&m->n_told, __ATOMIC_ACQUIRE);
  if (w->since == n) return false;
  // (More than is kept: nobody minds a TLB that forgets too much.)
  if (n - w->since >= TOLD) return true;
  // By the whole page it leads to, however big: any address in that has it forgotten.
  const u64 whole = (u64)PAGE << (9 * w->level), from = w->page & ~(whole - 1), last = from + (whole - 1);
  for (u32 i = w->since; i != n; i++) {
    const u64 va = m->told[i % TOLD].va, size = m->told[i % TOLD].size;
    const u64 end = va + (size - 1) < va ? ~0ull : va + (size - 1);
    if ((m->told[i % TOLD].asid == ONES || m->told[i % TOLD].asid == w->asid) && from <= end && last >= va) return true;
  }
  w->since = n;
  return false;
}

static const char *odd_leaf(struct card *c, const struct way *w) {
  const u64 size = (u64)PAGE << (9 * w->level), e = w->entry;
  const u64 to = e & (w->level == 0 ? 0xffffffffff000ull : 0xfffffffffe000ull);
  if (e & 0x200) return NULL;
  if (to % size != 0) return "its address isn't a multiple of its size, and the lower bits are ignored";
  if (e & 0x800) {
    if (to + size > VRAM) return "it's past the end of video memory";
    if (to + size > VRAM_CCS && to < VRAM_DSM)
      return "compression's state and the GGTT's own table are there, which nobody but the card may write";
  }
  if (w->level == 0 && (e & 0x100) && ((e & 0xffff000) ^ w->page) & 0xf000)
    return "it says that it's one of 16 that make 64 KiB (bit 8), and it isn't at its place there";
  return NULL;
}
/**
 * The machine's memory, by an entry of the PAT for which this wasn't told yet: once for each, as a driver that does it (Intel's for Windows, which
 * may know what its CPU has in its caches) does it with thousands of pages.
 */
static bool incoherent(struct card *c, const struct way *w) {
  return !(w->entry & 0xa00) && (w->pat_value & 3) == 0 && !(__atomic_load_n(&c->incoherent, __ATOMIC_RELAXED) >> w->pat % 32 & 1);
}
static u8 pat_index(u64 e, int level) {
  return (u8)(FIELD(e, 4, 3) + (level == 0 ? FIELD(e, 7, 7) : FIELD(e, 12, 12)) * 4 + FIELD(e, 62, 62) * 8 + FIELD(e, 61, 61) * 16);
}
/**
 * In an entry of level 1: its table is a small one, of 32 entries, each for 64 KiB (XE_PDE_64K; xe_pt.c's xe_compact_pt_shifts). Linux has
 * them where it can; Intel's driver for Windows has them for all its video memory.
 */
enum { COMPACT = 0x40 };
/** By the tables, as they are now. */
static bool walk(struct card *c, u64 root, u64 page, struct way *w, who_t who) {
  u64 table = root & 0xffffffffff000ull;
  w->there = false;
  for (int level = 4; level >= 0; level--) {
    const u64 at = table + (page >> (12 + 9 * level)) % 512 * 8;
    if (table + PAGE > VRAM_CCS) {
      say(c, WRONG, "%s: the page table of %llx, level %d, would be at %llx, which isn't video memory of a driver's", who,
          (unsigned long long)page, level, (unsigned long long)table);
      return false;
    }
    w->at[level] = (const u64 *)vram(c, at, 8, who);
    if (w->at[level] == NULL) return false;
    const u64 e = w->was[level] = __atomic_load_n(w->at[level], __ATOMIC_RELAXED);
    if (!(e & 1)) return false;
    if (level > 0 && !(e & 0x80)) {
      // (Tables are always in video memory on a card that has some.)
      if (level == 1 && (e & COMPACT)) {
        const u64 small = (e & 0xfffffffffff00ull) + (page >> 16) % 32 * 8;
        if (small + 8 > VRAM_CCS || (w->at[0] = (const u64 *)vram(c, small, 8, who)) == NULL) return false;
        const u64 of = w->was[0] = __atomic_load_n(w->at[0], __ATOMIC_RELAXED);
        if (!(of & 1)) return false;
        // From here on it's as if there were an entry for each 4 KiB of it.
        w->level = 0;
        w->entry = (of & ~0xf000ull) | (page & 0xf000);
        w->pat = pat_index(of, 0);
        w->pat_value = pat_entry(c, w->pat);
        return w->there = true;
      }
      table = e & 0xffffffffff000ull;
      continue;
    }
    if (level > 2) {
      say(c, WRONG, "%s: the level %d entry of %llx (%016llx) is a page, and none is that big", who, level, (unsigned long long)page,
          (unsigned long long)e);
      return false;
    }
    w->level = (u8)level;
    w->entry = e;
    w->pat = pat_index(e, level);
    w->pat_value = pat_entry(c, w->pat);
    return w->there = true;
  }
  return false;
}
u32 gt_pat(struct card *c, u64 e, int level) { return pat_entry(c, pat_index(e, level)); }
void space_look(struct card *c, const struct space *s, u64 va, struct region_look *l) {
  u64 table = s->root & 0xffffffffff000ull;
  memset(l, 0, sizeof *l);
  for (int level = 4; level > 0; level--) {
    if (table + PAGE > VRAM_CCS) return;
    const u64 *const at = (const u64 *)(const void *)vram(c, table, PAGE, "a look") + (va >> (12 + 9 * level)) % 512;
    const u64 e = __atomic_load_n(at, __ATOMIC_RELAXED);
    l->above[l->above_n] = at;
    l->was[l->above_n++] = e;
    if (!(e & 1)) return;
    if (e & 0x80) {
      // (Of 1 GiB: not told apart, as nobody makes them.)
      if (level == 1) l->large = e;
      return;
    }
    // (Those tables aren't told: whoever asks goes the long way.)
    if (level == 1 && (e & COMPACT)) return;
    table = e & 0xffffffffff000ull;
  }
  if (table + PAGE <= VRAM_CCS) l->pages = (const u64 *)(const void *)vram(c, table, PAGE, "a look");
}
u8 *entry_look(struct card *c, u64 entry, u64 va, bool large, bool *writable, bool *plain) {
  // (A null page is the CPU's, too: what's written there is lost.)
  if (!(entry & 1) || (entry & 0x200)) return NULL;
  const u8 pat = pat_index(entry, large);
  const struct way w = {.page = va & ~(u64)(PAGE - 1), .level = large, .entry = entry, .pat = pat, .pat_value = pat_entry(c, pat)};
  if (odd_leaf(c, &w) != NULL || incoherent(c, &w)) return NULL;
  const u64 to = (entry & 0xffffffffff000ull) + (large ? va % (2 * MIB) & ~(u64)(PAGE - 1) : 0);
  *writable = true;
  *plain = false;
  u8 *p;
  if (!(entry & 0x800)) p = guest_look(c, to, PAGE, writable);
  else {
    *plain = !(w.pat_value & BIT(9));
    p = to + PAGE > VRAM || (*plain && vram_any_compressed(c, to, PAGE)) ? NULL : vram(c, to, PAGE, "a look");
  }
  *writable &= (entry & 2) != 0;
  return p;
}
static struct way *way(struct card *c, const struct space *s, u64 va, who_t who) {
  const u64 page = va & ~(u64)(PAGE - 1);
  struct way *w = &my_tlb(c)->way[((page / PAGE) ^ (page >> 21) ^ (page >> 30) ^ (page >> 39) ^ s->asid * 0x9e5u ^ (s->root >> 12) * 0x61u) % WAYS];
  if (w->there && w->page == page && w->asid == s->asid && w->root == s->root && !forgotten(c->tables, w)) {
    bool same = true;
    for (int i = w->level; i <= 4; i++) same &= __atomic_load_n(w->at[i], __ATOMIC_RELAXED) == w->was[i];
    if (same || w->told) return w;
    struct way now = {.root = s->root, .page = page, .asid = s->asid, .since = w->since};
    if (walk(c, s->root, page, &now, who) && now.entry == w->entry && now.level == w->level) {
      *w = now;
      return w;
    }
    say(c, WRONG,
        "%s uses %llx by what its TLB still has of it, %016llx: it's %s%llx now, and the TLB wasn't told (GuC's action 7000 with asid %u)",
        who, (unsigned long long)page, (unsigned long long)w->entry, now.there ? "" : "gone, ", (unsigned long long)now.was[now.there ? now.level : 0],
        s->asid);
    w->told = true;
    return w;
  }
  *w = (struct way){.root = s->root, .page = page, .asid = s->asid, .since = __atomic_load_n(&c->tables->n_told, __ATOMIC_ACQUIRE)};
  if (!walk(c, s->root, page, w, who)) return NULL;
  const char *odd = odd_leaf(c, w);
  if (odd != NULL)
    say(c, WRONG, "%s: the entry of %llx (level %d, %016llx): %s", who, (unsigned long long)page, w->level, (unsigned long long)w->entry, odd);
  if (incoherent(c, w) && !(__atomic_fetch_or(&c->incoherent, BIT(w->pat % 32), __ATOMIC_RELAXED) >> w->pat % 32 & 1))
    say(c, WRONG,
        "%s: the entry of %llx (level %d, %016llx): it's the machine's memory by entry %u of the PAT, which isn't coherent (bits 1:0 are 0): the CPU's "
        "caches and this one won't agree (this is said once for each entry of the PAT)", who, (unsigned long long)page, w->level,
        (unsigned long long)w->entry, w->pat);
  return w;
}

/** n: how much there is to do; 0: not known. */
static u8 *lead(struct card *c, const struct space *s, u64 va, u64 n, u64 *left, u32 *pat, bool write, who_t who) {
  // (A null page's: what's read there is 0, whatever somebody wrote, which is lost. As aligned as whoever fills whole pages relies on.)
  static _Thread_local _Alignas(64) u8 nothing[2][PAGE];
  va = plain(va);
  struct way *w = way(c, s, va, who);
  if (w == NULL) return NULL;
  if (pat != NULL) *pat = w->pat | (w->entry & 0x200 ? NULL_PAGE : 0);
  const u64 e = w->entry;
  if (e & 0x200) {
    *left = PAGE - va % PAGE;
    if (c->recording) record_page(c, s, va, nothing[0] + va % PAGE, true, false);
    return nothing[write] + va % PAGE;
  }
  if (write && !(e & 2)) return NULL;
  const u64 size = (u64)PAGE << (9 * w->level);
  const u64 to = (e & (w->level == 0 ? 0xffffffffff000ull : 0xfffffffffe000ull) & ~(size - 1)) + va % size;
  // What's written is noted a page at a time; the guest's memory may be in several pieces.
  *left = write || !(e & 0x800) || c->recording ? PAGE - va % PAGE : size - va % size;
  u8 *p = e & 0x800 ? vram(c, to, *left, who) : guest(c, to, *left, write, who);
  if (p == NULL) return NULL;
  if (c->recording) record_page(c, s, va, p, e & 2, write);
  if (!(e & 0x800)) return p;
  if (write)
    wrote(c, to, n < *left ? n : *left, w->pat_value);
  else if (!(w->pat_value & BIT(9)) && vram_is_compressed(c, to) && !w->told) {
    say(c, WRONG,
        "%s reads %llx by PAT entry %u, which doesn't say that it may be compressed, and it was written by one that does: it reads what "
        "compression made of it", who, (unsigned long long)va, w->pat);
    w->told = true;
  }
  return p;
}
u8 *space_at(struct card *c, const struct space *s, u64 va, u64 *left, u32 *pat, bool write, who_t who) {
  return lead(c, s, va, 0, left, pat, write, who);
}
static bool space_copy(struct card *c, const struct space *s, u64 va, u8 *bytes, u64 n, bool write, who_t who, u64 *fault) {
  while (n > 0) {
    u64 left;
    u8 *p = lead(c, s, va, n, &left, NULL, write, who);
    if (p == NULL) {
      if (fault != NULL) *fault = va;
      return false;
    }
    const u64 part = n < left ? n : left;
    if (write)
      memcpy(p, bytes, part);
    else
      memcpy(bytes, p, part);
    va += part;
    bytes += part;
    n -= part;
  }
  return true;
}
bool space_read(struct card *c, const struct space *s, u64 va, void *to, u64 n, who_t who, u64 *fault) {
  return space_copy(c, s, va, to, n, false, who, fault);
}
bool space_write(struct card *c, const struct space *s, u64 va, const void *from, u64 n, who_t who, u64 *fault) {
  return space_copy(c, s, va, (u8 *)from, n, true, who, fault);
}

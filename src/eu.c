// An execution unit's thread: what runs a shader, an instruction after the
// other, on Xe2's machine code (graphics 20).
//
// Instructions are read once, and kept, made ready (struct step), until what's
// in memory there is something else. Each lane has a place of its own where it
// goes on; those whose place is here run, and the others wait until the thread
// comes to them, as the PRM has it ("PcIP").
//
// What the card punishes without a word is told: some of it for every thread,
// as it costs nothing (what an instruction may be, jumps to nowhere, messages
// that aren't any), and the rest, registers nobody wrote and waits that lack,
// for the first threads of each shader and one in so many after them, as it
// depends on the way through the code much more than on what's drawn.
#include "eu.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __SSE2__
#include <immintrin.h>
#endif

enum {
  SLOTS = PAGE / 8,
  BUCKETS = 1024,
  /** Pages and bytes that are kept at most: then it's begun anew. */
  PAGES = 8192,
  KEPT = 256 << 20,
  BLOCK = 1 << 20,
  /** Threads of a shader that are looked at closely, and one in so many of those after; and for how long, if it's a long one. */
  FIRST = EU_WATCHED_FIRST,
  EACH = EU_WATCHED_EACH,
  LONG_ENOUGH = 1 << 20,
  /** Instructions of a program that are done one by one before it's asked whether to translate it. */
  OFTEN = 4096,
};
struct eu_ways eu_ways;

struct code_page {
  struct code_page *more;
  u64 root, at;
  u32 grfs;
  /** When it was last compared with memory, and how often the card's own cache had been invalidated then. */
  u64 looked, invalidated;
  /** An instruction begins here that ends on the next one. */
  bool over;
  u8 bytes[PAGE];
  struct step *steps[SLOTS];
};
struct block {
  struct block *more;
  size_t used, size;
  _Alignas(64) u8 bytes[];
};
struct eu {
  struct code_page *pages[BUCKETS];
  u32 many;
  struct block *blocks;
  size_t kept;
  /** Those that were thrown away while a thread runs, which may be in the middle of one: they go before the next runs. */
  struct block *old;
  /** Counted up whenever all steps are thrown away. */
  u64 thrown;
  struct jit *jit;
  struct closely *closely;
  /** The thread that was looked at last. */
  const struct thread *watched;
};
/** How often eu_look() and eu_invalidate() were called: by the main thread, while no other is in here. */
static u64 looks = 1, invalidations;
/** Several of the host's threads carry out shaders at once. Each keeps instructions of its own, so that none waits for another. */
static _Thread_local struct eu *mine;
static struct eu *own(void) {
  if (mine == NULL) {
    mine = calloc(1, sizeof *mine);
    if (mine == NULL) bug("no memory");
    mine->closely = closely_new();
    mine->jit = eu_jit_new();
  }
  return mine;
}

// --------------------------------------------------------------- what's said

void eu_say(struct card *c, struct thread *t, struct step *s, enum kind kind, const char *fmt, ...) {
  if (s != NULL && s->said >= 8) return;
  if (s != NULL) s->said++;
  char what[256], text[160];
  va_list args;
  va_start(args, fmt);
  vsnprintf(what, sizeof what, fmt, args);
  va_end(args);
  text[0] = 0;
  if (s != NULL) eu_text(&s->i, text, sizeof text);
  const char *const name = t->kind == NULL ? "shader" : t->kind;
  if (s == NULL) say(c, kind, "%s 0x%llx, at byte 0x%x: %s", name, (unsigned long long)t->instructions, t->ip, what);
  else say(c, kind, "%s 0x%llx, at byte 0x%x, %s: %s", name, (unsigned long long)t->instructions, t->ip, text, what);
}

// ------------------------------------------------------------ code that's kept

void *eu_keep(size_t n) {
  n = (n + 63) & ~(size_t)63;
  struct block *b = own()->blocks;
  if (b == NULL || b->used + n > b->size) {
    const size_t size = n > BLOCK ? n : BLOCK;
    b = aligned_alloc(64, sizeof *b + size);
    if (b == NULL) bug("no memory for instructions");
    memset(b, 0, sizeof *b + size);
    b->size = size;
    b->more = mine->blocks;
    mine->blocks = b;
    mine->kept += size;
  }
  void *const p = b->bytes + b->used;
  b->used += n;
  return p;
}
static void free_old(struct eu *e) {
  for (struct block *b = e->old, *more; b != NULL; b = more) {
    more = b->more;
    free(b);
  }
  e->old = NULL;
}
static void throw_away(struct eu *e) {
  for (struct block *b = e->blocks, *more; b != NULL; b = more) {
    more = b->more;
    b->more = e->old;
    e->old = b;
  }
  for (u32 n = 0; n < BUCKETS; n++) {
    for (struct code_page *p = e->pages[n], *more; p != NULL; p = more) {
      more = p->more;
      free(p);
    }
    e->pages[n] = NULL;
  }
  e->blocks = NULL;
  e->kept = 0;
  e->many = 0;
  e->thrown++;
  if (e->jit != NULL) eu_jit_forget(e->jit);
}

static struct code_page **bucket_of(struct eu *e, const struct thread *t, u64 at) {
  return &e->pages[(at / PAGE ^ t->job->space.root / PAGE * 7) % BUCKETS];
}
static struct code_page *page_kept(struct eu *e, const struct thread *t, u64 at) {
  struct code_page *p = *bucket_of(e, t, at);
  while (p != NULL && (p->at != at || p->root != t->job->space.root || p->grfs != t->grfs)) p = p->more;
  return p;
}
/** The page of code that's at an address, as memory has it now; NULL: nothing's there, which was said. */
static struct code_page *page_at(struct card *c, struct thread *t, u64 at) {
  struct eu *const e = mine;
  const u64 root = t->job->space.root;
  const u32 grfs = t->grfs;
  struct code_page **const bucket = bucket_of(e, t, at);
  struct code_page *p = page_kept(e, t, at);
  if (p != NULL && p->looked == looks) return p;

  u64 left;
  u32 pat;
  const u8 *const now = space_at(c, &t->job->space, at, &left, &pat, false, t->job->who);
  if (now == NULL || left < PAGE) return NULL;
  if (p != NULL && memcmp(p->bytes, now, PAGE) == 0) {
    p->looked = looks;
    p->invalidated = invalidations;
    return p;
  }
  if (p != NULL && p->invalidated == invalidations)
    say(c, WRONG,
        "instructions at 0x%llx were changed, and no command invalidated the instruction cache since (PIPE_CONTROL, DW1 bit 11): the "
        "card may still carry out the old ones",
        (unsigned long long)at);
  if (p != NULL || e->many >= PAGES || e->kept >= KEPT) throw_away(e);
  p = calloc(1, sizeof *p);
  if (p == NULL) bug("no memory for instructions");
  *p = (struct code_page){.more = *bucket, .root = root, .at = at, .grfs = grfs, .looked = looks, .invalidated = invalidations};
  memcpy(p->bytes, now, PAGE);
  *bucket = p;
  e->many++;
  return p;
}

/** 32 lanes are done as two instructions of sixteen (brw_reg_allocate.cpp, jay_lower_spill.c): whether the second reads what the first wrote. */
static bool clobbers(const struct thread *t, const struct inst *i) {
  if (i->lanes != 32 || i->dst.indirect) return false;
  u16 to[256], from[256];
  const u32 many = eu_bytes(t, i, &i->dst, false, 0xffff, to);
  u8 written[ARF0 / 8 + ARF_BYTES / 8] = {0};
  for (u32 n = 0; n < many; n++) written[to[n] / 8] |= (u8)BIT(to[n] % 8);
  for (u32 k = 0; k < i->sources && many != 0; k++) {
    if (i->src[k].file == IMM || i->src[k].indirect) continue;
    const u32 read = eu_bytes(t, i, &i->src[k], true, 0xffff0000, from);
    for (u32 n = 0; n < read; n++)
      if (written[from[n] / 8] >> (from[n] % 8) & 1) return true;
  }
  return false;
}

static void in_halves(struct thread *t, const struct step *s, u32 mask) {
  if ((mask & 0xffff) != 0) s->half(t, s, mask & 0xffff);
  if (mask >> 16 != 0) s->half(t, s, mask & 0xffff0000);
}

/** Reads one that nobody read yet. */
static struct step *make_step(struct card *c, struct thread *t, struct code_page *p, u32 slot) {
  u32 words[4] = {0};
  if (slot + 1 < SLOTS) memcpy(words, p->bytes + slot * 8, 16);
  else {
    memcpy(words, p->bytes + slot * 8, 8);
    if (!(words[0] & BIT(29))) {
      // (Finding the next may throw this one away.)
      const u64 at = p->at;
      struct code_page *const next = page_at(c, t, at + PAGE);
      p = page_at(c, t, at);
      if (next == NULL || p == NULL) return NULL;
      memcpy(words + 2, next->bytes, 8);
      p->over = true;
    }
  }
  struct step *const s = eu_keep(sizeof *s);
  const char *const wrong = eu_decode(words, &s->i);
  struct inst *const i = &s->i;
  if (wrong != NULL) {
    eu_say(c, t, NULL, WRONG, "%08x %08x %08x %08x is no instruction (%s): the thread stops there, and the engine hangs", words[0], words[1],
           words[2], words[3], wrong);
    return NULL;
  }
  s->all = i->lanes == 32 ? ONES : BIT(i->lanes) - 1;
  const char *const refused = eu_refuses(i, t->grfs);
  if (refused != NULL) eu_say(c, t, s, WRONG, "%s", refused);
  // (What's below counts on that.)
  if (i->first + i->lanes > LANES) i->first = 0;
  const char *const wonder = eu_wonders(i);
  if (wonder != NULL) eu_say(c, t, s, UNKNOWN, "%s", wonder);

  s->special = i->form == FORM_SEND || i->form == FORM_BRANCH || i->form == FORM_NOP || i->form == FORM_DPAS || i->op == OP_SYNC;
  for (u32 k = 0; k < i->sources && !s->special; k++) {
    const u32 kind = i->src[k].nr >> 4;
    s->special = i->src[k].file == ARF && (kind == A_MASK || kind == A_IP || kind == A_TIME || kind == A_NOTIFY);
  }
  if (!s->special && i->dst.file == ARF && !i->dst.indirect) s->special = i->dst.nr >> 4 > A_FLAG;
  if (i->form == FORM_ONE || i->form == FORM_TWO || i->form == FORM_THREE)
    if (i->op != OP_SYNC) {
      const bool fast = eu_fast(s, t->grfs);
      if (!fast) s->kernel = NULL;
      if (!fast || eu_ways.slow) s->run = eu_slow;
      if (clobbers(t, i)) {
        eu_say(c, t, s, WRONG, "32 lanes are done sixteen at a time, and the first of them write over what the others read");
        s->half = s->run;
        s->run = in_halves;
      }
    }
  if (i->form == FORM_SEND) {
    s->send = eu_send;
    eu_unit_ready(s, t->grfs);
    eu_memory_ready(s, t->grfs);
  }
  p->steps[slot] = s;
  return s;
}
/** (Another program may lie before the thread's own.) */
static u64 place_of(const struct thread *t, u32 ip) { return t->instructions + (u64)(i64)(i32)ip; }
/** The instruction at a place; NULL if there's none, which was said. */
static struct step *step_at(struct card *c, struct thread *t, u32 ip) {
  const u64 at = place_of(t, ip);
  if (at % 8 != 0) {
    eu_say(c, t, NULL, WRONG, "it goes on at 0x%llx, which isn't a multiple of 8", (unsigned long long)at);
    return NULL;
  }
  struct code_page *p = page_at(c, t, at & ~(u64)(PAGE - 1));
  if (p != NULL && p->over) {
    // (Part of its last one is on the next: that may have changed.)
    const u64 thrown = mine->thrown;
    page_at(c, t, p->at + PAGE);
    if (mine->thrown != thrown) p = page_at(c, t, at & ~(u64)(PAGE - 1));
  }
  if (p == NULL) {
    eu_say(c, t, NULL, WRONG, "it goes on at 0x%llx, where nothing is mapped: a jump out of the program, or no last message (EOT)",
           (unsigned long long)at);
    return NULL;
  }
  const u32 slot = (u32)(at % PAGE / 8);
  return p->steps[slot] != NULL ? p->steps[slot] : make_step(c, t, p, slot);
}

/** Whether a page is as it was read; nothing's said if it isn't. */
static bool same_page(struct card *c, struct thread *t, struct code_page *p) {
  if (p->looked == looks) return true;
  u64 left;
  u32 pat;
  const u8 *const now = space_at(c, &t->job->space, p->at, &left, &pat, false, t->job->who);
  if (now == NULL || left < PAGE || memcmp(p->bytes, now, PAGE) != 0) return false;
  p->looked = looks;
  p->invalidated = invalidations;
  return true;
}
bool eu_same_pages(struct card *c, struct thread *t, struct code_page *const *pages, u32 n, u64 *looked) {
  if (*looked == looks) return true;
  for (u32 k = 0; k < n; k++)
    if (!same_page(c, t, pages[k])) return false;
  *looked = looks;
  return true;
}
struct step *eu_known(struct card *c, struct thread *t, u32 ip, struct code_page *page[2]) {
  const u64 at = place_of(t, ip);
  page[0] = page[1] = NULL;
  if (at % 8 != 0) return NULL;
  page[0] = page_kept(mine, t, at & ~(u64)(PAGE - 1));
  if (page[0] == NULL || !same_page(c, t, page[0])) return NULL;
  struct step *const s = page[0]->steps[at % PAGE / 8];
  if (s != NULL && at % PAGE + s->i.bytes > PAGE) {
    page[1] = page_kept(mine, t, (at & ~(u64)(PAGE - 1)) + PAGE);
    if (page[1] == NULL || !same_page(c, t, page[1])) return NULL;
  }
  return s;
}

void eu_look(struct card *c) { looks++; }
void eu_invalidate(struct card *c) { invalidations++; }
void eu_new(struct card *c) {}

// ------------------------------------------------------------------ threads

void eu_begin(struct thread *t) {
  // Registers stay as they are, as the thread before left them, but nobody wrote them.
  memset(t->written, 0, sizeof t->written);
  t->ip = t->left = t->root = 0;
  t->ran = 0;
  t->begun = t->ended = t->faulted = t->close = t->watched = false;
}
static void mark(struct thread *t, u32 at, u32 n) {
  for (; n > 0 && at % 64 != 0; at++, n--) t->written[at / 64] |= BIT64(at % 64);
  for (; n >= 64; at += 64, n -= 64) t->written[at / 64] = ~0ull;
  for (; n > 0; at++, n--) t->written[at / 64] |= BIT64(at % 64);
}
void eu_give(struct thread *t, u32 grf, u32 at, const void *from, u32 n) {
  if (grf >= GRFS || at > GRFS * GRF_BYTES || n > GRFS * GRF_BYTES || grf * GRF_BYTES + at + n > GRFS * GRF_BYTES)
    bug("%u bytes for register %u, from byte %u on", n, grf, at);
  memcpy(registers(t) + grf * GRF_BYTES + at, from, n);
  mark(t, grf * GRF_BYTES + at, n);
}
static bool written(const struct thread *t, u32 at) { return t->written[at / 64] >> (at % 64) & 1; }

/** While it runs. */
struct run {
  struct card *c;
  struct thread *t;
  /** Lanes whose place is here, and those that wait elsewhere. */
  u32 active, waiting;
  /** Of those, whoever left a loop, and waits for its end to be over. */
  u32 left;
  /** Where the next of them waits. */
  u32 wake;
  /** The instruction before, if this one lies right after it. */
  struct step *before;
  bool close;
  /** What the CPU did with floats before. */
  u32 floats;
};

static void set_arf(struct thread *t, u32 at, const void *from, u32 n) { memcpy(t->arf + at, from, n); }
static void begin(struct thread *t) {
  t->begun = true;
  if (t->grfs == 0) t->grfs = 128;
  if (t->sr0[0] == 0) t->sr0[0] = (t->number & 7) | (t->number >> 3 & 7) << 4;
  if (t->sr0[2] == 0) t->sr0[2] = t->lanes;
  if (t->sr0[3] == 0) t->sr0[3] = t->lanes;
  const u32 zero[8] = {0};
  set_arf(t, STATE, t->sr0, 16);
  set_arf(t, CONTROL, zero, 16);
  set_arf(t, CONTROL, &t->cr0, 4);
  // (Intel's compiler makes the thread's number again of sr0 and msg0, by which it finds private memory: eight threads to an
  // execution unit, eight of those to an Xe core.)
  const u32 core = t->number >> 6;
  set_arf(t, STACK, zero, 16);
  set_arf(t, STACK, &core, 1);
  set_arf(t, NOTIFY, zero, 16);
  set_arf(t, TDR, zero, 16);
  mark(t, ARF0 + MASK, ARF_END - MASK);
  for (u32 n = 0; n < LANES; n++) t->at[n] = t->ip;
}
typedef u32 four __attribute__((vector_size(16), aligned(4), may_alias));
/** Lanes whose place is there. */
static u32 lanes_at(const struct thread *t, u32 ip) {
  u32 all = 0;
  for (u32 n = 0; n < LANES; n += 4) {
    const four here = (four)(*(const four *)(const void *)&t->at[n] == (four){0} + ip) & (four){1, 2, 4, 8};
    all |= (here[0] | here[1] | here[2] | here[3]) << n;
  }
  return all;
}
/** Lanes in mask are at a place. */
static void set_places(struct thread *t, u32 mask, u32 ip) {
  for (u32 n = 0; n < LANES; n += 4) {
    const four one = {1, 2, 4, 8}, those = (four)(((four){0} + (mask >> n) & one) == one);
    four *const at = (four *)(void *)&t->at[n];
    *at = (*at & ~those) | (ip & those);
  }
}
static void sort_lanes(struct run *r) {
  struct thread *const t = r->t;
  const u32 all = r->active | r->waiting;
  r->active = lanes_at(t, t->ip) & all & ~r->left;
  r->waiting = all & ~r->active;
  r->wake = ONES;
  for (u32 m = r->waiting; m != 0; m &= m - 1) {
    const u32 at = t->at[__builtin_ctz(m)];
    if (at >= t->ip && at < r->wake) r->wake = at;
  }
}

/** What each lane's flag says of an instruction: lanes it's for, counted from its first. */
static u32 predicated(const struct thread *t, const struct step *s) {
  const struct inst *const i = &s->i;
  u32 flags;
  memcpy(&flags, t->arf + FLAGS + (i->flag >> 1) * 4, 4);
  const u32 shift = (i->flag & 1) * 16 + i->first, bits = (shift < 32 ? flags >> shift : 0) & s->all;
  if (i->predicate == P_NORMAL) return i->inverse ? ~bits : bits;
  const bool yes = i->predicate == P_ANY ? bits != 0 : bits == s->all;
  return yes != i->inverse ? ONES : 0;
}
u32 eu_predicated(const struct thread *t, const struct step *s) { return predicated(t, s); }

// ------------------------------------------------------------- control flow

void eu_passes_by(struct card *c, struct thread *t, struct step *s, u32 at, u32 lane) {
  eu_say(c, t, s, WRONG, "it jumps over byte 0x%x, where lane %u waits: that lane never runs again", at, lane);
}
/** Where nobody is it's gone on somewhere else. */
static bool flow(struct run *r, struct step *s, u32 mask) {
  struct thread *const t = r->t;
  const struct inst *const i = &s->i;
  const u32 ip = t->ip, next = ip + i->bytes;
  // What the hardware calls an address counts from the instructions' base.
  const u32 start = (u32)(t->instructions - t->instruction_base);
  // Lanes of the thread, not of the instruction.
  const u32 taken = mask << i->first & r->active;
  u32 jip = ip + (u32)i->jip, uip = ip + (u32)i->uip;
  if (i->form == FORM_BRANCH && i->src[0].file != IMM && i->op != OP_RET) {
    i32 end;
    const i32 at = eu_place(&i->src[0], t->grfs, &end);
    u32 v[2] = {0};
    if (at < 0 || at + 8 > end) {
      eu_say(r->c, t, s, WRONG, "where it goes isn't in a register there is");
      return false;
    }
    memcpy(v, registers(t) + at, 8);
    jip = ip + v[0];
    uip = ip + v[1];
  }
  u32 to = next;
  switch (i->op) {
  case OP_JMPI:
    // (All go, or none. Until Gfx12 it was from what's next on, now from itself: as Intel's assembler, iga64, has it for either.)
    if (mask & 1) {
      to = jip;
      if (r->close) closely_jumped(mine->closely);
    }
    if (r->waiting == 0) {
      t->ip = to;
      return true;
    }
    for (u32 m = r->active; m != 0; m &= m - 1) t->at[__builtin_ctz(m)] = to;
    t->ip = to;
    sort_lanes(r);
    return true;
  case OP_CALL:
  case OP_CALLA: {
    // (Of an address: v[0], as it was in the register.)
    if (i->op == OP_CALLA) jip = jip - ip - start;
    i32 end;
    const i32 at = eu_place(&i->dst, t->grfs, &end);
    if (i->dst.file != GRF || at < 0 || at + 8 > end) {
      eu_say(r->c, t, s, WRONG, "a call needs a register for where it comes back to");
      return false;
    }
    const u32 back[2] = {next + start, taken};
    memcpy(registers(t) + at, back, 8);
    mark(t, (u32)at, 8);
    for (u32 m = r->active; m != 0; m &= m - 1) {
      const u32 n = (u32)__builtin_ctz(m);
      t->at[n] = taken >> n & 1 ? jip : next;
    }
    to = taken != 0 ? jip : next;
    t->ip = to;
    sort_lanes(r);
    if (r->close) closely_jumped(mine->closely);
    return true;
  }
  case OP_RET: {
    i32 end;
    const i32 at = eu_place(&i->src[0], t->grfs, &end);
    if (i->src[0].file != GRF || at < 0 || at + 8 > end) {
      eu_say(r->c, t, s, WRONG, "where it returns to isn't in a register there is");
      return false;
    }
    u32 back[2];
    memcpy(back, registers(t) + at, 8);
    back[0] -= start;
    for (u32 m = r->active; m != 0; m &= m - 1) {
      const u32 n = (u32)__builtin_ctz(m);
      t->at[n] = taken >> n & 1 ? back[0] : next;
    }
    t->ip = (r->active & ~taken) != 0 ? next : back[0];
    sort_lanes(r);
    if (r->close) closely_jumped(mine->closely);
    return true;
  }
  }

  bool loops = false, some = false;
  bool ends = false;
  // Most often all go the same way, and nobody waits anywhere: then only that is to be known (at[] is of lanes that wait).
  if (r->waiting == 0 && (taken == 0 || taken == r->active) && r->active != 0) {
    const bool yes = taken != 0;
    switch (i->op) {
    case OP_IF: to = yes ? next : jip; break;
    case OP_ELSE: to = uip; break;
    case OP_WHILE: to = yes ? jip : next; break;
    case OP_CONT:
    case OP_HALT:
    case OP_GOTO:
    case OP_BRC: to = yes ? uip : next; break;
    case OP_BRD: to = yes ? jip : next; break;
    case OP_BREAK:
      if (yes) goto apart;
      break;
    }
    if (to != next && r->close) closely_jumped(mine->closely);
    t->ip = to;
    return true;
  }
apart:
  if (i->op == OP_BREAK && taken != 0) {
    // It's the loop's end that breaks go to, and they take no part in it: they go on after it.
    struct step *const end = step_at(r->c, t, uip);
    if (end == NULL) return false;
    ends = end->i.op == OP_WHILE;
  }
  for (u32 m = r->active; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    const bool yes = taken >> n & 1;
    u32 at = next;
    switch (i->op) {
    case OP_IF: at = yes ? next : jip; break;
    case OP_ELSE: at = uip; break;
    case OP_WHILE:
      at = yes ? jip : next;
      loops |= yes;
      break;
    case OP_BREAK:
      if (yes && ends) r->left |= BIT(n);
      at = yes ? uip : next;
      break;
    case OP_CONT:
    case OP_HALT:
    case OP_GOTO:
    case OP_BRC: at = yes ? uip : next; break;
    case OP_BRD: at = yes ? jip : next; break;
    }
    t->at[n] = at;
    some |= at == next && !(r->left >> n & 1);
  }
  // (Those who wait right behind it go on there, too.)
  for (u32 m = r->waiting; m != 0 && !some; m &= m - 1) some = t->at[__builtin_ctz(m)] == next;
  if (loops) to = jip;
  else if (i->op == OP_GOTO && i->branch_control && taken != 0) to = uip;
  else if (!some) to = jip;
  if (to != next) {
    if (r->close) closely_jumped(mine->closely);
    if (to > next)
      for (u32 m = r->active | r->waiting; m != 0; m &= m - 1) {
        const u32 n = (u32)__builtin_ctz(m);
        if (t->at[n] >= next && t->at[n] < to) {
          eu_passes_by(r->c, t, s, t->at[n], n);
          break;
        }
      }
  }
  t->ip = to;
  sort_lanes(r);
  return true;
}

// ----------------------------------------------------------------- messages

static const char *unit_name(u32 sfid) {
  static const char *const NAMES[16] = {[TO_SAMPLER] = "the sampler",   [TO_GATEWAY] = "the gateway",
                                        [TO_RENDER] = "the render cache", [TO_URB] = "the URB",
                                        [TO_DISPATCH] = "bindless dispatch", [TO_RAYS] = "ray tracing",
                                        [TO_INTERPOLATOR] = "the interpolator", [TO_TGM] = "typed memory"};
  return NAMES[sfid & 15] == NULL ? "an unknown unit" : NAMES[sfid & 15];
}
static bool send(struct run *r, struct step *s, u32 mask) {
  struct thread *const t = r->t;
  const struct inst *const i = &s->i;
  struct message m = {.sfid = i->function, .descriptor = i->descriptor, .extended = i->extended, .bindless = i->bindless,
                      .extra = i->extra,   .width = i->lanes,           .first = i->first,       .lanes = mask, .ends = i->ends};
  if (i->descriptor_in_a0) {
    memcpy(&m.descriptor, t->arf + ADDRESS, 4);
    if (r->close && !written(t, ARF0 + ADDRESS)) eu_say(r->c, t, s, WRONG, "its descriptor is in a0.0, which nothing was written to");
  }
  u32 more = i->second_length;
  if (i->extended_in_a0) {
    memcpy(&m.extended, t->arf + ADDRESS + i->extended_from, 4);
    if (r->close && !written(t, ARF0 + ADDRESS + i->extended_from))
      eu_say(r->c, t, s, WRONG, "its extended descriptor is in a0.%u, which nothing was written to", i->extended_from / 4);
    if (!i->bindless) {
      more = m.extended >> 6 & 31;
      m.extended &= ~(31u << 6);
    }
  }
  const u32 many = m.descriptor >> 25 & 15, back = m.descriptor >> 20 & 31;
  const struct operand *const a = &i->src[0], *const b = &i->src[1], *const d = &i->dst;
  if (many == 0 || a->file != GRF || a->nr + many > t->grfs || (more != 0 && (b->file != GRF || b->nr + more > t->grfs)) ||
      (back != 0 && d->file == GRF && d->nr + back > t->grfs)) {
    eu_say(r->c, t, s, WRONG, "its registers aren't there: %u and %u for the message, %u for what comes back, of %u", many, more, back, t->grfs);
    return false;
  }
  m.from[0] = t->grf[a->nr];
  m.from_grfs[0] = many;
  m.from[1] = more != 0 ? t->grf[b->nr] : NULL;
  m.from_grfs[1] = more;
  m.to = d->file == GRF && back != 0 ? t->grf[d->nr] : NULL;
  m.to_grfs = m.to != NULL ? back : 0;
  const bool fence = (m.sfid == TO_UGM || m.sfid == TO_SLM || m.sfid == TO_TGM || m.sfid == TO_URB) && (m.descriptor & 63) == 31;
  const bool memory = m.sfid == TO_UGM || m.sfid == TO_SLM || m.sfid == TO_TGM || m.sfid == TO_URB;

  if (r->close) {
    struct sent sent = {m.sfid, {a->nr * 64u, more != 0 ? b->nr * 64u : 0}, {many * 64, more * 64}, {many * 64, more * 64}, m.to != NULL ? d->nr * 64u : 0, m.to_grfs * 64};
    if (fence || m.sfid == TO_GATEWAY) sent.used[0] = sent.used[1] = 0;
    else if (memory && m.sfid != TO_TGM && (m.descriptor >> 15 & 1) && (m.descriptor & 63) != 2 && (m.descriptor & 63) != 6) {
      // A block: one address, and its numbers one after the other.
      static const u8 NUMBERS[8] = {1, 2, 3, 4, 8, 16, 32, 64};
      const u32 size = (m.descriptor >> 9 & 7) == 3 ? 8 : 4, bytes = NUMBERS[m.descriptor >> 12 & 7] * size;
      sent.used[0] = (m.descriptor >> 7 & 3) == 3 ? 8 : 4;
      if (bytes < sent.used[1]) sent.used[1] = bytes;
    } else if (memory && i->lanes < 16) {
      const u32 each = (m.descriptor >> 7 & 3) == 3 ? 8 : 4;
      if (m.sfid != TO_TGM && each * i->lanes < sent.used[0]) sent.used[0] = each * i->lanes;
      sent.used[1] = 0;
    }
    closely_waits(mine->closely, r->c, t, s, mask, &sent);
    // Of a payload only what lanes that run have is looked at, where that's known: of memory's.
    // (But for blocks that are saved, as the registers of who called: that may be nothing.)
    if (memory && !fence && mask != 0)
      for (u32 k = 0; k < (i->no_mask && i->lanes == 1 ? 1 : 2); k++) {
        const u32 first = (u32)__builtin_ctz(mask) * ((m.descriptor >> 7 & 3) == 3 && k == 0 ? 8 : 4);
        if (sent.bytes[k] == 0 || first + 4 > sent.bytes[k] || (k == 1 && sent.used[1] == 0)) continue;
        if (!written(t, sent.from[k] + first))
          eu_say(r->c, t, s, WRONG, "its payload: nothing was ever written to r%u.%u (byte)", (sent.from[k] + first) / 64, (sent.from[k] + first) % 64);
      }
  }

  bool good = true;
  unit_fn *unit = NULL;
  switch (m.sfid) {
  case TO_UGM:
  case TO_SLM: good = eu_memory(r->c, t, s, &m); break;
  case TO_TGM:
    if (fence) break;
    unit = t->typed;
    goto ask;
  case TO_URB:
    if (fence) break;
    if (t->urb_bytes != NULL) {
      good = eu_memory(r->c, t, s, &m);
      break;
    }
    unit = t->urb;
    goto ask;
  case TO_GATEWAY:
    // (The last message of a compute shader's thread, if it's nothing else, goes nowhere.)
    if (m.ends && t->gateway == NULL) break;
    unit = t->gateway;
    goto ask;
  case TO_SAMPLER: unit = t->sampler; goto ask;
  case TO_RENDER:
  case TO_INTERPOLATOR: unit = t->pixel; goto ask;
  case TO_DISPATCH:
  case TO_RAYS: unit = t->rays; goto ask;
  ask:
    if (unit != NULL) good = unit(r->c, t, &m);
    else {
      eu_say(r->c, t, s, m.sfid == TO_RAYS || m.sfid == TO_DISPATCH ? UNKNOWN : WRONG, "%s isn't there for a thread of this kind", unit_name(m.sfid));
      good = false;
    }
    break;
  case TO_NULL: break;
  default:
    eu_say(r->c, t, s, WRONG, "Xe2 has no such unit: the data ports before it (HDC) are gone, UGM, SLM and TGM are there instead");
    good = false;
  }
  if (m.to != NULL && r->close) mark(t, d->nr * 64u, m.to_grfs * 64);
  return good;
}

bool eu_send(struct card *c, struct thread *t, struct step *s, u32 mask) {
  // (Units reckon with floats as C has them.)
  const u32 was = eu_enter(CR_KEEP_F, false);
  struct run r = {.c = c, .t = t};
  const bool good = send(&r, s, mask);
  eu_leave(was);
  return good;
}

/** The same of one to a unit that isn't memory, whose descriptors and registers were looked at when it was read. */
static bool send_to_unit(struct card *c, struct thread *t, struct step *s, u32 mask) {
  unit_fn *const unit = *(unit_fn **)(void *)((u8 *)t + s->unit);
  if (unit == NULL) return eu_send(c, t, s, mask);
  const struct inst *const i = &s->i;
  struct message m = *s->message;
  m.lanes = mask;
  m.from[0] = t->grf[i->src[0].nr];
  m.from[1] = m.from_grfs[1] != 0 ? t->grf[i->src[1].nr] : NULL;
  m.to = m.to_grfs != 0 ? t->grf[i->dst.nr] : NULL;
#ifdef __SSE2__
  const u32 was = _mm_getcsr() & ~63u;
  if (was != 0x1f80) _mm_setcsr(0x1f80);
  const bool good = unit(c, t, &m);
  _mm_setcsr(was);
  return good;
#else
  return unit(c, t, &m);
#endif
}
void eu_unit_ready(struct step *s, u32 grfs) {
  const struct inst *const i = &s->i;
  const struct operand *const a = &i->src[0], *const b = &i->src[1], *const d = &i->dst;
  const u32 many = i->descriptor >> 25 & 15, back = i->descriptor >> 20 & 31, more = i->second_length;
  if (i->descriptor_in_a0 || i->extended_in_a0 || many == 0 || a->file != GRF || a->nr + many > grfs || (more != 0 && (b->file != GRF || b->nr + more > grfs)) ||
      (back != 0 && d->file == GRF && d->nr + back > grfs))
    return;
  switch (i->function) {
  case TO_SAMPLER: s->unit = offsetof(struct thread, sampler); break;
  case TO_RENDER:
  case TO_INTERPOLATOR: s->unit = offsetof(struct thread, pixel); break;
  default: return;
  }
  struct message *const m = eu_keep(sizeof *m);
  *m = (struct message){.sfid = i->function, .descriptor = i->descriptor, .extended = i->extended, .bindless = i->bindless, .extra = i->extra,
                        .width = i->lanes, .first = i->first, .ends = i->ends, .from_grfs = {many, more}, .to_grfs = d->file == GRF ? back : 0};
  s->message = m;
  s->send = send_to_unit;
}

// ------------------------------------------------------------------ running

/** One that isn't arithmetic, or of registers that change by themselves. What comes of it: RUNS, if it goes on. */
static enum ran special(struct run *r, struct step *s, u32 mask) {
  struct thread *const t = r->t;
  const struct inst *const i = &s->i;
  switch (i->form) {
  case FORM_BRANCH:
    if (r->close) closely_waits(mine->closely, r->c, t, s, mask, NULL);
    return flow(r, s, mask) ? RUNS : STUCK;
  case FORM_SEND: {
    // (A message for no lanes isn't sent, but the last one is what ends the thread.)
    if (mask == 0 && !i->ends) {
      if (r->close && i->dst.file == GRF) closely_unsent(mine->closely, i->dst.nr, i->descriptor_in_a0 ? 31u : i->descriptor >> 20 & 31);
      t->ip += i->bytes;
      return RUNS;
    }
    bool good;
    if (r->close) {
      eu_leave(r->floats);
      good = send(r, s, mask);
      r->floats = eu_enter(t->cr0, false);
    } else good = s->send(r->c, t, s, mask);
    if (!good) return STUCK;
    if (i->ends) {
      if (r->waiting != 0)
        eu_say(r->c, t, s, WRONG, "the thread ends here, and lanes 0x%x never came to it: they wait at byte 0x%x", r->waiting,
               t->at[__builtin_ctz(r->waiting)]);
      return ENDED;
    }
    break;
  }
  case FORM_NOP: break;
  case FORM_DPAS:
    if (r->close) {
      closely_waits(mine->closely, r->c, t, s, mask, NULL);
      mark(t, i->dst.nr * 64u + i->dst.sub, i->repeat * 16u * type_size(i->dst.type));
    }
    eu_dpas(t, i);
    break;
  default:
    if (i->op == OP_SYNC) {
      if (r->close) closely_waits(mine->closely, r->c, t, s, mask, NULL);
      if (i->function == S_BAR) {
        if (t->notified == 0) return WAITS;
        t->notified--;
      } else if (i->function != S_NOP && i->function != S_ALLRD && i->function != S_ALLWR && i->function != S_FENCE)
        eu_say(r->c, t, s, UNKNOWN, "what this waits for isn't simulated: it goes on");
      break;
    }
    // Registers that say how things are now.
    set_arf(t, MASK, &r->active, 4);
    const u32 ip = t->ip + (u32)(t->instructions - t->instruction_base);
    set_arf(t, IP, &ip, 4);
    set_arf(t, NOTIFY, &t->notified, 4);
    // (What time it is takes longer to find out than the rest.)
    for (u32 k = 0; k < i->sources; k++)
      if (i->src[k].file == ARF && i->src[k].nr >> 4 == A_TIME) {
        const u64 now = now_ns(r->c) * 12 / 625;
        set_arf(t, TIME, &now, 8);
        break;
      }
    s->run(t, s, mask);
    if (i->dst.file == ARF && !i->dst.indirect && i->dst.nr >> 4 == A_CONTROL) {
      memcpy(&t->cr0, t->arf + CONTROL, 4);
      eu_leave(r->floats);
      r->floats = eu_enter(t->cr0, false);
      t->root = t->ip + i->bytes;
    } else if (i->dst.file == ARF && !i->dst.indirect && (i->dst.nr >> 4 == A_STATE || i->dst.nr >> 4 == A_IP || i->dst.nr >> 4 == A_MASK))
      eu_say(r->c, t, s, WRONG, "that register can only be read");
    if (r->close) closely_after(mine->closely, t, s, mask);
  }
  t->ip += i->bytes;
  return RUNS;
}

/** The one the thread goes on with after s, which lies right before it. NULL: there's none. */
static struct step *after(struct run *r, struct step *s) {
  if (s->next != NULL) return s->next;
  // (Of another page it's asked each time whether that's as it was.)
  const u64 at = place_of(r->t, r->t->ip), thrown = mine->thrown;
  const u32 bytes = s->i.bytes;
  struct step *const next = step_at(r->c, r->t, r->t->ip);
  if (mine->thrown != thrown) r->before = NULL;
  else if (next != NULL && at / PAGE == (at - bytes) / PAGE) s->next = next;
  return next;
}
/** And after a jump. */
static struct step *there(struct run *r, struct step *s, u32 from) {
  const u32 ip = r->t->ip;
  if (s->far != NULL && s->far_ip == ip - from) return s->far;
  const u64 thrown = mine->thrown;
  struct step *const next = step_at(r->c, r->t, ip);
  if (mine->thrown == thrown && next != NULL && place_of(r->t, ip) / PAGE == place_of(r->t, from) / PAGE) {
    s->far = next;
    s->far_ip = ip - from;
  }
  return next;
}

struct jit *eu_jit_mine(void) { return own()->jit; }
u64 eu_special(void *run, struct step *s, u32 active) {
  struct run *const r = run;
  const struct inst *const i = &s->i;
  r->active = active;
  u32 mask = i->no_mask ? s->all : active >> i->first & s->all;
  if (i->predicate != P_NONE && i->op != OP_SEL) mask &= predicated(r->t, s);
  return special(r, s, mask);
}
/** Goes on in translated code, if there's some from s on. What's next then, or NULL: there's nothing. enough: the turn's to end there. */
static bool translated(struct run *r, struct step **s, u64 end, enum ran *ran, bool *enough) {
  struct thread *const t = r->t;
  struct whose w = {.active = r->active, .waiting = r->waiting, .left = r->left, .run = r};
  if (!eu_jit_run(mine->jit, r->c, t, (*s)->landing, &w, end - t->ran, ran)) return false;
  r->active = w.active;
  r->waiting = w.waiting;
  r->left = w.left;
  r->before = NULL;
  *enough = w.spent;
  if (*ran != RUNS || w.spent) return true;
  // (eu_run() says at its end where those are who run; it's only to be known here if it goes on.)
  set_places(t, r->active, t->ip);
  sort_lanes(r);
  *s = step_at(r->c, t, t->ip);
  return true;
}
/** So many instructions of its program were done one by one, by a thread that isn't looked at: once that's often it's translated. */
static void done_slowly(struct card *c, struct thread *t, u64 many) {
  if (mine->jit == NULL || eu_ways.jit == NOT_TRANSLATED || many == 0) return;
  struct code_page *page[2];
  struct step *const root = eu_known(c, t, t->root, page);
  if (root == NULL) return;
  root->slow += many < ONES / 4 ? (u32)many : ONES / 4;
  const bool at_once = eu_ways.jit == TRANSLATED_AT_ONCE;
  if (root->slow <= (root->enough == 0 ? OFTEN : root->enough) && !at_once) return;
  switch (eu_jit_build(mine->jit, c, t, t->root, at_once ? ONES : root->slow, &root->known)) {
  case BUILT: root->slow = 0; // fallthrough
  case NOT_YET: root->enough = root->slow < ONES / 8 ? root->slow * 2 + 4 * OFTEN : ONES; break;
  case NEVER: root->enough = ONES; break;
  case NO_ROOM: throw_away(mine); break;
  }
}

/** Arithmetic, as far as there's nothing else to it: where most of the time goes. Whatever's next, or NULL: there's nothing. */
static struct step *hurry(struct run *r, struct step *s, u64 end) {
  struct thread *const t = r->t;
  const u32 active = r->active, wake = r->wake;
  u64 left = end - t->ran;
  u32 ip = t->ip;
  while (!s->special && ip != wake && left != 0 && s->landing == NULL) {
    const struct inst *const i = &s->i;
    u32 mask = i->no_mask ? s->all : active >> i->first & s->all;
    if (i->predicate != P_NONE && i->op != OP_SEL) mask &= predicated(t, s);
    if (mask != 0) s->run(t, s, mask);
    ip += i->bytes;
    left--;
    if (s->next == NULL) {
      t->ip = ip;
      s = after(r, s);
      if (s == NULL) break;
    } else s = s->next;
  }
  t->ip = ip;
  t->ran = end - left;
  return s;
}

void eu_resume(struct thread *t, const u32 flags[4], const u32 address[8]) {
  u32 at[LANES];
  memcpy(at, t->at, sizeof at);
  begin(t);
  memcpy(t->at, at, sizeof at);
  set_arf(t, FLAGS, flags, 16);
  set_arf(t, ADDRESS, address, 32);
}
enum ran eu_run(struct card *c, struct thread *t, u64 most) {
  if (t->ended) return ENDED;
  if (t->job == NULL) bug("a thread without a job");
  free_old(own());
  eu_memory_for(c, &t->job->space, looks);
  struct run r = {.c = c, .t = t};
  struct step *s;
  if (!t->begun) {
    begin(t);
    s = step_at(c, t, t->ip);
    if (s == NULL) return STUCK;
    const u32 before = s->threads++;
    t->close = c->o.shaders == SHADERS_ALL || (c->o.shaders == SHADERS_SOME && (before < FIRST || before % EACH == 0 || t->watched));
  } else s = NULL;
  r.active = t->lanes;
  r.left = t->left;
  sort_lanes(&r);
  r.close = t->close;
  if (r.close && (mine->watched != t || t->ran == 0)) {
    closely_begin(mine->closely, t);
    mine->watched = t;
  }
  r.floats = eu_enter(t->cr0, false);
  enum ran ran = RUNS;
  const u64 end = t->ran + most;
  u64 slowly = 0;

  if (s == NULL) s = step_at(c, t, t->ip);
  while (t->ran < end && s != NULL) {
    if (!r.close) {
      const u64 before = t->ran;
      bool enough;
      if (s->landing != NULL && eu_ways.jit != NOT_TRANSLATED && translated(&r, &s, end, &ran, &enough)) {
        slowly -= t->ran - before;
        // (Those few that are left of the turn aren't done one by one, but in the next.)
        if (ran != RUNS || s == NULL || t->ran >= end || enough) break;
      }
      s = hurry(&r, s, end);
      if (s == NULL || t->ran >= end) break;
    }
    const struct inst *const i = &s->i;
    if (t->ip == r.wake) {
      // Lanes that waited here go on; but whoever left the loop whose end this is does so after it.
      u32 waited = 0;
      for (u32 m = r.waiting; m != 0; m &= m - 1) {
        const u32 n = (u32)__builtin_ctz(m);
        if (t->at[n] != t->ip) continue;
        if (r.left >> n & 1) {
          t->at[n] = t->ip + i->bytes;
          r.left &= ~BIT(n);
        } else waited |= BIT(n);
      }
      r.active |= waited;
      r.waiting &= ~waited;
      r.wake = ONES;
      for (u32 m = r.waiting; m != 0; m &= m - 1) {
        const u32 at = t->at[__builtin_ctz(m)];
        if (at > t->ip && at < r.wake) r.wake = at;
      }
      for (u32 m = r.active; m != 0; m &= m - 1) t->at[__builtin_ctz(m)] = t->ip;
    }
    u32 mask = i->no_mask ? s->all : r.active >> i->first & s->all;
    if (i->predicate != P_NONE && i->op != OP_SEL) mask &= predicated(t, s);
    t->ran++;

    if (r.close) {
      closely_before(mine->closely, c, t, s, r.before, mask, r.active);
      if (i->op != OP_SYNC) r.before = s;
      if (t->ran > LONG_ENOUGH && c->o.shaders != SHADERS_ALL) t->close = r.close = false;
    }
    if (!s->special) {
      if (mask != 0) s->run(t, s, mask);
      if (r.close) closely_after(mine->closely, t, s, mask);
      t->ip += i->bytes;
    } else {
      const u32 from = t->ip;
      ran = special(&r, s, mask);
      if (ran != RUNS) break;
      if (t->ip != from + i->bytes) {
        r.before = NULL;
        s = there(&r, s, from);
        continue;
      }
    }
    s = after(&r, s);
  }
  if (s == NULL) ran = STUCK;
  if (!r.close) done_slowly(c, t, t->ran + slowly - (end - most));
  eu_leave(r.floats);
  // Lanes that run are here; the others know where they are.
  set_places(t, r.active, t->ip);
  t->left = r.left;
  if (ran == ENDED) t->ended = true;
  return ran;
}

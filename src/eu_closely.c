// Threads that are looked at closely: the first of each shader, and one in so
// many after them. Of each instruction there it's asked whether its registers
// were ever written, whether it waits for what it has to (eu_waits.c), and
// whether it gets on with the one before it.
//
// In small pictures that's most of the threads there are, so it has to be
// quick. What can be known of an instruction without running it is worked out
// once (struct facts), and which bytes an operand is of is said by a bit for
// each, a register at a time, as thread.written has them. That's enough to
// see that nothing's wrong; if something may be, it's gone through again byte
// by byte, in the order lanes have them, to find out what's to be said.
#include "eu.h"
#include <stdlib.h>
#include <string.h>

struct closely {
  struct board *board;
  /** Bytes of the registers that an instruction was to write, a bit each, though maybe not for any lane that ran. */
  u64 meant[REGISTERS];
  /** What the arithmetic touches that's about to be carried out. */
  const struct begun *now;
  /** Most operands are of 32 bits, one lane right after the other: bytes of those in `lanes`, sixteen lanes a register. */
  u32 lanes;
  u64 dwords[2];
};
struct closely *closely_new(void) {
  struct closely *l = calloc(1, sizeof *l);
  if (l == NULL) bug("no memory");
  l->board = eu_board_new();
  return l;
}
void closely_begin(struct closely *l, const struct thread *t) {
  // (Between two turns all that was begun gets done.)
  eu_board_clear(l->board);
  // (And what was meant isn't known any more: it may be anything.)
  memset(l->meant, t->ran == 0 ? 0 : 0xff, sizeof l->meant);
}
void closely_unsent(struct closely *l, u32 grf, u32 n) {
  for (u32 k = grf; k < grf + n && k < GRFS; k++) l->meant[k] = ~0ull;
}
void closely_jumped(struct closely *l) { eu_board_jumped(l->board); }
static bool written(const struct thread *t, u32 at) { return t->written[at / 64] >> (at % 64) & 1; }

// -------------------------------------------------------- which bytes they are

/** Bytes of a lane, or of many, are put to those there are: how many pieces it is then. */
static u32 put(struct piece *to, u32 n, u32 at, u32 size) {
  for (u32 done = 0; done < size;) {
    const u32 row = (at + done) / GRF_BYTES, from = (at + done) % GRF_BYTES, left = size - done;
    const u32 some = left < GRF_BYTES - from ? left : GRF_BYTES - from;
    const u64 bytes = (some == GRF_BYTES ? ~0ull : BIT64(some) - 1) << from;
    if (n != 0 && to[n - 1].row == row) to[n - 1].bytes |= bytes;
    else to[n++] = (struct piece){bytes, row};
    done += some;
  }
  return n;
}
/** Bits, so far apart. */
static u64 spread(u64 x, u32 apart) {
  switch (apart) {
  case 1: return x;
  case 2:
    x = (x | x << 16) & 0x0000ffff0000ffff;
    x = (x | x << 8) & 0x00ff00ff00ff00ff;
    x = (x | x << 4) & 0x0f0f0f0f0f0f0f0f;
    x = (x | x << 2) & 0x3333333333333333;
    return (x | x << 1) & 0x5555555555555555;
  case 4:
    x = (x | x << 24) & 0x000000ff000000ff;
    x = (x | x << 12) & 0x000f000f000f000f;
    x = (x | x << 6) & 0x0303030303030303;
    return (x | x << 3) & 0x1111111111111111;
  default:
    x = (x | x << 28) & 0x0000000f0000000f;
    x = (x | x << 14) & 0x0003000300030003;
    return (x | x << 7) & 0x0101010101010101;
  }
}
static u32 evenly(const struct where *w, u32 mask, struct piece *to) {
  const u32 a_row = GRF_BYTES / w->apart;
  const u64 each = BIT64(w->size) - 1;
  u32 n = 0, first = w->at % GRF_BYTES / w->apart;
  for (u32 row = w->at / GRF_BYTES; mask != 0; row++, first = 0) {
    const u32 lanes = a_row - first;
    const u64 here = lanes >= LANES ? mask : mask & (BIT(lanes) - 1);
    if (here != 0) to[n++] = (struct piece){spread(here << first, w->apart) * each, row};
    mask = lanes >= LANES ? 0 : mask >> lanes;
  }
  return n;
}
static inline u32 dwords(struct closely *l, u32 row, u32 mask, struct piece *to) {
  if (mask != l->lanes) {
    l->lanes = mask;
    for (u32 k = 0; k < 2; k++) l->dwords[k] = spread(mask >> 16 * k & 0xffff, 4) * 15;
  }
  // (There's room for a second one, whether it's wanted or not.)
  to[0] = (struct piece){l->dwords[0], row};
  to[1] = (struct piece){l->dwords[1], row + 1};
  return mask >> 16 != 0 ? 2 : 1;
}
/** An operand's bytes, for lanes in mask: how many pieces they are. */
static u32 pieces_of(struct closely *l, const struct where *w, const struct thread *t, const struct step *s, const struct operand *o, u32 mask,
                     struct piece *to) {
  if (w->how == SAME || (mask == s->all && w->how != INDIRECT)) {
    for (u32 n = 0; n < w->all.n; n++) to[n] = w->all.p[n];
    return w->all.n;
  }
  u32 n = 0;
  switch (w->how) {
  case EVENLY:
    if (w->apart == 4 && w->size == 4 && w->at % GRF_BYTES == 0) return dwords(l, w->at / GRF_BYTES, mask, to);
    return evenly(w, mask, to);
  case ANYHOW:
    for (u32 m = mask; m != 0; m &= m - 1) {
      const i32 at = w->lanes[__builtin_ctz(m)];
      if (at >= 0) n = put(to, n, (u32)at, w->size);
    }
    return n;
  case INDIRECT: {
    u16 at[256];
    const u32 many = eu_bytes(t, &s->i, o, o != &s->i.dst, mask, at);
    for (u32 b = 0; b < many; b += w->size) n = put(to, n, at[b], w->size);
    return n;
  }
  default: return 0;
  }
}
/** false: some lanes of it are nowhere, or that's only known when it runs. */
static bool find(const struct thread *t, const struct step *s, const struct operand *o, struct where *w) {
  const struct inst *const i = &s->i;
  const bool source = o != &i->dst;
  *w = (struct where){.how = NOWHERE, .size = (u8)type_size(o->type)};
  if (o->file == IMM || (o->file == ARF && o->nr >> 4 == A_NULL && !o->indirect)) return true;
  if (o->indirect) {
    w->how = INDIRECT;
    return false;
  }
  const u32 lanes = source && o->vstride == 0 && o->hstride == 0 ? 1 : i->lanes;
  i32 at[LANES];
  bool good = true;
  struct piece all[PIECES];
  u32 n = 0;
  for (u32 k = 0; k < lanes; k++) {
    at[k] = eu_lane(t, i, o, source, k);
    if (at[k] >= 0) n = put(all, n, (u32)at[k], w->size);
    else good = false;
  }
  struct piece *const p = eu_keep(n * sizeof *p);
  memcpy(p, all, n * sizeof *p);
  w->all = (struct pieces){p, n};
  if (lanes == 1) {
    w->how = SAME;
    return good;
  }
  const i32 apart = at[1] - at[0];
  bool even = true;
  for (u32 k = 2; k < lanes; k++) even &= at[k] - at[k - 1] == apart;
  if (good && even && (apart == 1 || apart == 2 || apart == 4 || apart == 8) && w->size <= apart && at[0] % apart == 0) {
    w->how = EVENLY;
    w->at = (u16)at[0];
    w->apart = (u8)apart;
    return true;
  }
  i32 *const kept = eu_keep(sizeof at);
  memcpy(kept, at, lanes * sizeof *at);
  w->how = ANYHOW;
  w->lanes = kept;
  return good;
}

// ----------------------------------------------------- what's known beforehand

/**
 * It only moves what's there, whatever that is: values that are "undefined" go through code so, where branches meet, and nothing comes
 * of them. What it writes counts as written then as far as what it read does; whoever computes with it, or sends it, is told.
 */
static bool copies(const struct inst *i) {
  const struct operand *const d = &i->dst;
  if ((i->op != OP_MOV && (i->op != OP_SEL || i->predicate == P_NONE)) || i->saturate || i->cond != C_NONE) return false;
  if (d->indirect || (d->file == ARF && d->nr >> 4 != A_ACC)) return false;
  for (u32 k = 0; k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    if (o->file == IMM) continue;
    if (o->negate || o->abs || o->indirect || (o->file == ARF && o->nr >> 4 != A_ACC)) return false;
    if (type_size(o->type) != type_size(d->type) || type_float(o->type) != type_float(d->type)) return false;
  }
  return true;
}
/** The same twice, whose result doesn't depend on what it was (something xor itself is 0). */
static bool same_twice(const struct inst *i) {
  return (i->op == OP_XOR || (i->op == OP_CMP && !type_float(i->src[0].type))) && i->src[0].file == GRF &&
         memcmp(&i->src[0], &i->src[1], sizeof i->src[0]) == 0;
}
static u32 pipe_of(const struct inst *i) {
  if (i->form == FORM_SEND || i->form == FORM_DPAS || i->form == FORM_NOP || i->op == OP_SYNC) return NO_PIPE;
  if (i->op == OP_MATH) return MATHS;
  if (i->form == FORM_BRANCH) return INTS;
  return i->dst.type == DF ? LONGS : type_float(i->dst.type) ? FLOATS : INTS;
}
/** Pipes it waits for if it doesn't say which: by its sources, about which the two compilers think differently. */
static u32 unsaid(const struct inst *i) {
  u32 all = 0;
  for (u32 k = 0; k < i->sources; k++) {
    const u32 t = i->src[k].type;
    if (i->src[k].file == ARF && i->src[k].nr == 0) continue;
    // (Of q brw means the pipe for 64 bits, Intel's compiler the one for integers, where it's done.)
    all |= t == DF ? BIT(LONGS) : type_float(t) ? BIT(FLOATS) : type_size(t) == 8 ? BIT(LONGS) | BIT(INTS) : BIT(INTS);
  }
  return all;
}
static bool arithmetic(const struct inst *i) {
  return i->form != FORM_SEND && i->form != FORM_BRANCH && i->form != FORM_NOP && i->form != FORM_DPAS && i->op != OP_SYNC;
}
static const struct piece ACCUMULATOR = {.bytes = ~0ull, .row = (ARF0 + ACC) / GRF_BYTES};
static struct facts *facts_of(const struct thread *t, struct step *s) {
  if (s->facts != NULL) return s->facts;
  const struct inst *const i = &s->i;
  struct facts *const f = eu_keep(sizeof *f);
  s->facts = f;
  f->pipe = (u8)pipe_of(i);
  const u32 which = i->wait.pipe;
  if (i->wait.distance != 0) f->waits = (u8)(which == ALL_PIPES ? BIT(PIPES) - BIT(FLOATS) : which != NO_PIPE ? BIT(which) : unsaid(i));
  const u32 flag = FLAGS + i->flag * 2u + i->first / 8;
  put(&f->flags, 0, ARF0 + flag, i->lanes > 8 ? i->lanes / 8 : 1);
  f->reads_flags = i->predicate != P_NONE;
  if (!arithmetic(i)) return f;
  u32 many = 4;
  for (u32 k = 0; k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    f->unsure |= !find(t, s, o, &f->src[k]);
    many += o->indirect ? PIECES : f->src[k].all.n;
    if (o->indirect) put(&f->address[k], 0, ARF0 + ADDRESS + (o->sub & 15u) * 2, 2);
    // One for whichever lanes ("NoMask") may read what those that don't run left out, and nothing comes of that.
    // Nor may much come of the upper half of a flag register, if the lower one is what's wanted.
    f->lenient[k] = (i->no_mask && i->lanes > 1) || (o->file == ARF && o->nr >> 4 == A_FLAG);
  }
  find(t, s, &i->dst, &f->dst);
  many += i->dst.indirect ? PIECES : f->dst.all.n;
  f->large = many > FEW;
  f->writes_flags = i->cond != C_NONE && i->op != OP_SEL && i->op != OP_CSEL;
  f->sums = i->op == OP_MAC || i->op == OP_MACH || i->op == OP_MACL;
  f->copies = copies(i);
  f->blind = f->copies || same_twice(i);
  if (f->writes_flags || (i->op == OP_MATH && (i->function == M_INVM || i->function == M_RSQRTM))) f->also[f->also_n++] = f->flags;
  if (i->op == OP_MACH || i->op == OP_MACL || i->op == OP_ADDC || i->op == OP_SUBB) f->also[f->also_n++] = ACCUMULATOR;
  return f;
}

// --------------------------------------------------------------- its sources

static void look_at_flag(struct card *c, struct thread *t, struct step *s, u32 active) {
  const struct inst *const i = &s->i;
  if (i->predicate != P_NONE && active != 0 && !written(t, ARF0 + FLAGS + i->flag * 2 + i->first / 8))
    eu_say(c, t, s, WRONG, "its predicate is a flag that nothing was written to");
}
/** Bytes of its sources that nothing was written to: not 0 if there are any. (Of a sel each lane takes only one.) */
static u64 unwritten(const struct thread *t, const struct begun *e) {
  u64 not = 0;
  for (const struct piece *p = e->p + e->writes, *const end = p + e->src; p != end; p++) not |= p->bytes & ~t->written[p->row];
  return not;
}
/** Some of them may never have been written: whether that's so, and matters, and what. */
static void say_unwritten(struct closely *l, struct card *c, struct thread *t, struct step *s, u32 mask) {
  const struct inst *const i = &s->i;
  u16 at[256];
  for (u32 k = 0; k < i->sources; k++) {
    // (Of sel's two each lane takes one, and nothing comes of the other.)
    const u32 lanes = i->op != OP_SEL || i->predicate == P_NONE ? mask : k == 0 ? mask & eu_predicated(t, s) : mask & ~eu_predicated(t, s);
    if (lanes == 0) continue;
    const u32 n = eu_bytes(t, i, &i->src[k], true, lanes, at);
    if (i->src[k].file != IMM && (i->src[k].indirect || i->src[k].nr >> 4 != A_NULL || i->src[k].file == GRF) && n == 0)
      eu_say(c, t, s, WRONG, "source %u is of no register", k);
    bool any = false;
    for (u32 b = 0; b < n && s->facts->lenient[k] && !any; b++) any = written(t, at[b]) || (l->meant[at[b] / 64] >> (at[b] % 64) & 1);
    for (u32 b = 0; b < n && !any; b++) {
      if (written(t, at[b])) continue;
      if (at[b] < ARF0) eu_say(c, t, s, WRONG, "source %u: nothing was ever written to r%u.%u (byte)", k, at[b] / 64, at[b] % 64);
      else eu_say(c, t, s, WRONG, "source %u: nothing was ever written to that register", k);
      break;
    }
  }
}
void closely_before(struct closely *l, struct card *c, struct thread *t, struct step *s, const struct step *before, u32 mask, u32 active) {
  struct facts *const f = facts_of(t, s);
  if (before != NULL) {
    if (before != f->before) {
      f->before = before;
      f->quarrel = eu_quarrel(&before->i, &s->i);
    }
    if (f->quarrel != NULL) eu_say(c, t, s, WRONG, "%s", f->quarrel);
  }
  look_at_flag(c, t, s, active);
  if (!arithmetic(&s->i)) return;
  const struct inst *const i = &s->i;
  struct begun *const e = eu_board_next(l->board, f);
  l->now = e;
  u32 n = e->dst = pieces_of(l, &f->dst, t, s, &i->dst, mask, e->p);
  if (f->writes_flags) e->p[n++] = f->flags;
  if (f->sums && i->op != OP_MAC) e->p[n++] = ACCUMULATOR;
  e->writes = n;
  for (u32 k = 0; k < i->sources; k++) n += pieces_of(l, &f->src[k], t, s, &i->src[k], mask, e->p + n);
  e->src = n - e->writes;
  if (f->reads_flags) e->p[n++] = f->flags;
  if (f->sums) e->p[n++] = ACCUMULATOR;
  e->reads = n - e->writes;
  const char *const early = eu_board_step(l->board, t, s, mask, NULL);
  if (early != NULL) eu_say(c, t, s, WRONG, "%s", early);

  // Whether what's read was ever written.
  if (mask != 0 && !f->blind && (f->unsure || unwritten(t, e) != 0)) say_unwritten(l, c, t, s, mask);
}
void closely_waits(struct closely *l, struct card *c, struct thread *t, struct step *s, u32 mask, const struct sent *m) {
  facts_of(t, s);
  const char *const early = eu_board_step(l->board, t, s, mask, m);
  if (early != NULL) eu_say(c, t, s, WRONG, "%s", early);
}

// ---------------------------------------------------------------- its result

static void copy_what_is_known(struct thread *t, const struct step *s, u32 mask) {
  const struct inst *const i = &s->i;
  const u32 size = type_size(i->dst.type), first = i->op == OP_SEL ? eu_predicated(t, s) : ONES;
  // (All that's read first: it may be what's written.)
  bool known[LANES][8];
  for (u32 m = mask; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    const struct operand *const o = &i->src[first >> n & 1 ? 0 : 1];
    const i32 p = o->file == IMM ? -1 : eu_lane(t, i, o, true, n);
    for (u32 b = 0; b < size; b++) known[n][b] = p < 0 || written(t, (u32)p + b);
  }
  for (u32 m = mask; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    const i32 p = eu_lane(t, i, &i->dst, false, n);
    for (u32 b = 0; b < size && p >= 0; b++) {
      const u32 at = (u32)p + b;
      if (known[n][b]) t->written[at / 64] |= BIT64(at % 64);
      else t->written[at / 64] &= ~BIT64(at % 64);
    }
  }
}
void closely_after(struct closely *l, struct thread *t, struct step *s, u32 mask) {
  const struct facts *const f = s->facts;
  const struct begun *const e = l->now;
  if (mask != s->all) {
    struct piece room[PIECES];
    const u32 n = pieces_of(l, &f->dst, t, s, &s->i.dst, s->all, room);
    for (u32 k = 0; k < n; k++) l->meant[room[k].row] |= room[k].bytes;
  }
  if (f->copies) {
    if (mask == 0) return;
    if (unwritten(t, e) != 0) {
      copy_what_is_known(t, s, mask);
      return;
    }
  }
  for (u32 n = 0; n < e->dst; n++) t->written[e->p[n].row] |= e->p[n].bytes;
  for (u32 n = 0; n < f->also_n; n++) t->written[f->also[n].row] |= f->also[n].bytes;
}

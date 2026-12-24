// SPIR-V of an execution unit's code, all of it together: what a thread begins
// with, the order its blocks are done in, how it ends. gpu_code.h says how the
// work is shared out, src/gpu.h what the runtime counts on.
#include "gpu_code.h"
#include <stdlib.h>
#include <string.h>

#define T(name) spv_type(s, name)
#define N(v) spv_u32(s, v)
enum { SETS = (2 * GC_BLOCKS + 63) / 64 };

// --------------------------------------------------------------- registers

u32 gc_word_of(struct gc *g, u32 word) {
  if (g->word[word] == 0) {
    // (Flags and a0 come back whether anybody wrote them or not. Others that nobody wrote aren't read: start() sees to it.)
    if (word >= (ARF0 + FLAGS) / 4) g->word[word] = spv_local_of(&g->s, spv_type(&g->s, U32_), spv_u32(&g->s, 0));
    else g->word[word] = spv_local(&g->s, spv_type(&g->s, U32_));
  }
  return g->word[word];
}
u32 gc_get(struct gc *g, u32 word) {
  struct spirv *const s = &g->s;
  if (word < GC_WORDS) return g->lane ? gl_word(g, word) : spv_load(s, T(U32_), gc_word_of(g, word));
  // Registers that say what the thread is, as eu.c's begin() has them.
  const u32 at = word * 4 - ARF0;
  if (at == MASK) return spv_load(s, T(U32_), g->active);
  if (at == STACK) return spv_and(s, spv_shr(s, spv_load(s, T(U32_), g->number), N(6)), N(255));
  if (at == STATE) {
    const u32 n = spv_load(s, T(U32_), g->number);
    return spv_or(s, spv_and(s, n, N(7)), spv_shl(s, spv_and(s, spv_shr(s, n, N(3)), N(7)), N(4)));
  }
  if (at == STATE + 8) return spv_load(s, T(U32_), g->dispatch);
  if (at == STATE + 12) return spv_load(s, T(U32_), g->vector);
  if (at == CONTROL) return N(g->cr0_now);
  return N(0);
}
void gc_set(struct gc *g, u32 word, u32 value, u32 cond) {
  if (word >= GC_WORDS) return;
  struct spirv *const s = &g->s;
  if (cond != 0) value = spv_select(s, T(U32_), cond, value, gc_get(g, word));
  if (g->lane) gl_set_word(g, word, value);
  else spv_store(s, gc_word_of(g, word), value);
}
u32 gc_bits(struct gc *g, i32 at, u32 size) {
  struct spirv *const s = &g->s;
  if (at < 0) return size == 8 ? spv_u64(s, 0) : N(0);
  const u32 word = (u32)at / 4, in = (u32)at % 4;
  if (size == 8) {
    const u32 a = gc_bits(g, at, 4), b = gc_bits(g, at + 4, 4);
    return MAKE(s, OpBitcast, T(U64_), MAKE(s, OpCompositeConstruct, T(V2_), a, b));
  }
  u32 v = spv_shr(s, gc_get(g, word), N(8 * in));
  // (No instruction the hardware takes has a number that lies across two words.)
  if (in + size > 4) v = spv_or(s, v, spv_shl(s, gc_get(g, word + 1), N(32 - 8 * in)));
  return size == 4 ? v : spv_and(s, v, N(BIT(8 * size) - 1));
}
void gc_put(struct gc *g, i32 at, u32 size, u32 value, u32 cond) {
  struct spirv *const s = &g->s;
  if (at < 0) return;
  const u32 word = (u32)at / 4, in = (u32)at % 4;
  if (size == 8) {
    const u32 v = MAKE(s, OpBitcast, T(V2_), value);
    gc_put(g, at, 4, MAKE(s, OpCompositeExtract, T(U32_), v, 0), cond);
    gc_put(g, at + 4, 4, MAKE(s, OpCompositeExtract, T(U32_), v, 1), cond);
    return;
  }
  if (in == 0 && size == 4) {
    gc_set(g, word, value, cond);
    return;
  }
  for (u32 k = 0; k < size; k++) {
    // As much of it as is in one word.
    const u32 n = size - k < 4 - (in + k) % 4 ? size - k : 4 - (in + k) % 4, up = 8 * ((in + k) % 4), w = word + (in + k) / 4;
    const u32 mask = n == 4 ? ONES : (BIT(8 * n) - 1) << up;
    const u32 part = spv_and(s, spv_shl(s, spv_shr(s, value, N(8 * k)), N(up)), N(mask));
    gc_set(g, w, spv_or(s, spv_and(s, gc_get(g, w), N(~mask)), part), cond);
    k += n - 1;
  }
}

/** The flags an instruction's lanes have, from bit 0 on: eu.c's predicated(). */
static u32 predicate_bits(struct gc *g, const struct inst *i) {
  struct spirv *const s = &g->s;
  const u32 shift = (i->flag & 1) * 16 + i->first, all = i->lanes == 32 ? ONES : BIT(i->lanes) - 1;
  return shift < 32 ? spv_and(s, spv_shr(s, gc_get(g, (ARF0 + FLAGS) / 4 + (i->flag >> 1)), N(shift)), N(all)) : N(0);
}
/** Of any and all: a bool for all lanes. */
u32 gc_predicate_of_all(struct gc *g, const struct inst *i) {
  struct spirv *const s = &g->s;
  const u32 all = i->lanes == 32 ? ONES : BIT(i->lanes) - 1, bits = predicate_bits(g, i);
  const u32 yes = i->predicate == P_ANY ? spv_compare(s, OpINotEqual, bits, N(0)) : spv_compare(s, OpIEqual, bits, N(all));
  return i->inverse ? spv_never(s, yes) : yes;
}
u32 gc_runs(struct gc *g, const struct inst *i, u32 lane, bool predicated) {
  struct spirv *const s = &g->s;
  u32 runs = 0;
  if (!i->no_mask) runs = spv_compare(s, OpINotEqual, spv_and(s, spv_load(s, T(U32_), g->active), N(BIT(i->first + lane))), N(0));
  if (!predicated || i->predicate == P_NONE) return runs;
  u32 yes;
  if (i->predicate == P_NORMAL) yes = spv_compare(s, i->inverse ? OpIEqual : OpINotEqual, spv_and(s, predicate_bits(g, i), N(BIT(lane))), N(0));
  else yes = gc_predicate_of_all(g, i);
  return runs == 0 ? yes : spv_both(s, runs, yes);
}
u32 gc_mask(struct gc *g, const struct inst *i) {
  struct spirv *const s = &g->s;
  const u32 all = i->lanes == 32 ? ONES : BIT(i->lanes) - 1;
  u32 mask = i->no_mask ? N(all) : spv_and(s, spv_shr(s, spv_load(s, T(U32_), g->active), N(i->first)), N(all));
  if (i->predicate == P_NORMAL) {
    const u32 bits = predicate_bits(g, i);
    mask = spv_and(s, mask, i->inverse ? spv_not(s, bits) : bits);
  } else if (i->predicate != P_NONE) mask = spv_select(s, T(U32_), gc_predicate_of_all(g, i), mask, N(0));
  return mask;
}

// ------------------------------------------------------------------- stops

/** How a thread ended, besides enum gpu_how: as nothing of it is done, it's GPU_LOST in the end, for the CPU to do all of it. */
enum { ANEW = 100 };
/** A thread stops: what it was doing is told, and the loop left. The block of the module's ends by that. */
static void stops_at(struct gc *g, const struct gc_block *b, u32 k, enum gpu_how how, u32 why, u32 address, u32 more) {
  struct spirv *const s = &g->s;
  static _Thread_local u8 live[GC_BYTES];
  if (g->trying) return;
  gc_wanted(g, b, k, live);
  for (u32 n = ARF0; n < ARF0 + FLAGS && !g->keep_all; n++)
    if (live[n] != 0) {
      gc_fail(g, "an accumulator would have to be kept where the thread stops (byte %x)", b->ip);
      break;
    }
  // Whoever has done nothing yet that's seen may begin anew, and needn't leave its registers. (Of a group it'd be all or none.)
  const struct gc_step *const step = k < b->count ? &g->steps[b->first + k] : NULL;
  u32 reason = GPU_BY_CODE;
  const bool constant = spv_known(s, why, &reason);
  const bool anew = g->lane && how == GPU_STOPPED && step != NULL && step->fresh && g->a->from == 0 && g->a->group == 0 && !(constant && (reason == GPU_BY_CODE || reason == GPU_LONG));
  if (anew) spv_store(s, g->how, spv_select(s, T(U32_), spv_compare(s, OpIEqual, why, N(GPU_PAGE)), N(GPU_AGAIN), N(ANEW)));
  else spv_store(s, g->how, N(how));
  if (g->lane && how == GPU_WAITS) gl_remember(g, (u32)(b - g->blocks));
  else if (g->lane && !anew) gl_leave(g, live);
  spv_store(s, g->ip, N(k < b->count ? g->steps[b->first + k].ip : b->ip));
  spv_store(s, g->why, why);
  // (Nobody comes to a place where it isn't known, but by a jump over what changes it.)
  spv_store(s, g->cr0_left, N(k < b->count ? g->steps[b->first + k].cr0 : b->cr0));
  if (address != 0) spv_store(s, g->address, address);
  if (more != 0) spv_store(s, g->more, more);
  spv_goto(s, g->leaving);
}
void gc_stop_if(struct gc *g, u32 c, const struct gc_block *b, u32 k, enum gpu_why why, u32 address, u32 more) {
  gc_stop_if_told(g, c, b, k, spv_u32(&g->s, why), address, more);
}
void gc_stop_if_told(struct gc *g, u32 c, const struct gc_block *b, u32 k, u32 why, u32 address, u32 more) {
  struct spirv *const s = &g->s;
  u32 v;
  if (g->trying || (spv_known(s, c, &v) && !v)) return;
  const u32 merge = spv_if(s, c);
  stops_at(g, b, k, GPU_STOPPED, why, address, more);
  spv_at(s, merge);
}

// -------------------------------------------------------------------- jumps

static u32 waiting_at(struct gc *g, u32 at) {
  struct spirv *const s = &g->s;
  return g->wait[at] == 0 ? N(0) : spv_load(s, T(U32_), g->wait[at]);
}
static void waits_at(struct gc *g, u32 at, u32 who) {
  spv_store(&g->s, g->wait[at], spv_or(&g->s, waiting_at(g, at), who));
}
/** Those who waited here go on. */
static void arrive(struct gc *g, u32 n) {
  struct spirv *const s = &g->s;
  const struct gc_block *const b = &g->blocks[n];
  if (g->wait[g->blocks_n + n] != 0 && b->next != GC_NONE) {
    waits_at(g, b->next, waiting_at(g, g->blocks_n + n));
    spv_store(s, g->wait[g->blocks_n + n], N(0));
  }
  if (gc_nobody_waits(g, b)) spv_store(s, g->active, spv_load(s, T(U32_), g->lanes));
  else if (g->wait[n] != 0) spv_store(s, g->active, spv_or(s, spv_load(s, T(U32_), g->active), waiting_at(g, n)));
  if (g->wait[n] != 0) spv_store(s, g->wait[n], N(0));
}
/** Who waits at what's next already: also those this jump sent there, and those who left the loop whose end that is. */
static u32 who_is_next(struct gc *g, const struct gc_block *b) {
  struct gc_way ways[3];
  const u32 many = gc_ways(g, b, ways);
  bool may = gc_waits(b, b->next);
  for (u32 k = 0; k < many; k++)
    for (u32 n = 0; n < ways[k].many; n++) may |= ways[k].at[n] == b->next;
  u32 who = may ? waiting_at(g, b->next) : spv_u32(&g->s, 0);
  if (gc_waits(b, g->blocks_n + b->next)) who = spv_or(&g->s, who, waiting_at(g, g->blocks_n + b->next));
  return who;
}
/** eu.c's flow(). Leaves in g->to where the thread goes on. */
static void jump(struct gc *g, const struct gc_block *b, const struct inst *i) {
  struct spirv *const s = &g->s;
  const u32 U = T(U32_), next = N(b->next), jip = N(b->jip), uip = N(b->uip), none = N(0);
  if (i->op == OP_JMPI) {
    const u32 goes = spv_compare(s, OpINotEqual, spv_and(s, gc_mask(g, i), N(1)), none);
    spv_store(s, g->to, spv_select(s, U, goes, jip, next));
    return;
  }
  const u32 active = spv_load(s, U, g->active), all = spv_load(s, U, g->lanes);
  const bool alone = gc_nobody_waits(g, b);
  const u32 taken = spv_and(s, spv_shl(s, gc_mask(g, i), N(i->first)), active), others = spv_xor(s, active, taken);
  const u32 nobody = alone ? spv_bool(s, true) : spv_compare(s, OpIEqual, all, active);
  u32 stays = active, to;
#define SOMEBODY(v) spv_compare(s, OpINotEqual, spv_or(s, v, who_is_next(g, b)), none)
  switch (i->op) {
  case OP_IF:
    waits_at(g, b->jip, others);
    stays = taken;
    to = spv_select(s, U, SOMEBODY(taken), next, jip);
    break;
  case OP_ELSE: {
    // (It has no predicate, usually, which wouldn't matter but for this.)
    const u32 together = i->predicate == P_NONE ? nobody
                                                : spv_both(s, nobody, spv_either(s, spv_compare(s, OpIEqual, taken, none), spv_compare(s, OpIEqual, others, none)));
    waits_at(g, b->uip, active);
    stays = none;
    to = spv_select(s, U, SOMEBODY(none), next, spv_select(s, U, together, uip, jip));
    break;
  }
  case OP_WHILE: {
    const u32 loops = spv_compare(s, OpINotEqual, taken, none);
    stays = spv_select(s, U, loops, taken, active);
    to = spv_select(s, U, spv_either(s, loops, spv_never(s, SOMEBODY(active))), jip, next);
    waits_at(g, b->next, spv_select(s, U, loops, others, none));
    break;
  }
  case OP_BRD:
    waits_at(g, b->jip, taken);
    stays = others;
    to = spv_select(s, U, SOMEBODY(others), next, jip);
    break;
  case OP_BREAK:
    waits_at(g, gc_away(g, b), taken);
    stays = others;
    to = spv_select(s, U, SOMEBODY(others), next, jip);
    break;
  case OP_CONT:
  case OP_HALT:
  case OP_BRC:
  case OP_GOTO: {
    waits_at(g, b->uip, taken);
    stays = others;
    to = spv_select(s, U, SOMEBODY(others), next, spv_select(s, U, nobody, uip, jip));
    if (i->op == OP_GOTO && i->branch_control) {
      const u32 some = spv_compare(s, OpINotEqual, taken, none);
      waits_at(g, b->next, spv_select(s, U, some, others, none));
      stays = spv_select(s, U, some, none, others);
      to = spv_select(s, U, some, uip, to);
    }
    break;
  }
  default: to = alone ? next : spv_select(s, U, SOMEBODY(active), next, jip);
  }
#undef SOMEBODY
  spv_store(s, g->active, stays);
  spv_store(s, g->to, to);
}

/** Where a thread goes on here after a block. */
static u32 ways_of(const struct gc *g, u32 n, struct gc_way *ways) {
  const struct gc_block *const b = &g->blocks[n];
  if (b->ends || (b->done > 0 && gc_is_bar(&g->steps[b->first + b->done - 1]))) return 0;
  return gc_ways(g, b, ways);
}
/** All of a block. false: nobody comes out of it. */
static bool block(struct gc *g, u32 n) {
  struct spirv *const s = &g->s;
  const struct gc_block *const b = &g->blocks[n];
  if (g->lane) gl_block(g, n);
  arrive(g, n);
  for (u32 k = 0; k < b->done; k++) {
    const struct gc_step *const step = &g->steps[b->first + k];
    const struct inst *const i = &step->i;
    if (step->stops != NULL) break;
    g->cr0_now = step->cr0;
    if (gc_is_bar(step)) {
      // Whoever sent no message before would wait for ever: that's for the CPU to say. Others wait outside of all this (rounds()).
      gc_stop_if(g, spv_compare(s, OpIEqual, spv_load(s, T(U32_), g->sent), N(0)), b, k, GPU_ODD, 0, 0);
      spv_store(s, g->to, N(b->next));
      if (g->lane) gl_block_ends(g, n);
      stops_at(g, b, k, GPU_WAITS, N(GPU_BY_CODE), 0, 0);
      return false;
    }
    if (i->form == FORM_BRANCH) jump(g, b, i);
    else if (i->form == FORM_SEND) {
      if (i->ends) {
        // Lanes that wait somewhere will never come: that's for the CPU to say.
        if (!gc_nobody_waits(g, b))
          gc_stop_if(g, spv_compare(s, OpINotEqual, spv_load(s, T(U32_), g->lanes), spv_load(s, T(U32_), g->active)), b, k, GPU_ODD, 0, 0);
        spv_store(s, g->how, N(GPU_ENDED));
        spv_goto(s, g->leaving);
        return false;
      }
      gc_send(g, step, b, k);
    } else if (i->form != FORM_NOP && i->op != OP_SYNC && !(i->dst.file == ARF && !i->dst.indirect && i->dst.nr >> 4 == A_CONTROL)) gc_alu(g, step);
  }
  if (b->ends) {
    stops_at(g, b, b->done == 0 ? 0 : b->done - 1, GPU_STOPPED, N(GPU_BY_CODE), 0, 0);
    return false;
  }
  if (b->jip == GC_NONE) spv_store(s, g->to, N(b->next));
  if (g->lane) gl_block_ends(g, n);
  return true;
}
void gc_try_block(struct gc *g, u32 n) {
  // (What's a result of its own, or beyond the body, may stay: nobody uses it.)
  const u32 body = g->s.part[BODY].n, marks = g->s.part[MARKS].n;
  g->trying = true;
  block(g, n);
  g->trying = false;
  g->s.part[BODY].n = body;
  g->s.part[MARKS].n = marks;
}

// ------------------------------------------------------- blocks in their order

/** Blocks a thread may go on at, a bit each. */
struct set {
  u64 bits[SETS];
};
static bool is_in(const struct set *x, u32 n) { return x->bits[n / 64] >> (n % 64) & 1; }
static void put_in(struct set *x, u32 n) { x->bits[n / 64] |= BIT64(n % 64); }
static void take_out(struct set *x, u32 n) { x->bits[n / 64] &= ~BIT64(n % 64); }
static void put_all(struct set *x, const struct set *more) {
  for (u32 w = 0; w < SETS; w++) x->bits[w] |= more->bits[w];
}
/** The first from n on that's in it. */
static u32 first_in(const struct set *x, u32 n) {
  for (u32 w = n / 64; w < SETS; w++) {
    const u64 v = x->bits[w] & (w == n / 64 ? ~0ull << (n % 64) : ~0ull);
    if (v != 0) return w * 64 + (u32)__builtin_ctzll(v);
  }
  return GC_NONE;
}
static bool is_empty(const struct set *x) { return first_in(x, 0) == GC_NONE; }

static void find_reached(struct gc *g) {
  g->blocks[g->from].reached = true;
  for (bool more = true; more;) {
    more = false;
    for (u32 n = 0; n < g->blocks_n; n++) {
      const struct gc_block *const b = &g->blocks[n];
      struct gc_way ways[3];
      // (Those who wait at a barrier go on behind it, by a way that ways_of() has nothing of.)
      const u32 many = !b->reached || b->ends ? 0 : gc_ways(g, b, ways);
      for (u32 k = 0; k < many; k++)
        if (!g->blocks[ways[k].to].reached) g->blocks[ways[k].to].reached = more = true;
    }
  }
}
static bool find_loops(struct gc *g) {
  g->loops = calloc(3 * g->blocks_n + 1, sizeof *g->loops);
  if (g->loops == NULL) bug("no memory for a shader");
  for (u32 n = 0; n < g->blocks_n; n++) {
    struct gc_way ways[3];
    const u32 many = g->blocks[n].reached ? ways_of(g, n, ways) : 0;
    for (u32 k = 0; k < many; k++)
      if (ways[k].to <= n) g->loops[g->loops_n++] = (struct gc_loop){ways[k].to, n};
  }
  // Two that begin together, or lie half over each other, are one.
  for (bool more = true; more;) {
    more = false;
    for (u32 a = 0; a < g->loops_n; a++)
      for (u32 b = a + 1; b < g->loops_n; b++) {
        struct gc_loop *const x = &g->loops[a], *const y = &g->loops[b];
        const bool apart = x->to < y->from || y->to < x->from;
        const bool inside = (x->from < y->from && y->to <= x->to) || (y->from < x->from && x->to <= y->to);
        if (apart || inside) continue;
        if (y->from < x->from) x->from = y->from;
        if (y->to > x->to) x->to = y->to;
        *y = g->loops[--g->loops_n];
        more = true;
        b--;
      }
  }
  return true;
}
/** The largest loop that a block is of, inside of another (GC_NONE: of none): NULL, there's none. */
static const struct gc_loop *loop_at(const struct gc *g, u32 n, u32 inside) {
  const struct gc_loop *best = NULL;
  const struct gc_loop *const in = inside == GC_NONE ? NULL : &g->loops[inside];
  for (u32 k = 0; k < g->loops_n; k++) {
    const struct gc_loop *const l = &g->loops[k];
    if (n < l->from || n > l->to || l == in) continue;
    if (in != NULL && (l->from < in->from || l->to > in->to)) continue;
    if (best == NULL || l->to - l->from > best->to - best->from) best = l;
  }
  return best;
}
static bool within(struct gc *g, u32 from, u32 to, struct set *at, u32 inside);

/** A loop, whose blocks in `at` are where it's come to; gives where it's left for. */
static bool loop(struct gc *g, const struct gc_loop *l, struct set *at) {
  struct spirv *const s = &g->s;
  const u32 header = spv_label(s), body = spv_label(s), more = spv_label(s), merge = spv_label(s), before = g->leaving;
  struct set back = {0};
  for (u32 n = l->from; n <= l->to; n++) {
    struct gc_way ways[3];
    const u32 many = g->blocks[n].reached ? ways_of(g, n, ways) : 0;
    for (u32 k = 0; k < many; k++)
      // (Those to a loop within this one are that one's.)
      if (ways[k].to <= n && ways[k].to >= l->from) put_in(&back, ways[k].to);
  }
  struct set inner = back;
  for (u32 n = l->from + 1; n <= l->to; n++)
    if (is_in(&back, n)) {
      const struct gc_loop *const other = loop_at(g, n, (u32)(l - g->loops));
      if (other != NULL && other->from == n) take_out(&inner, n);
    }
  spv_goto(s, header);
  spv_at(s, header);
  DO(s, OpLoopMerge, merge, more, 0);
  spv_goto(s, body);
  spv_at(s, body);
  g->leaving = merge;
  put_all(at, &inner);
  const bool comes_out = within(g, l->from, l->to + 1, at, (u32)(l - g->loops));
  struct set again = {0};
  if (comes_out) {
    u32 backwards = 0, other = 0;
    for (u32 n = first_in(at, 0); n != GC_NONE; n = first_in(at, n + 1)) {
      if (n >= l->from && n <= l->to) {
        put_in(&again, n);
        backwards++;
      } else other++;
    }
    for (u32 n = first_in(&again, 0); n != GC_NONE; n = first_in(&again, n + 1)) take_out(at, n);
    if (backwards == 0) spv_goto(s, merge);
    else {
      const u32 to = spv_load(s, T(U32_), g->to);
      if (other != 0) {
        const u32 one = first_in(&again, 0);
        const u32 stays = backwards == 1 ? spv_compare(s, OpIEqual, to, N(one))
                                         : spv_both(s, spv_compare(s, OpUGreaterThanEqual, to, N(l->from)), spv_compare(s, OpULessThanEqual, to, N(l->to)));
        const u32 on = spv_label(s), skip = spv_label(s);
        spv_fork(s, stays, on, skip, on);
        spv_at(s, skip);
        spv_goto(s, merge);
        spv_at(s, on);
      }
      // It mustn't go on for ever.
      const u32 left = spv_sub(s, spv_load(s, T(U32_), g->budget), N(1));
      spv_store(s, g->budget, left);
      const u32 over = spv_compare(s, OpIEqual, left, N(0));
      for (u32 n = first_in(&again, 0); n != GC_NONE; n = first_in(&again, n + 1)) {
        if (g->lane) gl_block(g, n);
        gc_stop_if(g, backwards == 1 ? over : spv_both(s, over, spv_compare(s, OpIEqual, to, N(n))), &g->blocks[n], 0, GPU_LONG, 0, 0);
      }
      spv_goto(s, more);
    }
  } else {
    for (u32 w = 0; w < SETS; w++) at->bits[w] = 0;
  }
  spv_at(s, more);
  spv_goto(s, header);
  spv_at(s, merge);
  g->leaving = before;
  // Whoever stopped inside, or ended, leaves the next one, too.
  const u32 through = spv_compare(s, OpINotEqual, spv_load(s, T(U32_), g->how), N(GPU_LOST));
  if (is_empty(at)) {
    spv_goto(s, before);
    return false;
  }
  const u32 on = spv_label(s), leave = spv_label(s);
  spv_fork(s, through, leave, on, on);
  spv_at(s, leave);
  spv_goto(s, before);
  spv_at(s, on);
  return true;
}

/**
 * Blocks from `from` up to `to`, in their order; `at` has where the thread may go on when it begins, and then where it may when it's
 * through: what's neither here nor in it is known. What's jumped over is an if around it. false: nobody comes out.
 */
static bool within(struct gc *g, u32 from, u32 to, struct set *at, u32 inside) {
  struct spirv *const s = &g->s;
  struct set over = {0};
  for (u32 n = first_in(at, from); n != GC_NONE && n < to && !g->failed; n = first_in(at, n)) {
    const struct gc_loop *const l = loop_at(g, n, inside);
    // Those of all that are there who go on here.
    struct set here = {0};
    const u32 last = l != NULL ? l->to : n;
    const u32 first = l != NULL ? l->from : n;
    u32 many = 0;
    for (u32 k = n; k != GC_NONE && k <= last; k = first_in(at, k + 1)) {
      put_in(&here, k);
      take_out(at, k);
      many++;
    }
    struct set rest = *at;
    put_all(&rest, &over);
    bool comes_out;
    if (is_empty(&rest)) {
      if (l != NULL) comes_out = loop(g, l, &here);
      else {
        comes_out = block(g, n);
        struct gc_way ways[3];
        const u32 ways_n = ways_of(g, n, ways);
        here = (struct set){0};
        for (u32 k = 0; k < ways_n; k++) put_in(&here, ways[k].to);
      }
      if (!comes_out) return false;
    } else {
      const u32 where = spv_load(s, T(U32_), g->to);
      const u32 yes = many == 1 ? spv_compare(s, OpIEqual, where, N(n))
                                : spv_both(s, spv_compare(s, OpUGreaterThanEqual, where, N(first)), spv_compare(s, OpULessThanEqual, where, N(last)));
      // As far as the next place somebody else goes on at, or to where a loop begins that that's in.
      u32 end = first_in(at, last + 1);
      if (end == GC_NONE || end > to) end = to;
      if (end < to) {
        const struct gc_loop *const m = loop_at(g, end, inside);
        if (m != NULL && m->from > last && m->from < end) end = m->from;
      }
      const u32 merge = spv_if(s, yes);
      if (within(g, first, end, &here, inside)) spv_goto(s, merge);
      else here = (struct set){0};
      spv_at(s, merge);
    }
    put_all(at, &here);
    // (Jumps back are the loop's that this is in.)
    for (u32 k = first_in(at, 0); k != GC_NONE && k <= last; k = first_in(at, k + 1)) {
      put_in(&over, k);
      take_out(at, k);
    }
    n = last + 1;
  }
  put_all(at, &over);
  if (!is_empty(at)) return true;
  // (All that was here has gone some other way; the module doesn't know that.)
  spv_goto(s, g->leaving);
  return false;
}

// ----------------------------------------------------------- begin and end

static const u8 PUSH[] = {offsetof(struct gpu_push, table),    offsetof(struct gpu_push, regions),   offsetof(struct gpu_push, threads),
                          offsetof(struct gpu_push, first),    offsetof(struct gpu_push, budget),    offsetof(struct gpu_push, starts),
                          offsetof(struct gpu_push, given[0]), offsetof(struct gpu_push, given[1]),  offsetof(struct gpu_push, given[2]),
                          offsetof(struct gpu_push, given[3]), offsetof(struct gpu_push, hows),      offsetof(struct gpu_push, lefts),
                          offsetof(struct gpu_push, registers), offsetof(struct gpu_push, slm),      offsetof(struct gpu_push, surfaces),
                          offsetof(struct gpu_push, bindless), offsetof(struct gpu_push, binding_table), offsetof(struct gpu_push, general),
                          offsetof(struct gpu_push, instructions), offsetof(struct gpu_push, bound)};
static void make_push(struct gc *g) {
  struct spirv *const s = &g->s;
  u32 types[COUNT(PUSH)], offsets[COUNT(PUSH)];
  for (u32 k = 0; k < COUNT(PUSH); k++) {
    offsets[k] = PUSH[k];
    types[k] = T(k >= 1 && k <= 4 ? U32_ : U64_);
  }
  g->push = spv_global(s, InPushConstant, spv_struct(s, types, offsets, COUNT(PUSH)));
}
u32 gc_push(struct gc *g, u32 offset, enum spv_type type) {
  struct spirv *const s = &g->s;
  u32 k = 0;
  while (PUSH[k] != offset) k++;
  const u32 pointer = spv_pointer(s, InPushConstant, T(type));
  return spv_load(s, T(type), MAKE(s, OpAccessChain, pointer, g->push, N(k)));
}
static u32 beyond(struct gc *g, u32 address, u32 by, u32 each) {
  // address + by * each.
  struct spirv *const s = &g->s;
  const u32 bytes = MAKE(s, OpIMul, T(U64_), MAKE(s, OpUConvert, T(U64_), by), spv_u64(s, each));
  return MAKE(s, OpIAdd, T(U64_), address, bytes);
}
static u32 further(struct gc *g, u32 address, u32 bytes) {
  struct spirv *const s = &g->s;
  return bytes == 0 ? address : MAKE(s, OpIAdd, T(U64_), address, spv_u64(s, bytes));
}

/** Whether some of a word is wanted. */
static bool wants(const u8 *live, u32 at) { return live[at] | live[at + 1] | live[at + 2] | live[at + 3]; }
/** A register from memory, as far as it's wanted. */
static void fetch(struct gc *g, const u8 *live, u32 r, u32 from) {
  struct spirv *const s = &g->s;
  for (u32 q = 0; q < 4; q++) {
    u32 four = 0;
    for (u32 w = 0; w < 4; w++) {
      const u32 at = r * 64 + q * 16 + w * 4;
      if (!wants(live, at)) continue;
      if (four == 0) four = spv_peek(s, T(V4_), further(g, from, q * 16), 16);
      gc_set(g, at / 4, MAKE(s, OpCompositeExtract, T(U32_), four, w), 0);
    }
  }
}
/** How many registers come back. */
static u32 kept_of(const struct gc *g) {
  u32 many = 0;
  for (u32 n = 0; n < 4; n++) many += (u32)__builtin_popcountll(g->kept[n]);
  return many;
}
/** Registers that may be read before they're written: those that are given, and 0 for others. */
static void start(struct gc *g) {
  struct spirv *const s = &g->s;
  const u8 *const live = g->blocks[0].live;
  bool done[GRFS] = {0};
  for (u32 n = 0; n < GPU_GIVEN; n++) {
    const struct gpu_given *const v = &g->a->given[n];
    if (v->count == 0) continue;
    const u32 which = v->per == GPU_THREAD ? g->known_thread : v->per == GPU_PLACE ? g->place : N(0);
    const u32 from = beyond(g, gc_push(g, offsetof(struct gpu_push, given) + 8 * n, U64_), which, 64 * v->count);
    for (u32 r = v->first; r < v->first + v->count && r < g->a->grfs; r++) {
      done[r] = true;
      fetch(g, live, r, further(g, from, (r - v->first) * 64));
    }
  }
  for (u32 at = 0; at < ARF0 + FLAGS; at += 4)
    if ((at >= ARF0 || !done[at / 64]) && wants(live, at)) gc_set(g, at / 4, N(0), 0);
}
/** Goes on with a thread that stopped: all that leave() told of it. */
static void go_on(struct gc *g) {
  struct spirv *const s = &g->s;
  static _Thread_local u8 live[GC_BYTES];
  const struct gc_block *const b = &g->blocks[g->from];
  gc_wanted(g, b, 0, live);
  const u32 left = beyond(g, gc_push(g, offsetof(struct gpu_push, lefts), U64_), g->known_thread, sizeof(struct gpu_left));
  const u32 registers = beyond(g, gc_push(g, offsetof(struct gpu_push, registers), U64_), g->known_thread, 64 * kept_of(g));
  u32 k = 0;
  // (An invocation that's a lane finds them by itself: gpu_code_lane.c.)
  for (u32 r = 0; r < g->a->grfs && !g->lane; r++) {
    if (g->kept[r / 64] >> (r % 64) & 1) fetch(g, live, r, further(g, registers, 64 * k++));
    else
      for (u32 w = 0; w < 16; w++)
        if (wants(live, r * 64 + w * 4)) gc_set(g, r * 16 + w, N(0), 0);
  }
  for (u32 n = 0; n < 12; n += 4) {
    const u32 four = spv_peek(s, T(V4_), further(g, left, offsetof(struct gpu_left, flags) + 4 * n), 8);
    for (u32 w = 0; w < 4; w++) gc_set(g, (ARF0 + (n == 0 ? FLAGS : ADDRESS)) / 4 + (n == 0 ? 0 : n - 4) + w, MAKE(s, OpCompositeExtract, T(U32_), four, w), 0);
  }
  if (g->a->barriers) spv_store(s, g->sent, spv_shr(s, spv_peek(s, T(U32_), further(g, left, offsetof(struct gpu_left, barriers)), 4), N(16)));
  // Each lane to where it is.
  if (gc_nobody_waits(g, b)) return;
  const u32 out = spv_peek(s, T(U32_), further(g, left, offsetof(struct gpu_left, left)), 4);
  u32 active = N(0), four = 0, *const who = calloc(2 * g->blocks_n, sizeof *who);
  if (who == NULL) bug("no memory for a shader");
  for (u32 n = 0; n < g->a->lanes; n++) {
    if (n % 4 == 0) four = spv_peek(s, T(V4_), further(g, left, offsetof(struct gpu_left, at) + 4 * n), 8);
    const u32 at = MAKE(s, OpCompositeExtract, T(U32_), four, n % 4), bit = N(BIT(n));
    active = spv_or(s, active, spv_select(s, T(U32_), spv_compare(s, OpIEqual, at, N(b->ip)), bit, N(0)));
    for (u32 w = 0; w < 2 * g->blocks_n; w++) {
      if (!gc_waits(b, w) || g->wait[w] == 0) continue;
      const u32 there = spv_compare(s, OpIEqual, at, N(g->blocks[w % g->blocks_n].ip));
      who[w] = spv_or(s, who[w] == 0 ? N(0) : who[w], spv_select(s, T(U32_), there, bit, N(0)));
    }
  }
  const u32 lanes = spv_load(s, T(U32_), g->lanes);
  for (u32 w = 0; w < 2 * g->blocks_n; w++)
    if (who[w] != 0) spv_store(s, g->wait[w], spv_and(s, spv_and(s, who[w], lanes), w >= g->blocks_n ? out : spv_not(s, out)));
  spv_store(s, g->active, spv_and(s, spv_and(s, active, lanes), spv_not(s, out)));
  free(who);
}
/** Where a thread's registers go when it stops. */
u32 gc_registers(struct gc *g) { return beyond(g, gc_push(g, offsetof(struct gpu_push, registers), U64_), g->thread, 64 * kept_of(g)); }
static u32 four_of(struct gc *g, const u32 *v) {
  struct spirv *const s = &g->s;
  return MAKE(s, OpCompositeConstruct, T(V4_), v[0], v[1], v[2], v[3]);
}
/** What the CPU goes on with, of one that stopped. */
static void leave(struct gc *g) {
  struct spirv *const s = &g->s;
  const u32 U = T(U32_), to = beyond(g, gc_push(g, offsetof(struct gpu_push, lefts), U64_), g->thread, sizeof(struct gpu_left));
  const u32 ip = spv_load(s, U, g->ip);
  u32 at[LANES], left = N(0);
  for (u32 n = 0; n < LANES; n++) at[n] = ip;
  for (u32 w = 0; w < 2 * g->blocks_n; w++) {
    if (g->wait[w] == 0) continue;
    const u32 who = waiting_at(g, w), there = N(g->blocks[w % g->blocks_n].ip);
    if (w >= g->blocks_n) left = spv_or(s, left, who);
    for (u32 n = 0; n < g->a->lanes; n++) at[n] = spv_select(s, U, spv_compare(s, OpINotEqual, spv_and(s, who, N(BIT(n))), N(0)), there, at[n]);
  }
  const u32 address = MAKE(s, OpBitcast, T(V2_), spv_load(s, T(U64_), g->address));
  const u32 none = N(0), first[4] = {ip, spv_load(s, U, g->why), MAKE(s, OpCompositeExtract, U, address, 0), MAKE(s, OpCompositeExtract, U, address, 1)};
  const u32 second[4] = {spv_load(s, U, g->more), none, left, spv_shl(s, spv_load(s, U, g->sent), N(16))};
  spv_poke(s, T(V4_), to, four_of(g, first), 8);
  spv_poke(s, T(V4_), further(g, to, 16), four_of(g, second), 8);
  for (u32 n = 0; n < g->a->lanes; n += 4) spv_poke(s, T(V4_), further(g, to, offsetof(struct gpu_left, at) + n * 4), four_of(g, at + n), 8);
  u32 v[12];
  for (u32 n = 0; n < 4; n++) v[n] = spv_load(s, U, gc_word_of(g, (ARF0 + FLAGS) / 4 + n));
  for (u32 n = 0; n < 8; n++) v[4 + n] = spv_load(s, U, gc_word_of(g, (ARF0 + ADDRESS) / 4 + n));
  for (u32 n = 0; n < 3; n++) spv_poke(s, T(V4_), further(g, to, offsetof(struct gpu_left, flags) + n * 16), four_of(g, v + 4 * n), 8);

  // (cr0, as the program may have changed it.)
  spv_poke(s, U, further(g, to, offsetof(struct gpu_left, unused)), spv_load(s, U, g->cr0_left), 4);

  if (g->lane) return;
  const u32 registers = gc_registers(g);
  u32 k = 0;
  for (u32 r = 0; r < g->a->grfs; r++) {
    if (!(g->kept[r / 64] >> (r % 64) & 1)) continue;
    for (u32 q = 0; q < 4; q++) {
      u32 w[4];
      bool any = false;
      // (Words the code has nothing to do with are given back as they were given: as nobody asks for them they may be anything.)
      for (u32 n = 0; n < 4; n++) {
        const u32 word = r * 16 + q * 4 + n;
        any |= g->word[word] != 0;
        w[n] = g->word[word] != 0 ? gc_get(g, word) : N(0);
      }
      if (any) spv_poke(s, T(V4_), further(g, registers, k * 64 + q * 16), four_of(g, w), 16);
    }
    k++;
  }
}

/** The program, from where the thread is until it ends, stops or waits: g->how says which. */
static void once(struct gc *g) {
  struct spirv *const s = &g->s;
  // (A loop that's done once: whoever stops leaves it.)
  const u32 header = spv_label(s), body = spv_label(s), more = spv_label(s), merge = spv_label(s);
  spv_goto(s, header);
  spv_at(s, header);
  DO(s, OpLoopMerge, merge, more, 0);
  spv_goto(s, body);
  spv_at(s, body);
  g->leaving = merge;
  struct set at = {0};
  put_in(&at, g->from);
  for (u32 n = 0; n < g->blocks_n; n++) {
    const struct gc_block *const b = &g->blocks[n];
    // (And behind each barrier.)
    if (b->reached && b->done > 0 && gc_is_bar(&g->steps[b->first + b->done - 1])) put_in(&at, b->next);
  }
  if (within(g, 0, g->blocks_n, &at, GC_NONE)) {
    gc_fail(g, "its blocks don't come to an end");
    spv_goto(s, merge);
  }
  spv_at(s, more);
  spv_goto(s, header);
  spv_at(s, merge);
}
/** All of a group come to it, and what they wrote is seen. (Workgroup, twice; AcquireRelease, of buffers and shared memory.) */
static void together(struct gc *g) {
  struct spirv *const s = &g->s;
  DO(s, OpControlBarrier, N(2), N(2), N(8 | 0x40 | 0x100));
}
/**
 * All of a group's threads run until each ends, stops or waits, say so in shared memory, and come together. If all wait they go on, else
 * that's how they leave it: so nobody's waited for who doesn't come. What each says is in one of two rows, by turns, as the others may
 * still be reading the last.
 */
static void rounds(struct gc *g) {
  struct spirv *const s = &g->s;
  const u32 U = T(U32_), group = g->a->group, runs = spv_compare(s, OpINotEqual, spv_load(s, U, g->lanes), N(0));
  if (group == 0 || (!g->a->barriers && g->a->slm == 0)) {
    const u32 mine = spv_if(s, runs);
    once(g);
    spv_fi(s, mine);
    return;
  }
  const u32 hows = spv_global(s, InWorkgroup, spv_array(s, U, 2 * group, 0)), pointer = spv_pointer(s, InWorkgroup, U), turn = spv_local_of(s, U, N(0));
  const u32 all = spv_local(s, U), some = spv_local(s, U);
  if (g->a->slm >= 4) {
    // It's 0 at first, or as the group left it: what whoever ran there before had in it is nobody's business. Each thread sees to a part.
    const u32 was = beyond(g, gc_push(g, offsetof(struct gpu_push, slm), U64_), g->group, g->a->slm), words = g->a->slm / 4;
    const struct spv_for f = spv_for(s, N((words + g->m->invocations - 1) / g->m->invocations));
    const u32 word = spv_add(s, spv_mul(s, f.n, N(g->m->invocations)), g->nth), one = spv_if(s, spv_compare(s, OpULessThan, word, N(words)));
    spv_store(s, gc_shared(g, word), g->a->from == 0 ? N(0) : spv_peek(s, U, beyond(g, was, word, 4), 4));
    spv_fi(s, one);
    spv_rof(s, &f);
    together(g);
  }
  const u32 header = spv_label(s), body = spv_label(s), more = spv_label(s), merge = spv_label(s);
  spv_goto(s, header);
  spv_at(s, header);
  DO(s, OpLoopMerge, merge, more, 0);
  spv_goto(s, body);
  spv_at(s, body);
  const u32 mine = spv_if(s, runs);
  once(g);
  spv_fi(s, mine);
  const u32 row = spv_mul(s, spv_load(s, U, turn), N(group));
  // (Whoever has no lanes is through; whoever doesn't wait doesn't wait.)
  const u32 how = spv_select(s, U, runs, spv_load(s, U, g->how), N(GPU_ENDED));
  spv_store(s, MAKE(s, OpAccessChain, pointer, hows, spv_add(s, row, g->place)), how);
  together(g);
  spv_store(s, all, N(1));
  spv_store(s, some, N(0));
  const struct spv_for f = spv_for(s, N(group));
  const u32 his = spv_load(s, U, MAKE(s, OpAccessChain, pointer, hows, spv_add(s, row, f.n)));
  spv_store(s, all, spv_select(s, U, spv_compare(s, OpIEqual, his, N(GPU_WAITS)), spv_load(s, U, all), N(0)));
  spv_store(s, some, spv_select(s, U, spv_compare(s, OpIEqual, his, N(GPU_ENDED)), spv_load(s, U, some), N(1)));
  spv_rof(s, &f);
  spv_store(s, turn, spv_sub(s, N(1), spv_load(s, U, turn)));
  const u32 on = spv_label(s);
  DO(s, OpBranchConditional, spv_compare(s, OpINotEqual, spv_load(s, U, all), N(0)), on, merge);
  spv_at(s, on);
  // All sent their message, or they'd have stopped before.
  spv_store(s, g->sent, N(0));
  spv_store(s, g->how, N(GPU_LOST));
  spv_goto(s, more);
  spv_at(s, more);
  spv_goto(s, header);
  spv_at(s, merge);
  if (g->a->slm < 4) return;
  // Shared memory is told, if somebody has something left to do. (All are through with it.)
  const u32 first = spv_compare(s, OpIEqual, g->nth, N(0));
  const u32 tells = spv_if(s, spv_both(s, first, spv_compare(s, OpINotEqual, spv_load(s, U, some), N(0))));
  const u32 to = beyond(g, gc_push(g, offsetof(struct gpu_push, slm), U64_), g->group, g->a->slm);
  const struct spv_for w = spv_for(s, N(g->a->slm / 4));
  spv_poke(s, U, beyond(g, to, w.n, 4), spv_load(s, U, gc_shared(g, w.n)), 4);
  spv_rof(s, &w);
  spv_fi(s, tells);
}

static void float_modes(struct gc *g, u32 main) {
  struct spirv *const s = &g->s;
  const struct gpu_can *const can = g->a->can;
  const bool zero = (g->cr0 >> CR_ROUND & 3) == 3, keep = g->cr0 & CR_KEEP_F, keep_twice = g->cr0 & CR_KEEP_DF;
  const bool doubles = s->types[F64_] != 0, halves = s->types[F16_] != 0;
  const struct {
    bool wanted;
    u32 capability, mode, bits;
  } all[] = {
      {can->exact32, CanSignedZeroInfNanPreserve, ModeSignedZeroInfNanPreserve, 32},
      {can->exact16 && halves, CanSignedZeroInfNanPreserve, ModeSignedZeroInfNanPreserve, 16},
      {can->exact64 && doubles, CanSignedZeroInfNanPreserve, ModeSignedZeroInfNanPreserve, 64},
      {zero ? can->to_zero32 : false, CanRoundingModeRTZ, ModeRoundingModeRTZ, 32},
      {zero ? can->to_zero16 && halves : false, CanRoundingModeRTZ, ModeRoundingModeRTZ, 16},
      {zero ? can->to_zero64 && doubles : false, CanRoundingModeRTZ, ModeRoundingModeRTZ, 64},
      {!zero && can->to_even32, CanRoundingModeRTE, ModeRoundingModeRTE, 32},
      {!zero && can->to_even16 && halves, CanRoundingModeRTE, ModeRoundingModeRTE, 16},
      {!zero && can->to_even64 && doubles, CanRoundingModeRTE, ModeRoundingModeRTE, 64},
      {keep && can->keeps32, CanDenormPreserve, ModeDenormPreserve, 32},
      {!keep && can->flushes32, CanDenormFlushToZero, ModeDenormFlushToZero, 32},
      {can->keeps16 && halves, CanDenormPreserve, ModeDenormPreserve, 16},
      {keep_twice && can->keeps64 && doubles, CanDenormPreserve, ModeDenormPreserve, 64},
      {!keep_twice && can->flushes64 && doubles, CanDenormFlushToZero, ModeDenormFlushToZero, 64},
  };
  for (u32 n = 0; n < COUNT(all); n++) {
    if (!all[n].wanted) continue;
    spv_capability(s, all[n].capability);
    PUT(s, MODES, OpExecutionMode, main, all[n].mode, all[n].bits);
  }
}

/** Which invocation this is, and what's found by that. */
static void find_place(struct gc *g) {
  struct spirv *const s = &g->s;
  struct gpu_made *const m = g->m;
  const u32 U = T(U32_), lanes = g->a->lanes, group = spv_builtin(s, WorkgroupId, T(V3_)), index = spv_builtin(s, LocalInvocationIndex, U);
  u32 lane = 0;
  // (Threads of no group are put into some: so many that there's something to do at once, and few enough for any device.)
  m->of_thread = g->lane ? lanes : 1;
  m->subgroup = g->lane ? lanes : 0;
  const u32 threads = g->a->group != 0 ? g->a->group : g->lane ? 8 : 32;
  m->invocations = threads * m->of_thread;
  spv_at_start(s);
  if (g->lane) {
    // (Nobody says that subgroups' invocations follow each other.)
    g->place = spv_load(s, U, spv_builtin(s, SubgroupId, U));
    lane = spv_load(s, U, spv_builtin(s, SubgroupLocalInvocationId, U));
    g->nth = spv_add(s, spv_mul(s, g->place, N(lanes)), lane);
  } else g->nth = g->place = spv_load(s, U, index);
  g->group = spv_add(s, MAKE(s, OpCompositeExtract, U, spv_load(s, T(V3_), group), 0), gc_push(g, offsetof(struct gpu_push, first), U32_));
  g->thread = spv_add(s, spv_mul(s, g->group, N(threads)), g->place);
  // (There's one thread at least; nobody knows but we.)
  const u32 many = gc_push(g, offsetof(struct gpu_push, threads), U32_);
  g->known_thread = spv_glsl2(s, U, GlUMin, g->thread, spv_sub(s, many, N(1)));
  if (g->a->can->cpu) {
    const u32 even = MAKE(s, OpUConvert, U, gc_push(g, offsetof(struct gpu_push, registers), U64_));
    g->apart = MAKE(s, OpUConvert, T(U64_), spv_mul(s, spv_and(s, even, N(1)), g->nth));
  }
  if (g->lane) {
    gl_begin(g, lane);
    const u32 thread = g->known_thread;
    if (g->a->from != 0) gl_given(g, 0, beyond(g, gc_push(g, offsetof(struct gpu_push, registers), U64_), thread, 64 * kept_of(g)));
    for (u32 n = 0; n < GPU_GIVEN && g->a->from == 0; n++) {
      const struct gpu_given *const v = &g->a->given[n];
      if (v->count == 0) continue;
      const u32 which = v->per == GPU_THREAD ? thread : v->per == GPU_PLACE ? g->place : N(0);
      gl_given(g, n, beyond(g, gc_push(g, offsetof(struct gpu_push, given) + 8 * n, U64_), which, 64 * v->count));
    }
  }
  s->ones = spv_sub(s, N(0), spv_glsl2(s, U, GlUMin, many, N(1)));
  spv_at_start(s);
}
/** One form of it: an invocation is a lane, or a thread. */
static bool make_form(const struct gpu_ask *a, struct gpu_made *m, bool keep_all, bool lanes) {
  struct gc *const g = calloc(1, sizeof *g);
  if (g == NULL) bug("no memory for a shader");
  memset(m, 0, sizeof *m);
  g->a = a;
  g->m = m;
  g->keep_all = keep_all;
  g->who = calloc(1, sizeof *g->who);
  if (g->who == NULL) bug("no memory for a shader");
  g->who->grfs = a->grfs;
  struct spirv *const s = &g->s;
  spv_new(s);
  make_push(g);
  const u32 U = T(U32_), nothing = T(VOID_);
  const u32 kind = ONCE(s, OpTypeFunction, 0, nothing), main = spv_label(s);
  DO(s, OpFunction, nothing, main, 0, kind);
  spv_at(s, spv_label(s));
  g->active = spv_local(s, U);
  g->lanes = spv_local_of(s, U, N(0));
  g->to = spv_local(s, U);
  g->how = spv_local_of(s, U, N(GPU_LOST));
  g->ip = spv_local(s, U);
  g->why = spv_local(s, U);
  g->cr0_left = spv_local(s, U);
  g->address = spv_local_of(s, T(U64_), spv_u64(s, 0));
  g->more = spv_local_of(s, U, N(0));
  g->budget = spv_local(s, U);
  g->sent = spv_local_of(s, U, N(0));
  g->dispatch = spv_local(s, U);
  g->vector = spv_local(s, U);
  g->number = spv_local(s, U);
  g->textured = lanes;
  bool good = gc_read(g);
  if (good) {
    g->lane = lanes;
    if (lanes) gl_new(g);
    g->wait = calloc(2 * g->blocks_n, sizeof *g->wait);
    if (g->wait == NULL) bug("no memory for a shader");
    for (u32 n = 0; n < g->blocks_n; n++) {
      struct gc_way ways[3];
      const u32 many = gc_ways(g, &g->blocks[n], ways);
      for (u32 k = 0; k < many; k++)
        for (u32 w = 0; w < ways[k].many; w++) {
          const u32 at = ways[k].at[w];
          if (g->wait[at] == 0) g->wait[at] = spv_local_of(s, U, N(0));
          // (And then behind the loop.)
          const u32 behind = at >= g->blocks_n ? g->blocks[at - g->blocks_n].next : GC_NONE;
          if (behind != GC_NONE && g->wait[behind] == 0) g->wait[behind] = spv_local_of(s, U, N(0));
        }
    }
    find_reached(g);
    find_loops(g);
    find_place(g);
    if (lanes) gl_homes(g);
    good = !g->failed;
  }
  if (good) {
    // Whoever isn't there has no lanes, and counts as through: others may wait for it.
    const u32 there = spv_if(s, spv_compare(s, OpULessThan, g->thread, gc_push(g, offsetof(struct gpu_push, threads), U32_)));
    const u32 begins = spv_peek(s, T(V4_), beyond(g, gc_push(g, offsetof(struct gpu_push, starts), U64_), g->known_thread, sizeof(struct gpu_start)), 4);
    u32 mine = MAKE(s, OpCompositeExtract, U, begins, 0);
    if (a->from != 0) {
      // Only those who stopped right there.
      const u32 was = spv_peek(s, U, beyond(g, gc_push(g, offsetof(struct gpu_push, hows), U64_), g->known_thread, 4), 4);
      const u32 ip = spv_peek(s, U, beyond(g, gc_push(g, offsetof(struct gpu_push, lefts), U64_), g->known_thread, sizeof(struct gpu_left)), 4);
      mine = spv_select(s, U, spv_both(s, spv_compare(s, OpIEqual, was, N(GPU_STOPPED)), spv_compare(s, OpIEqual, ip, N(a->from))), mine, N(0));
    }
    spv_store(s, g->lanes, mine);
    const u32 any = spv_if(s, spv_compare(s, OpINotEqual, mine, N(0)));
    spv_store(s, g->active, mine);
    // (sr0's masks are those lanes, if nobody says.)
    const u32 dispatch = MAKE(s, OpCompositeExtract, U, begins, 1), vector = MAKE(s, OpCompositeExtract, U, begins, 2);
    spv_store(s, g->dispatch, spv_select(s, U, spv_compare(s, OpIEqual, dispatch, N(0)), mine, dispatch));
    spv_store(s, g->vector, spv_select(s, U, spv_compare(s, OpIEqual, vector, N(0)), mine, vector));
    spv_store(s, g->number, MAKE(s, OpCompositeExtract, U, begins, 3));
    spv_store(s, g->budget, gc_push(g, offsetof(struct gpu_push, budget), U32_));
    gc_buffers(g);
    if (a->from != 0) go_on(g);
    else if (!lanes) start(g);
    if (lanes) gl_enter(g);
    spv_fi(s, any);
    spv_fi(s, there);
    spv_store(s, g->to, N(g->from));
    rounds(g);

    const u32 is_one = spv_if(s, spv_compare(s, OpINotEqual, spv_load(s, U, g->lanes), N(0)));
    const u32 how = spv_load(s, U, g->how);
    // Registers of those who wait at a barrier, by where that is: until now it wasn't known whether they go on.
    for (u32 n = 0; n < g->blocks_n && lanes; n++) {
      if (!gl_recall(g, n)) continue;
      const struct gc_block *const b = &g->blocks[n];
      const u32 here = spv_compare(s, OpIEqual, spv_load(s, U, g->ip), N(g->steps[b->first + b->done - 1].ip));
      const u32 waits = spv_if(s, spv_both(s, spv_compare(s, OpIEqual, how, N(GPU_WAITS)), here));
      static _Thread_local u8 live[GC_BYTES];
      gc_wanted(g, b, b->done - 1, live);
      gl_leave(g, live);
      spv_fi(s, waits);
    }
    // One lane tells of the thread.
    const u32 one = lanes ? spv_if(s, gl_first(g)) : 0;
    const u32 stopped = spv_if(s, spv_compare(s, OpUGreaterThanEqual, how, N(GPU_STOPPED)));
    leave(g);
    spv_fi(s, stopped);
    const u32 told = spv_select(s, U, spv_compare(s, OpIEqual, how, N(ANEW)), N(GPU_LOST), how);
    spv_poke(s, U, beyond(g, gc_push(g, offsetof(struct gpu_push, hows), U64_), g->thread, 4), told, 4);
    if (one != 0) spv_fi(s, one);
    spv_fi(s, is_one);
    spv_put(s, BODY, OpReturn, NULL, 0);
    spv_put(s, BODY, OpFunctionEnd, NULL, 0);
    PUT(s, MODES, OpExecutionMode, main, ModeLocalSize, m->invocations, 1, 1);
    float_modes(g, main);
    memcpy(m->kept, g->kept, sizeof m->kept);
    m->samples = g->textured;
    if (!g->failed) m->words = spv_whole(s, main, &m->count);
  }
  good = !g->failed;
  if (g->lane) gl_free(g);
  gc_forget(g);
  free(g->wait);
  free(g->loops);
  free(g->who);
  spv_free(s);
  free(g);
  return good;
}
bool gc_make(const struct gpu_ask *a, struct gpu_made *m, u32 how) {
  if (!(how & GC_THREADS) && gl_can(a) && make_form(a, m, how & GC_KEEP_ALL, true)) return true;
  if (how & GC_LANES) return false;
  return make_form(a, m, how & GC_KEEP_ALL, false);
}
/** GPU_THREADS=1: an invocation is always a thread, to see whether something's wrong with the other form. */
bool gpu_code(const struct gpu_ask *a, struct gpu_made *m) { return gc_make(a, m, getenv("GPU_THREADS") != NULL ? GC_THREADS : 0); }

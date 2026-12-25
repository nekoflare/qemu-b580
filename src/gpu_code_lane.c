// An invocation for each lane: a thread is a subgroup, whose invocations go
// through the code together, those whose lanes don't run, too. So whatever all
// lanes have to know (which of them run, where the thread goes on) each works
// out for itself, and comes to the same; and nobody's missing when lanes ask
// each other.
//
// Most of a program's registers are vectors, of which a lane has only its own
// part: a register of sixteen floats is one float for each invocation. Others
// have something that's for all lanes: each has all of it. Which it is, is
// known for each word of the registers at each place of the program (struct
// gc_home): the instruction that wrote it last says. Whoever reads it another
// way asks the lane that has it. Where ways through the program meet, a word
// has to be in the same place on both: it's taken there at the end of a block.
//
// An instruction is done by each lane for itself (OWN), or all of its lanes
// are done by everybody (ALL), as gpu_code_alu.c does it otherwise: scalars,
// and what writes registers in ways that don't fit the above.
#include "gpu_code.h"
#include <stdlib.h>
#include <string.h>

#define T(name) spv_type(s, name)
#define N(v) spv_u32(s, v)
enum { VARIABLES = 1 << 14, KNOWN = 1024 };

struct gc_lane {
  /** Where words are now. */
  struct gc_home now[GC_HOMES];
  /** Each lane's part of a block of registers: a variable for each 4 bytes of it, by the block's stride, where it begins, and which 4 bytes. */
  struct {
    u32 key, id;
  } variables[VARIABLES];
  /** Of each half of a flag register: this lane's bit, a bool. */
  u32 flags[8];
  /** The invocation's number, and whether it's in some lanes, by the mask. */
  u32 lane, first;
  struct {
    u32 mask, id;
  } in[KNOWN];
  u32 in_n;
  struct {
    i32 v[LANES];
    u32 id;
  } numbers[KNOWN];
  u32 numbers_n;
  /** What registers were at first, by which bytes lanes want. */
  struct {
    i32 at[LANES];
    u32 id;
  } begun[KNOWN];
  u32 begun_n, given[GPU_GIVEN], starting;
  /** Whether this lane runs, as long as the block lasts and nobody jumps: 0: not worked out yet. */
  u32 runs;
};

bool gl_can(const struct gpu_ask *a) {
  const struct gpu_can *const c = a->can;
  const u32 lanes = a->lanes, group = a->group == 0 ? 8 : a->group;
  return (lanes == 8 || lanes == 16 || lanes == 32) && c->subgroup_least <= lanes && c->subgroup_most >= lanes && group * lanes <= c->invocations;
}
void gl_new(struct gc *g) {
  g->l = calloc(1, sizeof *g->l);
  if (g->l == NULL) bug("no memory for a shader");
  struct spirv *const s = &g->s;
  spv_capability(s, CanSubgroups);
  spv_capability(s, CanSubgroupVote);
  spv_capability(s, CanSubgroupBallot);
  spv_capability(s, CanSubgroupShuffle);
}
void gl_free(struct gc *g) {
  for (u32 n = 0; n < g->blocks_n; n++) {
    free(g->blocks[n].homes);
    free(g->blocks[n].waiting);
  }
  free(g->l);
  g->l = NULL;
}
static u32 every(const struct gc *g) { return g->a->lanes == 32 ? ONES : BIT(g->a->lanes) - 1; }

// -------------------------------------------------- what depends on the lane

/** What's worked out from here on is where the program begins, so that it's known everywhere; one within another. */
static void at_the_start(struct gc *g) {
  if (g->l->starting++ == 0) spv_at_start(&g->s);
}
static void and_back(struct gc *g) {
  if (--g->l->starting == 0) spv_at_start(&g->s);
}

u32 gl_lane(struct gc *g) { return g->l->lane; }
u32 gl_first(struct gc *g) { return g->l->first; }
void gl_begin(struct gc *g, u32 lane) {
  struct spirv *const s = &g->s;
  g->l->lane = lane;
  g->l->first = spv_compare(s, OpIEqual, lane, N(0));
}
/** Whether it's one of a mask's lanes. */
static u32 is_in(struct gc *g, u32 mask) {
  struct spirv *const s = &g->s;
  struct gc_lane *const l = g->l;
  mask &= every(g);
  if (mask == every(g)) return spv_bool(s, true);
  if (mask == 0) return spv_bool(s, false);
  for (u32 n = 0; n < l->in_n; n++)
    if (l->in[n].mask == mask) return l->in[n].id;
  at_the_start(g);
  u32 id;
  const u32 one = mask & (mask - 1), low = (u32)__builtin_ctz(mask), run = mask >> low;
  if (one == 0) id = spv_compare(s, OpIEqual, l->lane, N(low));
  else if ((run & (run + 1)) == 0) {
    // Some in a row.
    const u32 many = (u32)__builtin_popcount(run);
    id = spv_compare(s, OpULessThan, spv_sub(s, l->lane, N(low)), N(many));
  } else id = spv_compare(s, OpINotEqual, spv_and(s, spv_shr(s, N(mask), l->lane), N(1)), N(0));
  and_back(g);
  if (l->in_n < KNOWN) {
    l->in[l->in_n].mask = mask;
    l->in[l->in_n++].id = id;
  }
  return id;
}
/** One of `many` values, by some bits of the lane's number, from bit `bit` on. */
static u32 tree(struct gc *g, u32 type, const u32 *v, u32 many, u32 bit) {
  struct spirv *const s = &g->s;
  if (many == 1) return v[0];
  bool same = true;
  for (u32 n = 1; n < many; n++) same &= v[n] == v[0];
  if (same) return v[0];
  u32 half[2][LANES / 2];
  for (u32 n = 0; n < many; n++) half[n & 1][n / 2] = v[n];
  const u32 a = tree(g, type, half[0], many / 2, bit + 1), b = tree(g, type, half[1], many / 2, bit + 1);
  if (a == b) return a;
  u32 mask = 0;
  for (u32 n = 0; n < LANES; n++) mask |= (n >> bit & 1) << n;
  return spv_select(s, type, is_in(g, mask), b, a);
}
u32 gl_by_lane(struct gc *g, const i32 *v) {
  struct spirv *const s = &g->s;
  struct gc_lane *const l = g->l;
  const u32 lanes = g->a->lanes;
  bool same = true;
  for (u32 n = 1; n < lanes; n++) same &= v[n] == v[0];
  if (same) return N((u32)v[0]);
  for (u32 n = 0; n < l->numbers_n; n++)
    if (memcmp(l->numbers[n].v, v, lanes * 4) == 0) return l->numbers[n].id;
  at_the_start(g);
  u32 id = 0;
  // Most are some rows of so many columns: v[0] + lane / width * down + lane % width * across.
  for (u32 width = 1; width <= lanes && id == 0; width *= 2) {
    const i32 across = width > 1 ? v[1] - v[0] : 0, down = width < lanes ? v[width] - v[0] : 0;
    bool good = true;
    for (u32 n = 0; n < lanes; n++) good &= v[n] == v[0] + (i32)(n / width) * down + (i32)(n % width) * across;
    if (!good) continue;
    const u32 row = spv_shr(s, l->lane, N((u32)__builtin_ctz(width))), column = spv_and(s, l->lane, N(width - 1));
    id = spv_add(s, spv_add(s, spv_mul(s, width == lanes ? N(0) : row, N((u32)down)), spv_mul(s, width == 1 ? N(0) : column, N((u32)across))), N((u32)v[0]));
  }
  if (id == 0) {
    u32 all[LANES];
    for (u32 n = 0; n < lanes; n++) all[n] = N((u32)v[n]);
    id = tree(g, T(U32_), all, lanes, 0);
  }
  and_back(g);
  if (l->numbers_n < KNOWN) {
    memcpy(l->numbers[l->numbers_n].v, v, lanes * 4);
    l->numbers[l->numbers_n++].id = id;
  }
  return id;
}
u32 gl_any(struct gc *g, u32 c) {
  struct spirv *const s = &g->s;
  u32 v;
  // (Scope: Subgroup.)
  return spv_known(s, c, &v) ? c : MAKE(s, OpGroupNonUniformAny, T(BOOL_), N(3), c);
}
u32 gl_of_lane(struct gc *g, u32 type, u32 value, u32 lane) {
  struct spirv *const s = &g->s;
  u32 v;
  if (spv_known(s, value, &v)) return value;
  return MAKE(s, spv_known(s, lane, &v) ? OpGroupNonUniformBroadcast : OpGroupNonUniformShuffle, type, N(3), value, lane);
}
/** As a mask: which lanes have it so. */
static u32 ballot(struct gc *g, u32 c) {
  struct spirv *const s = &g->s;
  u32 v;
  if (spv_known(s, c, &v)) return N(v ? every(g) : 0);
  return MAKE(s, OpCompositeExtract, T(U32_), MAKE(s, OpGroupNonUniformBallot, T(V4_), N(3), c), 0);
}
u32 gl_among(struct gc *g, u32 mask) { return is_in(g, mask); }
u32 gl_who(struct gc *g, u32 c) { return spv_glsl1(&g->s, spv_type(&g->s, U32_), GlFindILsb, ballot(g, c)); }
static u32 bit_of(struct gc *g, u32 mask) {
  struct spirv *const s = &g->s;
  return spv_compare(s, OpINotEqual, spv_and(s, spv_shr(s, mask, g->l->lane), N(1)), N(0));
}

// ----------------------------------------------------- registers at the start

/** Where a byte of registers was, as the thread began: which of what's given, or ONES: nowhere, it's 0. */
static u32 given_by(const struct gc *g, i32 at) {
  if (at >= ARF0) return ONES;
  const u32 r = (u32)at / 64;
  if (g->a->from != 0) return g->kept[r / 64] >> (r % 64) & 1 ? 0 : ONES;
  for (u32 n = 0; n < GPU_GIVEN; n++)
    if (g->a->given[n].count != 0 && r >= g->a->given[n].first && r < g->a->given[n].first + (u32)g->a->given[n].count) return n;
  return ONES;
}
/** How far on, in bytes. */
static i32 given_at(const struct gc *g, i32 at, u32 which) {
  if (g->a->from == 0) return at - g->a->given[which].first * 64;
  i32 n = 0;
  for (i32 r = 0; r < at / 64; r++) n += g->kept[r / 64] >> (r % 64) & 1;
  return n * 64 + at % 64;
}
/** The word that each lane's byte is in, of those that begin in a word of their own: at[], multiples of 4 (-1: whatever). All from one run. */
static u32 begun(struct gc *g, const i32 *at, u32 which) {
  struct spirv *const s = &g->s;
  struct gc_lane *const l = g->l;
  const u32 lanes = g->a->lanes;
  i32 want[LANES] = {0}, some = -1;
  bool same = true;
  for (u32 n = 0; n < lanes; n++)
    if (at[n] >= 0) some = at[n];
  for (u32 n = 0; n < lanes; n++) want[n] = at[n] >= 0 ? at[n] : some, same &= want[n] == want[0];
  // (One word for all is looked for with its neighbours: they'll be wanted, too.)
  const i32 word = want[0] / 4 % 4;
  if (same)
    for (u32 n = 0; n < lanes; n++) want[n] = want[0] & ~15;
  want[0] = same ? want[0] | 1 : want[0];
  u32 id = 0;
  for (u32 n = 0; n < l->begun_n && id == 0; n++)
    if (memcmp(l->begun[n].at, want, lanes * 4) == 0) id = l->begun[n].id;
  if (id == 0) {
    if (same) want[0] &= ~1;
    i32 far[LANES];
    for (u32 n = 0; n < lanes; n++) far[n] = given_at(g, want[n], which);
    const u32 by = gl_by_lane(g, far);
    at_the_start(g);
    const u32 place = MAKE(s, OpIAdd, T(U64_), l->given[which], MAKE(s, OpUConvert, T(U64_), by));
    id = spv_peek(s, T(same ? V4_ : U32_), place, same ? 16 : 4);
    and_back(g);
    if (same) want[0] |= 1;
    if (l->begun_n < KNOWN) {
      memcpy(l->begun[l->begun_n].at, want, lanes * 4);
      l->begun[l->begun_n++].id = id;
    }
  }
  return same ? MAKE(s, OpCompositeExtract, T(U32_), id, (u32)word) : id;
}
void gl_given(struct gc *g, u32 which, u32 address) { g->l->given[which] = address; }

// ---------------------------------------------------------- reading registers

static u32 variable(struct gc *g, struct gc_home h, u32 part) {
  struct gc_lane *const l = g->l;
  const u32 key = 1u << 31 | (u32)h.stride << 24 | part << 20 | (u32)(h.base + 1024);
  for (u32 n = key * 0x9e3779b1u >> 18, tries = 0; tries < VARIABLES; n++, tries++) {
    const u32 at = n % VARIABLES;
    if (l->variables[at].key == key) return l->variables[at].id;
    if (l->variables[at].key != 0) continue;
    l->variables[at].key = key;
    return l->variables[at].id = spv_local(&g->s, spv_type(&g->s, U32_));
  }
  gc_fail(g, "too many registers in too many ways");
  return spv_local(&g->s, spv_type(&g->s, U32_));
}
/** Whose part a byte is in. */
static u32 owner(struct gc_home h, i32 at) { return (u32)(at - h.base) / h.stride; }

u32 gl_word(struct gc *g, u32 word) {
  struct spirv *const s = &g->s;
  const u32 U = T(U32_);
  if (word >= (ARF0 + FLAGS) / 4 && word < (ARF0 + FLAGS) / 4 + 4) {
    // Flags: lanes' bits, or all of them.
    const u32 r = word - (ARF0 + FLAGS) / 4, all = spv_load(s, U, gc_word_of(g, word));
    const bool low = g->l->now[GC_WORDS + 2 * r].kind == PARTED, high = g->l->now[GC_WORDS + 2 * r + 1].kind == PARTED;
    if (g->a->lanes == 32) return low ? ballot(g, spv_load(s, T(BOOL_), g->l->flags[2 * r])) : all;
    // (Of eight lanes there are bits next to theirs, which stay where they were.)
    u32 v = spv_and(s, all, N(~((low ? every(g) : 0) | (high ? every(g) << 16 : 0))));
    if (low) v = spv_or(s, v, ballot(g, spv_load(s, T(BOOL_), g->l->flags[2 * r])));
    if (high) v = spv_or(s, v, spv_shl(s, ballot(g, spv_load(s, T(BOOL_), g->l->flags[2 * r + 1])), N(16)));
    return v;
  }
  const struct gc_home h = g->l->now[word];
  const i32 at = (i32)word * 4;
  switch (h.kind) {
  case SHARED: return spv_load(s, U, gc_word_of(g, word));
  case PARTED: {
    if (h.stride >= 4) {
      const u32 part = (u32)(at - h.base) % h.stride / 4;
      return gl_of_lane(g, U, spv_load(s, U, variable(g, h, part)), N(owner(h, at)));
    }
    u32 v = N(0);
    for (i32 b = 0; b < 4; b += h.stride) v = spv_or(s, v, spv_shl(s, gl_of_lane(g, U, spv_load(s, U, variable(g, h, 0)), N(owner(h, at + b))), N(8 * (u32)b)));
    return v;
  }
  case FIRST_: {
    const u32 which = given_by(g, at);
    if (which == ONES) return N(0);
    i32 all[LANES];
    for (u32 n = 0; n < LANES; n++) all[n] = at;
    return begun(g, all, which);
  }
  }
  return N(0);
}
/** Up to 4 bytes of one word, each lane its own. */
static u32 read_within(struct gc *g, const i32 *at, u32 size) {
  struct spirv *const s = &g->s;
  const u32 U = T(U32_), lanes = g->a->lanes;
  u32 left = 0, result = 0;
  for (u32 n = 0; n < lanes; n++) left |= (u32)(at[n] >= 0) << n;
  if (left == 0) return N(0);
  while (left != 0) {
    // Those whose bytes are where the first one's are: in the same kind of place.
    const u32 one = (u32)__builtin_ctz(left);
    const struct gc_home h = g->l->now[at[one] / 4];
    const u32 which = h.kind == FIRST_ ? given_by(g, at[one]) : 0, part = h.kind == PARTED && h.stride >= 4 ? (u32)(at[one] - h.base) % h.stride / 4 : 0;
    u32 mine = 0;
    for (u32 n = one; n < lanes; n++) {
      if (!(left >> n & 1)) continue;
      const struct gc_home o = g->l->now[at[n] / 4];
      if (o.kind != h.kind || (h.kind == PARTED && (o.stride != h.stride || o.base != h.base))) continue;
      if (h.kind == FIRST_ && given_by(g, at[n]) != which) continue;
      if (h.kind == PARTED && h.stride >= 4 && (u32)(at[n] - h.base) % h.stride / 4 != part) continue;
      mine |= BIT(n);
    }
    left &= ~mine;
    if (h.kind == PARTED && h.stride < size) {
      // It's several lanes' parts.
      u32 all = N(0);
      for (u32 k = 0; k < size; k += h.stride) {
        i32 piece[LANES];
        for (u32 n = 0; n < LANES; n++) piece[n] = n < lanes && mine >> n & 1 ? at[n] + (i32)k : -1;
        all = spv_or(s, all, spv_shl(s, read_within(g, piece, h.stride), N(8 * k)));
      }
      result = result == 0 ? all : spv_select(s, U, is_in(g, mine), all, result);
      continue;
    }
    i32 up[LANES], from[LANES], word[LANES];
    bool own = true, one_word = true;
    for (u32 n = 0; n < lanes; n++) {
      const u32 p = mine >> n & 1 ? n : one;
      const u32 in = h.kind == PARTED && h.stride < 4 ? (u32)(at[p] - h.base) % h.stride : (u32)at[p] % 4;
      up[n] = (i32)(8 * in);
      word[n] = at[p] & ~3;
      one_word &= word[n] == word[0];
      from[n] = h.kind == PARTED ? (i32)(mine >> n & 1 ? owner(h, at[n]) : n) : 0;
      own &= from[n] == (i32)n;
    }
    // (Who isn't asked may say anything: what's simplest.)
    for (u32 n = 0; n < lanes && h.kind == PARTED && !own; n++)
      if (!(mine >> n & 1)) from[n] = from[one];
    u32 v;
    if (h.kind == PARTED) {
      v = spv_load(s, U, variable(g, h, part));
      if (!own) v = gl_of_lane(g, U, v, gl_by_lane(g, from));
    } else if (h.kind == FIRST_) v = which == ONES ? N(0) : begun(g, word, which);
    else if (h.kind == SHARED) {
      u32 all[LANES];
      if (one_word) v = gl_word(g, (u32)word[one] / 4);
      else {
        for (u32 n = 0; n < lanes; n++) {
          all[n] = 0;
          for (u32 k = 0; k < n && all[n] == 0; k++)
            if (word[k] == word[n]) all[n] = all[k];
          if (all[n] == 0) all[n] = gl_word(g, (u32)word[n] / 4);
        }
        v = tree(g, U, all, lanes, 0);
      }
    } else v = N(0);
    v = spv_shr(s, v, gl_by_lane(g, up));
    if (size < 4 && !(h.kind == PARTED && h.stride == size)) v = spv_and(s, v, N(BIT(8 * size) - 1));
    result = result == 0 ? v : spv_select(s, U, is_in(g, mine), v, result);
  }
  return result;
}
u32 gl_read(struct gc *g, const i32 *at, u32 size) {
  struct spirv *const s = &g->s;
  if (size < 8) return read_within(g, at, size);
  i32 upper[LANES];
  for (u32 n = 0; n < LANES; n++) upper[n] = at[n] < 0 ? -1 : at[n] + 4;
  const u32 a = read_within(g, at, 4), b = read_within(g, upper, 4);
  return MAKE(s, OpBitcast, T(U64_), MAKE(s, OpCompositeConstruct, T(V2_), a, b));
}

// ---------------------------------------------------------- writing registers

void gl_set_word(struct gc *g, u32 word, u32 value) {
  if (word >= GC_WORDS) return;
  spv_store(&g->s, gc_word_of(g, word), value);
  g->l->now[word] = (struct gc_home){.kind = SHARED};
  if (word >= (ARF0 + FLAGS) / 4 && word < (ARF0 + FLAGS) / 4 + 4)
    for (u32 h = 0; h < 2; h++) g->l->now[GC_WORDS + 2 * (word - (ARF0 + FLAGS) / 4) + h] = (struct gc_home){.kind = SHARED};
}
/**
 * The block of registers that lanes write to, if each has a part of it, as far from the last as the next: false: it's another way, or some
 * of the words that are written to have bytes of lanes that don't write.
 */
static bool block_of(const struct gc *g, const i32 *at, u32 size, struct gc_home *h) {
  const u32 lanes = g->a->lanes;
  u32 first = ONES, many = 0;
  i32 stride = 0;
  for (u32 n = 0; n < lanes; n++) {
    if (at[n] < 0) continue;
    many++;
    if (first == ONES) first = n;
    else if (stride == 0) stride = (at[n] - at[first]) / (i32)(n - first);
  }
  if (many < 2 || stride < (i32)size || stride > 16 || (stride & (stride - 1)) != 0) return false;
  const i32 zero = at[first] - (i32)first * stride, base = zero >= 0 ? zero / stride * stride : -((-zero + stride - 1) / stride * stride);
  if ((u32)(zero - base) + size > (u32)stride || base < -1000) return false;
  for (u32 n = 0; n < lanes; n++)
    if (at[n] >= 0 && at[n] != zero + (i32)n * stride) return false;
  if (stride < 4) {
    if (many * (u32)stride % 4 != 0 || at[first] / stride * stride % 4 != 0) return false;
    for (u32 n = first; n < first + many; n++)
      if (at[n] < 0) return false;
  }
  *h = (struct gc_home){.kind = PARTED, .stride = (u8)stride, .base = (int16_t)base};
  return true;
}
static bool same_home(struct gc_home a, struct gc_home b) { return a.kind == b.kind && (a.kind != PARTED || (a.stride == b.stride && a.base == b.base)); }

static void write_within(struct gc *g, const i32 *at, u32 size, u32 value, u32 cond, struct gc_home h) {
  struct spirv *const s = &g->s;
  const u32 U = T(U32_), lanes = g->a->lanes;
  u32 first = 0;
  while (at[first] < 0) first++;
  const u32 in = (u32)(at[first] - h.base) % h.stride, part = in / 4, up = 8 * (in % 4), whole = h.stride < 4 ? h.stride : 4u;
  if (cond != 0) value = spv_select(s, U, cond, value, read_within(g, at, size));
  i32 slot[LANES];
  for (u32 n = 0; n < lanes; n++) slot[n] = at[n] < 0 ? -1 : at[n] - (i32)(in % whole);
  if (size < whole) {
    // Of what's next to it: it goes with it.
    const u32 ones = (BIT(8 * size) - 1) << up, was = spv_and(s, read_within(g, slot, whole), N(~ones));
    value = spv_or(s, was, spv_and(s, spv_shl(s, value, N(up)), N(ones)));
  }
  // Lanes that don't write may have something else of the block.
  const u32 v = variable(g, h, part);
  u32 writes = 0;
  bool others = false;
  for (u32 n = 0; n < lanes; n++) {
    if (at[n] >= 0) {
      writes |= BIT(n);
      continue;
    }
    const i32 his = h.base + (i32)(n * h.stride + 4 * part);
    others |= his >= 0 && his < GC_BYTES && same_home(g->l->now[his / 4], h);
  }
  spv_store(s, v, others ? spv_select(s, U, is_in(g, writes), value, spv_load(s, U, v)) : value);
  for (u32 n = 0; n < lanes; n++)
    if (at[n] >= 0) g->l->now[at[n] / 4] = h;
}
void gl_write(struct gc *g, const i32 *at, u32 size, u32 value, u32 cond) {
  struct spirv *const s = &g->s;
  struct gc_home h;
  bool any = false;
  for (u32 n = 0; n < g->a->lanes; n++) any |= at[n] >= 0;
  if (!any) return;
  if (!block_of(g, at, size, &h)) {
    gc_fail(g, "registers are written in a way that lanes can't do by themselves");
    return;
  }
  if (size < 8) {
    write_within(g, at, size, value, cond, h);
    return;
  }
  i32 upper[LANES];
  for (u32 n = 0; n < LANES; n++) upper[n] = at[n] < 0 ? -1 : at[n] + 4;
  const u32 v = MAKE(s, OpBitcast, T(V2_), value);
  write_within(g, at, 4, MAKE(s, OpCompositeExtract, T(U32_), v, 0), cond, h);
  write_within(g, upper, 4, MAKE(s, OpCompositeExtract, T(U32_), v, 1), cond, h);
}
void gl_places(const struct gc *g, const struct inst *i, const struct operand *o, bool source, i32 *at) {
  for (u32 n = 0; n < LANES; n++) at[n] = n >= i->first && n < (u32)i->first + i->lanes ? eu_lane(g->who, i, o, source, n - i->first) : -1;
}

// --------------------------------------------------------- flags, who runs

/** The half of the flags that lanes have their bits in, if lane n's is n bits on: ONES: they aren't there. */
static u32 half_of(const struct gc *g, const struct inst *i) {
  if (g->a->lanes == 32) return i->flag & 1 ? ONES : i->flag;
  return i->flag;
}
u32 gl_flag(struct gc *g, const struct inst *i) {
  struct spirv *const s = &g->s;
  const u32 h = half_of(g, i);
  if (h != ONES && g->l->now[GC_WORDS + h].kind == PARTED) return spv_load(s, T(BOOL_), g->l->flags[h]);
  const u32 mask = gl_word(g, (ARF0 + FLAGS) / 4 + (i->flag >> 1));
  return bit_of(g, i->flag & 1 ? spv_shr(s, mask, N(16)) : mask);
}
void gl_set_flag(struct gc *g, const struct inst *i, u32 value, u32 cond) {
  struct spirv *const s = &g->s;
  struct gc_lane *const l = g->l;
  const u32 h = half_of(g, i), all = (u32)(((1ull << i->lanes) - 1) << i->first);
  if (h == ONES) {
    gc_fail(g, "flags in the upper half, of 32 lanes");
    return;
  }
  u32 runs = all == every(g) || (all & every(g)) == every(g) ? 0 : is_in(g, all);
  if (cond != 0) runs = runs == 0 ? cond : spv_both(s, runs, cond);
  if (runs != 0) value = spv_select(s, T(BOOL_), runs, value, gl_flag(g, i));
  if (l->flags[h] == 0) l->flags[h] = spv_local(s, T(BOOL_));
  // (The other half stays where it is; of 32 lanes they're one.)
  spv_store(s, l->flags[h], value);
  l->now[GC_WORDS + h] = (struct gc_home){.kind = PARTED};
  if (g->a->lanes == 32) l->now[GC_WORDS + h + 1] = (struct gc_home){.kind = PARTED};
}
u32 gl_runs(struct gc *g, const struct inst *i) {
  struct spirv *const s = &g->s;
  if (i->no_mask) return 0;
  if (g->l->runs == 0) g->l->runs = bit_of(g, spv_load(s, T(U32_), g->active));
  return g->l->runs;
}
u32 gl_predicate(struct gc *g, const struct inst *i) {
  struct spirv *const s = &g->s;
  if (i->predicate == P_NONE) return 0;
  if (i->predicate != P_NORMAL) return gc_predicate_of_all(g, i);
  const u32 yes = gl_flag(g, i);
  return i->inverse ? spv_never(s, yes) : yes;
}

// ------------------------------------------------------- who does what, where

/** Something all lanes have, or the same for all. */
static bool for_all(const struct gc *g, const struct inst *i, u32 k) {
  const struct operand *const o = &i->src[k];
  if (o->file == IMM) return type_size(o->type) > 0 && o->type != UV && o->type != V && o->type != VF;
  if (o->file == ARF && o->nr >> 4 == A_NULL) return true;
  i32 at[LANES];
  gl_places(g, i, o, true, at);
  for (u32 n = i->first; n < (u32)i->first + i->lanes; n++)
    if (at[n] >= 0 && at[n] < GC_BYTES && g->l->now[at[n] / 4].kind == PARTED) return false;
  return true;
}
static bool can_be_own(const struct gc *g, const struct gc_step *step) {
  const struct inst *const i = &step->i;
  if (i->lanes < 2 || step->halves || i->first + i->lanes > (int)g->a->lanes) return false;
  if (gc_sets_flags(i) && (half_of(g, i) == ONES || i->lanes < 8)) return false;
  // One that leaves something in accumulators as it goes, lane after lane, and reads other lanes' by name: a later lane sees what's new.
  const bool leaves = i->op == OP_ADDC || i->op == OP_SUBB || i->op == OP_MACH || i->op == OP_MACL;
  for (u32 k = 0; k < i->sources && leaves; k++) {
    const struct operand *const o = &i->src[k];
    if (o->file != ARF || o->nr >> 4 != A_ACC) continue;
    for (u32 n = 0; n < i->lanes; n++)
      if (type_size(o->type) != 4 || eu_lane(g->who, i, o, true, n) != (i32)(ARF0 + ACC + (n + i->first % 16) * 4 % 1024)) return false;
  }
  // What isn't among the registers here (sr0 and its like) is the same for all lanes, or they're done one after the other.
  for (u32 k = 0; k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    i32 from[LANES];
    if (o->file != ARF || o->nr >> 4 == A_NULL) continue;
    gl_places(g, i, o, true, from);
    for (u32 n = i->first; n < (u32)i->first + i->lanes; n++)
      if ((from[n] >= GC_BYTES || from[i->first] >= GC_BYTES) && from[n] != from[i->first]) return false;
  }
  const struct operand *const d = &i->dst;
  if (d->file == ARF && d->nr >> 4 == A_NULL) return true;
  if (d->file == ARF && d->nr >> 4 != A_ACC) return false;
  i32 at[LANES];
  struct gc_home h;
  gl_places(g, i, d, false, at);
  if (!block_of(g, at, type_size(d->type), &h)) return false;
  // (What accumulators have above 32 bits is by words.)
  if (d->file == ARF && !type_float(d->type) && h.stride != 4) return false;
  return true;
}
bool gl_own(struct gc *g, const struct gc_step *step) {
  struct gc_step *const s = &g->steps[step - g->steps];
  if (s->way != UNDECIDED) return s->way == OWN;
  bool own = can_be_own(g, s);
  if (own && s->i.no_mask && s->i.lanes <= 16) {
    // One of what all lanes know stays so: it's mostly a message's header, or a few numbers for all.
    bool all = true;
    for (u32 k = 0; k < s->i.sources; k++) all &= for_all(g, &s->i, k);
    const bool accumulates = s->i.op == OP_MACH || s->i.op == OP_MACL || s->i.op == OP_MAC || s->i.op == OP_ADDC || s->i.op == OP_SUBB;
    if (all && !accumulates && s->i.predicate == P_NONE && !gc_sets_flags(&s->i)) own = false;
  }
  s->way = own ? OWN : ALL;
  return own;
}

/** Whether a word is wanted when a block begins, by whoever's there or waits. */
static bool is_wanted(const struct gc *g, const struct gc_block *b, const u8 *waiting, u32 word) {
  const u32 at = word < GC_WORDS ? word * 4 : ARF0 + FLAGS + (word - GC_WORDS) * 2;
  u8 any = 0;
  for (u32 k = 0; k < (word < GC_WORDS ? 4 : 2); k++) any |= b->live[at + k] | waiting[at + k];
  return any != 0;
}
static void waiting_for(const struct gc *g, const struct gc_block *b, u8 *waiting) {
  memset(waiting, 0, GC_BYTES);
  for (u32 n = 0; n < g->blocks_n; n++) {
    const u8 *const a = gc_waits(b, n) ? g->blocks[n].live : NULL;
    const u8 *const c = gc_waits(b, g->blocks_n + n) && g->blocks[n].next != GC_NONE ? g->blocks[g->blocks[n].next].live : NULL;
    for (u32 k = 0; k < GC_BYTES && (a != NULL || c != NULL); k++) waiting[k] |= (a != NULL ? a[k] : 0) | (c != NULL ? c[k] : 0);
  }
}
/** A block's homes are those of whoever comes there first; who comes later has to take words there. true: something's new. */
static bool comes_to(struct gc *g, u32 n) {
  struct gc_block *const b = &g->blocks[n];
  static _Thread_local u8 waiting[GC_BYTES];
  waiting_for(g, b, waiting);
  bool more = false;
  const bool fresh = b->homes == NULL;
  if (fresh) {
    b->homes = calloc(GC_HOMES, sizeof *b->homes);
    if (b->homes == NULL) bug("no memory for a shader");
    more = true;
  }
  for (u32 w = 0; w < GC_HOMES; w++) {
    if (!is_wanted(g, b, waiting, w)) continue;
    const struct gc_home h = g->l->now[w];
    struct gc_home *const to = &b->homes[w];
    // (Where it was at first there's no way back to.)
    if (to->kind == GC_NOWHERE || (to->kind == FIRST_ && h.kind != FIRST_ && h.kind != GC_NOWHERE)) {
      more |= !same_home(*to, h);
      *to = h;
    }
  }
  return more;
}
static u32 ways_out(const struct gc *g, u32 n, struct gc_way *ways) {
  const struct gc_block *const b = &g->blocks[n];
  if (b->ends) return 0;
  return gc_ways(g, b, ways);
}
void gl_remember(struct gc *g, u32 n) {
  struct gc_block *const b = &g->blocks[n];
  if (b->waiting == NULL) b->waiting = malloc(sizeof g->l->now);
  if (b->waiting == NULL) bug("no memory for a shader");
  memcpy(b->waiting, g->l->now, sizeof g->l->now);
}
bool gl_recall(struct gc *g, u32 n) {
  if (g->blocks[n].waiting == NULL) return false;
  memcpy(g->l->now, g->blocks[n].waiting, sizeof g->l->now);
  return true;
}
static void as_given(struct gc *g) {
  for (u32 w = 0; w < GC_HOMES; w++) g->l->now[w] = (struct gc_home){.kind = w >= (ARF0 + FLAGS) / 4 ? SHARED : FIRST_};
}

void gl_homes(struct gc *g) {
  struct gc_lane *const l = g->l;
  as_given(g);
  comes_to(g, g->from);
  bool *const again = calloc(g->blocks_n, 1);
  if (again == NULL) bug("no memory for a shader");
  again[g->from] = true;
  for (bool more = true; more && !g->failed;) {
    more = false;
    for (u32 n = 0; n < g->blocks_n && !g->failed; n++) {
      if (!again[n]) continue;
      again[n] = false;
      memcpy(l->now, g->blocks[n].homes, sizeof l->now);
      gc_try_block(g, n);
      struct gc_way ways[3];
      const u32 many = ways_out(g, n, ways);
      for (u32 k = 0; k < many; k++)
        if (comes_to(g, ways[k].to)) again[ways[k].to] = more = true;
    }
  }
  free(again);
}
void gl_block(struct gc *g, u32 n) {
  if (g->blocks[n].homes != NULL) memcpy(g->l->now, g->blocks[n].homes, sizeof g->l->now);
  g->l->runs = 0;
}
/** Takes words to where a block has them. */
static void take_to(struct gc *g, const struct gc_block *b) {
  struct spirv *const s = &g->s;
  struct gc_lane *const l = g->l;
  const u32 U = T(U32_), lanes = g->a->lanes;
  static _Thread_local u8 waiting[GC_BYTES], done[GC_HOMES];
  waiting_for(g, b, waiting);
  memset(done, 0, sizeof done);
  // (All's read before anything's written: but a word has a place of its own for each home, so nothing's written that's still to be read.)
  for (u32 w = 0; w < GC_HOMES; w++) {
    const struct gc_home from = l->now[w], to = b->homes[w];
    if (done[w] || to.kind == GC_NOWHERE || to.kind == FIRST_ || same_home(from, to) || !is_wanted(g, b, waiting, w)) continue;
    if (w >= GC_WORDS) {
      const u32 h = w - GC_WORDS, word = (ARF0 + FLAGS) / 4 + h / 2;
      if (to.kind == SHARED) {
        const u32 v = gl_word(g, word);
        spv_store(s, gc_word_of(g, word), v);
        // (Both halves are in it now: the other one, if it's lanes', is also still there.)
      } else {
        if (l->flags[h] == 0) l->flags[h] = spv_local(s, T(BOOL_));
        const u32 mask = gl_word(g, word);
        spv_store(s, l->flags[h], bit_of(g, h & 1 ? spv_shr(s, mask, N(16)) : mask));
      }
      if (lanes == 32) done[w + 1 < GC_HOMES ? w + 1 : w] = 1;
      continue;
    }
    if (to.kind == SHARED) {
      spv_store(s, gc_word_of(g, w), gl_word(g, w));
      continue;
    }
    // All words that go to the same block of lanes' parts, and to the same 4 bytes of each lane's.
    const u32 part = to.stride >= 4 ? (u32)((i32)w * 4 - to.base) % to.stride / 4 : 0, size = to.stride < 4 ? to.stride : 4;
    i32 at[LANES];
    u32 mine = 0;
    for (u32 n = 0; n < lanes; n++) {
      const i32 p = to.base + (i32)(n * to.stride + 4 * part), word = p / 4;
      at[n] = -1;
      if (p < 0 || p >= GC_WORDS * 4 || !same_home(b->homes[word], to) || same_home(l->now[word], to) || !is_wanted(g, b, waiting, (u32)word)) continue;
      at[n] = p;
      mine |= BIT(n);
      done[word] = 1;
    }
    const u32 v = read_within(g, at, size), to_there = variable(g, to, part);
    spv_store(s, to_there, mine == every(g) ? v : spv_select(s, U, is_in(g, mine), v, spv_load(s, U, to_there)));
  }
}
void gl_enter(struct gc *g) {
  as_given(g);
  take_to(g, &g->blocks[g->from]);
}
void gl_block_ends(struct gc *g, u32 n) {
  struct gc_way ways[3];
  if (g->trying) return;
  const u32 many = ways_out(g, n, ways);
  for (u32 k = 0; k < many; k++) {
    bool before = false;
    for (u32 q = 0; q < k; q++) before |= ways[q].to == ways[k].to;
    if (!before) take_to(g, &g->blocks[ways[k].to]);
  }
}

// ------------------------------------------------------------------ stopping

void gl_leave(struct gc *g, const u8 *live) {
  struct spirv *const s = &g->s;
  struct gc_lane *const l = g->l;
  const u32 lanes = g->a->lanes, to = gc_registers(g);
  static _Thread_local bool done[GC_WORDS];
  memset(done, 0, sizeof done);
  i32 place[GRFS];
  i32 k = 0;
  for (u32 r = 0; r < GRFS; r++) place[r] = g->kept[r / 64] >> (r % 64) & 1 ? k++ * 64 : -1;
  for (u32 at = 0; at < g->a->grfs * 64; at++)
    if (live[at] != 0 && place[at / 64] < 0) {
      gc_fail(g, "r%u would have to come back, and there's no room for it", at / 64);
      return;
    }
  // Words that all have, lane 0 writes: four at a time.
  bool some = false;
  for (u32 w = 0; w < g->a->grfs * 16; w += 4)
    for (u32 q = 0; q < 4; q++) {
      const struct gc_home h = l->now[w + q];
      const bool wanted = live[(w + q) * 4] | live[(w + q) * 4 + 1] | live[(w + q) * 4 + 2] | live[(w + q) * 4 + 3];
      // (What nobody wrote is there already, if the thread goes on.)
      if (!wanted || h.kind == PARTED || (h.kind == FIRST_ && g->a->from != 0)) done[w + q] = !wanted || h.kind != PARTED;
      else some = true;
    }
  u32 values[4], merge = 0;
  if (some) {
    merge = spv_if(s, l->first);
    for (u32 w = 0; w < g->a->grfs * 16; w += 4) {
      // Those next to it may be anything only if nobody wants them: else they're there already, or lanes write them.
      bool any = false, stays = false;
      for (u32 q = 0; q < 4; q++) {
        const u32 at = (w + q) * 4;
        const bool mine = !done[w + q] && l->now[w + q].kind != PARTED;
        any |= mine;
        stays |= !mine && (live[at] | live[at + 1] | live[at + 2] | live[at + 3]) != 0;
      }
      if (!any) continue;
      const u32 there = MAKE(s, OpIAdd, T(U64_), to, spv_u64(s, (u64)(place[w / 16] + (i32)(w % 16) * 4)));
      for (u32 q = 0; q < 4; q++) {
        const bool mine = !done[w + q] && l->now[w + q].kind != PARTED;
        values[q] = mine ? gl_word(g, w + q) : N(0);
        if (mine && stays) spv_poke(s, T(U32_), q == 0 ? there : MAKE(s, OpIAdd, T(U64_), there, spv_u64(s, q * 4)), values[q], 4);
        if (l->now[w + q].kind != PARTED) done[w + q] = true;
      }
      if (!stays) spv_poke(s, T(V4_), there, MAKE(s, OpCompositeConstruct, T(V4_), values[0], values[1], values[2], values[3]), 16);
    }
    spv_fi(s, merge);
  }
  // Where each lane's own part of a row of them is, by how far they're apart.
  u32 rows[17] = {0};
  bool strides[17] = {0};
  for (u32 w = 0; w < g->a->grfs * 16; w++)
    if (!done[w]) strides[l->now[w].stride] = true;
  for (u32 n = 1; n <= 16; n *= 2)
    if (strides[n]) rows[n] = MAKE(s, OpIAdd, T(U64_), to, MAKE(s, OpUConvert, T(U64_), spv_mul(s, l->lane, N(n))));
  for (u32 w = 0; w < g->a->grfs * 16; w++) {
    if (done[w]) continue;
    const struct gc_home h = l->now[w];
    const u32 part = h.stride >= 4 ? (u32)((i32)w * 4 - h.base) % h.stride / 4 : 0, size = h.stride < 4 ? h.stride : 4;
    i32 far[LANES] = {0}, any = 0;
    u32 mine = 0;
    for (u32 n = 0; n < lanes; n++) {
      const i32 p = h.base + (i32)(n * h.stride + 4 * part);
      if (p < 0 || p >= (i32)g->a->grfs * 64 || !same_home(l->now[p / 4], h) || place[p / 64] < 0) continue;
      // (Two lanes' halves are one word: both are written.)
      if (done[p / 4] && size == 4) continue;
      mine |= BIT(n);
      far[n] = any = place[p / 64] + p % 64;
    }
    for (u32 n = 0; n < lanes; n++) {
      const i32 p = h.base + (i32)(n * h.stride + 4 * part);
      if (mine >> n & 1) done[p / 4] = true;
      else far[n] = any;
    }
    // (Orderly ones are easier to say: lanes that don't write go on in the row.)
    const i32 step = (i32)h.stride, first = (i32)__builtin_ctz(mine);
    bool orderly = true;
    for (u32 n = 0; n < lanes; n++) orderly &= !(mine >> n & 1) || far[n] == far[first] + ((i32)n - first) * step;
    const u32 only = mine == every(g) ? 0 : spv_if(s, is_in(g, mine));
    // (What's different for each word is a constant then, and nothing has to be kept for this all through the program.)
    u32 at;
    if (orderly) {
      u32 *const row = &rows[h.stride];
      if (*row == 0) gc_fail(g, "a stride that isn't one");
      at = MAKE(s, OpIAdd, T(U64_), *row, spv_u64(s, (u64)(i64)(far[first] - first * step)));
    } else at = MAKE(s, OpIAdd, T(U64_), to, MAKE(s, OpSConvert, T(U64_), gl_by_lane(g, far)));
    const u32 v = spv_load(s, T(U32_), variable(g, h, part));
    if (size == 4) spv_poke(s, T(U32_), at, v, 4);
    else {
      spv_capability(s, size == 2 ? CanStorage16 : CanStorage8);
      spv_poke(s, T(size == 2 ? U16_ : U8_), at, MAKE(s, OpUConvert, T(size == 2 ? U16_ : U8_), v), size);
    }
    if (only != 0) spv_fi(s, only);
  }
  // Flags go where leave() finds them.
  for (u32 r = 0; r < 4; r++) {
    if (l->now[GC_WORDS + 2 * r].kind != PARTED && l->now[GC_WORDS + 2 * r + 1].kind != PARTED) continue;
    const u32 word = (ARF0 + FLAGS) / 4 + r;
    spv_store(s, gc_word_of(g, word), gl_word(g, word));
  }
}

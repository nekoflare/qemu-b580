// Messages to the sampler as SPIR-V, within the program that sends them: what
// sampler.c does, for the kind of surface and the sampler's state that were
// bound there when the program was made (struct gpu_texture). So a program has
// only what these need of all the formats, tiles and filters there are, and
// where they're bound otherwise another one is made of the same code. What
// isn't among them (cubes, compressed blocks, a border's color) stops the
// thread, as before, and gpu_sampler.c does it for all at once.
//
// A surface's numbers are read where a message needs them, not once for all:
// what's kept all along takes registers, of which there are too few.
#include "gpu_code.h"
#include "eu_float.h"
#include <math.h>
#include <string.h>

#define T(name) spv_type(s, name)
#define N(v) spv_u32(s, v)
#define L(v) spv_u64(s, v)

enum { LUMINANCE = 1, INTENSITY };
/** What a message is for. */
enum work { SAMPLE, FETCH, GATHER, ASK_SIZE, ASK_SAMPLES, ASK_PLANES };
/**
 * Messages by their types (sampler.c's KINDS), as far as they're done here, with their parameters in their order: u, v and r, and which cube a
 * is; the level l, a bias b, the least level m, what's compared with c, which sample s; how u and v change across, x and y, and down, X and Y; _: whatever.
 */
static const struct message_kind {
  const char *parameters;
  u8 work;
  /** The level comes of how coordinates change from a pixel to the next; it's compared. */
  bool implicit, compares;
} KINDS[64] = {
    [0] = {"uvram", SAMPLE, true, false},  [1] = {"buvrm", SAMPLE, true, false}, [2] = {"luvr", SAMPLE, false, false},   [3] = {"cuvram", SAMPLE, true, true},
    [4] = {"uxXvyYrm", SAMPLE, false, false}, [5] = {"cbuvra", SAMPLE, true, true}, [6] = {"cluvra", SAMPLE, false, true}, [7] = {"uvlr", FETCH, false, false},
    [8] = {"uvra", GATHER, false, false},  [10] = {"l", ASK_SIZE, false, false}, [11] = {"", ASK_SAMPLES, false, false}, [13] = {"luvra", GATHER, false, false},
    [16] = {"cuvra", GATHER, false, true}, [24] = {"uvra", SAMPLE, false, false}, [25] = {"cuvra", SAMPLE, false, true},  [26] = {"uvr", FETCH, false, false},
    [28] = {"s____uvrl", FETCH, false, false}, [29] = {"uvrl", ASK_PLANES, false, false}, [30] = {"s_uvrl", FETCH, false, false}, [31] = {"suvrl", FETCH, false, false},
};
/** Of a message's descriptor: its number in KINDS, and how wide it is: 16 or 32 lanes (1, 2), or the same with halves (5, 6). */
#define SAMPLER_TYPE(d) (FIELD(d, 16, 12) | (d) >> 31 << 5)
#define SAMPLER_MODE(d) (FIELD(d, 18, 17) | ((d) >> 29 & 1) << 2)

/** How a message's parameters and answer lie. */
struct lie {
  const struct message_kind *kind;
  u32 type, given, grfs;
  bool small, small_back, header;
  u32 lanes, back;
};
static struct lie lie_of(u32 d, u32 more) {
  const u32 mode = SAMPLER_MODE(d);
  struct lie f = {.type = SAMPLER_TYPE(d), .small = mode >= 5, .small_back = d >> 30 & 1, .header = d >> 19 & 1, .lanes = mode == 2 || mode == 6 ? 32 : 16};
  f.kind = &KINDS[f.type];
  f.grfs = f.small || f.lanes == 16 ? 1 : 2;
  f.back = FIELD(d, 24, 20) / (f.small_back || f.lanes == 16 ? 1 : 2);
  f.given = (FIELD(d, 28, 25) + more - f.header) / f.grfs;
  return f;
}
bool gc_asks_neighbours(u32 d) { return KINDS[SAMPLER_TYPE(d)].parameters == NULL || KINDS[SAMPLER_TYPE(d)].implicit; }
bool gpu_code_samples(const struct gpu_can *can, const struct gpu_texture *t, u32 d, u32 first, u32 lanes, u32 cr0) {
  const u32 mode = SAMPLER_MODE(d);
  const struct lie f = lie_of(d, 0);
  if (f.kind->parameters == NULL || (mode != 1 && mode != 2 && mode != 5 && mode != 6) || first + lanes > LANES || lanes > f.lanes) return false;
  // (Its arithmetic is as the program's is, and rounds to the nearest.)
  if ((cr0 >> CR_ROUND & 3) != 0 || f.header) return false;
  if (t->type == TEXTURE_NONE) return true;
  if (t->type != TEXTURE_2D && t->type != TEXTURE_BUFFER) return false;
  if (f.kind->work == ASK_SIZE || f.kind->work == ASK_PLANES || f.kind->work == ASK_SAMPLES) return true;
  // What a texel is.
  if (t->bytes != 1 && t->bytes != 2 && t->bytes != 4 && t->bytes != 8 && t->bytes != 16) return false;
  for (u32 k = 0; k < 4; k++) {
    const u32 type = t->channel[k] & 15, at = FIELD(t->channel[k], 11, 4), bits = FIELD(t->channel[k], 18, 12);
    if (type != OF_NOTHING && (type > OF_FIXED || bits > 32 || bits == 0 || at % 32 + bits > 32)) return false;
    if ((type == OF_UNORM || type == OF_SNORM) && bits > (can->fma32 ? 24 : 23)) return false;
  }
  if (f.kind->work == FETCH) return !(t->flags & TEXTURE_SRGB);
  return false;
}

// ----------------------------------------------------------------- a message

struct asking {
  struct gc *g;
  struct spirv *s;
  const struct inst *i;
  const struct gpu_texture *t;
  struct lie f;
  /** Where its struct gpu_bound is: a u64. */
  u32 bound;
  /** What's read of that. */
  u32 regions, levels, layers, layer, pitch;
  /** Of each parameter there is: a u32, whole numbers with their sign, floats by their bits. 0: it isn't given. */
  u32 given[128];
  /** Components of the answer that somebody gets; and variables they're in, u32 each. */
  u32 wanted, got[4];
  /** Variables: enum gpu_why, or ONES; and the guest's address that isn't there. */
  u32 bad, missing;
};
static u32 add64(struct spirv *s, u32 a, u32 b) { return MAKE(s, OpIAdd, T(U64_), a, b); }
static u32 longer(struct spirv *s, u32 v) { return MAKE(s, OpUConvert, T(U64_), v); }
static u32 shorter(struct spirv *s, u32 v) { return MAKE(s, OpUConvert, T(U32_), v); }
static u32 part(struct spirv *s, u32 v, u32 n) { return MAKE(s, OpCompositeExtract, T(U32_), v, n); }
static u32 plainly(struct spirv *s, u32 id) {
  PUT(s, MARKS, OpDecorate, id, MarkNoContraction);
  return id;
}
static u32 bits_of(struct spirv *s, u32 f) { return MAKE(s, OpBitcast, T(U32_), f); }
static u32 float_of(struct spirv *s, u32 bits) {
  u32 v;
  return spv_known(s, bits, &v) ? spv_f32(s, from_bits(v)) : MAKE(s, OpBitcast, T(F32_), bits);
}
/** A whole number, as a float, by the largest there is of them, of so many bits: rounded as the division is (that was tried with all of them). */
static u32 divided(const struct gc *g, u32 f, u32 most) {
  struct spirv *const s = (struct spirv *)(uintptr_t)&g->s;
  if (most == 1) return f;
  const double whole = 1.0 / most;
  // Once by 1/most, and once by what a float hasn't of that. What the first gives has to be exact: it's not rounded, or has few enough bits.
  float by = (float)whole;
  if (!g->a->can->fma32) {
    int up;
    const double upper = frexp(whole, &up);
    const int few = 24 - (32 - __builtin_clz(most));
    by = (float)ldexp(floor(ldexp(upper, few)), up - few);
  }
  const u32 rest = plainly(s, MAKE(s, OpFMul, T(F32_), f, spv_f32(s, (float)(whole - (double)by))));
  if (!g->a->can->fma32) return plainly(s, MAKE(s, OpFAdd, T(F32_), plainly(s, MAKE(s, OpFMul, T(F32_), f, spv_f32(s, by))), rest));
  spv_capability(s, CanFma);
  spv_extension(s, "SPV_KHR_fma");
  return MAKE(s, OpFmaKHR, T(F32_), f, spv_f32(s, by), rest);
}

/** The words of its struct gpu_bound from byte `at` on: four of them. */
static u32 bound_words(const struct asking *a, u32 at) { return spv_peek(a->s, spv_type(a->s, V4_), at == 0 ? a->bound : add64(a->s, a->bound, spv_u64(a->s, at)), 16); }

static void when_done(struct spirv *s, u32 merge) {
  if (merge != 0) spv_fi(s, merge);
}

/** Bits of a column, or a row, where a tile's address has them. */
static u32 spread_bits(struct spirv *s, u32 v, const u32 *runs, u32 n) {
  u32 all = 0;
  for (u32 k = 0; k < n; k++) {
    if (runs[k] == 0) continue;
    const u32 some = spv_and(s, spv_shl(s, v, N(runs[k] >> 16)), N(runs[k] & 0xffff));
    all = all == 0 ? some : spv_or(s, all, some);
  }
  return all == 0 ? N(0) : all;
}
/** What a column (in texels) adds to a texel's place, and a row does: surface_at()'s, in two halves. */
static u32 column(const struct asking *a, u32 x) {
  struct spirv *const s = a->s;
  const struct gpu_texture *const t = a->t;
  const u32 bytes = spv_shl(s, x, N((u32)__builtin_ctz(t->bytes))), u = t->bits & 31, v = t->bits >> 5 & 31, r = t->bits >> 10 & 31, n = t->bits >> 15 & 31;
  if (t->bits == 0) return bytes;
  return spv_or(s, spv_shl(s, spv_shr(s, bytes, N(u)), N(u + v + r + n)), spread_bits(s, bytes, t->u, 4));
}
static u32 row(const struct asking *a, u32 y) {
  struct spirv *const s = a->s;
  const struct gpu_texture *const t = a->t;
  const u32 v = t->bits >> 5 & 31;
  if (t->bits == 0) return spv_mul(s, y, a->pitch);
  return spv_add(s, spv_mul(s, spv_shr(s, y, N(v)), a->pitch), spread_bits(s, y, t->v, 4));
}
/** The GPU's address, a u64, of what's so far from the surface's `begins`; what's there is of `there`, a bool. */
static u32 place_of(struct asking *a, u32 far, u32 *there) {
  struct spirv *const s = a->s;
  const u32 entry = spv_local(s, T(U64_));
  const u32 e = spv_peek(s, T(U64_), add64(s, a->regions, longer(s, spv_shl(s, spv_shr(s, far, N(21)), N(3)))), 8);
  const u32 apart = spv_compare(s, OpINotEqual, spv_and(s, shorter(s, e), N(GPU_PAGES)), N(0));
  spv_store(s, entry, e);
  const u32 some = spv_if(s, apart);
  const u32 page = spv_and(s, spv_shr(s, far, N(12)), N(511));
  spv_store(s, entry, spv_peek(s, T(U64_), add64(s, MAKE(s, OpBitwiseAnd, T(U64_), e, L(~4095ull)), longer(s, spv_shl(s, page, N(3)))), 8));
  spv_fi(s, some);
  const u32 now = spv_load(s, T(U64_), entry), in = spv_and(s, far, spv_select(s, T(U32_), apart, N(4095), N(0x1fffff)));
  *there = spv_compare(s, OpINotEqual, spv_and(s, shorter(s, now), N(GPU_THERE)), N(0));
  return add64(s, MAKE(s, OpBitwiseAnd, T(U64_), now, L(~4095ull)), longer(s, in));
}
/** A texel's words, 0 for those it doesn't have. */
static void words_at(struct asking *a, u32 place, u32 words[4]) {
  struct spirv *const s = a->s;
  const u32 bytes = a->t->bytes;
  for (u32 k = 0; k < 4; k++) words[k] = 0;
  if (bytes == 4) words[0] = spv_peek(s, T(U32_), place, 4);
  else if (bytes < 4) {
    spv_capability(s, bytes == 2 ? CanStorage16 : CanStorage8);
    words[0] = MAKE(s, OpUConvert, T(U32_), spv_peek(s, T(bytes == 2 ? U16_ : U8_), place, bytes));
  } else {
    const u32 all = spv_peek(s, T(bytes == 8 ? V2_ : V4_), place, bytes);
    for (u32 k = 0; k < bytes / 4; k++) words[k] = part(s, all, k);
  }
}
/** A component of a texel, by its words: texel_decode()'s. A u32: a float's bits, or a whole number. */
static u32 component(struct asking *a, const u32 words[4], u32 k) {
  struct spirv *const s = a->s;
  const struct gpu_texture *const t = a->t;
  const u32 spread = t->flags >> 12 & 3, c = t->channel[spread != 0 && (k < 3 || spread == INTENSITY) ? 0 : k];
  const u32 type = c & 15, at = FIELD(c, 11, 4), bits = FIELD(c, 18, 12), in = at % 32, whole = words[at / 32];
  if (type == OF_NOTHING) return N(k == 3 ? (t->flags & TEXTURE_FLOATS ? 0x3f800000 : 1) : 0);
  const bool sign = type == OF_SNORM || type == OF_SINT || type == OF_SSCALED || type == OF_FIXED;
  u32 v = whole;
  if (sign && bits < 32) v = spv_sar(s, spv_shl(s, v, N(32 - bits - in)), N(32 - bits));
  else if (bits < 32) {
    v = spv_shr(s, v, N(in));
    // (Nothing's above the last of a texel's bits.)
    if (in + bits < 32 && at + bits < 8 * t->bytes) v = spv_and(s, v, N(BIT(bits) - 1));
  }
  switch (type) {
  case OF_UNORM: return bits_of(s, divided(a->g, MAKE(s, OpConvertUToF, T(F32_), v), BIT(bits) - 1));
  case OF_SNORM: {
    const u32 f = divided(a->g, MAKE(s, OpConvertSToF, T(F32_), v), (BIT(bits) - 1) >> 1), low = MAKE(s, OpFOrdLessThan, T(BOOL_), f, spv_f32(s, -1));
    return bits_of(s, spv_select(s, T(F32_), low, spv_f32(s, -1), f));
  }
  case OF_FLOAT: return bits == 16 ? bits_of(s, gc_single_of_half(a->g, v)) : v;
  case OF_SMALL_FLOAT: return bits_of(s, gc_single_of_half(a->g, spv_shl(s, v, N(15 - bits))));
  case OF_USCALED: return bits_of(s, MAKE(s, OpConvertUToF, T(F32_), v));
  case OF_SSCALED: return bits_of(s, MAKE(s, OpConvertSToF, T(F32_), v));
  case OF_FIXED: return bits_of(s, plainly(s, MAKE(s, OpFMul, T(F32_), MAKE(s, OpConvertSToF, T(F32_), v), spv_f32(s, 1 / 65536.0f))));
  default: return v;
  }
}
/** Which of a texel's components become one of the answer's, by the surface's selects; if it's none of them: its value. */
static bool selected(const struct asking *a, u32 k, u32 *which) {
  const u32 one = a->t->select >> k * 8 & 255;
  *which = one >= 4 ? one - 4 : one == 1 ? (a->t->flags & TEXTURE_FLOATS ? 0x3f800000 : 1) : 0;
  return one >= 4;
}
/** What isn't there stops the thread: `missing` is where the guest has it. */
static void not_there(struct asking *a, u32 far) {
  struct spirv *const s = a->s;
  const u32 first = bound_words(a, 0), begins = MAKE(s, OpBitcast, T(U64_), MAKE(s, OpCompositeConstruct, T(V2_), part(s, first, 2), part(s, first, 3)));
  spv_store(s, a->bad, N(GPU_PAGE));
  spv_store(s, a->missing, add64(s, begins, longer(s, far)));
}

/** A level's words, as struct gpu_bound has them: 0 is the first there is. */
struct level {
  u32 from, width, height, within;
};
static struct level level_at(const struct asking *a, u32 n) {
  struct spirv *const s = a->s;
  u32 v, words;
  if (spv_known(s, n, &v)) words = bound_words(a, offsetof(struct gpu_bound, level) + 16 * v);
  else words = spv_peek(s, T(V4_), add64(s, a->bound, longer(s, spv_add(s, spv_shl(s, n, N(4)), N(offsetof(struct gpu_bound, level))))), 16);
  return (struct level){part(s, words, 0), part(s, words, 1), part(s, words, 2), a->t->flags & TEXTURE_STRAIGHT ? N(0) : part(s, words, 3)};
}
/** How far on a texel's column is that's x texels from its level's beginning; and a row, of layer z. */
static u32 column_of(const struct asking *a, const struct level *l, u32 x) { return column(a, spv_add(a->s, x, spv_and(a->s, l->within, spv_u32(a->s, 0xffff)))); }
static u32 row_of(const struct asking *a, const struct level *l, u32 y, u32 z) {
  struct spirv *const s = a->s;
  return spv_add(s, l->from, row(a, spv_add(s, spv_add(s, y, spv_shr(s, l->within, N(16))), spv_mul(s, z, a->layer))));
}
static u32 below(struct spirv *s, u32 v, u32 end) { return spv_compare(s, OpULessThan, v, end); }

/** ld and its like: a texel as it is. */
static void fetch(struct asking *a) {
  struct spirv *const s = a->s;
  const struct gpu_texture *const t = a->t;
  const bool flat = t->type == TEXTURE_BUFFER;
  const u32 x = a->given['u'] != 0 ? a->given['u'] : N(0), y = a->given['v'] == 0 || flat ? N(0) : a->given['v'], z = a->given['r'] == 0 || flat ? N(0) : a->given['r'];
  const u32 lod = a->given['l'] == 0 || flat ? N(0) : a->given['l'], sample = a->given['s'] == 0 || flat ? N(0) : a->given['s'];
  // (Beyond its edges it's 0.)
  for (u32 k = 0; k < 4; k++) {
    u32 v = 0;
    if (a->wanted >> k & 1) spv_store(s, a->got[k], N(selected(a, k, &v) ? 0 : v));
  }
  const u32 deep = t->flags & TEXTURE_LEVELS ? spv_if(s, below(s, lod, a->levels)) : 0;
  const struct level l = level_at(a, deep != 0 ? lod : N(0));
  u32 inside = spv_both(s, below(s, x, l.width), below(s, y, l.height));
  u32 v;
  if (!spv_known(s, z, &v) || v != 0) inside = spv_both(s, inside, below(s, z, a->layers));
  inside = spv_both(s, inside, below(s, sample, N(t->samples)));
  if (deep == 0) inside = spv_both(s, inside, spv_compare(s, OpIEqual, lod, N(0)));
  const u32 good = spv_if(s, inside);
  u32 far, there, words[4];
  // (A buffer's texels are `pitch` bytes apart, however large they are.)
  if (flat) far = spv_add(s, l.from, spv_mul(s, x, a->pitch));
  else far = spv_add(s, row_of(a, &l, y, z), column_of(a, &l, x));
  if (t->samples > 1) far = spv_add(s, far, spread_bits(s, sample, t->w, 2));
  const u32 place = place_of(a, far, &there), yes = spv_label(s), no = spv_label(s), merge = spv_label(s);
  spv_fork(s, there, yes, no, merge);
  spv_at(s, no);
  not_there(a, far);
  spv_goto(s, merge);
  spv_at(s, yes);
  words_at(a, place, words);
  for (u32 k = 0; k < 4; k++) {
    u32 which;
    if ((a->wanted >> k & 1) && selected(a, k, &which)) spv_store(s, a->got[k], component(a, words, which));
  }
  spv_goto(s, merge);
  spv_at(s, merge);
  spv_fi(s, good);
  when_done(s, deep);
}

// ------------------------------------------------------------ what's asked of it

/** resinfo. */
static void size_of(struct asking *a) {
  struct spirv *const s = a->s;
  const bool flat = a->t->type == TEXTURE_BUFFER;
  const u32 lod = a->given['l'] == 0 || flat ? N(0) : a->given['l'], there = below(s, lod, a->levels);
  for (u32 k = 0; k < 4; k++)
    if (a->wanted >> k & 1) spv_store(s, a->got[k], k == 3 ? flat ? N(1) : a->levels : N(0));
  const u32 good = spv_if(s, there);
  const struct level l = level_at(a, lod);
  const u32 all[3] = {l.width, flat ? N(0) : l.height, a->t->flags & TEXTURE_ARRAY ? a->layers : N(0)};
  for (u32 k = 0; k < 3; k++)
    if (a->wanted >> k & 1) spv_store(s, a->got[k], all[k]);
  spv_fi(s, good);
}
/** Which plane each sample's color is in, all in their own; and how many samples there are. */
static void planes_of(struct asking *a) {
  struct spirv *const s = a->s;
  const u32 n = a->t->samples;
  const u32 first = n == 2 ? 2 : n == 4 ? 0xe4 : n == 8 ? 0xfac688 : 0x76543210;
  u32 all[4] = {0};
  if (a->f.kind->work == ASK_SAMPLES) all[0] = n;
  else if (a->t->flags & TEXTURE_PLANES) all[0] = first, all[1] = n == 16 ? 0xfedcba98 : 0;
  for (u32 k = 0; k < 4; k++)
    if (a->wanted >> k & 1) spv_store(s, a->got[k], N(all[k]));
}

// ---------------------------------------------------------------- all together

static const struct gpu_texture *texture_of(const struct gc *g, u32 ip) {
  for (u32 n = 0; n < g->a->textures_n; n++)
    if (g->a->textures[n].ip == ip) return &g->a->textures[n];
  return NULL;
}
bool gc_samples(const struct gc *g, const struct inst *i, u32 ip) {
  const struct gpu_texture *const t = g->textured && i->function == TO_SAMPLER ? texture_of(g, ip) : NULL;
  if (t == NULL || t->place >= GPU_BOUND || i->descriptor_in_a0 || i->bindless || i->ends || i->predicate > P_NORMAL) return false;
  const struct lie f = lie_of(i->descriptor, i->second_length);
  // (With fewer registers than it says.)
  if ((f.given == 0 && f.kind->work != ASK_SAMPLES) || f.back == 0 || i->src[0].nr + FIELD(i->descriptor, 28, 25) > g->a->grfs || i->src[1].nr + i->second_length > g->a->grfs ||
      i->dst.nr + FIELD(i->descriptor, 24, 20) > g->a->grfs)
    return false;
  return gpu_code_samples(g->a->can, t, i->descriptor, i->first, i->lanes, g->a->cr0);
}
/** Where register n of a message's is. */
static u32 register_of(const struct inst *i, u32 n) {
  const u32 first = FIELD(i->descriptor, 28, 25);
  return n < first ? i->src[0].nr + n : i->src[1].nr + n - first;
}
/** Where each lane's part of a register (or two) is, of `size` bytes each. */
static void lanes_at(const struct gc *g, const struct inst *i, u32 grf, u32 size, i32 *at) {
  for (u32 n = 0; n < LANES; n++) at[n] = n >= i->first && n < (u32)i->first + i->lanes && n < g->a->lanes ? (i32)(grf * GRF_BYTES + (n - i->first) * size) : -1;
}
/** A parameter as it's worked with. */
static u32 parameter(struct asking *a, u32 raw) {
  struct spirv *const s = a->s;
  if (!a->f.small) return raw;
  const bool whole = a->f.kind->work == FETCH || a->f.kind->work == ASK_SIZE || a->f.kind->work == ASK_PLANES;
  return whole ? spv_sar(s, spv_shl(s, raw, N(16)), N(16)) : bits_of(s, gc_single_of_half(a->g, raw));
}

void gc_sample(struct gc *g, const struct gc_step *step, const struct gc_block *b, u32 k) {
  struct spirv *const s = &g->s;
  const struct inst *const i = &step->i;
  struct asking asked = {.g = g, .s = s, .i = i, .t = texture_of(g, step->ip), .f = lie_of(i->descriptor, i->second_length)}, *const a = &asked;
  const struct lie *const f = &a->f;
  const bool one = i->lanes == 1;
  if (i->first + i->lanes > g->a->lanes) {
    gc_fail(g, "a message of more lanes than the thread has");
    return;
  }
  // Which lanes, and of whom what was there before is kept: as send_by_lane() has it. One lane's is worked out by all.
  const u32 active = one ? 0 : gl_runs(g, i), predicate = one ? 0 : gl_predicate(g, i);
  const u32 whole = !one || (i->no_mask && i->predicate == P_NONE) ? 0 : spv_compare(s, OpINotEqual, gc_mask(g, i), N(0));
  u32 mine = one ? spv_bool(s, true) : gl_among(g, (u32)(((1ull << i->lanes) - 1) << i->first)), kept = whole;
  if (active != 0) mine = spv_both(s, mine, active);
  if (predicate != 0) mine = spv_both(s, mine, predicate);
  if (whole != 0) mine = spv_both(s, mine, whole);
  if (!one) {
    const u32 idle = step->idle_kept ? active : 0, off = step->off_kept ? predicate : 0;
    kept = idle != 0 && off != 0 ? spv_both(s, idle, off) : idle | off;
  }
  i32 at[LANES];
  const u32 size = f->small ? 2 : 4;
  for (u32 n = 0; f->kind->parameters[n] != 0 && n < f->given; n++) {
    const u32 name = (u32)f->kind->parameters[n], grf = register_of(i, f->header + n * f->grfs);
    if (name == '_') continue;
    lanes_at(g, i, grf, size, at);
    a->given[name] = parameter(a, one ? gc_bits(g, at[i->first], size) : gl_read(g, at, size));
  }
  const u32 back = i->dst.file != GRF ? 0 : f->back < 4 ? f->back : 4;
  a->wanted = BIT(back) - 1;
  for (u32 n = 0; n < back; n++) {
    a->got[n] = spv_local(s, T(U32_));
    spv_store(s, a->got[n], spv_undef(s, T(U32_)));
  }
  a->bad = spv_local(s, T(U32_));
  spv_store(s, a->bad, N(ONES));
  if (g->missing == 0) g->missing = spv_local_of(s, T(U64_), L(0));
  a->missing = g->missing;
  if (a->t->type == TEXTURE_NONE) {
    for (u32 n = 0; n < back; n++) spv_store(s, a->got[n], N(0));
  } else {
    a->bound = gc_push(g, offsetof(struct gpu_push, bound), U64_);
    if (g->apart != 0) a->bound = add64(s, a->bound, g->apart);
    if (a->t->place != 0) a->bound = add64(s, a->bound, L(a->t->place * sizeof(struct gpu_bound)));
    const u32 first = bound_words(a, 0), second = bound_words(a, 16);
    a->regions = MAKE(s, OpBitcast, T(U64_), MAKE(s, OpCompositeConstruct, T(V2_), part(s, first, 0), part(s, first, 1)));
    a->levels = part(s, second, 0);
    a->layers = part(s, second, 1);
    a->layer = part(s, second, 2);
    a->pitch = part(s, second, 3);
    // (If it isn't there that's for the CPU, all of it.)
    const u32 none = spv_compare(s, OpIEqual, a->levels, N(0)), yes = spv_label(s), no = spv_label(s), merge = spv_label(s);
    spv_fork(s, spv_both(s, mine, none), no, yes, merge);
    spv_at(s, no);
    spv_store(s, a->bad, N(GPU_ODD));
    spv_goto(s, merge);
    spv_at(s, yes);
    const u32 does = spv_if(s, mine);
    switch (f->kind->work) {
    case FETCH: fetch(a); break;
    case ASK_SIZE: size_of(a); break;
    default: planes_of(a);
    }
    spv_fi(s, does);
    spv_goto(s, merge);
    spv_at(s, merge);
    gc_stop_if_any(g, a->bad, a->missing, N(0), b, k);
  }
  for (u32 n = 0; n < back; n++) {
    u32 v = spv_load(s, T(U32_), a->got[n]);
    const u32 room = f->small_back ? 2 : 4, grf = i->dst.nr + n * (f->small_back || f->lanes == 16 ? 1 : 2);
    const bool floats = a->t->flags & TEXTURE_FLOATS || a->t->type == TEXTURE_NONE;
    if (f->small_back) v = floats ? gc_half_of_single(g, float_of(s, v)) : spv_and(s, v, N(0xffff));
    lanes_at(g, i, grf, room, at);
    if (one) gc_put(g, at[i->first], room, v, kept);
    else gl_write(g, at, room, v, kept);
  }
}

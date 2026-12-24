// The sampler for eight lanes at once, on x86-64 CPUs with AVX2, FMA and
// halves (x86-64-v3): what's usual of sampler.c's, which has to come to the
// same to the last bit (tests/sampler.c).
//
// What a message, its sampler and its surface say is looked at once, and kept
// as a plan: which registers have what, how a texel's place becomes an
// address, and what each component is made of. A plan is for just those
// states, which are compared each time: so it's never an old one.
//
// Nothing is said in here, and there are no faults: a message with an address
// that isn't there, or with anything else that's odd, is sampler.c's, all of
// it; and so are lanes whose coordinates are no numbers, or are far away.
#ifdef __x86_64__
#include "sampler.h"
#include <immintrin.h>
#include <math.h>
#include <stdlib.h>
#pragma STDC FP_CONTRACT OFF

// -------------------------------------------------------------------- plans

/** What a component of a texel is made of: some bits of one of its words. */
enum made {
  NOTHING,
  /** 1: a float, or a whole number. */
  ALL,
  /** A normalized number: multiplied so that it's what a division would give. */
  PART,
  PART_SIGNED,
  /** Looked up: sRGB. */
  TABLE,
  HALF,
  /** A small float without a sign, which is a half's upper bits. */
  SMALL,
  BITS,
  BITS_SIGNED,
  /** A whole number as a float, times something. */
  COUNTED,
  COUNTED_SIGNED,
  /** Nine bits, whose exponent is the word's upper five. */
  SHARED,
};
struct component {
  u8 made, word, at, bits;
  float by, rest;
  const float *table;
};
/** Which bits of a number go where in an address: up to four groups of them. */
struct spreading {
  u32 mask[4], up[4];
};
enum { NONE = 255 };
struct key {
  u64 stamp;
  u32 state[4], descriptor, sizes, width, header;
  union texel border;
};
struct plan {
  struct key key;
  /** There's a plan for this; else it's sampler.c's. */
  bool good;
  const struct surface *s;
  enum work work;
  // The message.
  /** Which register of the payload has a parameter; NONE: it's all 0. */
  u8 u, v, r, ai, bias, lod, mlod, ref, change[2][3], move, sample;
  bool small, small_back;
  /** Bits of a level or bias that aren't. */
  u32 not_level;
  /** What the move's register has: bits for each axis, from which on, and how many axes. */
  u8 move_bits, move_from, move_axes;
  /** r's register has a whole number in its lowest bits, and so has ai's: in how many. */
  u8 r_bits, ai_bits;
  i32 moved[3];
  u32 lanes, back;
  /** Components that go back: of what's sampled the first to the fourth, or 4: 0, 5: 1. */
  u8 give[4], give_n;
  u32 one;
  // The sampler.
  u8 axes, min, mag, mip, wrap[3], shadow, reduction;
  bool compares, texels, implicit, changes, bordered;
  /** The level matters, or only (or also) how many probes there are. */
  bool leveled, probes;
  float add, low, high, least, last, most_probes;
  // The surface.
  bool quick, cube, deep, array, floats, one_level, power[3];
  float size[3];
  i32 last_layer;
  u32 first_layer, layers, first_level, levels, samples, layer, width, height;
  /** By level: its size, and where it begins. (Sixteen, so that they can be looked up.) */
  u32 w[16], h[16], d[16], x[16], y[16], z[16];
  u64 base;
  u32 skip, bytes_log2, bytes;
  bool tiled;
  u32 tile_across, tile_down, tile_deep, tile_bits, stride;
  struct spreading across, down, deeper;
  // The format.
  const struct format *format;
  struct format raw;
  bool blocks;
  /** Its texels are four bytes, each a component; and they are numbers of which no filter makes anything else if it's between none. */
  bool eights, calm;
  struct component c[4];
  /** Which of those are asked for, a bit each. */
  u32 wants;
};

/** A compressed block that was decoded, by its bytes and its format. */
struct block {
  u64 bytes[2];
  u32 format;
  float t[16][4];
} __attribute__((aligned(64)));
enum { PLANS = 64, BLOCKS = 1024 };
/** Each of the host's threads has its own. */
struct kept {
  struct plan plan[PLANS];
  struct block block[BLOCKS];
  /** The last logarithm that was worked out: neighbours often have the same. */
  float log_of, log;
};
static _Thread_local struct kept *mine;

/** sRGB's numbers of 1 to 10 bits, made linear. */
static float unsrgb[11][1024];
static __attribute__((constructor)) void tables(void) {
  for (u32 n = 1; n <= 10; n++)
    for (u32 v = 0; v < 1u << n; v++) unsrgb[n][v] = srgb_to_linear((float)((double)v / (double)((1u << n) - 1)));
}

static struct spreading spreading_of(const char *bits, char letter) {
  struct spreading s = {{0}, {0}};
  u32 n = 0, groups = 0;
  for (u32 i = 0; bits[i] != 0; i++) {
    if (bits[i] != letter) continue;
    if (groups == 0 || s.up[groups - 1] != i - n) {
      if (groups == 4) bug("a tiling's bits are in too many places");
      s.up[groups++] = i - n;
    }
    s.mask[groups - 1] |= BIT(n);
    n++;
  }
  return s;
}
/** false: it's of a kind that's looked at one after the other. */
static bool component_of(const struct format *f, u32 i, struct component *c) {
  const bool floats = format_is_float(f);
  const u32 from = f->spread == SPREAD_NONE || (f->spread == SPREAD_LUMINANCE && i == 3) ? i : 0;
  const struct channel *h = &f->c[from];
  *c = (struct component){.made = NOTHING, .word = h->at / 32, .at = h->at % 32, .bits = h->bits, .by = 1};
  const u32 n = h->bits;
  if (h->type == CH_NONE) {
    c->made = from == 3 ? ALL : NOTHING;
    c->at = c->bits = c->word = 0;
    return true;
  }
  if (n < (h->type == CH_SN ? 2 : 1) || h->at % 32 + n > 32) return false;
  // (1 / n isn't quite that as a float, and `rest` is what it lacks: with it the product is what's nearest, for every number up to 24 bits.)
  const double all = (double)((1ull << (h->type == CH_SN ? n - 1 : n)) - 1);
  switch (h->type) {
  case CH_UN:
  case CH_SN:
    if (n > 24) return false;
    if (f->srgb && from < 3) {
      if (n > 10 || h->type == CH_SN) return false;
      c->made = TABLE;
      c->table = unsrgb[n];
      return true;
    }
    c->made = h->type == CH_UN ? PART : PART_SIGNED;
    c->by = (float)(1 / all);
    c->rest = (float)(1 / all - (double)c->by);
    return true;
  case CH_SF: c->made = n == 16 ? HALF : BITS; return !f->srgb && (n == 16 || n == 32);
  case CH_UF: c->made = f->number == 237 ? SHARED : SMALL; return !f->srgb;
  case CH_UI: c->made = BITS; return floats == false;
  case CH_SI: c->made = BITS_SIGNED; return true;
  case CH_US: c->made = COUNTED; return n < 32;
  case CH_SS: c->made = COUNTED_SIGNED; return true;
  case CH_SX:
    c->made = COUNTED_SIGNED;
    c->by = 1.0f / 65536;
    return true;
  default: return false;
  }
}

/** Where things are, and that no address of a texel is further from the base than 2 GiB. */
static bool lay(struct plan *p, const struct surface *s) {
  p->bytes = s->bytes;
  if (s->bytes == 0 || (s->bytes & (s->bytes - 1)) != 0 || s->bytes > 16) return false;
  p->bytes_log2 = (u32)__builtin_ctz(s->bytes);
  p->tiled = s->tiling != NULL;
  if (s->base % s->bytes != 0) return false;
  p->base = s->base & ~(u64)(PAGE - 1);
  p->skip = (u32)(s->base % PAGE);
  if (s->type == TYPE_BUFFER) {
    if (s->pitch % s->bytes != 0) return false;
    return (u64)s->width * s->pitch < BIT64(31) - PAGE;
  }
  const u32 across = s->format->across, down = s->format->down;
  u64 most_x = 0, most_y = 0, most_z = 0;
  for (u32 l = s->first_level; l < s->first_level + s->levels; l++) {
    p->w[l] = minified(s->width, l);
    p->h[l] = s->type == TYPE_1D ? 1 : minified(s->height, l);
    p->d[l] = s->type == TYPE_3D ? minified(s->depth, l) : s->layers;
    p->x[l] = s->at[l].x;
    p->y[l] = s->at[l].y;
    p->z[l] = s->at[l].z;
    most_x = most(most_x, p->x[l] + p->w[l] / across + 1);
    most_y = most(most_y, p->y[l] + p->h[l] / down + 1);
    most_z = most(most_z, p->z[l] + p->d[l] + p->first_layer);
  }
  p->layer = s->layer;
  if (!p->tiled) {
    // (A line's layers are so many texels apart.)
    p->stride = s->type == TYPE_1D ? s->bytes : s->pitch;
    if (p->stride % s->bytes != 0) return false;
    if (s->type == TYPE_1D) memset(p->y, 0, sizeof p->y);
    return most_x * s->bytes + (most_z * s->layer + most_y) * p->stride < BIT64(31) - PAGE;
  }
  const struct tiling *t = s->tiling;
  p->tile_across = t->u;
  p->tile_down = t->v;
  p->tile_deep = t->r;
  p->tile_bits = t->u + t->v + t->r + t->s;
  const u64 stride = (u64)s->pitch << (t->v + t->r + t->s);
  p->across = spreading_of(t->bits, 'u');
  p->down = spreading_of(t->bits, 'v');
  p->deeper = spreading_of(t->bits, t->r > 0 ? 'r' : 's');
  const u64 rows = (most_z + 1) * s->layer + most_y;
  p->stride = (u32)stride;
  return ((rows >> t->v) + 1) * stride + (((most_x * s->bytes >> t->u) + 1) << p->tile_bits) < BIT64(31) - PAGE;
}

/** Makes a plan: p->good says whether there's one. */
static void make(struct plan *p, struct worker *w, const struct user *user, const struct message *m, const struct surface *s, u64 state) {
  const u32 desc = m->descriptor, type = SAMPLER_TYPE(desc), mode = SAMPLER_MODE(desc);
  const struct message_kind *const k = &KINDS[type];
  const bool header = desc >> 19 & 1, wide = mode == 2 || mode == 6;
  const struct key key = p->key;
  memset(p, 0, sizeof *p);
  p->key = key;
  p->s = s;
  p->work = k->kind;
  p->small = mode >= 5;
  p->small_back = desc >> 30 & 1;
  p->lanes = wide ? 32 : 16;
  p->floats = s->floats;
  p->array = s->array;
  p->first_level = s->first_level;
  p->levels = s->levels;
  p->samples = s->samples;
  p->width = s->width;
  p->height = s->height;
  p->layers = s->layers;
  p->first_layer = s->type == TYPE_3D ? 0 : s->first_layer;

  // What sampler.c has something to say of, and what isn't done here.
  const bool samples = k->kind == SAMPLE || k->kind == GATHER;
  if (!samples && k->kind != FETCH) return;
  if (s->type == TYPE_NULL || s->type == TYPE_SCRATCH || s->format == NULL) return;
  if (s->type == TYPE_BUFFER ? samples || s->format->codec != PLAIN : s->format->codec > BC6_7) return;
  if (s->samples > 1 && (samples || s->interleaved || s->format->codec != PLAIN)) return;
  if (s->type == TYPE_3D && k->kind == GATHER) return;
  if (s->type == TYPE_1D && k->kind == FETCH && k->parameters[1] != V) return;
  if (s->type != TYPE_BUFFER && (s->first_level + s->levels > LEVELS || s->layers == 0)) return;

  // Parameters.
  const u32 grfs = p->small ? 1 : wide ? 2 : 1, given = (m->from_grfs[0] + m->from_grfs[1] - header) / grfs;
  u32 n = 0;
  while (k->parameters[n] != END) n++;
  if (given == 0 || given > n) return;
  u8 reg[PARAMETERS];
  memset(reg, NONE, sizeof reg);
  for (u32 i = 0; i < given; i++) reg[k->parameters[i]] = (u8)(header + i * grfs);
  p->u = reg[U], p->v = reg[V], p->r = reg[R], p->ai = reg[AI];
  p->bias = reg[BIAS], p->lod = reg[LOD], p->mlod = reg[MLOD], p->ref = reg[REF];
  p->change[0][0] = reg[DUDX], p->change[0][1] = reg[DVDX], p->change[0][2] = reg[DRDX];
  p->change[1][0] = reg[DUDY], p->change[1][1] = reg[DVDY], p->change[1][2] = reg[DRDY];
  p->sample = reg[SI];
  p->move = NONE;
  static const struct {
    u8 name, bits, from, axes;
  } MOVES[] = {{OFFUVR4, 4, 0, 3}, {OFFUV6, 6, 0, 2}, {OFFUVR6, 6, 0, 3}, {BIAS_OFF4, 4, 0, 3}, {BIAS_OFF6, 6, 0, 2}, {LOD_OFF4, 4, 0, 3}, {LOD_OFF6, 6, 0, 2},
               {OFF4_R, 4, 12, 3}, {OFF6_R, 6, 12, 2}};
  bool moves = false;
  for (u32 i = 0; i < n; i++)
    for (u32 q = 0; q < COUNT(MOVES); q++) {
      if (k->parameters[i] != MOVES[q].name) continue;
      if (moves || p->small || k->kind == FETCH) return;
      moves = true;
      const u8 at = p->move = reg[MOVES[q].name];
      p->move_bits = MOVES[q].bits;
      p->move_from = MOVES[q].from;
      p->move_axes = MOVES[q].axes;
      if (MOVES[q].name == BIAS_OFF4 || MOVES[q].name == BIAS_OFF6) p->bias = at, p->not_level = 0xfff;
      if (MOVES[q].name == LOD_OFF4 || MOVES[q].name == LOD_OFF6) p->lod = at, p->not_level = 0xfff;
      if (MOVES[q].from == 12) p->r = at, p->r_bits = 12;
      // (One that was left out is a move by nothing: not what the header says.)
      if (at == NONE) return;
    }
  if (type == 20 && s->array && s->type == TYPE_2D) p->r_bits = 9;
  bool numbered = false;
  for (u32 i = 0; i < n; i++) numbered |= k->parameters[i] == AI;
  if (s->type == TYPE_CUBE && s->array && k->kind == SAMPLE && (reg[LOD] != NONE || reg[BIAS] != NONE)) {
    // (A cube's number is in the lowest bits of these, unless it has a parameter of its own. As halves they're taken for 0.)
    p->not_level |= 511;
    if (p->small) p->lod = p->bias = NONE;
    else if (!numbered) {
      p->ai = reg[LOD] != NONE ? reg[LOD] : reg[BIAS];
      p->ai_bits = 9;
    }
  }
  if (p->r_bits != 0 && p->small) return;

  // What comes back.
  const u32 h2 = p->key.header;
  p->back = (p->small_back ? 1 : wide ? 2 : 1) * GRF_BYTES;
  p->moved[0] = (i32)(h2 << 20) >> 28;
  p->moved[1] = (i32)(h2 << 24) >> 28;
  p->moved[2] = (i32)(h2 << 28) >> 28;
  for (u32 i = 0; i < 4; i++)
    if (k->kind == GATHER || !(h2 >> (12 + i) & 1)) p->give[p->give_n++] = (u8)i;
  p->give_n = (u8)least(p->give_n, m->to_grfs * GRF_BYTES / p->back);
  if (p->give_n == 0) return;
  p->one = s->floats ? as_bits(1) : 1;
  p->compares = k->compares;
  if (k->kind == GATHER) {
    const u32 one = s->select[k->compares ? 0 : FIELD(h2, 17, 16)];
    // (`give` is which of the four texels; `wants` which of their components.)
    p->wants = one >= 4 ? BIT(one - 4) : 0;
    if (k->compares) p->wants = 1;
    else if (one < 4) return;
  } else
    for (u32 i = 0; i < p->give_n; i++) {
      const u32 one = k->compares ? 4 : s->select[p->give[i]];
      p->give[i] = (u8)(one >= 4 ? one - 4 : one + 4);
      if (one >= 4) p->wants |= BIT(one - 4);
    }

  // The format.
  p->format = s->format;
  if (samples) {
    struct sampler how;
    if (!sampler_of(w, user->shader, state, &how)) return;
    if (on(p->key.state, SAM_SamplerDisable)) return;
    p->min = how.min, p->mag = how.mag, p->mip = how.mip;
    memcpy(p->wrap, how.wrap, sizeof p->wrap);
    p->shadow = how.shadow;
    p->reduction = how.reduces ? how.reduction : 0;
    p->texels = how.texels;
    p->add = how.bias, p->low = how.low, p->high = how.high, p->most_probes = (float)how.most_probes;
    if (how.skips_srgb && s->format->srgb) {
      p->raw = *s->format;
      p->raw.srgb = 0;
      p->format = &p->raw;
    }
  }
  p->blocks = p->format->codec != PLAIN;
  p->calm = true;
  if (!p->blocks)
    for (u32 i = 0; i < 4; i++) {
      if (!component_of(p->format, i, &p->c[i])) return;
      p->calm &= p->c[i].made <= PART || p->c[i].made == TABLE;
    }
  p->eights = !p->blocks && s->bytes == 4;
  for (u32 i = 0; i < 4 && p->eights; i++) p->eights &= p->c[i].made == PART && p->c[i].bits == 8;
  if (!lay(p, s)) return;

  // How it's filtered.
  p->cube = s->type == TYPE_CUBE;
  p->deep = s->type == TYPE_3D;
  p->axes = s->type == TYPE_1D ? 1 : p->deep ? 3 : 2;
  p->last_layer = (i32)(p->cube ? s->layers / 6 : s->layers) - 1;
  p->least = s->least_level;
  p->last = (float)(s->levels - 1);
  p->implicit = k->implicit;
  p->changes = k->implicit || type == 4 || type == 20 || type == 36;
  p->size[0] = p->texels ? 1 : (float)s->width;
  p->size[1] = p->texels ? 1 : (float)s->height;
  p->size[2] = p->texels ? 1 : (float)s->depth;
  const u32 sizes[3] = {s->width, s->height, s->depth};
  for (u32 i = 0; i < 3; i++) p->power[i] = (sizes[i] & (sizes[i] - 1)) == 0;
  for (u32 i = 0; i < p->axes; i++) p->bordered |= !p->cube && (p->wrap[i] == 4 || p->wrap[i] == 6);
  p->quick = samples && s->type == TYPE_2D && !p->blocks && s->floats && !k->compares && p->reduction < 2;
  p->one_level = s->levels == 1;
  p->probes = p->min == 2 && !p->deep && p->changes && k->kind == SAMPLE;
  if (k->kind == GATHER) {
    static const u8 LEVEL[] = {LOD, LOD_OFF6};
    bool named = k->implicit;
    for (u32 i = 0; i < 2; i++) named |= k->parameters[0] == LEVEL[i] || k->parameters[1] == LEVEL[i];
    p->leveled = named && s->levels > 1;
    // (How many probes there would be changes the level.)
    p->probes = p->leveled && p->min == 2 && p->changes;
  } else
    p->leveled = (p->mip != 0 && s->levels > 1) || p->min != p->mag;
  // (Whole numbers between levels are taken for floats, and most of them are none: which one comes of two of those is the compiler's to say.)
  if (!s->floats && p->mip == 3 && s->levels > 1) return;
  p->good = true;
}

// ------------------------------------------------------------------ vectors

#pragma clang attribute push(__attribute__((target("arch=x86-64-v3"))), apply_to = function)
#define INLINE static inline __attribute__((always_inline))

typedef float floats __attribute__((vector_size(32)));
typedef i32 ints __attribute__((vector_size(32)));
typedef u32 uints __attribute__((vector_size(32)));

INLINE floats all(float x) { return (floats)_mm256_set1_ps(x); }
INLINE ints whole_all(i32 x) { return (ints)_mm256_set1_epi32(x); }
INLINE uints word_all(u32 x) { return (uints)_mm256_set1_epi32((i32)x); }
/** Where mask is all ones a, where it's 0 b. */
INLINE floats choose(ints mask, floats a, floats b) { return (floats)_mm256_blendv_ps((__m256)b, (__m256)a, (__m256)mask); }
INLINE ints choose_whole(ints mask, ints a, ints b) { return (ints)_mm256_blendv_epi8((__m256i)b, (__m256i)a, (__m256i)mask); }
INLINE bool none(ints mask) { return _mm256_testz_si256((__m256i)mask, (__m256i)mask); }
INLINE u32 bits_of(ints mask) { return (u32)_mm256_movemask_ps((__m256)mask); }
INLINE ints mask_of(u32 bits) {
  const ints each = {1, 2, 4, 8, 16, 32, 64, 128};
  return (whole_all((i32)bits) & each) == each;
}
INLINE floats to_floats(ints x) { return (floats)_mm256_cvtepi32_ps((__m256i)x); }
/** (Of one that isn't in range it's something or other.) */
INLINE ints to_ints(floats x) { return (ints)_mm256_cvttps_epi32((__m256)x); }
INLINE floats down(floats x) { return (floats)_mm256_floor_ps((__m256)x); }
INLINE floats even(floats x) { return (floats)_mm256_round_ps((__m256)x, _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC); }
INLINE floats size_of(floats x) { return (floats)((ints)x & 0x7fffffff); }
INLINE uints up_by(uints x, u32 n) { return (uints)_mm256_sll_epi32((__m256i)x, _mm_cvtsi32_si128((i32)n)); }
INLINE uints down_by(uints x, u32 n) { return (uints)_mm256_srl_epi32((__m256i)x, _mm_cvtsi32_si128((i32)n)); }
/** The numbers of a table of sixteen. */
INLINE ints look_up(const u32 table[16], ints i) {
  const __m256i a = _mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i *)(const void *)table), (__m256i)i),
                b = _mm256_permutevar8x32_epi32(_mm256_loadu_si256((const __m256i *)(const void *)(table + 8)), (__m256i)i);
  return (ints)_mm256_blendv_ps((__m256)a, (__m256)b, (__m256)(i << 28));
}

/** What's worked on: a message, and what it met. */
struct call {
  const struct plan *p;
  struct reach *r;
  const u8 *payload[2];
  u32 first_n;
  /** An address isn't there: all of it is sampler.c's. */
  bool missing;
  /** Lanes that are. */
  u32 odd;
};
/** Where eight lanes sample: coordinates (or the layer), what's compared, and what they're moved by. */
struct spots {
  floats u, v, r, ref;
  ints layer, move[3];
};
/** What the level is like that each lane looks at. */
struct sizes {
  ints w, h, d, x, y, z;
};
INLINE void sizes_of(const struct plan *p, ints level, struct sizes *s) {
  if (p->one_level) {
    const u32 l = p->first_level;
    s->w = whole_all((i32)p->w[l]), s->h = whole_all((i32)p->h[l]), s->d = whole_all((i32)p->d[l]);
    s->x = whole_all((i32)p->x[l]), s->y = whole_all((i32)p->y[l]), s->z = whole_all((i32)p->z[l]);
    return;
  }
  s->w = look_up(p->w, level), s->h = look_up(p->h, level), s->d = look_up(p->d, level);
  s->x = look_up(p->x, level), s->y = look_up(p->y, level), s->z = look_up(p->z, level);
}

/** A parameter of lanes from `from` on, as it is in registers. */
static const u8 nothing[2 * GRF_BYTES + 32];
INLINE const u8 *register_at(const struct call *k, u32 reg) {
  return reg == NONE ? nothing : reg < k->first_n ? k->payload[0] + reg * GRF_BYTES : k->payload[1] + (reg - k->first_n) * GRF_BYTES;
}
INLINE floats number(const struct call *k, u32 reg, u32 from) {
  const u8 *at = register_at(k, reg);
  if (k->p->small) return (floats)_mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(const void *)(at + from * 2)));
  return (floats)_mm256_loadu_ps((const float *)(const void *)(at + from * 4));
}
INLINE ints whole_number(const struct call *k, u32 reg, u32 from) {
  const u8 *at = register_at(k, reg);
  if (k->p->small) return (ints)_mm256_cvtepi16_epi32(_mm_loadu_si128((const __m128i *)(const void *)(at + from * 2)));
  return (ints)_mm256_loadu_si256((const __m256i *)(const void *)(at + from * 4));
}

// ------------------------------------------------------------------ places

/** What's left of x by n, never below 0. (x and n are exact as floats.) */
INLINE ints rest_of(ints x, ints n) {
  ints r = x - to_ints(down(to_floats(x) / to_floats(n))) * n;
  r += (r < 0) & n;
  return r - ((r >= n) & n);
}
/** sampler_wrapped(). */
INLINE ints wrapped(u32 mode, ints x, ints n, bool power) {
  const ints out = (x < 0) | (x >= n);
  if (none(out)) return x;
  ints y;
  switch (mode) {
  case 0: return power ? x & (n - 1) : choose_whole(out, rest_of(x, n), x);
  case 1: {
    const ints m = rest_of(x, 2 * n);
    y = choose_whole(m < n, m, 2 * n - 1 - m);
    break;
  }
  case 4:
  case 6: return x | out;
  case 5:
    y = choose_whole(x < 0, -1 - x, x);
    y = choose_whole(y < n, y, n - 1);
    break;
  case 7: {
    // (Of one texel there's only that: of nothing, anything is left.)
    const ints one = n == 1, round = choose_whole(one, whole_all(1), 2 * n - 2), m = rest_of(x, round);
    y = choose_whole(m < n, m, 2 * n - 2 - m) & ~one;
    break;
  }
  default: y = choose_whole(x < 0, whole_all(0), n - 1);
  }
  return choose_whole(out, y, x);
}
/** The two texels a place is between, and how far it is from the first: in 1/256. */
INLINE void between(floats x, ints move, ints *first, floats *part) {
  // floor((x - 0.5) * 256 + 0.5), without what's lost of a small number beside a large one.
  const floats y = x * 256, whole = down(y);
  const ints fixed = to_ints(whole) - (ints)(y - whole >= 0.5f) - 128;
  *first = (fixed >> 8) + move;
  *part = to_floats(fixed & 255) * (1.0f / 256);
}
/** Which lanes' coordinates are near enough for all this. */
INLINE ints not_far(floats x) { return (x >= -100000.0f) & (x < 100000.0f); }

INLINE uints spread(const struct spreading *s, uints x) {
  return up_by(x & s->mask[0], s->up[0]) | up_by(x & s->mask[1], s->up[1]) | up_by(x & s->mask[2], s->up[2]) | up_by(x & s->mask[3], s->up[3]);
}
/** What a texel's column (or a block's) adds to its address, and what its row does. */
INLINE uints column(const struct plan *p, ints x, bool tiled) {
  const uints at = up_by((uints)x, p->bytes_log2);
  if (!tiled) return at;
  return up_by(down_by(at, p->tile_across), p->tile_bits) | spread(&p->across, at);
}
INLINE uints row(const struct plan *p, ints y, ints z, bool tiled) {
  uints in = {0}, deep = (uints)z;
  if (tiled && p->tile_deep > 0) {
    in = spread(&p->deeper, deep);
    deep = down_by(deep, p->tile_deep);
  }
  const uints at = deep * p->layer + (uints)y;
  if (!tiled) return at * p->stride;
  return down_by(at, p->tile_down) * p->stride + (in | spread(&p->down, at));
}

// ------------------------------------------------------------------- memory

/** Where a page is, by its number from the surface's first on; NULL: nowhere, and k->missing. */
static const u8 *page_at(struct call *k, u32 page) {
  const u64 va = k->p->base + (u64)page * PAGE, number = (va & 0xffffffffffffull) / PAGE;
  const u32 i = (u32)(number ^ number >> 8) % REACH;
  if (k->r->seen[false][i].page == number + 1) return k->r->seen[false][i].at;
  const u8 *p = reach_look(k->r, va);
  if (p == NULL) k->missing = true;
  return p;
}
/** The texels of a corner of eight lanes: how far from the surface's base they are, and which lanes want one. */
struct corner {
  uints at;
  u32 lanes;
};
/** Where each of them is in the host's memory; lanes that want none have zeros. */
static bool find(struct call *k, const struct corner *c, u32 n, const u8 *to[][8]) {
  u32 last = ONES;
  const u8 *page = NULL;
  for (u32 i = 0; i < n; i++) {
    u32 at[8];
    _mm256_storeu_si256((__m256i *)(void *)at, (__m256i)c[i].at);
    for (u32 l = 0; l < 8; l++) to[i][l] = nothing;
    for (u32 m = c[i].lanes; m != 0; m &= m - 1) {
      const u32 l = (u32)__builtin_ctz(m);
      if (at[l] / PAGE != last) {
        last = at[l] / PAGE;
        page = page_at(k, last);
        if (page == NULL) return false;
      }
      to[i][l] = page + at[l] % PAGE;
    }
  }
  return true;
}
/** A texel's words for each lane. */
INLINE uints four_bytes(const u8 *const at[8]) {
  __m128i a = _mm_loadu_si32(at[0]), b = _mm_loadu_si32(at[4]);
  a = _mm_insert_epi32(a, *(const int *)(const void *)at[1], 1);
  a = _mm_insert_epi32(a, *(const int *)(const void *)at[2], 2);
  a = _mm_insert_epi32(a, *(const int *)(const void *)at[3], 3);
  b = _mm_insert_epi32(b, *(const int *)(const void *)at[5], 1);
  b = _mm_insert_epi32(b, *(const int *)(const void *)at[6], 2);
  b = _mm_insert_epi32(b, *(const int *)(const void *)at[7], 3);
  return (uints)_mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 1);
}
/** Four rows of four lanes each, twice, as four columns. */
INLINE void turned(const u8 *const at[8], uints w[4]) {
  __m256 r[4];
  for (u32 i = 0; i < 4; i++)
    r[i] = _mm256_insertf128_ps(_mm256_castps128_ps256(_mm_loadu_ps((const float *)(const void *)at[i])), _mm_loadu_ps((const float *)(const void *)at[i + 4]), 1);
  const __m256 a = _mm256_unpacklo_ps(r[0], r[1]), b = _mm256_unpackhi_ps(r[0], r[1]), c = _mm256_unpacklo_ps(r[2], r[3]), d = _mm256_unpackhi_ps(r[2], r[3]);
  w[0] = (uints)_mm256_shuffle_ps(a, c, 0x44);
  w[1] = (uints)_mm256_shuffle_ps(a, c, 0xee);
  w[2] = (uints)_mm256_shuffle_ps(b, d, 0x44);
  w[3] = (uints)_mm256_shuffle_ps(b, d, 0xee);
}
INLINE void words(const u8 *const at[8], u32 bytes, uints w[4]) {
  switch (bytes) {
  case 1: w[0] = (uints){*at[0], *at[1], *at[2], *at[3], *at[4], *at[5], *at[6], *at[7]}; break;
  case 2: {
    u16 h[8];
    for (u32 l = 0; l < 8; l++) memcpy(&h[l], at[l], 2);
    w[0] = (uints)_mm256_cvtepu16_epi32(_mm_loadu_si128((const __m128i *)(const void *)h));
    break;
  }
  case 4: w[0] = four_bytes(at); break;
  case 8: {
    __m256 r[2];
    for (u32 i = 0; i < 2; i++) {
      const __m128i a = _mm_unpacklo_epi64(_mm_loadu_si64(at[i * 2]), _mm_loadu_si64(at[i * 2 + 1])),
                    b = _mm_unpacklo_epi64(_mm_loadu_si64(at[i * 2 + 4]), _mm_loadu_si64(at[i * 2 + 5]));
      r[i] = (__m256)_mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 1);
    }
    w[0] = (uints)_mm256_shuffle_ps(r[0], r[1], 0x88);
    w[1] = (uints)_mm256_shuffle_ps(r[0], r[1], 0xdd);
    break;
  }
  default: turned(at, w);
  }
}

// ------------------------------------------------------------------- texels

INLINE floats from_halves(uints h) {
  const floats f = (floats)_mm256_cvtph_ps(_mm_packus_epi32(_mm256_castsi256_si128((__m256i)h), _mm256_extracti128_si256((__m256i)h, 1)));
  // (The CPU makes a signaling number that's none a quiet one.)
  const ints odd = (ints)(h & 0x7c00) == 0x7c00;
  if (none(odd)) return f;
  return choose(odd, (floats)((h & 0x8000) << 16 | 0x7f800000 | (h & 0x3ff) << 13), f);
}
/** x / 255, of x from 0 to 255: to the nearest float. */
INLINE floats part_of(floats x, float by, float rest) {
  return (floats)_mm256_fmadd_ps((__m256)x, _mm256_set1_ps(by), (__m256)(x * rest));
}
INLINE floats made(const struct plan *p, const struct component *c, const uints w[4]) {
  const uints from = w[c->word];
  const u32 left = 32 - c->bits - c->at, off = 32 - c->bits;
  switch ((enum made)c->made) {
  case NOTHING: return all(0);
  case ALL: return (floats)word_all(p->one);
  case PART: return part_of(to_floats((ints)down_by(up_by(from, left), off)), c->by, c->rest);
  case PART_SIGNED: {
    const floats x = part_of(to_floats((ints)_mm256_sra_epi32((__m256i)up_by(from, left), _mm_cvtsi32_si128((i32)off))), c->by, c->rest);
    return choose(x < -1.0f, all(-1), x);
  }
  case TABLE: return (floats)_mm256_i32gather_ps(c->table, (__m256i)down_by(up_by(from, left), off), 4);
  case HALF: return from_halves(down_by(up_by(from, left), off));
  case SMALL: return from_halves(up_by(down_by(up_by(from, left), off), 15 - c->bits));
  case BITS: return (floats)down_by(up_by(from, left), off);
  case BITS_SIGNED: return (floats)_mm256_sra_epi32((__m256i)up_by(from, left), _mm_cvtsi32_si128((i32)off));
  case COUNTED: return to_floats((ints)down_by(up_by(from, left), off)) * c->by;
  case COUNTED_SIGNED: return to_floats((ints)_mm256_sra_epi32((__m256i)up_by(from, left), _mm_cvtsi32_si128((i32)off))) * c->by;
  case SHARED: return to_floats((ints)down_by(up_by(from, left), off)) * (floats)((down_by(from, 27) + (127 - 24)) << 23);
  }
  return all(0);
}
/** One of the texels of four bytes that there's most of. */
INLINE floats eighth(const struct plan *p, u32 i, uints w) {
  return part_of(to_floats((ints)(down_by(w, p->c[i].at) & 255)), 0x1.010102p-8f, -0x1.fdfdfep-33f);
}

/** A block's texels, decoded: kept, by its bytes, which are looked at each time. */
static const float *block_texels(const struct plan *p, const u8 *from) {
  u64 b[2] = {0};
  memcpy(b, from, p->bytes);
  const u32 format = p->s->format->number << 1 | p->format->srgb;
  const u64 hash = (b[0] ^ b[1] * 0x9e3779b97f4a7c15u ^ format) * 0xff51afd7ed558ccdu;
  struct block *const k = &mine->block[hash >> 54];
  if (k->bytes[0] != b[0] || k->bytes[1] != b[1] || k->format != format + 1) {
    k->bytes[0] = b[0], k->bytes[1] = b[1], k->format = format + 1;
    for (u32 i = 0; i < 16; i++) block_decode(p->format, from, i % 4, i / 4, (union texel *)(void *)k->t[i]);
  }
  return k->t[0];
}
/** The components that are asked for of a corner's texels. sub: which of a block's. */
INLINE void texels(const struct plan *p, const u8 *at[8], u32 lanes, ints sub, floats t[4]) {
  uints w[4];
  if (p->blocks) {
    // (Copied, as the next one's block may take the place of this one's.)
    __m128 one[8];
    u32 which[8];
    _mm256_storeu_si256((__m256i *)(void *)which, (__m256i)sub);
    const u8 *last = NULL;
    const float *block = NULL;
    for (u32 l = 0; l < 8; l++) {
      if (!(lanes >> l & 1)) one[l] = _mm_setzero_ps();
      else {
        if (at[l] != last) {
          last = at[l];
          block = block_texels(p, last);
        }
        one[l] = _mm_loadu_ps(block + which[l] * 4);
      }
      at[l] = (const u8 *)&one[l];
    }
    turned(at, w);
    for (u32 i = 0; i < 4; i++) t[i] = (floats)w[i];
    return;
  }
  words(at, p->bytes, w);
  if (p->eights) {
    for (u32 i = 0; i < 4; i++) t[i] = eighth(p, i, w[0]);
    return;
  }
  for (u32 i = 0; i < 4; i++)
    if (p->wants >> i & 1) t[i] = made(p, &p->c[i], w);
}

// ------------------------------------------------------------------- levels

/** sampler.c's quick_at(): of a flat picture, whose texels are all there. Gives the lanes whose texels aren't. */
INLINE u32 quick(struct call *k, const struct spots *q, const struct sizes *s, u32 lanes, bool linear, floats out[4], bool tiled, bool eights) {
  const struct plan *const p = k->p;
  const floats u = p->texels ? q->u : q->u * to_floats(s->w), v = p->texels ? q->v : q->v * to_floats(s->h);
  const u32 far = lanes & ~bits_of(not_far(u) & not_far(v));
  k->odd |= far;
  lanes &= ~far;
  const ints z = q->layer + (i32)p->first_layer;
  u32 there = lanes;
  struct corner c[4];
  if (!linear) {
    const ints x = wrapped(p->wrap[0], to_ints(down(u)) + q->move[0], s->w, p->power[0]), y = wrapped(p->wrap[1], to_ints(down(v)) + q->move[1], s->h, p->power[1]);
    if (p->bordered) there &= ~bits_of(x | y);
    c[0] = (struct corner){column(p, x + s->x, tiled) + row(p, y + s->y, z, tiled) + p->skip, there};
    const u8 *at[1][8];
    if (!find(k, c, 1, at)) return 0;
    uints w[4];
    words(at[0], eights ? 4 : p->bytes, w);
    for (u32 i = 0; i < 4; i++)
      if (p->wants >> i & 1) out[i] = eights ? eighth(p, i, w[0]) : made(p, &p->c[i], w);
    return lanes & ~there;
  }
  ints x, y;
  floats px, py;
  between(u, q->move[0], &x, &px);
  between(v, q->move[1], &y, &py);
  const ints x1 = wrapped(p->wrap[0], x + 1, s->w, p->power[0]), y1 = wrapped(p->wrap[1], y + 1, s->h, p->power[1]);
  x = wrapped(p->wrap[0], x, s->w, p->power[0]);
  y = wrapped(p->wrap[1], y, s->h, p->power[1]);
  if (p->bordered) there &= ~bits_of(x | y | x1 | y1);
  const uints c0 = column(p, x + s->x, tiled) + p->skip, c1 = column(p, x1 + s->x, tiled) + p->skip, r0 = row(p, y + s->y, z, tiled),
              r1 = row(p, y1 + s->y, z, tiled);
  c[0] = (struct corner){r0 + c0, there};
  c[1] = (struct corner){r0 + c1, there};
  c[2] = (struct corner){r1 + c0, there};
  c[3] = (struct corner){r1 + c1, there};
  const u8 *at[4][8];
  if (!find(k, c, 4, at)) return 0;
  uints w[4][4];
  if (p->calm && none((ints)(px + py) & mask_of(there))) {
    // (Not between any: pixels that are as large as texels. The others' pages were asked for all the same.)
    words(at[0], eights ? 4 : p->bytes, w[0]);
    for (u32 i = 0; i < 4; i++)
      if (p->wants >> i & 1) out[i] = eights ? eighth(p, i, w[0][0]) : made(p, &p->c[i], w[0]);
    return lanes & ~there;
  }
  for (u32 i = 0; i < 4; i++) words(at[i], eights ? 4 : p->bytes, w[i]);
  const floats qx = 1 - px, qy = 1 - py;
  for (u32 i = 0; i < 4; i++) {
    if (!(p->wants >> i & 1)) continue;
    floats t[4];
    for (u32 n = 0; n < 4; n++) t[n] = eights ? eighth(p, i, w[n][0]) : made(p, &p->c[i], w[n]);
    out[i] = (t[0] * qx + t[1] * px) * qy + (t[2] * qx + t[3] * px) * py;
  }
  return lanes & ~there;
}
static u32 quick_eights(struct call *k, const struct spots *q, const struct sizes *s, u32 lanes, bool linear, floats out[4]) {
  return quick(k, q, s, lanes, linear, out, true, true);
}
static u32 quick_any(struct call *k, const struct spots *q, const struct sizes *s, u32 lanes, bool linear, floats out[4]) {
  return k->p->tiled ? quick(k, q, s, lanes, linear, out, true, false) : quick(k, q, s, lanes, linear, out, false, false);
}

/** sampler.c's compared(). */
INLINE floats compared(u32 function, floats t, floats ref) {
  ints is;
  switch (function) {
  case 0: return all(0);
  case 1: return all(1);
  case 2: is = t < ref; break;
  case 3: is = t == ref; break;
  case 4: is = t <= ref; break;
  case 5: is = t > ref; break;
  case 6: is = t != ref; break;
  default: is = t >= ref;
  }
  return (floats)(~is & (ints)all(1));
}
/** Some more of what's put together: a sum, or the least or the largest of those that count. */
struct sum {
  floats of[4];
  ints any;
};
INLINE void add(const struct plan *p, struct sum *s, const floats t[4], floats weight) {
  const ints counts = weight != 0;
  for (u32 i = 0; i < 4; i++) {
    if (!(p->wants >> i & 1)) continue;
    // (What doesn't count isn't added even if it's no number.)
    if (p->reduction < 2) s->of[i] += (floats)((ints)(t[i] * weight) & counts);
    else {
      const ints better = p->reduction == 2 ? t[i] < s->of[i] : t[i] > s->of[i];
      s->of[i] = choose(counts & (better | ~s->any), t[i], s->of[i]);
    }
  }
  s->any |= counts;
}
/** Texels of a level at so many places, at most eight: columns, rows and slices or layers, by which lanes, and where the border is instead. */
struct places {
  ints x, y, z;
  u32 lanes, border;
};
static bool texels_at(struct call *k, const struct sizes *s, const struct places *q, u32 n, floats t[][4]) {
  const struct plan *const p = k->p;
  struct corner c[8];
  ints sub[8];
  for (u32 i = 0; i < n; i++) {
    ints x = q[i].x, y = q[i].y;
    if (p->blocks) {
      sub[i] = (y & 3) << 2 | (x & 3);
      x >>= 2, y >>= 2;
    }
    const ints z = q[i].z + s->z + (i32)p->first_layer;
    c[i].at = p->tiled ? column(p, x + s->x, true) + row(p, y + s->y, z, true) + p->skip : column(p, x + s->x, false) + row(p, y + s->y, z, false) + p->skip;
    c[i].lanes = q[i].lanes;
  }
  const u8 *at[8][8];
  if (!find(k, c, n, at)) return false;
  for (u32 i = 0; i < n; i++) {
    texels(p, at[i], q[i].lanes, sub[i], t[i]);
    if (q[i].border != 0) {
      const ints border = mask_of(q[i].border);
      for (u32 e = 0; e < 4; e++)
        if (p->wants >> e & 1) t[i][e] = choose(border, all(p->key.border.f[e]), t[i][e]);
    }
  }
  return true;
}
/** Those beside a cube's face are on another. */
static void around(struct places *q, u32 lanes, ints n) {
  for (u32 m = lanes & bits_of((q->x < 0) | (q->y < 0) | (q->x >= n) | (q->y >= n)); m != 0; m &= m - 1) {
    const u32 l = (u32)__builtin_ctz(m);
    i32 x = q->x[l], y = q->y[l], z = q->z[l];
    sampler_around(n[l], &x, &y, &z);
    q->x[l] = x, q->y[l] = y, q->z[l] = z;
  }
}
/** sampler.c's level_at() for any kind of surface. */
static void level_any(struct call *k, const struct spots *q, const struct sizes *s, u32 lanes, bool linear, floats out[4]) {
  const struct plan *const p = k->p;
  const floats c[3] = {q->u, q->v, q->r};
  const ints n[3] = {s->w, s->h, s->d};
  ints first[3] = {0}, second[3] = {0};
  floats part[3];
  for (u32 i = 0; i < p->axes; i++) {
    const floats x = p->texels ? c[i] : c[i] * to_floats(n[i]);
    const u32 far = lanes & ~bits_of(not_far(x));
    k->odd |= far;
    lanes &= ~far;
    if (linear) between(x, q->move[i], &first[i], &part[i]);
    else first[i] = to_ints(down(x)) + q->move[i];
    second[i] = first[i] + 1;
    if (p->cube) continue;
    first[i] = wrapped(p->wrap[i], first[i], n[i], p->power[i]);
    if (linear) second[i] = wrapped(p->wrap[i], second[i], n[i], p->power[i]);
  }
  const u32 corners = linear ? BIT(p->axes) : 1;
  struct places at[8];
  floats weight[8];
  for (u32 i = 0; i < corners; i++) {
    at[i].x = i & 1 ? second[0] : first[0];
    at[i].y = i & 2 ? second[1] : first[1];
    at[i].z = p->deep ? (i & 4 ? second[2] : first[2]) : q->layer;
    at[i].lanes = lanes;
    if (linear) {
      weight[i] = i & 1 ? part[0] : 1 - part[0];
      if (p->axes > 1) weight[i] = weight[i] * (i & 2 ? part[1] : 1 - part[1]);
      if (p->axes > 2) weight[i] = weight[i] * (i & 4 ? part[2] : 1 - part[2]);
      at[i].lanes &= bits_of(weight[i] != 0);
    }
    at[i].border = 0;
    if (p->cube) around(&at[i], at[i].lanes, s->w);
    else if (p->bordered) {
      at[i].border = at[i].lanes & bits_of(at[i].x | at[i].y | at[i].z);
      at[i].lanes &= ~at[i].border;
    }
  }
  floats t[8][4];
  if (!texels_at(k, s, at, corners, t)) return;
  struct sum sum = {0};
  for (u32 i = 0; i < corners; i++) {
    if (p->compares) t[i][0] = compared(p->shadow, t[i][0], q->ref);
    if (linear) add(p, &sum, t[i], weight[i]);
  }
  memcpy(out, linear ? sum.of : t[0], sizeof sum.of);
}
/** One level at eight places. Lanes that aren't asked for have anything. */
static void level_at(struct call *k, const struct spots *q, ints level, u32 lanes, bool linear, floats out[4]) {
  const struct plan *const p = k->p;
  struct sizes s;
  sizes_of(p, level, &s);
  if (!p->quick) {
    level_any(k, q, &s, lanes, linear, out);
    return;
  }
  const u32 rest = p->eights && p->tiled ? quick_eights(k, q, &s, lanes, linear, out) : quick_any(k, q, &s, lanes, linear, out);
  if (rest == 0 || k->missing) return;
  floats more[4];
  level_any(k, q, &s, rest, linear, more);
  const ints those = mask_of(rest);
  for (u32 i = 0; i < 4; i++)
    if (p->wants >> i & 1) out[i] = choose(those, more[i], out[i]);
}

/** sampler.c's sampled(): between levels. */
static void sampled(struct call *k, const struct spots *q, floats lod, u32 lanes, floats out[4]) {
  const struct plan *const p = k->p;
  const ints larger = lod <= 0;
  floats l = all(0);
  if (p->mip != 0 && !p->one_level) l = choose(lod > 0, choose(lod < p->last, lod, all(p->last)), l);
  if (p->mip == 1) l = down(l + 0.5f);
  const floats whole = down(l);
  const ints first = to_ints(whole) + (i32)p->first_level;
  // Lanes that filter: all of them, or none, unless the state has it one way for larger pictures, and another for smaller ones.
  const u32 linear = !p->floats ? 0 : (p->mag != 0 ? lanes & bits_of(larger) : 0) | (p->min != 0 ? lanes & ~bits_of(larger) : 0);
  if (linear != 0) level_at(k, q, first, linear, true, out);
  if (linear != lanes && !k->missing) {
    floats sharp[4];
    level_at(k, q, first, lanes & ~linear, false, linear != 0 ? sharp : out);
    if (linear != 0)
      for (u32 i = 0; i < 4; i++)
        if (p->wants >> i & 1) out[i] = choose(mask_of(linear), out[i], sharp[i]);
  }
  if (p->mip != 3 || p->one_level || k->missing) return;
  const floats part = down((l - whole) * 256) * (1.0f / 256);
  const u32 more = lanes & bits_of(part != 0);
  if (more == 0) return;
  floats next[4];
  if ((more & linear) != 0) level_at(k, q, first + 1, more & linear, true, next);
  if ((more & ~linear) != 0 && !k->missing) {
    floats sharp[4];
    level_at(k, q, first + 1, more & ~linear, false, (more & linear) != 0 ? sharp : next);
    if ((more & linear) != 0)
      for (u32 i = 0; i < 4; i++)
        if (p->wants >> i & 1) next[i] = choose(mask_of(linear), next[i], sharp[i]);
  }
  if (k->missing) return;
  struct sum sum = {0};
  add(p, &sum, out, 1 - part);
  add(p, &sum, next, part);
  const ints those = mask_of(more);
  for (u32 i = 0; i < 4; i++)
    if (p->wants >> i & 1) out[i] = choose(those, sum.of[i], out[i]);
}

// ----------------------------------------------------------------- messages

/** A layer by a coordinate: to the nearest, and one that's there. */
INLINE ints layer_of(const struct plan *p, floats r) {
  const floats x = even(r);
  const floats last = all((float)p->last_layer);
  return to_ints((floats)((ints)choose(x > last, last, x) & (x > 0)));
}
/** Which face of a cube directions go through, and where: sampler.c's face_of(). */
INLINE ints face_of(const floats d[3], floats *u, floats *v) {
  const floats x = size_of(d[0]), y = size_of(d[1]), z = size_of(d[2]);
  const ints by_x = (x >= y) & (x >= z), by_y = ~by_x & (y >= z);
  const ints below[3] = {d[0] < 0, d[1] < 0, d[2] < 0};
  const floats minus[3] = {-d[0], -d[1], -d[2]};
  floats m = choose(by_x, x, choose(by_y, y, z));
  const floats s = choose(by_x, choose(below[0], d[2], minus[2]), choose(by_y, d[0], choose(below[2], minus[0], d[0])));
  const floats t = choose(by_y, choose(below[1], minus[2], d[2]), minus[1]);
  m = choose(m == 0, all(1), m);
  *u = (s / m + 1) / 2;
  *v = (t / m + 1) / 2;
  return choose_whole(by_x, -below[0], choose_whole(by_y, 2 - below[1], 4 - below[2]));
}
static float logarithm(float x) {
  if (x != mine->log_of) {
    mine->log_of = x;
    mine->log = log2f(x);
  }
  return mine->log;
}

/** Everything a sample is by but the texels: where it is, its level, and its probes. */
struct sample {
  struct spots at;
  floats lod, probes, along[2];
  /** The most that a lane has; 1: `probes` and `along` aren't there. */
  u32 most_probes;
};
INLINE void sample_of(struct call *k, u32 from, u32 lanes, struct sample *a) {
  const struct plan *const p = k->p;
  struct spots *const q = &a->at;
  q->u = number(k, p->u, from);
  q->v = number(k, p->v, from);
  q->r = number(k, p->r, from);
  if (p->r_bits != 0) q->r = to_floats((ints)q->r & (i32)(BIT(p->r_bits) - 1));
  q->ref = p->compares ? number(k, p->ref, from) : all(0);
  for (u32 i = 0; i < 3; i++) q->move[i] = whole_all(p->moved[i]);
  if (p->move != NONE) {
    const uints by = down_by((uints)number(k, p->move, from), p->move_from);
    for (u32 i = 0; i < p->move_axes; i++)
      q->move[i] = (ints)_mm256_sra_epi32((__m256i)up_by(by, 32 - p->move_bits * (i + 1)), _mm_cvtsi32_si128(32 - p->move_bits));
  }
  // How much coordinates change from one pixel to the next, across and down.
  const floats d[3] = {q->u, q->v, q->r};
  floats change[2][3];
  const bool changes = p->changes && (p->leveled || p->probes);
  if (changes)
    for (u32 i = 0; i < 3; i++) {
      if (!p->implicit) {
        change[0][i] = number(k, p->change[0][i], from);
        change[1][i] = number(k, p->change[1][i], from);
        continue;
      }
      const __m256 x = (__m256)d[i];
      const floats o = (floats)_mm256_permute_ps(x, 0);
      change[0][i] = (floats)_mm256_permute_ps(x, 0x55) - o;
      change[1][i] = (floats)_mm256_permute_ps(x, 0xaa) - o;
    }
  q->layer = whole_all(0);
  if (p->cube) {
    const ints face = face_of(d, &q->u, &q->v);
    q->layer = face;
    if (p->array) {
      floats which = number(k, p->ai, from);
      if (p->ai_bits != 0) which = to_floats((ints)which & (i32)(BIT(p->ai_bits) - 1));
      q->layer += layer_of(p, which) * 6;
    }
    for (u32 e = 0; e < 2 && changes; e++) {
      const floats next[3] = {d[0] + change[e][0], d[1] + change[e][1], d[2] + change[e][2]};
      floats m = size_of(choose(face < 2, next[0], choose(face < 4, next[1], next[2])));
      m = choose(m == 0, all(1), m);
      const floats x = next[0] / m, y = next[1] / m, z = next[2] / m;
      const floats u = (choose(face == 0, -z, choose(face == 1, z, choose(face == 5, -x, x))) + 1) / 2;
      const floats v = (choose(face == 2, z, choose(face == 3, -z, -y)) + 1) / 2;
      change[e][0] = u - q->u;
      change[e][1] = v - q->v;
    }
  } else if (p->axes == 2) {
    if (p->array) q->layer = layer_of(p, q->r);
  } else if (p->axes == 1) {
    if (p->array) q->layer = layer_of(p, q->v);
    q->v = all(0);
  }
  a->most_probes = 1;
  a->lod = all(0);
  floats lod = number(k, p->lod, from);
  if (p->not_level != 0) lod = (floats)((uints)lod & ~p->not_level);
  if (changes) {
    floats length[2];
    for (u32 e = 0; e < 2; e++) {
      const floats x = change[e][0] * p->size[0], y = p->axes > 1 ? change[e][1] * p->size[1] : all(0);
      length[e] = x * x + y * y;
      if (p->deep) {
        const floats z = change[e][2] * p->size[2];
        length[e] += z * z;
      }
    }
    const ints major = length[1] > length[0];
    floats longest = choose(major, length[1], length[0]);
    if (p->min == 2 && !p->deep) {
      const floats shortest = choose(major, length[0], length[1]);
      const floats ratio = (floats)_mm256_sqrt_ps((__m256)(longest / choose(shortest > 1e-12f, shortest, all(1e-12f))));
      const floats many = (floats)_mm256_ceil_ps((__m256)choose(ratio < p->most_probes, ratio, all(p->most_probes)));
      const ints several = (many > 1) & (longest > 1);
      if ((bits_of(several) & lanes) != 0) {
        a->probes = choose(several, many, all(1));
        longest = choose(several, longest / (many * many), longest);
        a->along[0] = (floats)((ints)choose(major, change[1][0], change[0][0]) & several);
        a->along[1] = p->axes > 1 ? (floats)((ints)choose(major, change[1][1], change[0][1]) & several) : all(0);
        for (u32 m = lanes; m != 0; m &= m - 1) a->most_probes = most(a->most_probes, (u32)a->probes[__builtin_ctz(m)]);
      }
    }
    if (p->leveled) {
      float to[8], log[8];
      _mm256_storeu_ps(to, (__m256)longest);
      // (Four lanes that are a square have the same, but for a cube's.)
      const bool square = p->implicit && !p->cube;
      for (u32 l = 0; l < 8; l++) {
        if (square && l % 4 != 0) log[l] = log[l - 1];
        else if (!(lanes >> l & (square ? 15 : 1))) log[l] = 0;
        else log[l] = to[l] > 0 ? 0.5f * logarithm(to[l]) : -100;
      }
      lod = (floats)_mm256_loadu_ps(log);
      if (p->bias != NONE) {
        floats bias = number(k, p->bias, from);
        if (p->not_level != 0) bias = (floats)((uints)bias & ~p->not_level);
        lod += bias;
      }
    }
  }
  if (p->leveled) {
    const floats free = lod + p->add;
    floats held = choose(free < p->low, all(p->low), choose(free > p->high, all(p->high), free));
    held = choose(free != free, all(p->low), held);
    held = choose(held < p->least, all(p->least), held);
    if (p->mlod != NONE) {
      const floats bound = number(k, p->mlod, from);
      held = choose(held < bound, bound, held);
    }
    a->lod = held;
  }
}
static void sample(struct call *k, u32 from, u32 lanes, floats out[4]) {
  const struct plan *const p = k->p;
  struct sample a;
  sample_of(k, from, lanes, &a);
  if (a.most_probes == 1) {
    sampled(k, &a.at, a.lod, lanes, out);
    return;
  }
  floats sum[4] = {0};
  for (u32 i = 0; i < a.most_probes; i++) {
    const u32 those = lanes & bits_of(a.probes > (float)i);
    const floats part = ((float)i + 0.5f) / a.probes - 0.5f;
    struct spots e = a.at;
    e.u += a.along[0] * part;
    e.v += a.along[1] * part;
    floats one[4];
    sampled(k, &e, a.lod, those, one);
    if (k->missing) return;
    const ints there = mask_of(those);
    for (u32 n = 0; n < 4; n++) {
      if (!(p->wants >> n & 1)) continue;
      sum[n] += (floats)((ints)(one[n] / a.probes) & there);
      // (One that's alone is what it is.)
      if (i == 0) out[n] = one[n];
    }
  }
  const ints alone = a.probes == 1;
  for (u32 n = 0; n < 4; n++)
    if (p->wants >> n & 1) out[n] = choose(alone, out[n], sum[n]);
}
/** One component of the four texels that would be between, the lower left one first, against the clock. */
static void gather(struct call *k, u32 from, u32 lanes, floats out[4]) {
  const struct plan *const p = k->p;
  struct sample a;
  sample_of(k, from, lanes, &a);
  ints level = whole_all((i32)p->first_level);
  if (p->leveled) level += to_ints((floats)((ints)choose(a.lod < p->last, even(a.lod), all(p->last)) & (a.lod > 0)));
  struct sizes s;
  sizes_of(p, level, &s);
  const floats c[2] = {a.at.u, a.at.v};
  const ints n[2] = {s.w, s.h};
  ints first[2];
  for (u32 i = 0; i < 2; i++) {
    const u32 far = lanes & ~bits_of(not_far(c[i]) & not_far(c[i] * to_floats(n[i])));
    k->odd |= far;
    lanes &= ~far;
    // (As doubles, which the product is exact in.)
    __m128i half[2];
    for (u32 e = 0; e < 2; e++) {
      const __m256d x = _mm256_cvtps_pd(e == 0 ? _mm256_castps256_ps128((__m256)c[i]) : _mm256_extractf128_ps((__m256)c[i], 1)),
                    by = p->texels ? _mm256_set1_pd(1) : _mm256_cvtepi32_pd(e == 0 ? _mm256_castsi256_si128((__m256i)n[i]) : _mm256_extracti128_si256((__m256i)n[i], 1));
      const __m256d fixed = _mm256_floor_pd((x * by - 0.5) * 256 + 0.5);
      half[e] = _mm256_cvttpd_epi32(_mm256_floor_pd(fixed / 256));
    }
    first[i] = (ints)_mm256_inserti128_si256(_mm256_castsi128_si256(half[0]), half[1], 1) + a.at.move[i];
  }
  struct places at[4];
  static const i32 AROUND[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
  for (u32 i = 0; i < 4; i++) {
    at[i] = (struct places){first[0] + AROUND[i][0], first[1] + AROUND[i][1], a.at.layer, lanes, 0};
    if (p->cube) {
      around(&at[i], lanes, s.w);
      continue;
    }
    at[i].x = wrapped(p->wrap[0], at[i].x, s.w, p->power[0]);
    at[i].y = wrapped(p->wrap[1], at[i].y, s.h, p->axes == 1 ? true : p->power[1]);
    at[i].border = lanes & bits_of(at[i].x | at[i].y);
    at[i].lanes &= ~at[i].border;
  }
  floats t[4][4];
  if (!texels_at(k, &s, at, 4, t)) return;
  const u32 one = (u32)__builtin_ctz(p->wants);
  for (u32 i = 0; i < 4; i++) out[i] = p->compares ? compared(p->shadow, t[i][0], a.at.ref) : t[i][one];
}
/** Texels as they are, by their numbers; what isn't there is 0. */
static void fetch(struct call *k, u32 from, u32 lanes, floats out[4]) {
  const struct plan *const p = k->p;
  const ints x = whole_number(k, p->u, from);
  const u8 *at[1][8];
  struct corner c;
  floats t[4];
  if (p->s->type == TYPE_BUFFER) {
    const u32 there = lanes & bits_of((uints)x < p->width);
    c = (struct corner){(uints)x * p->s->pitch + p->skip, there};
    if (!find(k, &c, 1, at)) return;
    texels(p, at[0], there, x, t);
    const ints those = mask_of(there);
    for (u32 i = 0; i < 4; i++)
      if (p->wants >> i & 1) out[i] = (floats)((ints)t[i] & those);
    return;
  }
  const uints level = (uints)whole_number(k, p->lod, from), sample = (uints)whole_number(k, p->sample, from);
  ints good = (level < p->levels) & (sample < p->samples);
  struct sizes s;
  sizes_of(p, (ints)(level & (uints)good) + (i32)p->first_level, &s);
  struct places q = {.x = x + p->moved[0], .y = whole_number(k, p->v, from) + p->moved[1], .z = whole_number(k, p->r, from) + (p->deep ? p->moved[2] : 0)};
  if (p->axes == 1) {
    // (A line's layer is its second coordinate.)
    q.z = p->array ? q.y - p->moved[1] : whole_all(0);
    q.y = whole_all(0);
  }
  good &= ((uints)q.x < (uints)s.w) & ((uints)q.y < (uints)s.h) & ((uints)q.z < (uints)s.d);
  q.x &= good, q.y &= good, q.z &= good;
  q.lanes = lanes & bits_of(good);
  q.border = 0;
  if (p->samples == 1) {
    if (!texels_at(k, &s, &q, 1, &t)) return;
  } else {
    // (Those are in tiles of 64 KiB always, and are one level.)
    c = (struct corner){column(p, q.x + s.x, true) + row(p, q.y + s.y, q.z + (i32)p->first_layer, true) + spread(&p->deeper, sample & (uints)good) + p->skip, q.lanes};
    if (!find(k, &c, 1, at)) return;
    texels(p, at[0], q.lanes, x, t);
  }
  for (u32 i = 0; i < 4; i++)
    if (p->wants >> i & 1) out[i] = (floats)((ints)t[i] & good);
}

/** Halves of floats: sampler.c's, which has one kind of number that's none. */
INLINE __m128i to_halves(floats x) {
  const __m128i h = _mm256_cvtps_ph((__m256)x, _MM_FROUND_TO_NEAREST_INT);
  const ints odd = x != x;
  if (none(odd)) return h;
  const __m128i mask = _mm_packs_epi32(_mm256_castsi256_si128((__m256i)odd), _mm256_extracti128_si256((__m256i)odd, 1));
  return _mm_blendv_epi8(h, _mm_or_si128(_mm_and_si128(h, _mm_set1_epi16((short)0x8000)), _mm_set1_epi16(0x7e00)), mask);
}
INLINE void give(const struct plan *p, u8 *to, u32 from, u32 lanes, const floats out[4]) {
  const ints mask = mask_of(lanes);
  for (u32 i = 0; i < p->give_n; i++) {
    const floats x = p->give[i] < 4 ? out[p->give[i]] : p->give[i] == 4 ? all(0) : (floats)word_all(p->one);
    if (!p->small_back) {
      float *const at = (float *)(void *)(to + i * p->back + from * 4);
      _mm256_storeu_ps(at, lanes == 255 ? (__m256)x : (__m256)choose(mask, x, (floats)_mm256_loadu_ps(at)));
      continue;
    }
    __m128i h;
    if (p->floats) h = to_halves(x);
    else {
      const __m256i low = _mm256_and_si256((__m256i)x, _mm256_set1_epi32(0xffff));
      h = _mm_packus_epi32(_mm256_castsi256_si128(low), _mm256_extracti128_si256(low, 1));
    }
    __m128i *const at = (__m128i *)(void *)(to + i * p->back + from * 2);
    const __m128i narrow = _mm_packs_epi32(_mm256_castsi256_si128((__m256i)mask), _mm256_extracti128_si256((__m256i)mask, 1));
    _mm_storeu_si128(at, _mm_blendv_epi8(_mm_loadu_si128(at), h, narrow));
  }
}

bool sampler_lanes(struct card *c, struct thread *t, const struct message *m, const struct surface *s, bool *good) {
  const struct user *const user = t->of;
  struct worker *const w = user->w;
  if (w->reach.faulted || s->stamp == 0) return false;
  if (mine == NULL) {
    mine = aligned_alloc(64, (sizeof *mine + 63) / 64 * 64);
    memset(mine, 0, sizeof *mine);
  }
  // What the plan is for.
  const u32 desc = m->descriptor;
  const bool header = desc >> 19 & 1;
  const u32 *const head = (const u32 *)(const void *)m->from[0];
  struct key key = {.stamp = s->stamp, .descriptor = desc & ~0xfffu, .sizes = m->from_grfs[0] | m->from_grfs[1] << 8 | m->to_grfs << 16,
                    .width = m->width, .header = header ? head[2] : 0};
  const enum work work = KINDS[SAMPLER_TYPE(desc)].kind;
  u64 state = 0;
  if (work == SAMPLE || work == GATHER) {
    state = (header ? user->shader->dynamic + (head[3] & ~31u) : user->shader->samplers) + FIELD(desc, 11, 8) * 16;
    if (state % 16 != 0) return false;
    const u8 *p = reach_look_at(&w->reach, state);
    if (p == NULL) return false;
    memcpy(key.state, p, 16);
    // (4 and 6 are the ones with a border.)
    if ((get(key.state, SAM_TCXAddressControlMode) & 5) == 4 || (get(key.state, SAM_TCYAddressControlMode) & 5) == 4 ||
        (get(key.state, SAM_TCZAddressControlMode) & 5) == 4) {
      const u64 border = user->shader->dynamic + get(key.state, SAM_BorderColorPointer);
      if (border % 16 != 0 || (p = reach_look_at(&w->reach, border)) == NULL) return false;
      memcpy(&key.border, p, 16);
    }
  }
  const u64 hash = (key.stamp * 0x9e3779b97f4a7c15u ^ key.state[0] ^ (u64)key.state[3] << 20 ^ desc >> 12 ^ (u64)key.header << 7) * 0xff51afd7ed558ccdu;
  struct plan *const p = &mine->plan[hash >> 58];
  if (memcmp(&p->key, &key, sizeof key) != 0) {
    p->key = key;
    make(p, w, user, m, s, state);
  }
  if (!p->good) return false;
  if (s->type != TYPE_BUFFER) sampler_stale(w, t, s, KINDS[SAMPLER_TYPE(desc)].name);

  struct call k = {.p = p, .r = &w->reach, .payload = {m->from[0], m->from[1]}, .first_n = m->from_grfs[0]};
  const u32 lanes = m->lanes & (u32)((1ull << least(p->lanes, m->width)) - 1);
  floats out[4][4];
  u32 rest = 0;
  for (u32 from = 0; from < p->lanes; from += 8) {
    const u32 those = lanes >> from & 255;
    if (those == 0) continue;
    k.odd = 0;
    if (p->work == SAMPLE) sample(&k, from, those, out[from / 8]);
    else if (p->work == FETCH) fetch(&k, from, those, out[from / 8]);
    else gather(&k, from, those, out[from / 8]);
    if (k.missing) return false;
    rest |= k.odd << from;
  }
  *good = true;
  // (These first, as what comes back may go where the payload is.)
  if (rest != 0) {
    struct message few = *m;
    few.lanes = rest;
    *good = sampler_one_by_one(c, t, &few, s);
  }
  for (u32 from = 0; from < p->lanes; from += 8)
    if ((lanes & ~rest) >> from & 255) give(p, m->to, from, (lanes & ~rest) >> from & 255, out[from / 8]);
  if (key.header >> 23 & 1 && m->to_grfs > p->give_n * p->back / GRF_BYTES) memset(m->to + (m->to_grfs - 1) * GRF_BYTES, 0xff, 4);
  return true;
}
#pragma clang attribute pop
#endif

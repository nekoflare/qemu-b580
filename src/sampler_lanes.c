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
#include "texels.h"
#include <math.h>
#include <stdlib.h>

// -------------------------------------------------------------------- plans

enum { NONE = 255 };
struct key {
  /** The surface's; the descriptor but for where states are; how many registers there are, and lanes; and the header's word that says more. */
  u64 stamp;
  u32 descriptor, sizes, header, spare;
  /** The sampler's. */
  u32 state[4];
};
struct call;
struct spots;
/** What comes of eight lanes: four components, and room for a 0 and a 1, for what goes back as that. */
typedef floats answer[6];
typedef void lanes_fn(struct call *k, u32 lanes, answer *out);
typedef bool eager_fn(struct call *k, const struct spots *q, const struct sizes *s, u32 lanes, bool linear, floats out[4]);
struct plan {
  struct key key;
  /** The surface, and what's asked for of its texels. */
  struct texture in;
  /** The border's color, if there's one (as `frame` says): it's read for each message. */
  union texel border;
  /** Where that is, from the dynamic state's base on. */
  u32 border_at;
  /** There's a plan for this; else it's sampler.c's. */
  bool good;
  const struct surface *s;
  enum work work;
  /** Does so many lanes, eight at once. */
  lanes_fn *run;
  /** A flat picture's level, if there's nothing special about where they look; false: there is, and nothing's done. NULL: it's another kind. */
  eager_fn *eager;
  // The message.
  /** Which register of the payload has a parameter; NONE: it's all 0. */
  u8 u, v, r, ai, bias, lod, mlod, ref, change[2][3], move, sample;
  bool small, small_back;
  /** What's noted of the surface once it was asked whether what's in it is stale. */
  u64 noted;
  /** Bits of a level or bias that aren't. */
  u32 not_level;
  /** What the move's register has: bits for each axis, from which on, and how many axes. */
  u8 move_bits, move_from, move_axes;
  /** r's register has a whole number in its lowest bits, and so has ai's: in how many. */
  u8 r_bits, ai_bits;
  i32 moved[3];
  /** How many lanes, those that may run at all, and how far apart components that come back are, in bytes. */
  u32 lanes, all, back;
  /** Components that go back: of what's sampled the first to the fourth, or 4: 0, 5: 1. And where each is in an answer, in bytes. */
  u8 give[4], give_n;
  bool gives_numbers;
  u32 give_at[4];
  /** The surface's format, but for its sRGB. */
  struct format raw;
  // The sampler.
  u8 axes, min, mag, mip, wrap[3], shadow, reduction;
  bool compares, texels, implicit, changes, bordered, frame, moves, stales;
  /** The level matters, or only (or also) how many probes there are. */
  bool leveled, probes;
  float add, low, high, least, last, most_probes;
  // The surface.
  bool quick, cube, deep, array, floats, power[3];
  float size[3];
  i32 last_layer;
  u32 samples, width, planes[2];
};

/** A compressed block that was decoded, by its bytes and its format. */
struct block {
  __m128i bytes;
  u32 format;
  union texel t[16];
} __attribute__((aligned(64)));
enum { PLANS = 64, SET = 4, BLOCKS = 1024 };
/** Each of the host's threads has its own. */
struct kept {
  /** In sets of four, any of which it may be; the next one of a set to go. */
  struct plan plan[PLANS];
  u8 next[PLANS / SET];
  struct block block[BLOCKS];
  /** The last logarithm that was worked out: neighbours often have the same. */
  float log_of, log;
};
static _Thread_local struct kept *mine;

static void ways(struct plan *p);
/** Makes a plan: p->good says whether there's one. */
static void make(struct plan *p, struct worker *w, const struct user *user, const struct message *m, const struct surface *s, u64 state) {
  const u32 desc = m->descriptor, type = SAMPLER_TYPE(desc), mode = SAMPLER_MODE(desc);
  const struct message_kind *const k = &KINDS[type];
  if (k->name == NULL || (mode != 1 && mode != 2 && mode != 5 && mode != 6)) {
    p->good = false;
    return;
  }
  const bool header = desc >> 19 & 1, wide = mode == 2 || mode == 6;
  const struct key key = p->key;
  memset(p, 0, sizeof *p);
  p->key = key;
  p->s = s;
  p->work = k->kind;
  p->small = mode >= 5;
  p->small_back = desc >> 30 & 1;
  p->lanes = wide ? 32 : 16;
  p->all = (u32)((1ull << least(p->lanes, m->width)) - 1);
  p->floats = s->floats;
  p->array = s->array;
  p->samples = s->samples;
  p->width = s->width;
  p->stales = s->type != TYPE_BUFFER;
  p->noted = surface_noting(s->type == TYPE_3D ? 0 : s->first_layer, s->first_level);

  // What sampler.c has something to say of, and what isn't done here.
  const bool samples = k->kind == SAMPLE || k->kind == GATHER;
  const bool asks = k->kind == ASK_SIZE || k->kind == ASK_MCS;
  if (!samples && k->kind != FETCH && !asks) return;
  if (s->type == TYPE_NULL || s->type == TYPE_SCRATCH || s->format == NULL) return;
  if (s->type == TYPE_BUFFER ? samples || s->format->codec != PLAIN : s->format->codec > BC6_7) return;
  if (s->samples > 1 && !asks && (samples || s->interleaved || s->format->codec != PLAIN)) return;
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
  p->compares = k->compares;
  if (k->kind == GATHER) {
    const u32 one = s->select[k->compares ? 0 : FIELD(h2, 17, 16)];
    // (`give` is which of the four texels; `wants` which of their components.)
    p->in.wants = one >= 4 ? BIT(one - 4) : 0;
    if (k->compares) p->in.wants = 1;
    else if (one < 4) return;
  } else if (!asks)
    for (u32 i = 0; i < p->give_n; i++) {
      const u32 one = k->compares ? 4 : s->select[p->give[i]];
      p->give[i] = (u8)(one >= 4 ? one - 4 : one + 4);
      if (one >= 4) p->in.wants |= BIT(one - 4);
    }

  // The format.
  const struct format *format = s->format;
  if (samples) {
    struct sampler how;
    if (!sampler_of(w, user->shader, state, &how)) return;
    if (on(p->key.state, SAM_SamplerDisable)) return;
    p->min = how.min, p->mag = how.mag, p->mip = how.mip;
    memcpy(p->wrap, how.wrap, sizeof p->wrap);
    for (u32 i = 0; i < 3; i++) p->frame |= how.wrap[i] == 4 || how.wrap[i] == 6;
    p->border_at = (u32)get(p->key.state, SAM_BorderColorPointer);
    p->border = how.border;
    p->shadow = how.shadow;
    p->reduction = how.reduces ? how.reduction : 0;
    p->texels = how.texels;
    p->add = how.bias, p->low = how.low, p->high = how.high, p->most_probes = (float)how.most_probes;
    if (how.skips_srgb && s->format->srgb) {
      p->raw = *s->format;
      p->raw.srgb = 0;
      format = &p->raw;
    }
  }
  p->deep = s->type == TYPE_3D;
  p->axes = s->type == TYPE_1D ? 1 : p->deep ? 3 : 2;
  if (asks) {
    if (s->type == TYPE_BUFFER) return;
    if (k->kind == ASK_MCS && s->aux == 2) {
      // (Which plane each sample is in: all in their own.)
      p->planes[0] = s->samples == 2 ? 2 : s->samples == 4 ? 0xe4 : s->samples == 8 ? 0xfac688 : 0x76543210;
      p->planes[1] = s->samples == 16 ? 0xfedcba98 : 0;
    }
    texture_sizes(&p->in, s);
    ways(p);
    p->good = true;
    return;
  }
  if (!texture_of(&p->in, s, format)) return;
  // (A 3D one has no first layer that a sampler minds.)
  if (p->deep) p->in.first_layer = 0;

  // How it's filtered.
  p->cube = s->type == TYPE_CUBE;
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
  p->quick = samples && s->type == TYPE_2D && !p->in.blocks && s->floats && !k->compares && p->reduction < 2;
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
  // (Whole numbers between levels, or of several probes, are taken for floats, and most of them are none: which one comes of two of those is
  // the compiler's to say.)
  if (!s->floats && ((p->mip == 3 && s->levels > 1) || p->probes)) return;
  p->moves = p->move != NONE || (h2 & 0xfff) != 0;
  ways(p);
  p->good = true;
}

// ------------------------------------------------------------------ vectors

#pragma clang attribute push(__attribute__((target("arch=x86-64-v3"))), apply_to = function)

/** What's worked on: a message, and what it met. */
struct call {
  const struct plan *p;
  /** (If one is missing, all of it is sampler.c's.) */
  struct pages pages;
  const u8 *payload[2];
  u32 first_n;
  /** Lanes that are sampler.c's. */
  u32 odd;
};
/** Where eight lanes sample: coordinates (or the layer), what's compared, and what they're moved by. */
struct spots {
  floats u, v, r, ref;
  ints layer, move[3];
};
/** A parameter of lanes from `from` on, as it is in registers. */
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
INLINE void between(floats x, ints *first, floats *part) {
  // floor((x - 0.5) * 256 + 0.5), without what's lost of a small number beside a large one.
  const floats y = x * 256, whole = down(y);
  const ints fixed = to_ints(whole) - (ints)(y - whole >= 0.5f) - 128;
  *first = fixed >> 8;
  *part = to_floats(fixed & 255) * (1.0f / 256);
}
/** Which lanes' coordinates are near enough for all this. */
INLINE ints not_far(floats x) { return (x >= -100000.0f) & (x < 100000.0f); }

// ------------------------------------------------------------------- blocks

/** A block's texels, decoded: kept, by its bytes, which are looked at each time. */
static __attribute__((noinline)) const union texel *new_block(const struct plan *p, struct block *b, __m128i bytes) {
  _mm_store_si128(&b->bytes, bytes);
  b->format = p->in.block_format;
  block_decode_all(p->in.format, (const u8 *)&b->bytes, b->t);
  return b->t;
}
INLINE const union texel *block_texels(const struct plan *p, const u8 *from) {
  const __m128i bytes = p->in.bytes == 8 ? _mm_loadu_si64(from) : _mm_loadu_si128((const __m128i *)(const void *)from);
  const u64 low = (u64)_mm_cvtsi128_si64(bytes), high = (u64)_mm_extract_epi64(bytes, 1);
  struct block *const b = &mine->block[(low ^ high * 0x9e3779b97f4a7c15u) * 0xff51afd7ed558ccdu >> 54];
  const __m128i differ = _mm_xor_si128(bytes, b->bytes);
  if (b->format != p->in.block_format || !_mm_testz_si128(differ, differ)) return new_block(p, b, bytes);
  return b->t;
}
/** Texels of blocks: where theirs are, and which of a block's they are. */
INLINE void blocks_at(const struct plan *p, const u8 *base, uints at, ints which, floats t[4]) {
  __m128 one[8];
  IN_MEMORY(o, at);
  IN_MEMORY(i, which);
  // (Copied, as the next one's block may take the place of this one's.)
  u32 last = o[0];
  const union texel *block = block_texels(p, base + last);
  one[0] = _mm_loadu_ps(block[i[0]].f);
  for (u32 l = 1; l < 8; l++) {
    if (o[l] != last) {
      last = o[l];
      block = block_texels(p, base + last);
    }
    one[l] = _mm_loadu_ps(block[i[l]].f);
  }
  const u8 *to[8];
  for (u32 l = 0; l < 8; l++) to[l] = (const u8 *)&one[l];
  uints w[4];
  turned(to, w);
  for (u32 l = 0; l < 4; l++) t[l] = (floats)w[l];
}
/** The components that are asked for of a corner's texels. sub: which of a block's. */
INLINE void texels(const struct plan *p, const u8 *at[8], u32 lanes, ints sub, floats t[4]) {
  uints w[4];
  if (p->in.blocks) {
    // (Copied, as the next one's block may take the place of this one's.)
    __m128 one[8];
    u32 which[8];
    _mm256_storeu_si256((__m256i *)(void *)which, (__m256i)sub);
    const u8 *last = NULL;
    const union texel *block = NULL;
    for (u32 l = 0; l < 8; l++) {
      if (!(lanes >> l & 1)) one[l] = _mm_setzero_ps();
      else {
        if (at[l] != last) {
          last = at[l];
          block = block_texels(p, last);
        }
        one[l] = _mm_loadu_ps(block[which[l]].f);
      }
      at[l] = (const u8 *)&one[l];
    }
    turned(at, w);
    for (u32 i = 0; i < 4; i++) t[i] = (floats)w[i];
    return;
  }
  words(at, p->in.bytes, w);
  for (u32 i = 0; i < 4; i++)
    if (p->in.wants >> i & 1) t[i] = made(&p->in, &p->in.c[i], w);
}

// ------------------------------------------------------------------- levels

/** sampler.c's quick_at(): of a flat picture, whose texels are all there. Gives the lanes whose texels aren't. */
static u32 quick(struct call *k, const struct spots *q, const struct sizes *s, u32 lanes, bool linear, floats out[4]) {
  const struct plan *const p = k->p;
  const floats u = p->texels ? q->u : q->u * s->fw, v = p->texels ? q->v : q->v * s->fh;
  const u32 far = lanes & ~bits_of(not_far(u) & not_far(v));
  k->odd |= far;
  lanes &= ~far;
  const ints z = q->layer + (i32)p->in.first_layer;
  u32 there = lanes;
  struct corner c[4];
  const u8 *at[4][8];
  uints w[4][4];
  if (!linear) {
    const ints x = wrapped(p->wrap[0], to_ints(down(u)) + q->move[0], s->w, p->power[0]), y = wrapped(p->wrap[1], to_ints(down(v)) + q->move[1], s->h, p->power[1]);
    if (p->bordered) there &= ~bits_of(x | y);
    c[0] = (struct corner){column(&p->in, x + s->x) + row(&p->in, y + s->y, z), there};
    if (!find(&k->pages, c, 1, at)) return 0;
    words(at[0], p->in.bytes, w[0]);
    for (u32 i = 0; i < 4; i++)
      if (p->in.wants >> i & 1) out[i] = made(&p->in, &p->in.c[i], w[0]);
    return lanes & ~there;
  }
  ints x, y;
  floats px, py;
  between(u, &x, &px);
  between(v, &y, &py);
  x += q->move[0], y += q->move[1];
  const ints x1 = wrapped(p->wrap[0], x + 1, s->w, p->power[0]), y1 = wrapped(p->wrap[1], y + 1, s->h, p->power[1]);
  x = wrapped(p->wrap[0], x, s->w, p->power[0]);
  y = wrapped(p->wrap[1], y, s->h, p->power[1]);
  if (p->bordered) there &= ~bits_of(x | y | x1 | y1);
  const uints c0 = column(&p->in, x + s->x), c1 = column(&p->in, x1 + s->x), r0 = row(&p->in, y + s->y, z), r1 = row(&p->in, y1 + s->y, z);
  c[0] = (struct corner){r0 + c0, there};
  c[1] = (struct corner){r0 + c1, there};
  c[2] = (struct corner){r1 + c0, there};
  c[3] = (struct corner){r1 + c1, there};
  if (!find(&k->pages, c, 4, at)) return 0;
  for (u32 i = 0; i < 4; i++) words(at[i], p->in.bytes, w[i]);
  const floats qx = 1 - px, qy = 1 - py;
  for (u32 i = 0; i < 4; i++) {
    if (!(p->in.wants >> i & 1)) continue;
    floats t[4];
    for (u32 n = 0; n < 4; n++) t[n] = made(&p->in, &p->in.c[i], w[n]);
    out[i] = (t[0] * qx + t[1] * px) * qy + (t[2] * qx + t[3] * px) * py;
  }
  return lanes & ~there;
}

// What most messages are: all the texels are there, near each other, and in memory that's in one piece.

/** Texels of a corner, whichever way. */
INLINE void corner_at(const struct plan *p, const u8 *base, uints at, ints which, enum reading how, floats t[4]) {
  if (how == BLOCKS_OF_TEXELS) {
    blocks_at(p, base, at, which, t);
    return;
  }
  uints w[4];
  raw_at(&p->in, base, at, how, w);
  for (u32 i = 0; i < 4; i++)
    if (p->in.wants >> i & 1) t[i] = made(&p->in, &p->in.c[i], w);
}
INLINE floats compared(u32 function, floats t, floats ref);
/** Where a texel's column or row is, or its block's. */
INLINE ints whose(ints x, enum reading how) { return how == BLOCKS_OF_TEXELS ? x >> 2 : x; }
/**
 * A level of a flat picture or a cube's face. sums: filtered as sampler.c's level_at() does it, where what counts for nothing isn't looked at;
 * else as its quick_at() does.
 */
INLINE bool eager(struct call *k, const struct spots *q, const struct sizes *s, u32 lanes, bool linear, floats out[4], enum reading how, bool sums) {
  const struct plan *const p = k->p;
  floats u = q->u, v = q->v;
  if (!p->texels) u *= s->fw, v *= s->fh;
  // (As whole numbers, what's no float is larger than any.)
  const uints far = (uints)_mm256_max_epu32(_mm256_and_si256((__m256i)u, _mm256_set1_epi32(0x7fffffff)), _mm256_and_si256((__m256i)v, _mm256_set1_epi32(0x7fffffff)));
  if ((bits_of((ints)far > 0x47c34fff) & lanes) != 0) return false;
  const ints z = q->layer + (i32)p->in.first_layer;
  ints x, y;
  floats px, py;
  if (linear) between(u, &x, &px), between(v, &y, &py);
  else x = to_ints(down(u)), y = to_ints(down(v));
  if (p->moves) x += q->move[0], y += q->move[1];
  const i32 more = linear ? 1 : 0;
  ints x1 = x + 1, y1 = y + 1;
  const bool inside = (bits_of(x | y | (s->w - 1 - more - x) | (s->h - 1 - more - y)) & lanes) == 0;
  if (!inside) {
    if (p->cube) return false;
    x = wrapped(p->wrap[0], x, s->w, p->power[0]);
    y = wrapped(p->wrap[1], y, s->h, p->power[1]);
    if (linear) {
      x1 = wrapped(p->wrap[0], x1, s->w, p->power[0]);
      y1 = wrapped(p->wrap[1], y1, s->h, p->power[1]);
    } else x1 = x, y1 = y;
    if (p->bordered && (bits_of(x | y | x1 | y1) & lanes) != 0) return false;
  }
  const uints c0 = column(&p->in, whose(x, how) + s->x), r0 = row(&p->in, whose(y, how) + s->y, z);
  uints at[4];
  at[0] = only_those(r0 + c0, lanes);
  if (!linear) {
    const u8 *const base = in_one(&k->pages, at, 1, lanes);
    if (base == NULL) return false;
    if (sums) corner_at(p, base, at[0], (y & 3) << 2 | (x & 3), how, out);
    else as_they_are(&p->in, base, at[0], how, out);
    if (p->compares) out[0] = compared(p->shadow, out[0], q->ref);
    return true;
  }
  // (A column further: the bits between a column's are made ones, so that what's carried goes through them.)
  const uints c1 = how == BLOCKS_OF_TEXELS || !inside ? column(&p->in, whose(x1, how) + s->x) : p->in.tiled ? (c0 + p->in.next) & p->in.keep : c0 + p->in.bytes;
  const uints r1 = row(&p->in, whose(y1, how) + s->y, z);
  const floats qx = 1 - px, qy = 1 - py;
  at[1] = r0 + c1, at[2] = r1 + c0, at[3] = r1 + c1;
  if (sums) {
    // (Lanes that a corner counts for nothing in have the first one's there, which they need anyhow: x and y are the nearer ones, but for a part of 0.)
    const ints on_x = px == 0, on_y = py == 0;
    at[1] = (uints)choose_whole(on_x, (ints)at[0], (ints)at[1]);
    at[2] = (uints)choose_whole(on_y, (ints)at[0], (ints)at[2]);
    at[3] = (uints)choose_whole(on_x | on_y, (ints)at[0], (ints)at[3]);
  }
  for (u32 n = 1; n < 4; n++) at[n] = only_those(at[n], lanes);
  const u8 *const base = in_one(&k->pages, at, 4, lanes);
  if (base == NULL) return false;
  if (!sums && p->in.calm && (bits_of(px + py != 0) & lanes) == 0) {
    // (Not between any: pixels that are as large as texels. The others' pages were asked for all the same.)
    as_they_are(&p->in, base, at[0], how, out);
    return true;
  }
  floats t[4][4];
  if (sums) {
    const ints sx[2] = {x & 3, x1 & 3}, sy[2] = {(y & 3) << 2, (y1 & 3) << 2};
    const floats weight[4] = {qx * qy, px * qy, qx * py, px * py};
    floats sum[4] = {0};
    for (u32 n = 0; n < 4; n++) {
      corner_at(p, base, at[n], sy[n >> 1] | sx[n & 1], how, t[n]);
      if (p->compares) t[n][0] = compared(p->shadow, t[n][0], q->ref);
    }
    for (u32 i = 0; i < 4; i++) {
      if (!(p->in.wants >> i & 1)) continue;
      // (What doesn't count isn't added even if it's no number: which matters only where there may be such.)
      for (u32 n = 0; n < 4; n++) {
        const floats part = t[n][i] * weight[n];
        sum[i] += p->in.calm || p->compares ? part : (floats)((ints)part & (weight[n] != 0));
      }
      out[i] = sum[i];
    }
    return true;
  }
  if (how == HALVES) {
    for (u32 n = 0; n < 4; n++) halves_at(&p->in, base, at[n], t[n]);
    for (u32 i = 0; i < 4; i++)
      if (i < 3 || (p->in.wants & 8)) out[i] = (t[0][i] * qx + t[1][i] * px) * qy + (t[2][i] * qx + t[3][i] * px) * py;
    return true;
  }
  uints w[4][4];
  for (u32 n = 0; n < 4; n++) raw_at(&p->in, base, at[n], how, w[n]);
  for (u32 i = 0; i < 4; i++) {
    if (!(p->in.wants >> i & 1)) continue;
    floats e[4];
    for (u32 n = 0; n < 4; n++) e[n] = how == EIGHTS ? eighth(&p->in, i, w[n][0]) : made(&p->in, &p->in.c[i], w[n]);
    out[i] = (e[0] * qx + e[1] * px) * qy + (e[2] * qx + e[3] * px) * py;
  }
  return true;
}
/** Has f do eight lanes at a time. */
INLINE void by_eight(struct call *k, u32 lanes, answer *out, void (*f)(struct call *k, u32 from, u32 lanes, floats out[4])) {
  u32 odd = 0;
  for (u32 from = 0; from < k->p->lanes && !k->pages.missing; from += 8) {
    if ((lanes >> from & 255) == 0) continue;
    k->odd = 0;
    f(k, from, lanes >> from & 255, out[from / 8]);
    odd |= k->odd << from;
  }
  k->odd = odd;
}
static void sample_8(struct call *k, u32 from, u32 lanes, floats out[4]);
INLINE ints layer_of(const struct plan *p, floats r);
/** One level, and one filter whether it's larger or smaller: how large it's drawn doesn't matter. */
INLINE void flat(struct call *k, u32 lanes, answer *out, enum reading how, bool sums) {
  const struct plan *const p = k->p;
  const float *const u = (const float *)(const void *)register_at(k, p->u), *const v = (const float *)(const void *)register_at(k, p->v),
              *const r = (const float *)(const void *)register_at(k, p->r), *const ref = (const float *)(const void *)register_at(k, p->ref);
  struct spots q;
  q.layer = whole_all(0);
  u32 odd = 0;
  for (u32 from = 0; from < p->lanes; from += 8) {
    const u32 those = lanes >> from & 255;
    if (those == 0) continue;
    q.u = (floats)_mm256_loadu_ps(u + from);
    q.v = (floats)_mm256_loadu_ps(v + from);
    if (p->array) q.layer = layer_of(p, (floats)_mm256_loadu_ps(r + from));
    if (p->compares) q.ref = (floats)_mm256_loadu_ps(ref + from);
    if (eager(k, &q, &p->in.only, those, p->min != 0 && p->floats, out[from / 8], how, sums)) continue;
    k->odd = 0;
    sample_8(k, from, those, out[from / 8]);
    if (k->pages.missing) return;
    odd |= k->odd << from;
  }
  k->odd = odd;
}
/** Texels by their numbers, if all of them are there. */
static void fetch_8(struct call *k, u32 from, u32 lanes, floats out[4]);
INLINE void flat_fetch(struct call *k, u32 lanes, answer *out, enum reading how) {
  const struct plan *const p = k->p;
  const struct sizes *const s = &p->in.only;
  for (u32 from = 0; from < p->lanes && !k->pages.missing; from += 8) {
    const u32 those = lanes >> from & 255;
    if (those == 0) continue;
    const ints x = whole_number(k, p->u, from), y = whole_number(k, p->v, from), z = whole_number(k, p->r, from), level = whole_number(k, p->lod, from),
               one = whole_number(k, p->sample, from);
    const uints out_of = (uints)(x | y | z | one | (s->w - 1 - x) | (s->h - 1 - y) | (s->d - 1 - z) | ((i32)p->samples - 1 - one));
    if (((bits_of((ints)out_of) | ~bits_of(level == 0)) & those) == 0) {
      uints at = column(&p->in, whose(x, how) + s->x) + row(&p->in, whose(y, how) + s->y, z + (i32)p->in.first_layer);
      if (p->samples > 1) at += spread(&p->in.deeper, (uints)one);
      at = only_those(at, those);
      const u8 *const base = in_one(&k->pages, &at, 1, those);
      if (base != NULL) {
        if (how == BLOCKS_OF_TEXELS) blocks_at(p, base, at, (y & 3) << 2 | (x & 3), out[from / 8]);
        else as_they_are(&p->in, base, at, how, out[from / 8]);
        continue;
      }
    }
    fetch_8(k, from, those, out[from / 8]);
  }
}
#define FILTERED(NAME, HOW, SUMS)                                                                                                  \
  static bool eager_##NAME(struct call *k, const struct spots *q, const struct sizes *s, u32 lanes, bool linear, floats out[4]) {  \
    return eager(k, q, s, lanes, linear, out, HOW, SUMS);                                                                          \
  }                                                                                                                                \
  static void flat_##NAME(struct call *k, u32 lanes, answer *out) { flat(k, lanes, out, HOW, SUMS); }
#define FETCHED(HOW) \
  static void fetch_##HOW(struct call *k, u32 lanes, answer *out) { flat_fetch(k, lanes, out, HOW); }
FILTERED(EIGHTS, EIGHTS, false)
FILTERED(HALVES, HALVES, false)
FILTERED(UP_TO_4, UP_TO_4, false)
FILTERED(OF_8, OF_8, false)
FILTERED(OF_16, OF_16, false)
FILTERED(sum_UP_TO_4, UP_TO_4, true)
FILTERED(sum_OF_8, OF_8, true)
FILTERED(sum_OF_16, OF_16, true)
FILTERED(sum_BLOCKS, BLOCKS_OF_TEXELS, true)
FETCHED(EIGHTS)
FETCHED(HALVES)
FETCHED(UP_TO_4)
FETCHED(OF_8)
FETCHED(OF_16)
FETCHED(BLOCKS_OF_TEXELS)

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
    if (!(p->in.wants >> i & 1)) continue;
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
    if (p->in.blocks) {
      sub[i] = (y & 3) << 2 | (x & 3);
      x >>= 2, y >>= 2;
    }
    const ints z = q[i].z + s->z + (i32)p->in.first_layer;
    c[i].at = column(&p->in, x + s->x) + row(&p->in, y + s->y, z);
    c[i].lanes = q[i].lanes;
  }
  const u8 *at[8][8];
  if (!find(&k->pages, c, n, at)) return false;
  for (u32 i = 0; i < n; i++) {
    texels(p, at[i], q[i].lanes, sub[i], t[i]);
    if (q[i].border != 0) {
      const ints border = mask_of(q[i].border);
      for (u32 e = 0; e < 4; e++)
        if (p->in.wants >> e & 1) t[i][e] = choose(border, all(p->border.f[e]), t[i][e]);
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
    if (linear) between(x, &first[i], &part[i]);
    else first[i] = to_ints(down(x));
    first[i] += q->move[i];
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
  struct sizes these;
  const struct sizes *const s = sizes_of(&p->in, level, &these);
  if (p->eager == NULL) {
    level_any(k, q, s, lanes, linear, out);
    return;
  }
  if (p->eager(k, q, s, lanes, linear, out)) return;
  if (k->pages.missing) return;
  const u32 rest = p->quick ? quick(k, q, s, lanes, linear, out) : lanes;
  if (rest == 0 || k->pages.missing) return;
  floats more[4];
  level_any(k, q, s, rest, linear, more);
  const ints those = mask_of(rest);
  for (u32 i = 0; i < 4; i++)
    if (p->in.wants >> i & 1) out[i] = choose(those, more[i], out[i]);
}

/** sampler.c's sampled(): between levels. */
static void sampled(struct call *k, const struct spots *q, floats lod, u32 lanes, floats out[4]) {
  const struct plan *const p = k->p;
  const ints larger = lod <= 0;
  floats l = all(0);
  if (p->mip != 0 && !p->in.one_level) l = choose(lod > 0, choose(lod < p->last, lod, all(p->last)), l);
  if (p->mip == 1) l = down(l + 0.5f);
  const floats whole = down(l);
  const ints first = to_ints(whole) + (i32)p->in.first_level;
  // Lanes that filter: all of them, or none, unless the state has it one way for larger pictures, and another for smaller ones.
  const u32 linear = !p->floats ? 0 : (p->mag != 0 ? lanes & bits_of(larger) : 0) | (p->min != 0 ? lanes & ~bits_of(larger) : 0);
  if (linear != 0) level_at(k, q, first, linear, true, out);
  if (linear != lanes && !k->pages.missing) {
    floats sharp[4];
    level_at(k, q, first, lanes & ~linear, false, linear != 0 ? sharp : out);
    if (linear != 0)
      for (u32 i = 0; i < 4; i++)
        if (p->in.wants >> i & 1) out[i] = choose(mask_of(linear), out[i], sharp[i]);
  }
  if (p->mip != 3 || p->in.one_level || k->pages.missing) return;
  const floats part = down((l - whole) * 256) * (1.0f / 256);
  const u32 more = lanes & bits_of(part != 0);
  if (more == 0) return;
  floats next[4];
  if ((more & linear) != 0) level_at(k, q, first + 1, more & linear, true, next);
  if ((more & ~linear) != 0 && !k->pages.missing) {
    floats sharp[4];
    level_at(k, q, first + 1, more & ~linear, false, (more & linear) != 0 ? sharp : next);
    if ((more & linear) != 0)
      for (u32 i = 0; i < 4; i++)
        if (p->in.wants >> i & 1) next[i] = choose(mask_of(linear), next[i], sharp[i]);
  }
  if (k->pages.missing) return;
  struct sum sum = {0};
  add(p, &sum, out, 1 - part);
  add(p, &sum, next, part);
  const ints those = mask_of(more);
  for (u32 i = 0; i < 4; i++)
    if (p->in.wants >> i & 1) out[i] = choose(those, sum.of[i], out[i]);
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
static void sample_8(struct call *k, u32 from, u32 lanes, floats out[4]) {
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
    if (k->pages.missing) return;
    const ints there = mask_of(those);
    for (u32 n = 0; n < 4; n++) {
      if (!(p->in.wants >> n & 1)) continue;
      sum[n] += (floats)((ints)(one[n] / a.probes) & there);
      // (One that's alone is what it is.)
      if (i == 0) out[n] = one[n];
    }
  }
  const ints alone = a.probes == 1;
  for (u32 n = 0; n < 4; n++)
    if (p->in.wants >> n & 1) out[n] = choose(alone, out[n], sum[n]);
}
/** One component of the four texels that would be between, the lower left one first, against the clock. */
static void gather_8(struct call *k, u32 from, u32 lanes, floats out[4]) {
  const struct plan *const p = k->p;
  struct sample a;
  sample_of(k, from, lanes, &a);
  ints level = whole_all((i32)p->in.first_level);
  if (p->leveled) level += to_ints((floats)((ints)choose(a.lod < p->last, even(a.lod), all(p->last)) & (a.lod > 0)));
  struct sizes these;
  const struct sizes *const s = sizes_of(&p->in, level, &these);
  const floats c[2] = {a.at.u, a.at.v};
  const ints n[2] = {s->w, s->h};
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
      around(&at[i], lanes, s->w);
      continue;
    }
    at[i].x = wrapped(p->wrap[0], at[i].x, s->w, p->power[0]);
    at[i].y = wrapped(p->wrap[1], at[i].y, s->h, p->axes == 1 ? true : p->power[1]);
    at[i].border = lanes & bits_of(at[i].x | at[i].y);
    at[i].lanes &= ~at[i].border;
  }
  floats t[4][4];
  if (!texels_at(k, s, at, 4, t)) return;
  const u32 one = (u32)__builtin_ctz(p->in.wants);
  for (u32 i = 0; i < 4; i++) out[i] = p->compares ? compared(p->shadow, t[i][0], a.at.ref) : t[i][one];
}
/** Texels as they are, by their numbers; what isn't there is 0. */
static void fetch_8(struct call *k, u32 from, u32 lanes, floats out[4]) {
  const struct plan *const p = k->p;
  const ints x = whole_number(k, p->u, from);
  const u8 *at[1][8];
  struct corner c;
  floats t[4];
  if (p->s->type == TYPE_BUFFER) {
    const u32 there = lanes & bits_of((uints)x < p->width);
    c = (struct corner){(uints)x * p->s->pitch + p->in.skip, there};
    if (!find(&k->pages, &c, 1, at)) return;
    texels(p, at[0], there, x, t);
    const ints those = mask_of(there);
    for (u32 i = 0; i < 4; i++)
      if (p->in.wants >> i & 1) out[i] = (floats)((ints)t[i] & those);
    return;
  }
  const uints level = (uints)whole_number(k, p->lod, from), sample = (uints)whole_number(k, p->sample, from);
  ints good = (level < p->in.levels) & (sample < p->samples);
  struct sizes these;
  const struct sizes *const s = sizes_of(&p->in, (ints)(level & (uints)good) + (i32)p->in.first_level, &these);
  struct places q = {.x = x + p->moved[0], .y = whole_number(k, p->v, from) + p->moved[1], .z = whole_number(k, p->r, from) + (p->deep ? p->moved[2] : 0)};
  if (p->axes == 1) {
    // (A line's layer is its second coordinate.)
    q.z = p->array ? q.y - p->moved[1] : whole_all(0);
    q.y = whole_all(0);
  }
  good &= ((uints)q.x < (uints)s->w) & ((uints)q.y < (uints)s->h) & ((uints)q.z < (uints)s->d);
  q.x &= good, q.y &= good, q.z &= good;
  q.lanes = lanes & bits_of(good);
  q.border = 0;
  if (p->samples == 1) {
    if (!texels_at(k, s, &q, 1, &t)) return;
  } else {
    // (Those are in tiles of 64 KiB always, and are one level.)
    c = (struct corner){column(&p->in, q.x + s->x) + row(&p->in, q.y + s->y, q.z + (i32)p->in.first_layer) + spread(&p->in.deeper, sample & (uints)good), q.lanes};
    if (!find(&k->pages, &c, 1, at)) return;
    texels(p, at[0], q.lanes, x, t);
  }
  for (u32 i = 0; i < 4; i++)
    if (p->in.wants >> i & 1) out[i] = (floats)((ints)t[i] & good);
}

/** How large a level is, and how many there are. */
static void size_8(struct call *k, u32 from, u32 lanes, floats out[4]) {
  const struct plan *const p = k->p;
  const uints level = (uints)whole_number(k, p->lod, from);
  const ints good = level < p->in.levels, layers = whole_all(p->array ? (i32)p->in.layers : 0);
  struct sizes these;
  const struct sizes *const s = sizes_of(&p->in, (ints)(level & (uints)good) + (i32)p->in.first_level, &these);
  out[0] = (floats)(s->w & good);
  out[1] = (floats)((p->axes == 1 ? layers : s->h) & good);
  out[2] = (floats)((p->deep ? s->d : p->axes == 1 ? whole_all(0) : layers) & good);
  out[3] = (floats)word_all(p->in.levels);
}
static void planes(struct call *k, u32 lanes, answer *out) {
  for (u32 i = 0; i < k->p->lanes / 8; i++)
    for (u32 e = 0; e < 4; e++) out[i][e] = (floats)word_all(e < 2 ? k->p->planes[e] : 0);
}
static void sample(struct call *k, u32 lanes, answer *out) { by_eight(k, lanes, out, sample_8); }
static void gather(struct call *k, u32 lanes, answer *out) { by_eight(k, lanes, out, gather_8); }
static void fetch(struct call *k, u32 lanes, answer *out) { by_eight(k, lanes, out, fetch_8); }
static void size(struct call *k, u32 lanes, answer *out) { by_eight(k, lanes, out, size_8); }
static void ways(struct plan *p) {
  static const struct {
    eager_fn *eager;
    lanes_fn *flat;
  } WAY[2][6] = {{[EIGHTS] = {eager_EIGHTS, flat_EIGHTS},
                  [HALVES] = {eager_HALVES, flat_HALVES},
                  [UP_TO_4] = {eager_UP_TO_4, flat_UP_TO_4},
                  [OF_8] = {eager_OF_8, flat_OF_8},
                  [OF_16] = {eager_OF_16, flat_OF_16}},
                 {[EIGHTS] = {eager_sum_UP_TO_4, flat_sum_UP_TO_4},
                  [HALVES] = {eager_sum_OF_8, flat_sum_OF_8},
                  [UP_TO_4] = {eager_sum_UP_TO_4, flat_sum_UP_TO_4},
                  [OF_8] = {eager_sum_OF_8, flat_sum_OF_8},
                  [OF_16] = {eager_sum_OF_16, flat_sum_OF_16},
                  [BLOCKS_OF_TEXELS] = {eager_sum_BLOCKS, flat_sum_BLOCKS}}};
  static lanes_fn *const FETCH_WAY[] = {[EIGHTS] = fetch_EIGHTS, [HALVES] = fetch_HALVES, [UP_TO_4] = fetch_UP_TO_4, [OF_8] = fetch_OF_8, [OF_16] = fetch_OF_16,
                                        [BLOCKS_OF_TEXELS] = fetch_BLOCKS_OF_TEXELS};
  for (u32 i = 0; i < p->give_n; i++) {
    p->give_at[i] = p->give[i] * (u32)sizeof(floats);
    p->gives_numbers |= p->give[i] >= 4;
  }
  p->run = p->work == SAMPLE ? sample : p->work == FETCH ? fetch : p->work == GATHER ? gather : p->work == ASK_SIZE ? size : planes;
  if (p->work == ASK_SIZE || p->work == ASK_MCS) return;
  bool eights = p->in.bytes == 4, halves = p->in.bytes == 8;
  for (u32 i = 0; i < 4; i++) {
    eights &= (p->in.c[i].made == PART && p->in.c[i].bits == 8) || (i == 3 && p->in.c[i].made == ALL && p->floats);
    halves &= p->in.c[i].made == HALF && p->in.c[i].word * 32u + p->in.c[i].at == i * 16;
  }
  const enum reading how = p->in.blocks ? BLOCKS_OF_TEXELS : eights ? EIGHTS : halves ? HALVES : p->in.bytes <= 4 ? UP_TO_4 : p->in.bytes == 8 ? OF_8 : OF_16;
  if (p->work == FETCH) {
    if (p->s->type == TYPE_2D && p->in.one_level && !p->moves) p->run = FETCH_WAY[how];
    return;
  }
  if (p->axes != 2 || p->reduction >= 2 || p->work != SAMPLE) return;
  p->eager = WAY[!p->quick][how].eager;
  if (!p->cube && p->in.one_level && !p->leveled && !p->probes && !p->moves && p->r_bits == 0 && !p->small) p->run = WAY[!p->quick][how].flat;
}

/** Halves of floats: sampler.c's, which has one kind of number that's none. */
INLINE __m128i to_halves(floats x) {
  const __m128i h = _mm256_cvtps_ph((__m256)x, _MM_FROUND_TO_NEAREST_INT);
  const ints odd = x != x;
  if (none(odd)) return h;
  const __m128i mask = _mm_packs_epi32(_mm256_castsi256_si128((__m256i)odd), _mm256_extracti128_si256((__m256i)odd, 1));
  return _mm_blendv_epi8(h, _mm_or_si128(_mm_and_si128(h, _mm_set1_epi16((short)0x8000)), _mm_set1_epi16(0x7e00)), mask);
}
INLINE void give(const struct plan *p, u8 *to, u32 from, u32 lanes, answer out) {
  if (p->gives_numbers) out[4] = all(0), out[5] = (floats)word_all(p->in.one);
  const u8 *const answers = (const u8 *)out;
  // (Taken out of the plan first: for all the compiler knows it may be written to by what goes back.)
  const u32 n = p->give_n, apart = p->back, where[4] = {p->give_at[0], p->give_at[1], p->give_at[2], p->give_at[3]};
  if (!p->small_back) {
    u8 *at = to + from * 4;
    if (lanes == 255) {
      for (u32 i = 0; i < n; i++, at += apart) _mm256_storeu_ps((float *)(void *)at, *(const __m256 *)(const void *)(answers + where[i]));
      return;
    }
    const ints mask = mask_of(lanes);
    for (u32 i = 0; i < n; i++, at += apart) {
      const floats was = (floats)_mm256_loadu_ps((const float *)(const void *)at);
      _mm256_storeu_ps((float *)(void *)at, (__m256)choose(mask, *(const floats *)(const void *)(answers + where[i]), was));
    }
    return;
  }
  const ints mask = mask_of(lanes);
  const __m128i narrow = _mm_packs_epi32(_mm256_castsi256_si128((__m256i)mask), _mm256_extracti128_si256((__m256i)mask, 1));
  for (u32 i = 0; i < n; i++) {
    const floats x = *(const floats *)(const void *)(answers + where[i]);
    __m128i h;
    if (p->floats) h = to_halves(x);
    else {
      const __m256i low = _mm256_and_si256((__m256i)x, _mm256_set1_epi32(0xffff));
      h = _mm_packus_epi32(_mm256_castsi256_si128(low), _mm256_extracti128_si256(low, 1));
    }
    __m128i *const at = (__m128i *)(void *)(to + i * apart + from * 2);
    _mm_storeu_si128(at, _mm_blendv_epi8(_mm_loadu_si128(at), h, narrow));
  }
}

bool sampler_lanes(struct card *c, struct thread *t, const struct message *m, const struct surface *s, bool *good) {
  const struct user *const user = t->of;
  struct worker *const w = user->w;
  struct kept *all_kept = mine;
  if (w->reach.faulted || s->stamp == 0) return false;
  if (all_kept == NULL) {
    all_kept = mine = aligned_alloc(64, (sizeof *mine + 63) / 64 * 64);
    memset(mine, 0, sizeof *mine);
  }
  // What the plan is for.
  const u32 desc = m->descriptor;
  const u32 *const head = desc >> 19 & 1 ? (const u32 *)(const void *)m->from[0] : NULL;
  const u32 sizes = m->from_grfs[0] | m->from_grfs[1] << 8 | m->to_grfs << 16 | m->width << 24, h2 = head != NULL ? head[2] : 0;
  const enum work work = KINDS[SAMPLER_TYPE(desc)].kind;
  u64 at = 0;
  __m128i state = _mm_setzero_si128();
  if (work <= GATHER && work != FETCH) {
    at = (head != NULL ? user->shader->dynamic + (head[3] & ~31u) : user->shader->samplers) + FIELD(desc, 11, 8) * 16;
    const u8 *const p = at % 16 != 0 ? NULL : reach_look_at(&w->reach, at);
    if (p == NULL) return false;
    state = _mm_loadu_si128((const __m128i *)(const void *)p);
  }
  // (Which one of a few samplers it is is in the first of these bits, and what else tells plans apart in the others.)
  const u64 hash = (s->stamp * 0x9e3779b97f4a7c15u ^ desc >> 8 ^ (u64)h2 << 20) * 0xff51afd7ed558ccdu;
  const u32 set = (u32)(hash >> 32) % (PLANS / SET);
  const __m256i key = _mm256_inserti128_si256(_mm256_castsi128_si256(state), _mm_set_epi32(0, (i32)h2, (i32)sizes, (i32)(desc & ~0xfffu)), 1);
  struct plan *p = NULL;
  for (u32 i = 0; i < SET && p == NULL; i++) {
    struct plan *const one = &all_kept->plan[set * SET + i];
    if (one->key.stamp != s->stamp) continue;
    const __m256i is = _mm256_loadu2_m128i((const __m128i *)(const void *)&one->key.descriptor, (const __m128i *)(const void *)one->key.state);
    if (none((ints)_mm256_xor_si256(key, is))) p = one;
  }
  if (p == NULL) {
    p = &all_kept->plan[set * SET + all_kept->next[set]++ % SET];
    p->key = (struct key){.stamp = s->stamp, .descriptor = desc & ~0xfffu, .sizes = sizes, .header = h2};
    _mm_storeu_si128((__m128i *)(void *)p->key.state, state);
    make(p, w, user, m, s, at);
  }
  if (!p->good) return false;
  if (p->frame) {
    const u64 border = user->shader->dynamic + p->border_at;
    const u8 *b = border % 16 != 0 ? NULL : reach_look_at(&w->reach, border);
    if (b == NULL) return false;
    memcpy(&p->border, b, 16);
  }
  if (p->stales && *surface_noted(s) != p->noted) sampler_stale(w, t, s, KINDS[SAMPLER_TYPE(desc)].name);

  struct call k = {.p = p, .pages = {&p->in, &w->reach, false}, .payload = {m->from[0], m->from[1]}, .first_n = m->from_grfs[0]};
  const u32 lanes = m->lanes & p->all;
  answer out[4];
  p->run(&k, lanes, out);
  if (k.pages.missing) return false;
  const u32 rest = k.odd;
  *good = true;
  // (These first, as what comes back may go where the payload is.)
  if (rest != 0) {
    struct message few = *m;
    few.lanes = rest;
    *good = sampler_one_by_one(c, t, &few, s);
  }
  const u32 done = lanes & ~rest;
  for (u32 from = 0; from < p->lanes; from += 8)
    if (done >> from & 255) give(p, m->to, from, done >> from & 255, out[from / 8]);
  if (h2 >> 23 & 1 && m->to_grfs > p->give_n * p->back / GRF_BYTES) memset(m->to + (m->to_grfs - 1) * GRF_BYTES, 0xff, 4);
  return true;
}
#pragma clang attribute pop
#endif

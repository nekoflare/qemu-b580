// Texels for eight lanes at once, on x86-64 CPUs with AVX2, FMA and halves
// (x86-64-v3): where they are in memory, and what their bits say. What a
// surface's state comes to is worked out once (texels.c), in numbers that
// need no asking for each texel. sampler_lanes.c and typed_lanes.c are made of
// this; what's right is surface_at() and texel_decode().
//
// Nothing's said in here, and nothing faults: whoever finds that a page isn't
// there leaves all of its message to those who do it one lane after the other.
#pragma once
#ifdef __x86_64__
#include "render.h"
#include <immintrin.h>
#pragma STDC FP_CONTRACT OFF

#define INLINE static inline __attribute__((always_inline))
typedef float floats __attribute__((vector_size(32)));
typedef i32 ints __attribute__((vector_size(32)));
typedef u32 uints __attribute__((vector_size(32)));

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
  uints mask[4];
  __m128i up[4];
};
/** What the level is like that each lane looks at: how large it is, and where it begins. */
struct sizes {
  ints w, h, d, x, y, z;
  floats fw, fh;
};
/** A surface, made ready. */
struct texture {
  /** The first layer that's seen, how many (cubes: faces); levels likewise; and rows from one layer to the next. */
  u32 first_layer, layers, first_level, levels, layer;
  bool one_level;
  /** By level: its size, and where it begins. (Sixteen, so that they can be looked up.) */
  u32 w[16], h[16], d[16], x[16], y[16], z[16];
  /** The first level's. */
  struct sizes only;
  u64 base;
  u32 skip, bytes_log2, bytes;
  bool tiled;
  u32 tile_across, tile_down, tile_deep, tile_bits, stride;
  /** What's added to a column's part of an address for the next one's, and the bits of it that are a column's. */
  u32 next, keep;
  struct spreading across, down, deeper;
  /** Which one a block is kept as: 0 is none. */
  u32 block_format;
  const struct format *format;
  bool blocks;
  /** Its texels are numbers of which no filter makes anything else if it's between none. */
  bool calm;
  struct component c[4];
  /** 1, as one that's always 1 is. */
  u32 one;
  /** Which of those are asked for, a bit each. */
  u32 wants;
};
/** Works all of that out but for `wants`; f: the surface's format, or how it's to be read instead. false: it's nothing for eight lanes at once. */
bool texture_of(struct texture *in, const struct surface *s, const struct format *f);
/** The same, only how large its levels are. */
void texture_sizes(struct texture *in, const struct surface *s);

// ------------------------------------------------------------------ vectors

#pragma clang attribute push(__attribute__((target("arch=x86-64-v3"))), apply_to = function)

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

/** Each lane's level, whose numbers are put in `to` if they aren't all the same one's. */
INLINE const struct sizes *sizes_of(const struct texture *in, ints level, struct sizes *to) {
  if (in->one_level) return &in->only;
  to->w = look_up(in->w, level), to->h = look_up(in->h, level), to->d = look_up(in->d, level);
  to->x = look_up(in->x, level), to->y = look_up(in->y, level), to->z = look_up(in->z, level);
  to->fw = to_floats(to->w), to->fh = to_floats(to->h);
  return to;
}

// ------------------------------------------------------------------ places

INLINE uints spread(const struct spreading *s, uints x) {
  return (uints)_mm256_sll_epi32((__m256i)(x & s->mask[0]), s->up[0]) | (uints)_mm256_sll_epi32((__m256i)(x & s->mask[1]), s->up[1]) |
         (uints)_mm256_sll_epi32((__m256i)(x & s->mask[2]), s->up[2]) | (uints)_mm256_sll_epi32((__m256i)(x & s->mask[3]), s->up[3]);
}
/** What a texel's column (or a block's) adds to its address, and what its row does. */
INLINE uints column(const struct texture *in, ints x) {
  const uints at = up_by((uints)x, in->bytes_log2);
  if (!in->tiled) return at;
  return up_by(down_by(at, in->tile_across), in->tile_bits) | spread(&in->across, at);
}
INLINE uints row(const struct texture *in, ints y, ints z) {
  uints inside = {0}, deep = (uints)z;
  if (in->tile_deep > 0) {
    inside = spread(&in->deeper, deep);
    deep = down_by(deep, in->tile_deep);
  }
  const uints at = deep * in->layer + (uints)y;
  // (The base's part of a page is in here, too.)
  if (!in->tiled) return at * in->stride + in->skip;
  return down_by(at, in->tile_down) * in->stride + (inside | spread(&in->down, at)) + in->skip;
}

// ------------------------------------------------------------------- memory

/** Where pages of a texture are looked for. */
struct pages {
  const struct texture *in;
  struct reach *r;
  /** One isn't there. */
  bool missing;
};
/** Zeros, for what isn't asked for. */
static const u8 nothing[2 * GRF_BYTES + 32];
/** The beginning of the page of a byte, by how far that is from the surface's first page; NULL: nowhere, and k->missing. */
static inline const u8 *page_at(struct pages *k, u32 at) {
  const u64 va = k->in->base + at, number = (va & 0xffffffffffffull) / PAGE;
  const u32 i = (u32)(number ^ number >> 8) % REACH;
  if (k->r->seen[false][i].page == number + 1) return k->r->seen[false][i].at;
  const u8 *p = reach_look(k->r, va, false);
  if (p == NULL) return k->missing = true, NULL;
  return p - va % PAGE;
}
/** The texels of a corner of eight lanes: how far from the surface's base they are, and which lanes want one. */
struct corner {
  uints at;
  u32 lanes;
};
/** Where each of them is in the host's memory; lanes that want none have zeros. */
static inline bool find(struct pages *k, const struct corner *c, u32 n, const u8 *to[][8]) {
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
        page = page_at(k, at[l]);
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
/** Halves of floats: float_to_half(), which has one kind of number that's none. */
INLINE __m128i to_halves(floats x) {
  const __m128i h = _mm256_cvtps_ph((__m256)x, _MM_FROUND_TO_NEAREST_INT);
  const ints odd = x != x;
  if (none(odd)) return h;
  const __m128i mask = _mm_packs_epi32(_mm256_castsi256_si128((__m256i)odd), _mm256_extracti128_si256((__m256i)odd, 1));
  return _mm_blendv_epi8(h, _mm_or_si128(_mm_and_si128(h, _mm_set1_epi16((short)0x8000)), _mm_set1_epi16(0x7e00)), mask);
}
/** x / 255, of x from 0 to 255: to the nearest float. */
INLINE floats part_of(floats x, float by, float rest) {
  return (floats)_mm256_fmadd_ps((__m256)x, _mm256_set1_ps(by), (__m256)(x * rest));
}
INLINE floats made(const struct texture *in, const struct component *c, const uints w[4]) {
  const uints from = w[c->word];
  const u32 left = 32 - c->bits - c->at, off = 32 - c->bits;
  switch ((enum made)c->made) {
  case NOTHING: return all(0);
  case ALL: return (floats)word_all(in->one);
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
INLINE floats eighth(const struct texture *in, u32 i, uints w) {
  if (i == 3 && in->c[3].made == ALL) return all(1);
  return part_of(to_floats((ints)(down_by(w, in->c[i].at) & 255)), 0x1.010102p-8f, -0x1.fdfdfep-33f);
}

/** How texels are read and taken apart: four bytes that are each a component, four halves, or whatever of so many bytes. */
enum reading { EIGHTS, HALVES, UP_TO_4, OF_8, OF_16, BLOCKS_OF_TEXELS };
/** The page of eight lanes' first texel, less how far it is from the surface's base; all the others' have to be beside it in the same way. NULL: they aren't. */
static inline __attribute__((noinline)) const u8 *other_pages(struct pages *k, const uints *at, u32 n, u32 lanes, const u8 *base, u32 page) {
  u32 left = n == 1 ? lanes : lanes * 0x01010101u, last = page;
  uints of[4];
  for (u32 i = 0; i < n; i++) of[i] = at[i] >> 12;
  for (;;) {
    u32 same = 0;
    for (u32 i = 0; i < n; i++) same |= bits_of((ints)(of[i] == last)) << 8 * i;
    left &= ~same;
    if (left == 0) return base;
    const u32 next = (u32)__builtin_ctz(left);
    last = of[next / 8][next % 8];
    const u8 *p = page_at(k, at[next / 8][next % 8]);
    if (p == NULL || p != base + (u64)last * PAGE) return NULL;
  }
}
INLINE const u8 *in_one(struct pages *k, const uints *at, u32 n, u32 lanes) {
  const uints first = (uints)_mm256_permutevar8x32_epi32((__m256i)at[0], (__m256i)whole_all(__builtin_ctz(lanes)));
  const u32 one = (u32)_mm256_extract_epi32((__m256i)first, 0), page = one / PAGE;
  const u8 *p = page_at(k, one);
  if (p == NULL) return NULL;
  p -= (u64)page * PAGE;
  uints differ = at[0] ^ first;
  for (u32 i = 1; i < n; i++) differ |= at[i] ^ first;
  if ((bits_of((ints)(differ >= PAGE)) & lanes) == 0) return p;
  return other_pages(k, at, n, lanes, p, page);
}
/** Lanes that aren't there have places like the others': where the first one's is. */
INLINE uints only_those(uints at, u32 lanes) {
  if (lanes == 255) return at;
  const uints first = (uints)_mm256_permutevar8x32_epi32((__m256i)at, (__m256i)whole_all(__builtin_ctz(lanes)));
  return (uints)choose_whole(mask_of(lanes), (ints)at, (ints)first);
}
/** Eight numbers, in memory: the compiler would rather take them out of the vector one by one, which is slower. */
#define IN_MEMORY(name, v)                                 \
  u32 name[8] __attribute__((aligned(32)));                \
  _mm256_store_si256((__m256i *)(void *)name, (__m256i)v); \
  __asm__("" : "+m"(name))
/** Four bytes for each lane. (Quicker than the CPU's own gathering.) */
INLINE uints words_at(const u8 *base, uints at) {
  IN_MEMORY(o, at);
  __m128i a = _mm_loadu_si32(base + o[0]), b = _mm_loadu_si32(base + o[4]);
  a = _mm_insert_epi32(a, *(const int *)(const void *)(base + o[1]), 1);
  a = _mm_insert_epi32(a, *(const int *)(const void *)(base + o[2]), 2);
  a = _mm_insert_epi32(a, *(const int *)(const void *)(base + o[3]), 3);
  b = _mm_insert_epi32(b, *(const int *)(const void *)(base + o[5]), 1);
  b = _mm_insert_epi32(b, *(const int *)(const void *)(base + o[6]), 2);
  b = _mm_insert_epi32(b, *(const int *)(const void *)(base + o[7]), 3);
  return (uints)_mm256_inserti128_si256(_mm256_castsi128_si256(a), b, 1);
}
INLINE __m128i pair_at(const u8 *a, const u8 *b) { return (__m128i)_mm_loadh_pi((__m128)_mm_loadu_si64(a), (const __m64 *)(const void *)b); }
/** Eight texels of eight bytes: the first four, and the others. */
INLINE void longs_at(const u8 *base, uints at, __m256i *a, __m256i *b) {
  IN_MEMORY(o, at);
  // (0, 1, 4, 5 and 2, 3, 6, 7: as both who use them want it.)
  *a = _mm256_inserti128_si256(_mm256_castsi128_si256(pair_at(base + o[0], base + o[1])), pair_at(base + o[4], base + o[5]), 1);
  *b = _mm256_inserti128_si256(_mm256_castsi128_si256(pair_at(base + o[2], base + o[3])), pair_at(base + o[6], base + o[7]), 1);
}
/** Eight lanes' texels, as words that made() takes. */
INLINE void raw_at(const struct texture *in, const u8 *base, uints at, enum reading how, uints w[4]) {
  if (how == EIGHTS || (how == UP_TO_4 && in->bytes == 4)) w[0] = words_at(base, at);
  else if (how == UP_TO_4) w[0] = (uints)_mm256_srlv_epi32((__m256i)words_at(base, at & ~3u), (__m256i)((at & 3) << 3));
  else if (how == OF_16) {
    IN_MEMORY(o, at);
    const u8 *to[8];
    for (u32 l = 0; l < 8; l++) to[l] = base + o[l];
    turned(to, w);
  } else {
    __m256i a, b;
    longs_at(base, at, &a, &b);
    w[0] = (uints)_mm256_shuffle_ps((__m256)a, (__m256)b, 0x88);
    w[1] = (uints)_mm256_shuffle_ps((__m256)a, (__m256)b, 0xdd);
  }
}
/** Eight texels of four halves, each component by itself. */
INLINE void halves_at(const struct texture *in, const u8 *base, uints at, floats t[4]) {
  __m256i a, b;
  longs_at(base, at, &a, &b);
  const __m256i pairs = _mm256_setr_epi8(0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15, 0, 1, 8, 9, 2, 3, 10, 11, 4, 5, 12, 13, 6, 7, 14, 15);
  a = _mm256_shuffle_epi8(a, pairs);
  b = _mm256_shuffle_epi8(b, pairs);
  const __m256i rg = _mm256_permute4x64_epi64(_mm256_unpacklo_epi32(a, b), 0xd8), ba = _mm256_permute4x64_epi64(_mm256_unpackhi_epi32(a, b), 0xd8);
  t[0] = (floats)_mm256_cvtph_ps(_mm256_castsi256_si128(rg));
  t[1] = (floats)_mm256_cvtph_ps(_mm256_extracti128_si256(rg, 1));
  t[2] = (floats)_mm256_cvtph_ps(_mm256_castsi256_si128(ba));
  if (in->wants & 8) t[3] = (floats)_mm256_cvtph_ps(_mm256_extracti128_si256(ba, 1));
}
/** Texels as they are. */
INLINE void as_they_are(const struct texture *in, const u8 *base, uints at, enum reading how, floats out[4]) {
  if (how == HALVES) {
    halves_at(in, base, at, out);
    // (A half that's no number may be one of those that the CPU changes.)
    const floats alpha = in->wants & 8 ? out[3] - out[3] : all(0), none_of = (out[0] - out[0]) + (out[1] - out[1]) + (out[2] - out[2]) + alpha;
    if (bits_of(none_of != none_of) == 0) return;
    how = OF_8;
  }
  uints w[4];
  raw_at(in, base, at, how, w);
  for (u32 i = 0; i < 4; i++)
    if (in->wants >> i & 1) out[i] = how == EIGHTS ? eighth(in, i, w[0]) : made(in, &in->c[i], w);
}
#pragma clang attribute pop
#endif

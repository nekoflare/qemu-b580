// Typed messages' texels for eight lanes at once, on x86-64 CPUs with AVX2,
// FMA and halves (x86-64-v3): what's usual of surface_typed.c's loop, which has
// to come to the same (tests/sampler.c). All pages are looked for before
// anything's written: if one isn't there, nothing was done.
#ifdef __x86_64__
#include "texels.h"
#include <stdlib.h>

/** How a texel's bytes are made of what's written. */
enum making {
  /** They aren't here. */
  NOT_AT_ONCE,
  /** Each component by itself, by how it's told of in the format: numbers of 32 bits, halves, and whole numbers of any size. */
  PIECES,
  /** Four normalized bytes, all of them. */
  FOUR_BYTES,
};
struct image {
  u64 stamp;
  bool good;
  enum making making;
  /** The components that are any bits of a texel, a bit each; and whether these are all of its bits. */
  u32 has;
  bool full;
  struct texture in;
};
enum { IMAGES = 16 };
static _Thread_local struct image *images;

static void ready(struct image *a, const struct surface *s) {
  memset(a, 0, sizeof *a);
  a->stamp = s->stamp;
  a->in.wants = 15;
  a->good = (s->type == TYPE_BUFFER || s->layers > 0) && texture_of(&a->in, s, s->format);
  if (!a->good) return;
  const struct format *f = s->format;
  u32 bits = 0;
  bool pieces = f->spread == SPREAD_NONE && !f->srgb;
  for (u32 i = 0; i < 4; i++) {
    const struct channel *c = &f->c[i];
    if (c->type == CH_NONE) continue;
    a->has |= BIT(i);
    bits += c->bits;
    pieces &= (c->type == CH_SF && (c->bits == 16 || c->bits == 32)) || c->type == CH_UI || c->type == CH_SI;
  }
  a->full = bits == s->bytes * 8;
  a->making = f->number == 192 || f->number == 199 ? FOUR_BYTES : pieces ? PIECES : NOT_AT_ONCE;
}

#pragma clang attribute push(__attribute__((target("arch=x86-64-v3"))), apply_to = function)

INLINE uints lanes_at(const u8 *p, u32 from) { return (uints)_mm256_loadu_si256((const __m256i *)(const void *)(p + from * 4)); }
/** A component's bits, at their place in its word: texel_encode()'s. */
INLINE uints piece(const struct channel *c, uints v) {
  uints x = v;
  if (c->type == CH_SF && c->bits == 16) x = (uints)_mm256_cvtepu16_epi32(to_halves((floats)v));
  else if (c->bits < 32 && c->type == CH_UI) x = (uints)_mm256_min_epu32((__m256i)v, _mm256_set1_epi32((i32)(BIT(c->bits) - 1)));
  else if (c->bits < 32 && c->type == CH_SI) {
    const i32 high = (i32)(BIT(c->bits - 1) - 1);
    x = (uints)_mm256_max_epi32(_mm256_min_epi32((__m256i)v, _mm256_set1_epi32(high)), _mm256_set1_epi32(-high - 1)) & (BIT(c->bits) - 1);
  }
  return up_by(x, c->at % 32);
}
/** Texels' words, of what's written of each component. */
INLINE void put_together(const struct image *a, const uints v[4], uints w[4]) {
  if (a->making == FOUR_BYTES) {
    const u32 *const at = (const u32[4]){a->in.c[0].at, a->in.c[1].at, a->in.c[2].at, a->in.c[3].at};
    for (u32 i = 0; i < 4; i++) {
      // (What's no number is 0.)
      const floats x = (floats)v[i], held = (floats)_mm256_min_ps(_mm256_max_ps((__m256)x, _mm256_setzero_ps()), _mm256_set1_ps(1));
      w[0] |= up_by((uints)_mm256_cvtps_epi32((__m256)(held * 255.0f)), at[i]);
    }
    return;
  }
  for (u32 i = 0; i < 4; i++)
    if (a->has >> i & 1) w[a->in.format->c[i].at / 32] |= piece(&a->in.format->c[i], v[i]);
}

bool typed_lanes(const struct typed *t) {
  const struct surface *const s = t->s;
  if (s->stamp == 0 || t->w->reach.faulted) return false;
  if (images == NULL) {
    images = aligned_alloc(64, (IMAGES * sizeof *images + 63) / 64 * 64);
    memset(images, 0, IMAGES * sizeof *images);
  }
  struct image *const a = &images[s->stamp % IMAGES];
  if (a->stamp != s->stamp) ready(a, s);
  if (!a->good) return false;
  const struct texture *const in = &a->in;
  // A store that leaves some of a texel as it is has to read it first, which is only done if there's nothing left of that.
  const bool reads = !t->store || !(s->plain && t->mask == 15);
  if (t->store && (a->making == NOT_AT_ONCE || (a->has & ~t->mask) != 0 || (reads && !a->full) || (a->making == FOUR_BYTES && t->mask != 15))) return false;

  uints at[4] = {{0}};
  u32 there[4] = {0};
  for (u32 n = 0; n < t->width / 8; n++) {
    const u32 those = t->lanes >> n * 8 & 255;
    if (those == 0) continue;
    const uints x = lanes_at(t->at[0], n * 8);
    uints y = lanes_at(t->at[1], n * 8), z = lanes_at(t->at[2], n * 8);
    if (s->type == TYPE_BUFFER) {
      there[n] = those & bits_of(x < s->width);
      at[n] = x * s->pitch + in->skip;
      continue;
    }
    if (s->type == TYPE_1D) z = s->array ? y : (uints){0}, y = (uints){0};
    else if (s->type == TYPE_2D && !s->array) z = (uints){0};
    const ints inside = (x < (uints)in->only.w) & (y < (uints)in->only.h) & (z < (uints)in->only.d);
    there[n] = those & bits_of(inside);
    at[n] = column(in, (ints)x + in->only.x) + row(in, (ints)y + in->only.y, (ints)z + in->only.z + (i32)in->first_layer);
  }
  // Where they are.
  u8 *to[32];
  u32 last = ONES;
  u8 *page = NULL;
  for (u32 n = 0; n < t->width / 8; n++) {
    IN_MEMORY(o, at[n]);
    for (u32 m = there[n]; m != 0; m &= m - 1) {
      const u32 l = (u32)__builtin_ctz(m);
      if (o[l] / PAGE != last) {
        last = o[l] / PAGE;
        const u64 va = in->base + o[l];
        if (reads) page = reach_look_at(&t->w->reach, va, false);
        if (reads && page == NULL) return false;
        if (t->store) page = reach_look_at(&t->w->reach, va, true);
        if (page == NULL) return false;
        page -= va % PAGE;
      }
      to[n * 8 + l] = page + o[l] % PAGE;
    }
  }

  for (u32 n = 0; n < t->width / 8; n++) {
    const u32 those = t->lanes >> n * 8 & 255;
    if (those == 0) continue;
    uints w[4] = {{0}, {0}, {0}, {0}};
    if (t->store) {
      uints v[4] = {{0}, {0}, {0}, {0}};
      for (u32 i = 0; i < 4; i++)
        if (t->mask >> i & 1) v[i] = lanes_at(t->from[i], n * 8);
      put_together(a, v, w);
      u32 word[4][8];
      memcpy(word, w, sizeof word);
      // (One after the other, as the last of those that write to the same place has it.)
      for (u32 m = there[n]; m != 0; m &= m - 1) {
        const u32 l = (u32)__builtin_ctz(m);
        u8 *const p = to[n * 8 + l];
        if (in->bytes >= 4)
          for (u32 i = 0; i < in->bytes / 4; i++) memcpy(p + i * 4, &word[i][l], 4);
        else memcpy(p, &word[0][l], in->bytes);
      }
      continue;
    }
    const u8 *from[8];
    for (u32 l = 0; l < 8; l++) from[l] = there[n] >> l & 1 ? to[n * 8 + l] : nothing;
    words(from, in->bytes, w);
    const ints here = mask_of(there[n]), run = mask_of(those);
    u8 *back = t->to + n * 32;
    for (u32 i = 0; i < 4; i++) {
      if (!(t->mask >> i & 1)) continue;
      const floats e = (floats)((ints)made(in, &in->c[i], w) & here);
      _mm256_storeu_ps((float *)(void *)back, (__m256)choose(run, e, (floats)_mm256_loadu_ps((const float *)(const void *)back)));
      back += t->apart;
    }
  }
  return true;
}
#pragma clang attribute pop
#endif

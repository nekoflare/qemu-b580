// Pixels, sixteen at a time: what render_raster.c and render_pixel.c do for
// one after the other, for the formats, tiles and states that are usual, on
// x86-64 with AVX2 and halves. It has to come to the same bits, and to touch
// the same bytes of memory; what isn't here is theirs (tests/raster.c).
//
// Four squares of 2x2 pixels are done at once, as a thread has them: a
// square's upper two pixels are its first two lanes. In every kind of tile a
// square is two pieces of memory, a row each, in one page.
#include "render_draw.h"
#include <math.h>

#ifdef __x86_64__
#include <immintrin.h>
#pragma clang attribute push(__attribute__((target("arch=x86-64-v3"))), apply_to = function)
#pragma STDC FP_CONTRACT OFF

bool fast_there(void) { return __builtin_cpu_supports("x86-64-v3") != 0; }

// ---------------------------------------------------------------- where squares are

/** A layer of a level of a surface: what's the same for all of its squares. */
struct view {
  const struct tiling *t;
  u64 base, rows, pitch;
  /** From a square's first row to its second, and from its first column to its second. */
  u64 step;
  u32 next;
  u32 x, y, in, shift, bits, samples;
  /** How many of the bits of a place, in bytes and in rows, are within a page. */
  u32 page_across, page_down;
  bool interleaved;
};
static inline bool view_of(struct view *v, const struct surface *s, u32 z, u32 level) {
  const u32 bytes = s->bytes;
  if (bytes == 0 || bytes > 16 || (bytes & (bytes - 1)) != 0 || s->type == TYPE_1D) return false;
  const struct tiling *const t = s->tiling;
  v->t = t;
  v->base = s->base;
  v->x = s->at[level].x;
  v->y = s->at[level].y;
  v->shift = (u32)__builtin_ctz(bytes);
  v->samples = s->samples;
  v->interleaved = s->interleaved && s->samples > 1;
  v->in = 0;
  z += s->at[level].z;
  if (t == NULL) {
    v->pitch = v->step = s->pitch;
    v->next = bytes;
  } else {
    // (One at half a page is said to be wrong, and drawn to all the same.)
    if (s->base % PAGE != 0) return false;
    if (t->r > 0) {
      v->in = t->deep[z & ((1u << t->r) - 1)];
      z >>= t->r;
    }
    v->bits = (u32)t->u + t->v + t->r + t->s;
    v->pitch = (u64)s->pitch << (v->bits - t->u);
    // (Nor is a pitch that isn't of whole tiles: a tile isn't whole pages then.)
    if (v->pitch % PAGE != 0) return false;
    v->step = t->down[1];
    v->next = t->across[bytes];
    v->page_across = (u32)__builtin_popcount(t->across[(1u << t->u) - 1] % PAGE);
    v->page_down = (u32)__builtin_popcount(t->down[(1u << t->v) - 1] % PAGE);
  }
  v->rows = (u64)z * s->layer;
  return ((v->rows + v->y) & 1) == 0 && (v->x & 1) == 0;
}
/** Where that is; NULL: nowhere, which is no fault yet: the plain way finds it out, and tells. (One that was met before stays one.) */
static inline u8 *ask(struct reach *r, u64 va, bool write) {
  if (r->faulted) return NULL;
  u8 *const p = reach_at(r, va, write);
  if (p == NULL) r->faulted = false;
  return p;
}
/** For squares nobody asks for: something that can be read. */
static _Alignas(16) u8 nowhere[32];
/**
 * Both rows of each of up to four squares that has some of `lanes`. false: one isn't in one piece, or there's no such page: the plain way finds
 * out, and tells. A page is asked for by a texel that's really used, as by where it's first touched it's noted what of it is compressed.
 */
static bool all_at(const struct view *v, struct reach *r, const struct square *q, u32 lanes, u32 sample, bool write, u8 *row[4][2]) {
  const struct tiling *const t = v->t;
  if (t == NULL) {
    for (u32 i = 0; i < 4; i++) {
      row[i][0] = row[i][1] = nowhere;
      const u64 from = v->base + (v->rows + v->y + (u32)q[i].y) * v->pitch + (((u32)q[i].x + v->x) << v->shift);
      for (u32 k = 0; k < 2; k++) {
        const u32 those = lanes >> (i * 4 + k * 2) & 3, second = those == 2 ? 1u << v->shift : 0;
        const u64 at = from + k * v->step;
        if (those == 0) continue;
        if (at % PAGE + (2u << v->shift) > PAGE) return false;
        u8 *const p = ask(r, at + second, write);
        if (p == NULL) return false;
        row[i][k] = p - second;
      }
    }
    return true;
  }
  // (Of one page for the next: squares are near each other.)
  u64 last = ~0ull;
  u8 *page = NULL;
  const u32 in = t->s > 0 && !v->interleaved ? t->deep[sample & ((1u << t->s) - 1)] : v->in;
  for (u32 i = 0; i < 4; i++) {
    row[i][0] = row[i][1] = nowhere;
    const u32 those = lanes >> i * 4 & 15;
    if (those == 0) continue;
    u32 x = (u32)q[i].x, y = (u32)q[i].y;
    if (v->interleaved) {
      // (As surface_at() has it.)
      const u32 n = v->samples;
      x = (n >= 8 ? x << 2 | (sample & 4) : x << 1) | (sample & 1) << 1;
      if (n == 16) y = y << 2 | (sample & 8) >> 1 | (sample & 2);
      else if (n >= 4) y = y << 1 | (sample & 2);
    }
    const u32 at = (x + v->x) << v->shift;
    const u64 down = v->rows + (y + v->y), which = (down >> v->page_down) << 32 | at >> v->page_across;
    const u32 low = in | t->across[at & ((1u << t->u) - 1)] | t->down[down & ((1u << t->v) - 1)];
    if (which != last) {
      const u32 first = (u32)__builtin_ctz(those);
      const u64 va = v->base + (down >> t->v) * v->pitch + ((u64)(at >> t->u) << v->bits) + low + (first >> 1) * v->step + ((first & 1) << v->shift);
      page = ask(r, va, write);
      if (page == NULL) return false;
      page -= va % PAGE;
      last = which;
    }
    row[i][0] = page + low % PAGE;
    row[i][1] = row[i][0] + v->step;
  }
  return true;
}
/** Texels of up to four squares, in lanes' order. */
struct texels {
  _Alignas(32) u8 at[16 * 16];
};
static inline __m128i two_rows(u8 *const row[2]) {
  return _mm_castps_si128(_mm_loadh_pi(_mm_castsi128_ps(_mm_loadl_epi64((const __m128i *)(const void *)row[0])), (const __m64 *)(const void *)row[1]));
}
static inline int four_bytes(const u8 *p) {
  int v;
  memcpy(&v, p, 4);
  return v;
}
static inline short two_bytes(const u8 *p) {
  short v;
  memcpy(&v, p, 2);
  return v;
}
/** (Put together in registers: what's written in small pieces and read in a large one right after has the CPU wait.) */
static inline void load(const struct view *v, u8 *const row[4][2], struct texels *to) {
  switch (v->shift) {
  case 0:
    _mm_store_si128((__m128i *)(void *)to->at,
                    _mm_setr_epi16(two_bytes(row[0][0]), two_bytes(row[0][1]), two_bytes(row[1][0]), two_bytes(row[1][1]), two_bytes(row[2][0]),
                                   two_bytes(row[2][1]), two_bytes(row[3][0]), two_bytes(row[3][1])));
    break;
  case 1:
    for (int q = 0; q < 4; q += 2)
      _mm_store_si128((__m128i *)(void *)(to->at + q * 8),
                      _mm_setr_epi32(four_bytes(row[q][0]), four_bytes(row[q][1]), four_bytes(row[q + 1][0]), four_bytes(row[q + 1][1])));
    break;
  case 2:
    for (int q = 0; q < 4; q += 2) _mm256_store_si256((__m256i *)(void *)(to->at + q * 16), _mm256_set_m128i(two_rows(row[q + 1]), two_rows(row[q])));
    break;
  case 3:
    for (int q = 0; q < 4; q++)
      _mm256_store_si256((__m256i *)(void *)(to->at + q * 32), _mm256_loadu2_m128i((const __m128i *)(const void *)row[q][1], (const __m128i *)(const void *)row[q][0]));
    break;
  default:
    for (int q = 0; q < 4; q++)
      for (int k = 0; k < 4; k++) {
        const u8 *const from = row[q][k >> 1];
        memcpy(to->at + q * 64 + k * 16, from == nowhere ? from : from + (k & 1) * v->next, 16);
      }
  }
}
/** Only lanes that are in `lanes`: what's beside them may be somebody else's, who writes there now. */
static inline __attribute__((always_inline)) void store_as(const struct view *v, u8 *const row[4][2], u32 lanes, const struct texels *from, u32 bytes) {
  for (u32 q = 0; q < 4; q++) {
    const u32 m = lanes >> q * 4 & 15;
    const u8 *const at = from->at + q * 4 * bytes;
    if (m == 15 && bytes < 16) {
      memcpy(row[q][0], at, 2 * bytes);
      memcpy(row[q][1], at + 2 * bytes, 2 * bytes);
      continue;
    }
    for (u32 k = 0; k < 4; k++)
      if (m >> k & 1) memcpy(row[q][k >> 1] + (k & 1) * v->next, at + k * bytes, bytes);
  }
}
static inline void store(const struct view *v, u8 *const row[4][2], u32 lanes, const struct texels *from) {
  switch (v->shift) {
  case 0: store_as(v, row, lanes, from, 1); break;
  case 1: store_as(v, row, lanes, from, 2); break;
  case 2: store_as(v, row, lanes, from, 4); break;
  case 3: store_as(v, row, lanes, from, 8); break;
  default: store_as(v, row, lanes, from, 16); break;
  }
}
/** Those of four squares that some lane is of. */
static inline u32 squares_of(u32 lanes) {
  const u32 m = lanes | lanes >> 1;
  return ((m | m >> 2) & 0x1111) * 0x1248 >> 12 & 15;
}
/** Sixteen numbers of 16 bits that are all ones, or 0. */
static inline __m256i lanes16(u32 lanes) {
  const __m256i bit = _mm256_setr_epi16(1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, (short)0x8000);
  return _mm256_cmpeq_epi16(_mm256_and_si256(_mm256_set1_epi16((short)lanes), bit), bit);
}
/** Lanes whose bit `sample` is set, of sixteen numbers of 16 bits. */
static inline u32 with_sample(__m256i of, u32 sample) {
  const __m256i up = _mm256_sll_epi16(of, _mm_cvtsi32_si128((int)(15 - sample)));
  return (u32)_mm_movemask_epi8(_mm_packs_epi16(_mm256_castsi256_si128(up), _mm256_extracti128_si256(up, 1)));
}

// ---------------------------------------------------------------- coverage

i32 fast_cover(const struct draw *d, const struct prim *p, i32 tx, i32 ty, i32 size, struct cover *to) {
  const i32 x0 = p->x0 > tx ? p->x0 : tx, y0 = p->y0 > ty ? p->y0 : ty, x1 = p->x1 < tx + size ? p->x1 : tx + size,
            y1 = p->y1 < ty + size ? p->y1 : ty + size;
  if (x0 >= x1 || y0 >= y1) return 0;
  enum { SUB = 256 };
  // Edges that go through it. One pixel further an edge's value is `a` more, 256 times: so its value over 256, rounded down, does as well.
  struct {
    i64 a, b, c;
  } edge[EDGES];
  u32 edges = 0;
  const i64 left = (i64)x0 * SUB, right = (i64)x1 * SUB, top = (i64)y0 * SUB, bottom = (i64)y1 * SUB;
  for (u32 i = 0; i < p->edges; i++) {
    const i64 a = p->edge[i].a, b = p->edge[i].b, c = p->edge[i].c;
    const i64 highest = a * (a > 0 ? right : left) + b * (b > 0 ? bottom : top) + c, lowest = a * (a > 0 ? left : right) + b * (b > 0 ? top : bottom) + c;
    if (highest < 0) return 0;
    if (lowest >= 0) continue;
    // (All of its values in the tile have room in 32 bits then: it's 0 somewhere in there.)
    if ((a < 0 ? -a : a) + (b < 0 ? -b : b) >= 1 << 25) return -1;
    edge[edges].a = a;
    edge[edges].b = b;
    edge[edges++].c = c;
  }
  const u32 columns = (u32)((1ull << (x1 - tx)) - (1ull << (x0 - tx))), first = (u32)(y0 - ty), last = (u32)(y1 - ty);
  to->x = tx, to->y = ty;
  to->x0 = (u32)(x0 - tx), to->x1 = (u32)(x1 - tx);
  to->from = first & ~1u, to->end = (last + 1) & ~1u;
  // (If samples aren't tested each where it is, they're all as the first one.)
  const u32 samples = d->several ? d->samples : 1;
  u32 some = 0;
  for (u32 s = 0; s < samples; s++) {
    u32 *const rows = to->rows[s];
    rows[to->from] = rows[to->end - 1] = 0;
    const u32 at_first = d->several && !(d->sample_mask >> s & 1) ? 0 : columns;
    for (u32 y = first; y < last; y++) rows[y] = at_first;
    if (at_first == 0) continue;
    const u32 low = to->x0 / 8, high = (to->x1 - 1) / 8;
    for (u32 i = 0; i < edges; i++) {
      const i64 sx = (i64)tx * SUB + d->spots[s][0] * (SUB / 16), sy = (i64)ty * SUB + d->spots[s][1] * (SUB / 16);
      const i32 a = (i32)edge[i].a, b = (i32)edge[i].b, c = (i32)((edge[i].a * sx + edge[i].b * sy + edge[i].c) >> 8);
      const __m256i steps = _mm256_mullo_epi32(_mm256_set1_epi32(a), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
      for (u32 k = low; k <= high; k++) {
        __m256i at = _mm256_add_epi32(steps, _mm256_set1_epi32(c + a * (i32)(k * 8) + b * (i32)first));
        const __m256i down = _mm256_set1_epi32(b);
        for (u32 y = first; y < last; y++) {
          rows[y] &= ~((u32)_mm256_movemask_ps(_mm256_castsi256_ps(at)) << k * 8);
          at = _mm256_add_epi32(at, down);
        }
      }
    }
    for (u32 y = first; y < last; y++) some |= rows[y];
  }
  if (!d->several) {
    if (d->sample_mask == 0) return 0;
    for (u32 s = d->samples; s-- > 0;)
      for (u32 y = to->from; y < to->end && (s > 0 || !(d->sample_mask & 1)); y++) to->rows[s][y] = d->sample_mask >> s & 1 ? to->rows[0][y] : 0;
  }
  return some != 0;
}
u32 fast_squares(const struct cover *c, u32 samples, struct square *to) {
  u32 n = 0;
  if (samples == 1) {
    const __m128i bit = _mm_setr_epi16(1, 2, 4, 8, 0, 0, 0, 0);
    for (u32 y = c->from; y < c->end; y += 2) {
      const u32 r0 = c->rows[0][y], r1 = c->rows[0][y + 1], any = r0 | r1;
      for (u32 m = (any | any >> 1) & 0x55555555; m != 0; m &= m - 1) {
        const u32 x = (u32)__builtin_ctz(m);
        const __m128i four = _mm_set1_epi16((short)((r0 >> x & 3) | (r1 >> x & 3) << 2));
        struct square *const q = &to[n++];
        q->x = c->x + (i32)x;
        q->y = c->y + (i32)y;
        _mm_storel_epi64((__m128i *)(void *)q->cover, _mm_srli_epi16(_mm_cmpeq_epi16(_mm_and_si128(four, bit), bit), 15));
        q->sample = 0;
      }
    }
    return n;
  }
  for (u32 y = c->from; y < c->end; y += 2) {
    u32 any = 0;
    for (u32 s = 0; s < samples; s++) any |= c->rows[s][y] | c->rows[s][y + 1];
    for (u32 m = (any | any >> 1) & 0x55555555; m != 0; m &= m - 1) {
      const u32 x = (u32)__builtin_ctz(m);
      struct square *const q = &to[n++];
      u32 all[4] = {0};
      for (u32 s = 0; s < samples; s++) {
        const u32 r0 = c->rows[s][y] >> x, r1 = c->rows[s][y + 1] >> x;
        all[0] |= (r0 & 1) << s, all[1] |= (r0 >> 1 & 1) << s, all[2] |= (r1 & 1) << s, all[3] |= (r1 >> 1 & 1) << s;
      }
      q->x = c->x + (i32)x;
      q->y = c->y + (i32)y;
      for (int k = 0; k < 4; k++) q->cover[k] = (u16)all[k];
      q->sample = 0;
    }
  }
  return n;
}

// ---------------------------------------------------------------- depth and stencil

static inline __m256 held8(__m256 v, float low, float high) {
  // (What isn't a number is the lower one, as max gives its second then.)
  return _mm256_min_ps(_mm256_max_ps(v, _mm256_set1_ps(low)), _mm256_set1_ps(high));
}
/** Rounded to the nearest whole number, of 0 to 1 times `all`. */
static inline __m256i whole8(__m256 v, double all) {
  const __m256 h = held8(v, 0, 1);
  const __m256d by = _mm256_set1_pd(all);
  const __m128i a = _mm256_cvtpd_epi32(_mm256_mul_pd(_mm256_cvtps_pd(_mm256_castps256_ps128(h)), by));
  const __m128i b = _mm256_cvtpd_epi32(_mm256_mul_pd(_mm256_cvtps_pd(_mm256_extractf128_ps(h, 1)), by));
  return _mm256_set_m128i(b, a);
}
static inline u32 holds8(u32 function, __m256 a, __m256 b) {
  switch (function) {
  case 0: return 255;
  case 1: return 0;
  case 2: return (u32)_mm256_movemask_ps(_mm256_cmp_ps(a, b, _CMP_LT_OQ));
  case 3: return (u32)_mm256_movemask_ps(_mm256_cmp_ps(a, b, _CMP_EQ_OQ));
  case 4: return (u32)_mm256_movemask_ps(_mm256_cmp_ps(a, b, _CMP_LE_OQ));
  case 5: return (u32)_mm256_movemask_ps(_mm256_cmp_ps(a, b, _CMP_GT_OQ));
  case 6: return (u32)_mm256_movemask_ps(_mm256_cmp_ps(a, b, _CMP_NEQ_UQ));
  default: return (u32)_mm256_movemask_ps(_mm256_cmp_ps(a, b, _CMP_GE_OQ));
  }
}
/** The same for whole numbers that aren't below 0. */
static inline u32 holds8i(u32 function, __m256i a, __m256i b) {
  const u32 more = (u32)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpgt_epi32(a, b)));
  const u32 equal = (u32)_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(a, b)));
  switch (function) {
  case 0: return 255;
  case 1: return 0;
  case 2: return ~(more | equal) & 255;
  case 3: return equal;
  case 4: return ~more & 255;
  case 5: return more;
  case 6: return ~equal & 255;
  default: return more | equal;
  }
}
static inline u32 holds16u8(u32 function, __m128i a, __m128i b) {
  const u32 equal = (u32)_mm_movemask_epi8(_mm_cmpeq_epi8(a, b)), least_a = (u32)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_min_epu8(a, b), a));
  switch (function) {
  case 0: return 0xffff;
  case 1: return 0;
  case 2: return least_a & ~equal;
  case 3: return equal;
  case 4: return least_a;
  case 5: return ~least_a & 0xffff;
  case 6: return ~equal & 0xffff;
  default: return (~least_a | equal) & 0xffff;
  }
}
static inline __m128i stencil16(u32 op, __m128i was, u8 reference) {
  const __m128i one = _mm_set1_epi8(1);
  switch (op) {
  case 1: return _mm_setzero_si128();
  case 2: return _mm_set1_epi8((char)reference);
  case 3: return _mm_adds_epu8(was, one);
  case 4: return _mm_subs_epu8(was, one);
  case 5: return _mm_add_epi8(was, one);
  case 6: return _mm_sub_epi8(was, one);
  case 7: return _mm_xor_si128(was, _mm_set1_epi8(-1));
  default: return was;
  }
}
static inline __m128i bytes16(u32 lanes);
/** What becomes of stencils, by which passed the test of depth, and which this one. */
static inline __m128i stencil_next(const struct stencil *side, __m128i v, u32 passes_z, u32 passes) {
  const __m128i fails = stencil16(side->fails, v, side->reference), deeper = stencil16(side->passes_not_z, v, side->reference),
                well = stencil16(side->passes, v, side->reference), mask = _mm_set1_epi8((char)side->write_mask);
  const __m128i next = _mm_blendv_epi8(fails, _mm_blendv_epi8(deeper, well, bytes16(passes_z)), bytes16(passes));
  return _mm_or_si128(_mm_andnot_si128(mask, v), _mm_and_si128(next, mask));
}
static inline __m128i bytes16(u32 lanes) {
  const __m128i bit = _mm_setr_epi8(1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32, 64, -128);
  const __m128i v = _mm_shuffle_epi8(_mm_cvtsi32_si128((int)lanes), _mm_setr_epi8(0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1));
  return _mm_cmpeq_epi8(_mm_and_si128(v, bit), bit);
}
/** A plane's value for each pixel of a square, whose first is x, y (at the same place in each). */
static inline __m256d at_square(const struct plane *p, double x, double y) {
  const __m256d px = _mm256_add_pd(_mm256_set1_pd(x), _mm256_setr_pd(0, 1, 0, 1)), py = _mm256_add_pd(_mm256_set1_pd(y), _mm256_setr_pd(0, 0, 1, 1));
  return _mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(_mm256_set1_pd(p->a), px), _mm256_mul_pd(_mm256_set1_pd(p->b), py)), _mm256_set1_pd(p->c));
}

bool fast_test(struct worker *w, const struct draw *d, const struct prim *p, const struct square *q, u32 n, const float *z, bool writes, u16 left[16]) {
  const struct surface *const ds = &d->depth.s, *const ss = &d->stencil.s;
  const bool has_depth = d->depth.there && (d->depth.test || d->depth.write), has_stencil = d->stencil.test;
  if (d->bounds || w->reach.faulted) return false;
  struct view depth, stencil;
  if (has_depth && (p->layer >= d->depth.layers || !view_of(&depth, ds, ds->first_layer + p->layer, ds->first_level))) return false;
  if (has_stencil && (p->layer >= d->stencil.layers || !view_of(&stencil, ss, ss->first_layer + p->layer, ss->first_level))) return false;
  // (Pixels that are beyond the edge of these pass.)
  u32 wide = ONES, high = ONES;
  if (has_depth) wide = minified(ds->width, ds->first_level), high = minified(ds->height, ds->first_level);
  if (has_stencil) wide = least(wide, minified(ss->width, ss->first_level)), high = least(high, minified(ss->height, ss->first_level));
  _Alignas(32) u16 cover[16] = {0};
  for (u32 i = 0; i < n; i++) {
    if ((u32)q[i].x + 1 >= wide || (u32)q[i].y + 1 >= high) return false;
    memcpy(&cover[i * 4], q[i].cover, 8);
  }
  const __m256i covers = _mm256_load_si256((const __m256i *)(const void *)cover);
  __m256i result = _mm256_setzero_si256();
  const u32 number = has_depth ? ds->format->number : 0;
  const double all = number == 266 ? 65535 : 16777215;
  for (u32 s = 0; s < d->samples; s++) {
    const u32 lanes = with_sample(covers, s);
    if (lanes == 0) continue;
    u8 *at[4][2], *to[4][2];
    u32 passes_z = 0xffff;
    struct texels was, now;
    if (has_depth) {
      if (!all_at(&depth, &w->reach, q, lanes, s, false, at)) return false;
      load(&depth, at, &was);
      __m256 is[2];
      if (z != NULL) is[0] = _mm256_loadu_ps(z), is[1] = _mm256_loadu_ps(z + 8);
      else {
        const u8 *const spot = d->spots[d->several ? s : 0];
        __m128 four[4] = {_mm_setzero_ps(), _mm_setzero_ps(), _mm_setzero_ps(), _mm_setzero_ps()};
        for (u32 i = 0; i < n; i++) four[i] = _mm256_cvtpd_ps(at_square(&p->z, q[i].x + spot[0] / 16.0, q[i].y + spot[1] / 16.0));
        is[0] = _mm256_set_m128(four[1], four[0]);
        is[1] = _mm256_set_m128(four[3], four[2]);
      }
      u32 holds = 0;
      for (int h = 0; h < 2; h++) {
        const __m256 v = held8(is[h], p->z_low, p->z_high);
        if (number == 216) {
          const __m256 old = _mm256_load_ps((const float *)(const void *)(was.at + h * 32));
          if (d->depth.test) holds |= holds8(d->depth.function, v, old) << h * 8;
          _mm256_store_ps((float *)(void *)(now.at + h * 32), v);
          continue;
        }
        // (Two that differ as whole numbers do as floats, too: of 24 bits all are another one.)
        const __m256i whole = whole8(v, all);
        if (number == 266) {
          const __m256i old = _mm256_cvtepu16_epi32(_mm_load_si128((const __m128i *)(const void *)(was.at + h * 16)));
          if (d->depth.test) holds |= holds8i(d->depth.function, whole, old) << h * 8;
          _mm_store_si128((__m128i *)(void *)(now.at + h * 16), _mm_packus_epi32(_mm256_castsi256_si128(whole), _mm256_extracti128_si256(whole, 1)));
        } else {
          const __m256i old = _mm256_load_si256((const __m256i *)(const void *)(was.at + h * 32)), low = _mm256_set1_epi32(0xffffff);
          if (d->depth.test) holds |= holds8i(d->depth.function, whole, _mm256_and_si256(old, low)) << h * 8;
          _mm256_store_si256((__m256i *)(void *)(now.at + h * 32), _mm256_or_si256(_mm256_andnot_si256(low, old), whole));
        }
      }
      if (d->depth.test) passes_z = holds;
    }
    u32 passes = passes_z & lanes;
    if (has_stencil) {
      const struct stencil *const side = &d->stencil.side[p->back];
      struct texels value;
      u8 *there[4][2];
      if (!all_at(&stencil, &w->reach, q, lanes, s, false, there)) return false;
      load(&stencil, there, &value);
      const __m128i v = _mm_load_si128((const __m128i *)(const void *)value.at), of = _mm_set1_epi8((char)side->test_mask);
      const u32 good = holds16u8(side->function, _mm_and_si128(_mm_set1_epi8((char)side->reference), of), _mm_and_si128(v, of));
      if (writes && d->stencil.write) {
        const __m128i whole = stencil_next(side, v, passes_z, good);
        const u32 change = ~(u32)_mm_movemask_epi8(_mm_cmpeq_epi8(whole, v)) & lanes;
        if (change != 0) {
          _mm_store_si128((__m128i *)(void *)value.at, whole);
          if (!all_at(&stencil, &w->reach, q, change, s, true, there)) return false;
          store(&stencil, there, change, &value);
        }
      }
      passes &= good;
    }
    if (passes == 0) continue;
    if (writes && has_depth && d->depth.write) {
      if (!all_at(&depth, &w->reach, q, passes, s, true, to)) return false;
      store(&depth, to, passes, &now);
    }
    result = _mm256_or_si256(result, _mm256_and_si256(lanes16(passes), _mm256_set1_epi16((short)(1u << s))));
  }
  _mm256_storeu_si256((__m256i *)(void *)left, result);
  return true;
}

/** A tile of 32x32 pixels in a depth or stencil buffer, one of its samples: where pairs of pixels lie. */
struct pairs {
  const struct view *v;
  struct reach *r;
  u32 sample;
  /** For each pair of a row: which page across, from the first on, and where in it. */
  u8 page[TILE / 2];
  u16 low[TILE / 2];
  /** For each four of them: they're in the same page. */
  bool together[TILE / 8];
  /** All that are asked for are. */
  bool one_page;
  u32 first_at;
  u64 first_down;
  /** A row's: which page down, and where in it; and the row, among all of the surface's. */
  u32 row_page, row_low;
  u64 down;
  /** Pages that were found, to read and to write. Sixteen samples are four times as wide and high. */
  u8 *at[2][5][5];
};
static inline void pairs_of(struct pairs *g, const struct view *v, struct reach *r, const struct cover *c, u32 sample) {
  g->v = v;
  g->r = r;
  g->sample = sample;
  memset(g->at, 0, sizeof g->at);
  const u32 n = v->interleaved ? v->samples : 1, by = n >= 8 ? 2 : n >= 2 ? 1 : 0;
  const u32 more = n >= 8 ? (sample & 4) | (sample & 1) << 1 : n >= 2 ? (sample & 1) << 1 : 0;
  const u32 from = c->x0 / 8 * 4, to = (c->x1 + 7) / 8 * 4;
  for (u32 k = from; k < to; k++) {
    const u32 at = (((u32)(c->x + (i32)k * 2) << by | more) + v->x) << v->shift, page = at >> v->page_across;
    if (k == from) g->first_at = page;
    g->page[k] = (u8)(page - g->first_at);
    g->low[k] = v->t->across[at & ((1u << v->t->u) - 1)] % PAGE;
  }
  for (u32 k = from; k < to; k += 4) g->together[k / 4] = g->page[k] == g->page[k + 3];
  g->one_page = g->page[to - 1] == 0;
  g->first_down = ~0ull;
}
static inline void pairs_row(struct pairs *g, u32 y) {
  const struct view *const v = g->v;
  if (v->interleaved) {
    const u32 n = v->samples, s = g->sample;
    if (n == 16) y = (y & ~1u) << 2 | (s & 8) >> 1 | (s & 2) | (y & 1);
    else if (n >= 4) y = (y & ~1u) << 1 | (s & 2) | (y & 1);
  }
  g->down = v->rows + (y + v->y);
  const u64 page = g->down >> v->page_down;
  if (g->first_down == ~0ull) g->first_down = page;
  g->row_page = (u32)(page - g->first_down);
  g->row_low = (v->t->down[g->down & ((1u << v->t->v) - 1)] | v->in) % PAGE;
}
/** The page of a row's pixel, which is one that's used. */
static inline u8 *pair_page(struct pairs *g, u32 pixel, bool write) {
  const u32 k = pixel / 2;
  u8 **const known = &g->at[write][g->row_page][g->page[k]];
  if (*known != NULL) return *known;
  const struct view *const v = g->v;
  const u32 at = (g->first_at + g->page[k]) << v->page_across;
  const u64 to = v->base + (g->down >> v->t->v) * v->pitch + ((u64)(at >> v->t->u) << v->bits) +
                 (v->in | v->t->across[at & ((1u << v->t->u) - 1)] | v->t->down[g->down & ((1u << v->t->v) - 1)]);
  const u64 va = (to & ~(u64)(PAGE - 1)) + (g->low[k] | g->row_low) + ((pixel & 1) << v->shift);
  u8 *const it = ask(g->r, va, write);
  if (it == NULL) return NULL;
  return *known = it - va % PAGE;
}
/** Four pairs of a row, from the kth on, those that have some of `lanes` (which aren't none). false: a page isn't there. */
static inline bool four_pairs(struct pairs *g, u32 k, u32 lanes, bool write, u8 *to[4]) {
  if (g->together[k / 4]) {
    u8 *const page = pair_page(g, k * 2 + (u32)__builtin_ctz(lanes), write);
    if (page == NULL) return false;
    for (u32 i = 0; i < 4; i++) to[i] = page + (g->low[k + i] | g->row_low);
    return true;
  }
  for (u32 i = 0; i < 4; i++) {
    const u32 those = lanes >> i * 2 & 3;
    to[i] = nowhere;
    if (those == 0) continue;
    u8 *const page = pair_page(g, (k + i) * 2 + (those == 2), write);
    if (page == NULL) return false;
    to[i] = page + (g->low[k + i] | g->row_low);
  }
  return true;
}
static inline __attribute__((always_inline)) void pairs_store(u8 *const to[4], u32 mask, const u8 *from, u32 bytes) {
  for (u32 i = 0; i < 4; i++, mask >>= 2) {
    if ((mask & 3) == 3) memcpy(to[i], from + i * 2 * bytes, 2 * bytes);
    else if (mask & 1) memcpy(to[i], from + i * 2 * bytes, bytes);
    else if (mask & 2) memcpy(to[i] + bytes, from + (i * 2 + 1) * bytes, bytes);
  }
}

/** What's usual, in as few steps as can be: a row of floats in one page, against a plane. Gives the lanes that pass; those are written. */
struct depth_row {
  const struct pairs *g;
  const __m256d *across;
  __m256d down, more;
  __m256 z_low, z_high;
  const u8 *from;
  u8 *to;
};
static inline __attribute__((always_inline)) u32 floats_by(const struct depth_row *r, u32 lanes, u32 function) {
  u32 left = lanes;
  for (u32 k = (u32)__builtin_ctz(lanes) / 8; k < 4 && lanes >> k * 8 != 0; k++) {
    const u32 m = lanes >> k * 8 & 255;
    if (m == 0) continue;
    const u16 *const low = &r->g->low[k * 4];
    const __m128 a = _mm256_cvtpd_ps(_mm256_add_pd(_mm256_add_pd(r->across[k * 2], r->down), r->more));
    const __m128 b = _mm256_cvtpd_ps(_mm256_add_pd(_mm256_add_pd(r->across[k * 2 + 1], r->down), r->more));
    const __m256 v = _mm256_min_ps(_mm256_max_ps(_mm256_set_m128(b, a), r->z_low), r->z_high);
    u32 passes = m;
    if (function != 0) {
      const __m128 e = _mm_loadh_pi(_mm_castsi128_ps(_mm_loadl_epi64((const __m128i *)(const void *)(r->from + low[0]))), (const __m64 *)(const void *)(r->from + low[1]));
      const __m128 f = _mm_loadh_pi(_mm_castsi128_ps(_mm_loadl_epi64((const __m128i *)(const void *)(r->from + low[2]))), (const __m64 *)(const void *)(r->from + low[3]));
      passes &= holds8(function, v, _mm256_set_m128(f, e));
      left &= ~((m & ~passes) << k * 8);
    }
    if (r->to == NULL || passes == 0) continue;
    if (passes == 255) {
      const __m128 e = _mm256_castps256_ps128(v), f = _mm256_extractf128_ps(v, 1);
      _mm_storel_pi((__m64 *)(void *)(r->to + low[0]), e), _mm_storeh_pi((__m64 *)(void *)(r->to + low[1]), e);
      _mm_storel_pi((__m64 *)(void *)(r->to + low[2]), f), _mm_storeh_pi((__m64 *)(void *)(r->to + low[3]), f);
      continue;
    }
    _Alignas(32) float now[8];
    _mm256_store_ps(now, v);
    u8 *const to[4] = {r->to + low[0], r->to + low[1], r->to + low[2], r->to + low[3]};
    pairs_store(to, passes, (const u8 *)now, 4);
  }
  return left;
}
static u32 floats_row(const struct depth_row *r, u32 lanes, u32 function) {
  switch (function) {
  case 0: return floats_by(r, lanes, 0);
  case 2: return floats_by(r, lanes, 2);
  case 3: return floats_by(r, lanes, 3);
  case 4: return floats_by(r, lanes, 4);
  case 5: return floats_by(r, lanes, 5);
  case 6: return floats_by(r, lanes, 6);
  case 7: return floats_by(r, lanes, 7);
  default: return 0;
  }
}

bool fast_test_all(struct worker *w, struct draw *d, const struct prim *p, struct cover *c, bool writes) {
  const struct surface *const ds = &d->depth.s, *const ss = &d->stencil.s;
  const bool has_depth = d->depth.there && (d->depth.test || d->depth.write), has_stencil = d->stencil.test;
  if (d->bounds || w->reach.faulted) return false;
  struct view depth, stencil;
  // (Pixels that are beyond the edge of these pass.)
  const u32 x1 = (u32)c->x + c->x1, y1 = (u32)c->y + c->end;
  if (has_depth && (p->layer >= d->depth.layers || x1 > minified(ds->width, ds->first_level) || y1 > minified(ds->height, ds->first_level) ||
                    !view_of(&depth, ds, ds->first_layer + p->layer, ds->first_level)))
    return false;
  if (has_stencil && (p->layer >= d->stencil.layers || x1 > minified(ss->width, ss->first_level) || y1 > minified(ss->height, ss->first_level) ||
                      !view_of(&stencil, ss, ss->first_layer + p->layer, ss->first_level)))
    return false;
  const u32 number = has_depth ? ds->format->number : 0;
  const struct stencil *const side = &d->stencil.side[p->back];
  const double all = number == 266 ? 65535 : 16777215;
  const u32 low = c->x0 / 8, high = (c->x1 - 1) / 8;
  for (u32 s = 0; s < d->samples; s++) {
    u32 *const rows = c->rows[s];
    u32 some = 0;
    for (u32 y = c->from; y < c->end; y++) some |= rows[y];
    if (some == 0) continue;
    struct pairs dp, sp;
    if (has_depth) pairs_of(&dp, &depth, &w->reach, c, s);
    if (has_stencil) pairs_of(&sp, &stencil, &w->reach, c, s);
    // The plane's part that's a column's is the same for all rows.
    const u8 *const spot = d->spots[d->several ? s : 0];
    __m256d across[TILE / 4];
    for (u32 k = low * 2; has_depth && k < high * 2 + 2; k++) {
      const __m256d x = _mm256_add_pd(_mm256_set1_pd(c->x + (i32)k * 4 + spot[0] / 16.0), _mm256_setr_pd(0, 1, 2, 3));
      across[k] = _mm256_mul_pd(_mm256_set1_pd(p->z.a), x);
    }
    for (u32 y = c->from; y < c->end; y++) {
      if (rows[y] == 0) continue;
      const __m256d by = _mm256_set1_pd(p->z.b * (c->y + (i32)y + spot[1] / 16.0)), more = _mm256_set1_pd(p->z.c);
      if (has_depth) pairs_row(&dp, (u32)c->y + y);
      if (has_stencil) pairs_row(&sp, (u32)c->y + y);
      if (number == 216 && !has_stencil && dp.one_page) {
        const u8 *const from = pair_page(&dp, (u32)__builtin_ctz(rows[y]), false);
        const bool keeps = writes && d->depth.write;
        const u32 function = d->depth.test ? d->depth.function : 0;
        // (A page is only asked for to be written if something is: until then it's looked first, and written after that.)
        u8 *known = keeps ? dp.at[1][dp.row_page][0] : NULL;
        if (from != NULL) {
          struct depth_row r = {&dp, across, by, more, _mm256_set1_ps(p->z_low), _mm256_set1_ps(p->z_high), from + dp.row_low, known == NULL ? NULL : known + dp.row_low};
          const u32 left = function == 0 && known == NULL ? rows[y] : floats_row(&r, rows[y], function);
          if (!keeps || known != NULL || left == 0) {
            rows[y] = left;
            continue;
          }
          known = pair_page(&dp, (u32)__builtin_ctz(left), true);
          if (known != NULL) {
            r.to = known + dp.row_low;
            rows[y] = floats_row(&r, left, 0);
            continue;
          }
        }
      }
      for (u32 k = low; k <= high; k++) {
        const u32 lanes = rows[y] >> k * 8 & 255;
        if (lanes == 0) continue;
        u32 passes_z = 255, passes = lanes;
        u8 *at[4], *there[4];
        _Alignas(32) u8 now[32], value[16];
        if (has_depth && !four_pairs(&dp, k * 4, lanes, false, at)) goto plainly;
        if (has_stencil && !four_pairs(&sp, k * 4, lanes, false, there)) goto plainly;
        if (has_depth) {
          const __m128 a = _mm256_cvtpd_ps(_mm256_add_pd(_mm256_add_pd(across[k * 2], by), more));
          const __m128 b = _mm256_cvtpd_ps(_mm256_add_pd(_mm256_add_pd(across[k * 2 + 1], by), more));
          const __m256 v = held8(_mm256_set_m128(b, a), p->z_low, p->z_high);
          if (number == 266) {
            const __m256i old = _mm256_cvtepu16_epi32(_mm_setr_epi32(four_bytes(at[0]), four_bytes(at[1]), four_bytes(at[2]), four_bytes(at[3])));
            const __m256i whole = whole8(v, all);
            if (d->depth.test) passes_z = holds8i(d->depth.function, whole, old);
            _mm_store_si128((__m128i *)(void *)now, _mm_packus_epi32(_mm256_castsi256_si128(whole), _mm256_extracti128_si256(whole, 1)));
          } else {
            const __m256i old = _mm256_set_m128i(two_rows(&at[2]), two_rows(&at[0]));
            if (number == 216) {
              if (d->depth.test) passes_z = holds8(d->depth.function, v, _mm256_castsi256_ps(old));
              _mm256_store_ps((float *)(void *)now, v);
            } else {
              // (Two that differ as whole numbers do as floats, too: of 24 bits all are another one.)
              const __m256i whole = whole8(v, all), those = _mm256_set1_epi32(0xffffff);
              if (d->depth.test) passes_z = holds8i(d->depth.function, whole, _mm256_and_si256(old, those));
              _mm256_store_si256((__m256i *)(void *)now, _mm256_or_si256(_mm256_andnot_si256(those, old), whole));
            }
          }
          passes &= passes_z;
        }
        u32 change = 0;
        if (has_stencil) {
          const __m128i v = _mm_setr_epi16(two_bytes(there[0]), two_bytes(there[1]), two_bytes(there[2]), two_bytes(there[3]), 0, 0, 0, 0),
                        of = _mm_set1_epi8((char)side->test_mask);
          const u32 good = holds16u8(side->function, _mm_and_si128(_mm_set1_epi8((char)side->reference), of), _mm_and_si128(v, of));
          if (writes && d->stencil.write) {
            const __m128i next = stencil_next(side, v, passes_z, good);
            change = ~(u32)_mm_movemask_epi8(_mm_cmpeq_epi8(next, v)) & lanes;
            _mm_store_si128((__m128i *)(void *)value, next);
            if (change != 0 && !four_pairs(&sp, k * 4, change, true, there)) goto plainly;
          }
          passes &= good;
        }
        if (writes && has_depth && d->depth.write && passes != 0) {
          if (!four_pairs(&dp, k * 4, passes, true, at)) goto plainly;
          if (number == 266) pairs_store(at, passes, now, 2);
          else pairs_store(at, passes, now, 4);
        }
        if (change != 0) pairs_store(there, change, value, 1);
        rows[y] &= ~((lanes & ~passes) << k * 8);
        continue;
      plainly:
        for (u32 m = lanes; m != 0; m &= m - 1) {
          const u32 x = k * 8 + (u32)__builtin_ctz(m);
          if (pixel_test(w, d, p, c->x + (i32)x, c->y + (i32)y, 1u << s, NULL, NULL, writes) == 0) rows[y] &= ~(1u << x);
        }
        if (w->reach.faulted) return true;
      }
    }
  }
  return true;
}

// ---------------------------------------------------------------- clears

/** Bytes from..to of a page's rows top..bottom, by where each of its pieces of 16 bytes is. */
static void fill_page(u8 *page, const struct tiling *t, u32 in, u32 from, u32 to, u32 top, u32 bottom, __m256i texels) {
  const __m128i four = _mm256_castsi256_si128(texels);
  _Alignas(16) u8 one[16];
  _mm_store_si128((__m128i *)(void *)one, four);
  for (u32 y = top; y < bottom; y++) {
    const u32 row = (in | t->down[y & ((1u << t->v) - 1)]) % PAGE;
    for (u32 x = from; x < to;) {
      u8 *const at = page + (row | t->across[x & ((1u << t->u) - 1)] % PAGE);
      const u32 end = least((x | 15) + 1, to);
      if (end - x == 16) _mm_storeu_si128((__m128i *)(void *)at, four);
      else memcpy(at, one + x % 16, end - x);
      x = end;
    }
  }
}
bool fast_fill(struct worker *w, const struct surface *s, u32 z, u32 level, u32 x0, u32 y0, u32 x1, u32 y1, const u8 *texel) {
  struct view v;
  if (w->reach.faulted || !view_of(&v, s, z, level)) return false;
  if (x0 >= x1 || y0 >= y1) return true;
  const u32 bytes = 1u << v.shift;
  _Alignas(32) u8 some[32];
  for (u32 i = 0; i < 32; i++) some[i] = texel[i % bytes];
  const __m256i texels = _mm256_load_si256((const __m256i *)(const void *)some);
  if (v.interleaved) {
    // Whole squares are all of a rectangle in the larger picture that has samples as pixels.
    if ((x0 | x1 | y0 | y1) & 1) return false;
    const u32 n = v.samples, across = n >= 8 ? 2 : 1, down = n == 16 ? 2 : n >= 4 ? 1 : 0;
    x0 <<= across, x1 <<= across, y0 <<= down, y1 <<= down;
  }
  if (v.t == NULL) {
    if ((s->base | s->pitch) % bytes != 0) return false;
    for (u32 y = y0; y < y1; y++) {
      u64 at = v.base + (v.rows + v.y + y) * v.pitch + ((x0 + v.x) << v.shift);
      for (u32 left = (x1 - x0) << v.shift; left > 0;) {
        const u32 part = least(left, PAGE - (u32)(at % PAGE));
        u8 *const to = reach_at(&w->reach, at, true);
        if (to == NULL) return true;
        u32 k = 0;
        for (; k + 32 <= part; k += 32) _mm256_storeu_si256((__m256i *)(void *)(to + k), texels);
        memcpy(to + k, some, part - k);
        at += part;
        left -= part;
      }
    }
    return true;
  }
  const struct tiling *const t = v.t;
  const u32 from = (x0 + v.x) << v.shift, to = (x1 + v.x) << v.shift, wide = 1u << v.page_across, high = 1u << v.page_down;
  const u64 top = v.rows + v.y + y0, bottom = v.rows + v.y + y1;
  for (u32 sample = 0; sample < (v.interleaved ? 1 : v.samples); sample++) {
    const u32 in = t->s > 0 && !v.interleaved ? t->deep[sample] : v.in;
    for (u64 y = top; y < bottom;) {
      const u64 next_y = (y | (high - 1)) + 1, end_y = next_y < bottom ? next_y : bottom;
      for (u32 x = from; x < to;) {
        const u32 end_x = least((x | (wide - 1)) + 1, to);
        // (A page that's filled wholly has some samples: the first of them does it for all.)
        const bool whole = x % wide == 0 && end_x - x == wide && end_y - y == high && t->r == 0;
        const u64 first = v.base + (y >> t->v) * v.pitch + ((u64)(x >> t->u) << v.bits) +
                         (in | t->across[x & ((1u << t->u) - 1)] | t->down[y & ((1u << t->v) - 1)]);
        if (!whole || in % PAGE == 0) {
          u8 *at = reach_at(&w->reach, first, true);
          if (at == NULL) return true;
          at -= first % PAGE;
          if (whole)
            for (u32 k = 0; k < PAGE; k += 32) _mm256_store_si256((__m256i *)(void *)(at + k), texels);
          else fill_page(at, t, in, x, end_x, (u32)y, (u32)y + (u32)(end_y - y), texels);
        }
        x = end_x;
      }
      y = end_y;
    }
  }
  return true;
}

// ---------------------------------------------------------------- what threads get

void fast_shares(const struct prim *p, const struct square *const q[4], const u8 (*spots)[2], bool perspective, float *one, float *two) {
  const __m256d a0 = _mm256_set1_pd(p->share[0].a), b0 = _mm256_set1_pd(p->share[0].b), c0 = _mm256_set1_pd(p->share[0].c);
  const __m256d a1 = _mm256_set1_pd(p->share[1].a), b1 = _mm256_set1_pd(p->share[1].b), c1 = _mm256_set1_pd(p->share[1].c);
  const __m256d a2 = _mm256_set1_pd(p->share[2].a), b2 = _mm256_set1_pd(p->share[2].b), c2 = _mm256_set1_pd(p->share[2].c);
  const __m256d in_x = _mm256_setr_pd(0.5, 1.5, 0.5, 1.5), in_y = _mm256_setr_pd(0.5, 0.5, 1.5, 1.5);
  const __m256d w1 = _mm256_set1_pd(p->w[1]), w2 = _mm256_set1_pd(p->w[2]);
#pragma clang loop unroll(disable)
  for (int i = 0; i < 4; i++) {
    __m256d x = in_x, y = in_y;
    if (spots != NULL) {
      const u8(*const at)[2] = spots + i * 4;
      const double by = 1 / 16.0;
      x = _mm256_setr_pd(at[0][0] * by, 1 + at[1][0] * by, at[2][0] * by, 1 + at[3][0] * by);
      y = _mm256_setr_pd(at[0][1] * by, at[1][1] * by, 1 + at[2][1] * by, 1 + at[3][1] * by);
    }
    x = _mm256_add_pd(_mm256_set1_pd(q[i]->x), x);
    y = _mm256_add_pd(_mm256_set1_pd(q[i]->y), y);
    __m256d b = _mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(a1, x), _mm256_mul_pd(b1, y)), c1);
    __m256d e = _mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(a2, x), _mm256_mul_pd(b2, y)), c2);
    if (perspective) {
      const __m256d first = _mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(a0, x), _mm256_mul_pd(b0, y)), c0);
      const __m256d all = _mm256_add_pd(_mm256_add_pd(first, b), e);
      b = _mm256_div_pd(b, all);
      e = _mm256_div_pd(e, all);
    } else {
      b = _mm256_mul_pd(b, w1);
      e = _mm256_mul_pd(e, w2);
    }
    _mm_storeu_ps(one + i * 4, _mm256_cvtpd_ps(b));
    _mm_storeu_ps(two + i * 4, _mm256_cvtpd_ps(e));
  }
}
u32 fast_lanes(const struct square *q, u32 n, u16 cover[LANES]) {
  u32 lanes = 0;
  for (u32 h = 0; h < 2; h++) {
    i64 c[4] = {0};
    for (u32 k = h * 4; k < n && k < h * 4 + 4; k++) memcpy(&c[k - h * 4], q[k].cover, 8);
    const __m256i v = _mm256_setr_epi64x(c[0], c[1], c[2], c[3]), none = _mm256_cmpeq_epi16(v, _mm256_setzero_si256());
    _mm256_storeu_si256((__m256i *)(void *)&cover[h * 16], v);
    lanes |= (~(u32)_mm_movemask_epi8(_mm_packs_epi16(_mm256_castsi256_si128(none), _mm256_extracti128_si256(none, 1))) & 0xffff) << h * 16;
  }
  return lanes;
}
static inline u32 ones(__m256i v) {
  return (u32)(__builtin_popcountll((u64)_mm256_extract_epi64(v, 0)) + __builtin_popcountll((u64)_mm256_extract_epi64(v, 1)) +
               __builtin_popcountll((u64)_mm256_extract_epi64(v, 2)) + __builtin_popcountll((u64)_mm256_extract_epi64(v, 3)));
}
u32 fast_left(const u16 cover[16], u32 lanes, u16 left[16]) {
  const __m256i v = _mm256_and_si256(_mm256_loadu_si256((const __m256i *)(const void *)cover), lanes16(lanes));
  _mm256_storeu_si256((__m256i *)(void *)left, v);
  return ones(v);
}

// ---------------------------------------------------------------- colors

/** Sixteen colors, a component after the other. */
struct colors {
  __m256 c[4][2];
};
/** Formats that are done here; others are, a texel at a time, by surface_texel.c. */
enum packing { ONE_BY_ONE, BYTES, NORMALIZED, SMALL_FLOATS, FOUR_HALVES, FOUR_FLOATS, FLOAT_ALONE, BYTE_ALONE };
static enum packing packing_of(const struct format *f) {
  switch (f->number) {
  case 192:
  case 199: return BYTES;
  // Normalized numbers in 32 bits, whichever: of 8 and 10 bits, sRGB, without an alpha.
  case 193:
  case 194:
  case 200:
  case 209:
  case 233:
  case 234:
  case 235:
  case 236:
  case 238:
  // (And whole ones without a sign, which are written much the same, and never blended: of 10, 8 and 16 bits.)
  case 196:
  case 203:
  case 207: return NORMALIZED;
  case 211: return SMALL_FLOATS;
  case 132: return FOUR_HALVES;
  // (Whole numbers of 32 bits are put there as they are, too.)
  case 0:
  case 1:
  case 2: return FOUR_FLOATS;
  case 216: return FLOAT_ALONE;
  case 320: return BYTE_ALONE;
  default: return ONE_BY_ONE;
  }
}

/**
 * A linear color as sRGB's byte, without a power for each: where the next byte begins, for each 1/128 of an octave from 2^-13 on, in which
 * there's never more than one such place. An entry has the byte at its beginning (bits 31:24), and how far on that place is (17:0).
 */
enum { SRGB_FROM = 0x39000000, SRGB_BITS = 16, SRGB_N = ((0x3f800000 - SRGB_FROM) >> SRGB_BITS) + 1 };
static u32 srgb_bytes[SRGB_N];
static u32 srgb_byte(u32 bits) {
  union texel t = {.u = {bits, 0, 0, as_bits(1)}};
  u8 to[4] = {0};
  texel_encode(format_of(200), &t, to, 15);
  return to[0];
}
/** Whether it's as it's said to be, and so is what's near to each such place: a power that's rounded might go back a step. */
static bool srgb_made(void) {
  static _Atomic int state;
  int now = atomic_load_explicit(&state, memory_order_acquire);
  if (now != 0) return now > 0;
  bool good = srgb_byte(SRGB_FROM) == 0 && srgb_byte(0x3f800000) == 255;
  u32 made[SRGB_N];
  for (u32 i = 0; i < SRGB_N; i++) {
    const u32 from = SRGB_FROM + (i << SRGB_BITS), first = srgb_byte(from), all = 1u << SRGB_BITS;
    u32 next = 2 * all;
    if (i + 1 < SRGB_N && srgb_byte(from + all - 1) != first) {
      // (It's after `low`, and not after `high`.)
      u32 low = 0, high = all - 1;
      while (high - low > 1) *(srgb_byte(from + (low + high) / 2) == first ? &low : &high) = (low + high) / 2;
      next = high;
      good &= srgb_byte(from + all - 1) == first + 1;
      for (u32 k = 1; k < 8; k++) good &= (high < k || srgb_byte(from + high - k) == first) && srgb_byte(from + high + k) == first + 1;
    }
    made[i] = first << 24 | next;
  }
  // (Whoever makes it makes the same.)
  static _Atomic bool taken;
  if (!atomic_exchange(&taken, true)) {
    memcpy(srgb_bytes, made, sizeof made);
    atomic_store_explicit(&state, good ? 1 : -1, memory_order_release);
  } else
    while ((now = atomic_load_explicit(&state, memory_order_acquire)) == 0) _mm_pause();
  return good;
}
static inline __m256i srgb8(__m256 v) {
  const __m256i bits = _mm256_max_epi32(_mm256_castps_si256(held8(v, 0, 1)), _mm256_set1_epi32(SRGB_FROM));
  const __m256i entry = _mm256_i32gather_epi32((const int *)srgb_bytes, _mm256_srli_epi32(_mm256_sub_epi32(bits, _mm256_set1_epi32(SRGB_FROM)), SRGB_BITS), 4);
  const __m256i at = _mm256_and_si256(bits, _mm256_set1_epi32((1 << SRGB_BITS) - 1)), next = _mm256_and_si256(entry, _mm256_set1_epi32(0x3ffff));
  // (One less, which is taken away, where it's at that place or after it.)
  return _mm256_add_epi32(_mm256_add_epi32(_mm256_srli_epi32(entry, 24), _mm256_set1_epi32(1)), _mm256_cmpgt_epi32(next, at));
}

/** small_float() of render's surface_texel.c, and what's around it: floats without a sign that have five bits of exponent. */
static inline __m256i small8(__m256 v, u32 bits) {
  const __m256i b = _mm256_castps_si256(v), one = _mm256_set1_epi32(1), all_bits = _mm256_set1_epi32(0x7fffffff), low = _mm256_set1_epi32(0x7fffff);
  const __m256i a = _mm256_and_si256(b, all_bits), infinite = _mm256_set1_epi32((int)(31u << bits));
  const __m256i to = _mm256_sub_epi32(_mm256_srli_epi32(a, 23), _mm256_set1_epi32(112)), tiny = _mm256_cmpgt_epi32(one, to);
  // One without a leading 1 is shifted further, and has that as a bit of its own.
  const __m256i all = _mm256_blendv_epi8(_mm256_sub_epi32(a, _mm256_set1_epi32(112 << 23)), _mm256_or_si256(_mm256_and_si256(a, low), _mm256_set1_epi32(0x800000)), tiny);
  const __m256i down = _mm256_add_epi32(_mm256_set1_epi32((int)(23 - bits)), _mm256_and_si256(tiny, _mm256_sub_epi32(one, to)));
  const __m256i odd = _mm256_and_si256(_mm256_srlv_epi32(all, down), one), half = _mm256_sllv_epi32(one, _mm256_sub_epi32(down, one));
  __m256i r = _mm256_srlv_epi32(_mm256_add_epi32(all, _mm256_add_epi32(_mm256_sub_epi32(half, one), odd)), down);
  r = _mm256_blendv_epi8(r, infinite, _mm256_cmpgt_epi32(to, _mm256_set1_epi32(30)));
  const __m256i none = _mm256_castps_si256(_mm256_cmp_ps(v, v, _CMP_UNORD_Q));
  r = _mm256_andnot_si256(_mm256_srai_epi32(b, 31), r);
  return _mm256_blendv_epi8(r, _mm256_or_si256(infinite, _mm256_set1_epi32(1 << (bits - 1))), none);
}
static inline __m256 small_to_floats(__m256i v, int up) {
  const __m256i h = _mm256_slli_epi32(v, up);
  return _mm256_cvtph_ps(_mm_packus_epi32(_mm256_castsi256_si128(h), _mm256_extracti128_si256(h, 1)));
}

static const float *linear_of_bytes(void) {
  static float linear[256];
  static _Atomic bool made;
  if (!atomic_load_explicit(&made, memory_order_acquire)) {
    // (Whoever makes it makes the same.)
    for (u32 i = 0; i < 256; i++) {
      union texel t;
      texel_decode(format_of(200), (const u8[4]){(u8)i}, &t);
      linear[i] = t.f[0];
    }
    atomic_store_explicit(&made, true, memory_order_release);
  }
  return linear;
}
static void transpose(const u8 *from, struct colors *to) {
  // Sixteen texels of four floats: four of them, four times.
  const float *const f = (const float *)(const void *)from;
  for (int h = 0; h < 2; h++) {
    const float *const at = f + h * 32;
    const __m256 a = _mm256_set_m128(_mm_load_ps(at + 16), _mm_load_ps(at)), b = _mm256_set_m128(_mm_load_ps(at + 20), _mm_load_ps(at + 4)),
                 c = _mm256_set_m128(_mm_load_ps(at + 24), _mm_load_ps(at + 8)), d = _mm256_set_m128(_mm_load_ps(at + 28), _mm_load_ps(at + 12));
    const __m256 ab = _mm256_unpacklo_ps(a, b), cd = _mm256_unpacklo_ps(c, d), ab2 = _mm256_unpackhi_ps(a, b), cd2 = _mm256_unpackhi_ps(c, d);
    to->c[0][h] = _mm256_shuffle_ps(ab, cd, 0x44);
    to->c[1][h] = _mm256_shuffle_ps(ab, cd, 0xee);
    to->c[2][h] = _mm256_shuffle_ps(ab2, cd2, 0x44);
    to->c[3][h] = _mm256_shuffle_ps(ab2, cd2, 0xee);
  }
}
static void transpose_back(const struct colors *from, u8 *to) {
  float *const f = (float *)(void *)to;
  for (int h = 0; h < 2; h++) {
    float *const at = f + h * 32;
    const __m256 r = from->c[0][h], g = from->c[1][h], b = from->c[2][h], a = from->c[3][h];
    const __m256 rg = _mm256_unpacklo_ps(r, g), ba = _mm256_unpacklo_ps(b, a), rg2 = _mm256_unpackhi_ps(r, g), ba2 = _mm256_unpackhi_ps(b, a);
    const __m256 t[4] = {_mm256_shuffle_ps(rg, ba, 0x44), _mm256_shuffle_ps(rg, ba, 0xee), _mm256_shuffle_ps(rg2, ba2, 0x44), _mm256_shuffle_ps(rg2, ba2, 0xee)};
    for (int i = 0; i < 4; i++) {
      _mm_store_ps(at + i * 4, _mm256_castps256_ps128(t[i]));
      _mm_store_ps(at + 16 + i * 4, _mm256_extractf128_ps(t[i], 1));
    }
  }
}
/** v over `all`, for whole numbers up to that: the nearest float, as a division gives (it's so for all of up to 16 bits). */
static inline __m256 over8(__m256i v, float all) {
  const __m256 x = _mm256_cvtepi32_ps(v), by = _mm256_set1_ps(1 / all), q = _mm256_mul_ps(x, by);
  return _mm256_fmadd_ps(_mm256_fnmadd_ps(q, _mm256_set1_ps(all), x), by, q);
}
static void decode(const struct format *f, enum packing kind, const struct texels *from, u32 lanes, struct colors *to) {
  const __m256 zero = _mm256_setzero_ps(), one = _mm256_set1_ps(1);
  switch (kind) {
  case BYTES:
    for (int h = 0; h < 2; h++) {
      const int red = f->c[0].at == 0 ? 0 : 2;
      const __m256i v = _mm256_load_si256((const __m256i *)(const void *)(from->at + h * 32)), low = _mm256_set1_epi32(255);
      to->c[red][h] = over8(_mm256_and_si256(v, low), 255);
      to->c[1][h] = over8(_mm256_and_si256(_mm256_srli_epi32(v, 8), low), 255);
      to->c[2 - red][h] = over8(_mm256_and_si256(_mm256_srli_epi32(v, 16), low), 255);
      to->c[3][h] = over8(_mm256_srli_epi32(v, 24), 255);
    }
    return;
  case NORMALIZED:
    for (int h = 0; h < 2; h++) {
      const __m256i v = _mm256_load_si256((const __m256i *)(const void *)(from->at + h * 32));
      for (int i = 0; i < 4; i++) {
        const struct channel *const c = &f->c[i];
        if (c->type == CH_NONE) {
          to->c[i][h] = one;
          continue;
        }
        const u32 all = (1u << c->bits) - 1;
        const __m256i n = _mm256_and_si256(_mm256_srl_epi32(v, _mm_cvtsi32_si128(c->at)), _mm256_set1_epi32((int)all));
        to->c[i][h] = f->srgb && i < 3 ? _mm256_i32gather_ps(linear_of_bytes(), n, 4) : over8(n, (float)all);
      }
    }
    return;
  case SMALL_FLOATS:
    for (int h = 0; h < 2; h++) {
      const __m256i v = _mm256_load_si256((const __m256i *)(const void *)(from->at + h * 32)), low = _mm256_set1_epi32(0x7ff);
      to->c[0][h] = small_to_floats(_mm256_and_si256(v, low), 4);
      to->c[1][h] = small_to_floats(_mm256_and_si256(_mm256_srli_epi32(v, 11), low), 4);
      to->c[2][h] = small_to_floats(_mm256_srli_epi32(v, 22), 5);
      to->c[3][h] = one;
    }
    return;
  case FOUR_HALVES: {
    struct texels all;
    for (int i = 0; i < 8; i++)
      _mm256_store_ps((float *)(void *)(all.at + i * 32), _mm256_cvtph_ps(_mm_load_si128((const __m128i *)(const void *)(from->at + i * 16))));
    transpose(all.at, to);
    return;
  }
  case FOUR_FLOATS: transpose(from->at, to); return;
  case FLOAT_ALONE:
    for (int h = 0; h < 2; h++) to->c[0][h] = _mm256_load_ps((const float *)(const void *)(from->at + h * 32)), to->c[1][h] = to->c[2][h] = zero, to->c[3][h] = one;
    return;
  case BYTE_ALONE:
    for (int h = 0; h < 2; h++) {
      to->c[0][h] = over8(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(const void *)(from->at + h * 8))), 255);
      to->c[1][h] = to->c[2][h] = zero, to->c[3][h] = one;
    }
    return;
  case ONE_BY_ONE: break;
  }
  const u32 bytes = f->bits / 8;
  _Alignas(32) union texel t[16] = {0};
  for (u32 m = lanes; m != 0; m &= m - 1) {
    const u32 i = (u32)__builtin_ctz(m);
    texel_decode(f, from->at + i * bytes, &t[i]);
  }
  transpose((const u8 *)t, to);
}
static inline __m256i byte8(__m256 v) { return _mm256_cvtps_epi32(_mm256_mul_ps(held8(v, 0, 1), _mm256_set1_ps(255))); }
/** As texel_encode() does for lanes in `lanes`, into what `to` has. */
static void encode(const struct format *f, enum packing kind, const struct colors *from, u32 lanes, u32 mask, struct texels *to) {
  switch (kind) {
  case BYTES:
    if (mask != 15) {
      for (int h = 0; h < 2; h++) {
        __m256i v = _mm256_load_si256((const __m256i *)(const void *)(to->at + h * 32));
        for (int i = 0; i < 4; i++) {
          if (!(mask >> i & 1)) continue;
          const __m128i by = _mm_cvtsi32_si128(f->c[i].at);
          v = _mm256_or_si256(_mm256_andnot_si256(_mm256_sll_epi32(_mm256_set1_epi32(255), by), v), _mm256_sll_epi32(whole8(from->c[i][h], 255), by));
        }
        _mm256_store_si256((__m256i *)(void *)(to->at + h * 32), v);
      }
      return;
    }
    // (With all four components it's calculated in floats.)
    for (int h = 0; h < 2; h++) {
      const int red = f->c[0].at == 0 ? 0 : 2;
      const __m256i low = _mm256_or_si256(byte8(from->c[red][h]), _mm256_slli_epi32(byte8(from->c[1][h]), 8));
      const __m256i high = _mm256_or_si256(_mm256_slli_epi32(byte8(from->c[2 - red][h]), 16), _mm256_slli_epi32(byte8(from->c[3][h]), 24));
      _mm256_store_si256((__m256i *)(void *)(to->at + h * 32), _mm256_or_si256(low, high));
    }
    return;
  case NORMALIZED:
    if (f->srgb && !srgb_made()) break;
    for (int h = 0; h < 2; h++) {
      __m256i v = _mm256_load_si256((const __m256i *)(const void *)(to->at + h * 32));
      for (int i = 0; i < 4; i++) {
        const struct channel *const c = &f->c[i];
        if (c->type == CH_NONE || !(mask >> i & 1)) continue;
        const u32 all = (1u << c->bits) - 1;
        const __m128i by = _mm_cvtsi32_si128(c->at);
        const __m256i n = c->type == CH_UI        ? _mm256_min_epu32(_mm256_castps_si256(from->c[i][h]), _mm256_set1_epi32((int)all))
                          : f->srgb && i < 3 ? srgb8(from->c[i][h])
                                             : whole8(from->c[i][h], all);
        v = _mm256_or_si256(_mm256_andnot_si256(_mm256_sll_epi32(_mm256_set1_epi32((int)all), by), v), _mm256_sll_epi32(n, by));
      }
      _mm256_store_si256((__m256i *)(void *)(to->at + h * 32), v);
    }
    return;
  case SMALL_FLOATS:
    for (int h = 0; h < 2; h++) {
      const __m256i r = small8(from->c[0][h], 6), g = _mm256_slli_epi32(small8(from->c[1][h], 6), 11), b = _mm256_slli_epi32(small8(from->c[2][h], 5), 22);
      const __m256i keep = _mm256_set1_epi32((int)((mask & 1 ? 0 : 0x7ffu) | (mask & 2 ? 0 : 0x3ff800u) | (mask & 4 ? 0 : 0xffc00000u)));
      const __m256i old = _mm256_load_si256((const __m256i *)(const void *)(to->at + h * 32));
      _mm256_store_si256((__m256i *)(void *)(to->at + h * 32), _mm256_or_si256(_mm256_and_si256(old, keep), _mm256_andnot_si256(keep, _mm256_or_si256(_mm256_or_si256(r, g), b))));
    }
    return;
  case FOUR_HALVES: {
    if (mask != 15) break;
    struct texels all;
    transpose_back(from, all.at);
    for (int i = 0; i < 8; i++) {
      const __m256 v = _mm256_load_ps((const float *)(const void *)(all.at + i * 32));
      // What isn't a number is always the same one, with its sign.
      const __m256i none = _mm256_castps_si256(_mm256_cmp_ps(v, v, _CMP_UNORD_Q));
      const __m128i lacks = _mm_packs_epi32(_mm256_castsi256_si128(none), _mm256_extracti128_si256(none, 1));
      const __m128i half = _mm256_cvtps_ph(v, _MM_FROUND_TO_NEAREST_INT);
      const __m128i other = _mm_or_si128(_mm_and_si128(half, _mm_set1_epi16((short)0x8000)), _mm_set1_epi16(0x7e00));
      _mm_store_si128((__m128i *)(void *)(to->at + i * 16), _mm_blendv_epi8(half, other, lacks));
    }
    return;
  }
  case FOUR_FLOATS:
    if (mask != 15) break;
    transpose_back(from, to->at);
    return;
  case FLOAT_ALONE:
    if (mask & 1)
      for (int h = 0; h < 2; h++) _mm256_store_ps((float *)(void *)(to->at + h * 32), from->c[0][h]);
    return;
  case BYTE_ALONE:
    if (mask & 1) {
      const __m256i a = whole8(from->c[0][0], 255), b = whole8(from->c[0][1], 255);
      const __m256i v = _mm256_permute4x64_epi64(_mm256_packus_epi32(a, b), 0xd8);
      _mm_store_si128((__m128i *)(void *)to->at, _mm_packus_epi16(_mm256_castsi256_si128(v), _mm256_extracti128_si256(v, 1)));
    }
    return;
  case ONE_BY_ONE: break;
  }
  const u32 bytes = f->bits / 8;
  _Alignas(32) union texel t[16];
  transpose_back(from, (u8 *)t);
  for (u32 m = lanes; m != 0; m &= m - 1) {
    const u32 i = (u32)__builtin_ctz(m);
    texel_encode(f, &t[i], to->at + i * bytes, mask);
  }
}

/** One of the factors of render_pixel.c's factor(), component i of it. */
static inline __m256 factor8(u32 f, int i, const __m256 *s, const __m256 *s1, const __m256 *t, const float *k) {
  const __m256 one = _mm256_set1_ps(1);
  __m256 x = _mm256_setzero_ps();
  switch (f & 15) {
  case 1: x = one; break;
  case 2: x = s[i]; break;
  case 3: x = s[3]; break;
  case 4: x = t[3]; break;
  case 5: x = t[i]; break;
  case 6: return i == 3 ? one : _mm256_min_ps(s[3], _mm256_sub_ps(one, t[3]));
  case 7: x = _mm256_set1_ps(k[i]); break;
  case 8: x = _mm256_set1_ps(k[3]); break;
  case 9: x = s1[i]; break;
  case 10: x = s1[3]; break;
  default: break;
  }
  return f >= 16 ? _mm256_sub_ps(one, x) : x;
}
static inline __m256 combined8(u32 function, __m256 s, __m256 sf, __m256 t, __m256 tf) {
  switch (function) {
  case 0: return _mm256_add_ps(_mm256_mul_ps(s, sf), _mm256_mul_ps(t, tf));
  case 1: return _mm256_sub_ps(_mm256_mul_ps(s, sf), _mm256_mul_ps(t, tf));
  case 2: return _mm256_sub_ps(_mm256_mul_ps(t, tf), _mm256_mul_ps(s, sf));
  case 3: return _mm256_min_ps(s, t);
  default: return _mm256_max_ps(s, t);
  }
}
/** What colors are clamped to by a state; false: to nothing. */
static bool limits(const struct surface *t, u32 range, float *low) {
  *low = range == 1 ? -1 : 0;
  if (range == 2) {
    const u32 type = t->format->c[0].type != CH_NONE ? t->format->c[0].type : t->format->c[3].type;
    if (type == CH_SN) *low = -1;
    else if (type != CH_UN) return false;
  }
  return true;
}
static void blend(const struct draw *d, const struct surface *target, const struct blend *b, const struct colors *source, const struct colors *second,
                  const struct colors *old, struct colors *out) {
  float low;
  const bool clamps = limits(target, b->range, &low);
  for (int h = 0; h < 2; h++) {
    __m256 s[4], s1[4], t[4];
    for (int i = 0; i < 4; i++) {
      s[i] = source->c[i][h], s1[i] = second->c[i][h], t[i] = old->c[i][h];
      if (clamps && (b->clamp_before || b->clamp_source)) s[i] = held8(s[i], low, 1);
    }
    for (int i = 0; i < 4; i++) {
      const bool own = i == 3 && d->independent_alpha;
      const __m256 sf = factor8(own ? b->source_alpha : b->source, i, s, s1, t, d->constant), tf = factor8(own ? b->target_alpha : b->target, i, s, s1, t, d->constant);
      __m256 r = combined8(own ? b->alpha_function : b->function, s[i], sf, t[i], tf);
      if (clamps && b->clamp_after) r = held8(r, low, 1);
      out->c[i][h] = r;
    }
  }
}

/** Four squares' colors, to all of their samples that are left. false: not by this. */
static bool paint_four(struct worker *w, const struct draw *d, const struct surface *t, const struct blend *b, const struct view *v, enum packing kind,
                       const struct square *q, __m256i left, u32 lanes, u32 inside, const u8 *const color[4], const u8 *const second[4]) {
  // Lanes of each sample; with one there's nothing else to be known of them.
  u32 which[SAMPLES], any = 0;
  for (u32 s = 0; s < t->samples; s++) any |= which[s] = with_sample(left, s) & lanes;
  // (What's beyond the target's edges isn't drawn.)
  if (inside != ONES) {
    const u32 width = minified(t->width, t->levels - 1), height = minified(t->height, t->levels - 1);
    u32 in = 0;
    for (u32 m = squares_of(any); m != 0; m &= m - 1) {
      const u32 i = (u32)__builtin_ctz(m), x = (u32)q[i].x, y = (u32)q[i].y;
      const u32 column = (x < width ? 5u : 0) | (x + 1 < width ? 10u : 0), row = (y < height ? 3u : 0) | (y + 1 < height ? 12u : 0);
      in |= (column & row) << i * 4;
    }
    any &= in;
    for (u32 s = 0; s < t->samples; s++) which[s] &= in;
  }
  if (any == 0) return true;
  const bool blends = b->blends && t->floats, reads = b->blends || b->mask != 15;
  // Where everything is, before anything is written.
  u8 *from[SAMPLES][4][2], *to[SAMPLES][4][2];
  for (u32 s = 0; s < t->samples; s++) {
    if (which[s] == 0) continue;
    if (reads && !all_at(v, &w->reach, q, which[s], s, false, from[s])) return false;
    if (!all_at(v, &w->reach, q, which[s], s, true, to[s])) return false;
  }
  struct colors c;
  const bool swaps = !t->plain && !(t->select[0] == 4 && t->select[1] == 5 && t->select[2] == 6);
  for (int k = 0; k < 4; k++)
    for (int h = 0; h < 2; h++) c.c[k][h] = _mm256_loadu_ps((const float *)(const void *)(color[k] + h * 32));
  if (swaps) {
    const struct colors as_they_come = c;
    for (int i = 0; i < 4; i++)
      if (t->select[i] >= 4)
        for (int h = 0; h < 2; h++) c.c[t->select[i] - 4][h] = as_they_come.c[i][h];
  }
  if (t->floats && d->alpha_to_one) c.c[3][0] = c.c[3][1] = _mm256_set1_ps(1);
  struct texels texels;
  if (!reads) {
    // (Bits that no component has are 0.)
    if (kind == ONE_BY_ONE || kind == NORMALIZED) memset(&texels, 0, sizeof texels);
    encode(t->format, kind, &c, any, 15, &texels);
    for (u32 s = 0; s < t->samples; s++)
      if (which[s] != 0) store(v, to[s], which[s], &texels);
    return true;
  }
  struct colors c1;
  if (blends)
    for (int k = 0; k < 4; k++)
      for (int h = 0; h < 2; h++) c1.c[k][h] = second[k] == NULL ? _mm256_setzero_ps() : _mm256_loadu_ps((const float *)(const void *)(second[k] + h * 32));
  // Inside of what was drawn before, a pixel's samples are mostly the same: then what comes of one does for the next.
  struct texels was, now;
  const u32 bytes = 16u << v->shift;
  u32 made = 0;
  for (u32 s = 0; s < t->samples; s++) {
    if (which[s] == 0) continue;
    load(v, from[s], &now);
    if ((which[s] & ~made) != 0 || memcmp(&was, &now, bytes) != 0) {
      memcpy(&was, &now, bytes);
      made = which[s];
      texels = now;
      if (blends) {
        struct colors old, out;
        decode(t->format, kind, &now, made, &old);
        blend(d, t, b, &c, &c1, &old, &out);
        encode(t->format, kind, &out, made, b->mask, &texels);
      } else
        encode(t->format, kind, &c, made, b->mask, &texels);
    }
    store(v, to[s], which[s], &texels);
  }
  return true;
}
u32 fast_target(struct worker *w, const struct draw *d, const struct surface *t, const struct blend *b, u32 z, const struct paint *p) {
  const u32 level = t->levels - 1;
  struct view v;
  if (b->logic || w->reach.faulted || !view_of(&v, t, z, level)) return 0;
  // (All of a thread's squares are in one tile: mostly that's wholly inside of the target.)
  const u32 inside = ((u32)p->q->x | (TILE - 1)) < minified(t->width, level) && ((u32)p->q->y | (TILE - 1)) < minified(t->height, level) ? ONES : 0;
  const enum packing kind = packing_of(t->format);
  u32 done = 0;
  for (u32 h = 0; h < p->halves; h++) {
    const __m256i left = _mm256_loadu_si256((const __m256i *)(const void *)(p->left + h * 16));
    const struct square *const q = p->q + h * 4;
    const u32 lanes = p->lanes >> h * 16 & 0xffff;
    if (lanes == 0 || _mm256_testz_si256(left, left)) {
      done |= 0xffffu << h * 16;
      continue;
    }
    if (paint_four(w, d, t, b, &v, kind, q, left, lanes, inside, p->color[h], p->second[h])) done |= 0xffffu << h * 16;
  }
  return done;
}

#pragma clang attribute pop
#else
bool fast_there(void) { return false; }
i32 fast_cover(const struct draw *d, const struct prim *p, i32 tx, i32 ty, i32 size, struct cover *to) { return -1; }
u32 fast_squares(const struct cover *c, u32 samples, struct square *to) { return 0; }
bool fast_test_all(struct worker *w, struct draw *d, const struct prim *p, struct cover *c, bool writes) { return false; }
bool fast_test(struct worker *w, const struct draw *d, const struct prim *p, const struct square *q, u32 n, const float *z, bool writes, u16 left[16]) {
  return false;
}
bool fast_fill(struct worker *w, const struct surface *s, u32 z, u32 level, u32 x0, u32 y0, u32 x1, u32 y1, const u8 *texel) { return false; }
void fast_shares(const struct prim *p, const struct square *const q[4], const u8 (*spots)[2], bool perspective, float *one, float *two) {}
u32 fast_lanes(const struct square *q, u32 n, u16 cover[LANES]) { return 0; }
u32 fast_left(const u16 cover[16], u32 lanes, u16 left[16]) { return 0; }
u32 fast_target(struct worker *w, const struct draw *d, const struct surface *t, const struct blend *b, u32 z, const struct paint *p) { return 0; }
#endif

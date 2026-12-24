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
    v->step = t->down[1];
    v->next = t->across[bytes];
  }
  v->rows = (u64)z * s->layer;
  return ((v->rows + v->y) & 1) == 0 && (v->x & 1) == 0;
}
/** Both rows of a square, x and y of which are even. false: it isn't in one piece, or there's no such page: the plain way finds out, and tells. */
static inline bool square_at(const struct view *v, struct reach *r, u32 x, u32 y, u32 sample, bool write, u8 *row[2]) {
  if (v->interleaved) {
    // (As surface_at() has it.)
    const u32 n = v->samples;
    x = (n >= 8 ? x << 2 | (sample & 4) : x << 1) | (sample & 1) << 1;
    if (n == 16) y = y << 2 | (sample & 8) >> 1 | (sample & 2);
    else if (n >= 4) y = y << 1 | (sample & 2);
  }
  x += v->x;
  y += v->y;
  const struct tiling *const t = v->t;
  const u32 at = x << v->shift;
  if (t == NULL) {
    const u64 from = v->base + (v->rows + y) * v->pitch + at;
    if (from % PAGE + (2u << v->shift) > PAGE || (from + v->step) % PAGE + (2u << v->shift) > PAGE) return false;
    row[0] = reach_at(r, from, write);
    row[1] = row[0] == NULL ? NULL : reach_at(r, from + v->step, write);
  } else {
    const u64 down = v->rows + y;
    u32 in = v->in;
    if (t->s > 0 && !v->interleaved) in = t->deep[sample & ((1u << t->s) - 1)];
    const u64 tile = (down >> t->v) * v->pitch + ((u64)(at >> t->u) << v->bits);
    row[0] = reach_at(r, v->base + tile + (in | t->across[at & ((1u << t->u) - 1)] | t->down[down & ((1u << t->v) - 1)]), write);
    row[1] = row[0] == NULL ? NULL : row[0] + v->step;
  }
  if (row[1] != NULL) return true;
  r->faulted = false;
  return false;
}
/** Texels of up to four squares, in lanes' order. */
struct texels {
  _Alignas(32) u8 at[16 * 16];
};
static inline __attribute__((always_inline)) void load_as(const struct view *v, u8 *const row[4][2], u32 squares, struct texels *to, u32 bytes) {
  for (u32 q = 0; q < 4; q++) {
    if (!(squares >> q & 1)) continue;
    u8 *const at = to->at + q * 4 * bytes;
    if (bytes == 16) {
      memcpy(at, row[q][0], 16), memcpy(at + 16, row[q][0] + v->next, 16);
      memcpy(at + 32, row[q][1], 16), memcpy(at + 48, row[q][1] + v->next, 16);
    } else {
      memcpy(at, row[q][0], 2 * bytes);
      memcpy(at + 2 * bytes, row[q][1], 2 * bytes);
    }
  }
}
static inline void load(const struct view *v, u8 *const row[4][2], u32 squares, struct texels *to) {
  switch (v->shift) {
  case 0: load_as(v, row, squares, to, 1); break;
  case 1: load_as(v, row, squares, to, 2); break;
  case 2: load_as(v, row, squares, to, 4); break;
  case 3: load_as(v, row, squares, to, 8); break;
  default: load_as(v, row, squares, to, 16); break;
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
static inline bool all_at(const struct view *v, struct reach *r, const struct square *q, u32 squares, u32 sample, bool write, u8 *row[4][2]) {
  for (u32 m = squares; m != 0; m &= m - 1) {
    const u32 i = (u32)__builtin_ctz(m);
    if (!square_at(v, r, (u32)q[i].x, (u32)q[i].y, sample, write, row[i])) return false;
  }
  return true;
}
/** Lanes whose bit `sample` is set, of sixteen numbers of 16 bits. */
static inline u32 with_sample(__m256i of, u32 sample) {
  const __m256i up = _mm256_sll_epi16(of, _mm_cvtsi32_si128((int)(15 - sample)));
  return (u32)_mm_movemask_epi8(_mm_packs_epi16(_mm256_castsi256_si128(up), _mm256_extracti128_si256(up, 1)));
}

// ---------------------------------------------------------------- coverage

i32 fast_cover(const struct draw *d, const struct prim *p, i32 tx, i32 ty, struct square *to) {
  const i32 x0 = p->x0 > tx ? p->x0 : tx, y0 = p->y0 > ty ? p->y0 : ty, x1 = p->x1 < tx + TILE ? p->x1 : tx + TILE,
            y1 = p->y1 < ty + TILE ? p->y1 : ty + TILE;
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
  const u32 samples = d->several ? d->samples : 1, all = (1u << d->samples) - 1 & d->sample_mask;
  const u32 columns = (u32)((1ull << (x1 - tx)) - (1ull << (x0 - tx)));
  u32 rows[SAMPLES][TILE];
  const u32 first = (u32)(y0 - ty), last = (u32)(y1 - ty), from = first & ~1u, end = (last + 1) & ~1u;
  for (u32 s = 0; s < samples; s++) {
    rows[s][from] = rows[s][end - 1] = 0;
    const u32 at_first = d->several && !(d->sample_mask >> s & 1) ? 0 : columns;
    for (u32 y = first; y < last; y++) rows[s][y] = at_first;
    if (at_first == 0) continue;
    const u32 low = (u32)(x0 - tx) / 8, high = (u32)(x1 - tx - 1) / 8;
    for (u32 i = 0; i < edges; i++) {
      const i64 sx = (i64)tx * SUB + d->spots[s][0] * (SUB / 16), sy = (i64)ty * SUB + d->spots[s][1] * (SUB / 16);
      const i32 a = (i32)edge[i].a, b = (i32)edge[i].b, c = (i32)((edge[i].a * sx + edge[i].b * sy + edge[i].c) >> 8);
      const __m256i steps = _mm256_mullo_epi32(_mm256_set1_epi32(a), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
      for (u32 k = low; k <= high; k++) {
        __m256i at = _mm256_add_epi32(steps, _mm256_set1_epi32(c + a * (i32)(k * 8) + b * (i32)first));
        const __m256i down = _mm256_set1_epi32(b);
        for (u32 y = first; y < last; y++) {
          rows[s][y] &= ~((u32)_mm256_movemask_ps(_mm256_castsi256_ps(at)) << k * 8);
          at = _mm256_add_epi32(at, down);
        }
      }
    }
  }
  u32 n = 0;
  if (!d->several) {
    // All samples, or none.
    if (all == 0) return 0;
    const __m128i cover = _mm_set1_epi16((short)all);
    const __m128i bit = _mm_setr_epi16(1, 2, 4, 8, 0, 0, 0, 0);
    for (u32 y = from; y < end; y += 2) {
      const u32 r0 = rows[0][y], r1 = rows[0][y + 1], any = r0 | r1;
      for (u32 m = (any | any >> 1) & 0x55555555; m != 0; m &= m - 1) {
        const u32 x = (u32)__builtin_ctz(m);
        const __m128i four = _mm_set1_epi16((short)((r0 >> x & 3) | (r1 >> x & 3) << 2));
        struct square *const q = &to[n++];
        q->x = tx + (i32)x;
        q->y = ty + (i32)y;
        _mm_storel_epi64((__m128i *)(void *)q->cover, _mm_and_si128(_mm_cmpeq_epi16(_mm_and_si128(four, bit), bit), cover));
        q->sample = 0;
      }
    }
    return (i32)n;
  }
  for (u32 y = from; y < end; y += 2) {
    u32 any = 0;
    for (u32 s = 0; s < samples; s++) any |= rows[s][y] | rows[s][y + 1];
    for (u32 m = (any | any >> 1) & 0x55555555; m != 0; m &= m - 1) {
      const u32 x = (u32)__builtin_ctz(m);
      struct square *const q = &to[n++];
      u32 c[4] = {0};
      for (u32 s = 0; s < samples; s++) {
        const u32 r0 = rows[s][y] >> x, r1 = rows[s][y + 1] >> x;
        c[0] |= (r0 & 1) << s, c[1] |= (r0 >> 1 & 1) << s, c[2] |= (r1 & 1) << s, c[3] |= (r1 >> 1 & 1) << s;
      }
      q->x = tx + (i32)x;
      q->y = ty + (i32)y;
      for (int k = 0; k < 4; k++) q->cover[k] = (u16)c[k];
      q->sample = 0;
    }
  }
  return (i32)n;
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
    const u32 squares = squares_of(lanes);
    u8 *at[4][2], *to[4][2];
    u32 passes_z = 0xffff;
    struct texels was, now;
    if (has_depth) {
      if (!all_at(&depth, &w->reach, q, squares, s, false, at)) return false;
      load(&depth, at, squares, &was);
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
      if (!all_at(&stencil, &w->reach, q, squares, s, false, there)) return false;
      load(&stencil, there, squares, &value);
      const __m128i v = _mm_load_si128((const __m128i *)(const void *)value.at), of = _mm_set1_epi8((char)side->test_mask);
      const u32 good = holds16u8(side->function, _mm_and_si128(_mm_set1_epi8((char)side->reference), of), _mm_and_si128(v, of));
      if (writes && d->stencil.write) {
        const __m128i fails = stencil16(side->fails, v, side->reference), deeper = stencil16(side->passes_not_z, v, side->reference),
                      well = stencil16(side->passes, v, side->reference);
        const __m128i next = _mm_blendv_epi8(fails, _mm_blendv_epi8(deeper, well, bytes16(passes_z)), bytes16(good)), mask = _mm_set1_epi8((char)side->write_mask);
        const __m128i whole = _mm_or_si128(_mm_andnot_si128(mask, v), _mm_and_si128(next, mask));
        const u32 change = ~(u32)_mm_movemask_epi8(_mm_cmpeq_epi8(whole, v)) & lanes;
        if (change != 0) {
          _mm_store_si128((__m128i *)(void *)value.at, whole);
          if (!all_at(&stencil, &w->reach, q, squares_of(change), s, true, there)) return false;
          store(&stencil, there, change, &value);
        }
      }
      passes &= good;
    }
    if (passes == 0) continue;
    if (writes && has_depth && d->depth.write) {
      if (!all_at(&depth, &w->reach, q, squares_of(passes), s, true, to)) return false;
      store(&depth, to, passes, &now);
    }
    const __m256i lane = _mm256_cvtepi8_epi16(bytes16(passes));
    result = _mm256_or_si256(result, _mm256_and_si256(lane, _mm256_set1_epi16((short)(1u << s))));
  }
  _mm256_storeu_si256((__m256i *)(void *)left, result);
  return true;
}

// ---------------------------------------------------------------- what threads get

static inline __m256d at4(const struct plane *p, __m256d x, __m256d y) {
  return _mm256_add_pd(_mm256_add_pd(_mm256_mul_pd(_mm256_set1_pd(p->a), x), _mm256_mul_pd(_mm256_set1_pd(p->b), y)), _mm256_set1_pd(p->c));
}
void fast_shares(const struct prim *p, const double *x, const double *y, bool perspective, float *one, float *two) {
  for (int i = 0; i < 16; i += 4) {
    const __m256d px = _mm256_loadu_pd(x + i), py = _mm256_loadu_pd(y + i);
    __m256d b = at4(&p->share[1], px, py), e = at4(&p->share[2], px, py);
    if (perspective) {
      const __m256d all = _mm256_add_pd(_mm256_add_pd(at4(&p->share[0], px, py), b), e);
      b = _mm256_div_pd(b, all);
      e = _mm256_div_pd(e, all);
    } else {
      b = _mm256_mul_pd(b, _mm256_set1_pd(p->w[1]));
      e = _mm256_mul_pd(e, _mm256_set1_pd(p->w[2]));
    }
    _mm_storeu_ps(one + i, _mm256_cvtpd_ps(b));
    _mm_storeu_ps(two + i, _mm256_cvtpd_ps(e));
  }
}

// ---------------------------------------------------------------- colors

/** Sixteen colors, a component after the other. */
struct colors {
  __m256 c[4][2];
};
/** Formats that are done here; others are, a texel at a time, by surface_texel.c. */
enum packing { ONE_BY_ONE, BYTES, BYTES_SRGB, TENS, FOUR_HALVES, FOUR_FLOATS, FLOAT_ALONE, BYTE_ALONE };
static enum packing packing_of(const struct format *f) {
  switch (f->number) {
  case 192:
  case 199: return BYTES;
  case 193:
  case 200: return BYTES_SRGB;
  case 194: return TENS;
  case 132: return FOUR_HALVES;
  case 0: return FOUR_FLOATS;
  case 216: return FLOAT_ALONE;
  case 320: return BYTE_ALONE;
  default: return ONE_BY_ONE;
  }
}
/** Where a component of 32 bits begins, in formats that have all of them in there. */
static inline u32 begins(const struct format *f, int i) { return f->c[i].at; }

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
static void decode(const struct format *f, enum packing kind, const struct texels *from, u32 lanes, struct colors *to) {
  const __m256 zero = _mm256_setzero_ps(), one = _mm256_set1_ps(1);
  switch (kind) {
  case BYTES:
  case BYTES_SRGB:
    for (int h = 0; h < 2; h++) {
      const __m256i v = _mm256_load_si256((const __m256i *)(const void *)(from->at + h * 32)), low = _mm256_set1_epi32(255);
      for (int i = 0; i < 4; i++) {
        const __m256i b = _mm256_and_si256(_mm256_srl_epi32(v, _mm_cvtsi32_si128((int)begins(f, i))), low);
        to->c[i][h] = kind == BYTES_SRGB && i < 3 ? _mm256_i32gather_ps(linear_of_bytes(), b, 4) : _mm256_div_ps(_mm256_cvtepi32_ps(b), _mm256_set1_ps(255));
      }
    }
    return;
  case TENS:
    for (int h = 0; h < 2; h++) {
      const __m256i v = _mm256_load_si256((const __m256i *)(const void *)(from->at + h * 32)), low = _mm256_set1_epi32(1023);
      for (int i = 0; i < 3; i++)
        to->c[i][h] = _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srl_epi32(v, _mm_cvtsi32_si128(i * 10)), low)), _mm256_set1_ps(1023));
      to->c[3][h] = _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_srli_epi32(v, 30)), _mm256_set1_ps(3));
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
      to->c[0][h] = _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_cvtepu8_epi32(_mm_loadl_epi64((const __m128i *)(const void *)(from->at + h * 8)))), _mm256_set1_ps(255));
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
/** As texel_encode() does for lanes in `lanes`, into what `to` has. */
static void encode(const struct format *f, enum packing kind, const struct colors *from, u32 lanes, u32 mask, struct texels *to) {
  switch (kind) {
  case BYTES:
    if (mask != 15) {
      for (int h = 0; h < 2; h++) {
        __m256i v = _mm256_load_si256((const __m256i *)(const void *)(to->at + h * 32));
        for (int i = 0; i < 4; i++) {
          if (!(mask >> i & 1)) continue;
          const __m128i by = _mm_cvtsi32_si128((int)begins(f, i));
          v = _mm256_or_si256(_mm256_andnot_si256(_mm256_sll_epi32(_mm256_set1_epi32(255), by), v), _mm256_sll_epi32(whole8(from->c[i][h], 255), by));
        }
        _mm256_store_si256((__m256i *)(void *)(to->at + h * 32), v);
      }
      return;
    }
    // (With all four components it's calculated in floats.)
    for (int h = 0; h < 2; h++) {
      __m256i v = _mm256_setzero_si256();
      for (int i = 0; i < 4; i++) {
        const __m256i b = _mm256_cvtps_epi32(_mm256_mul_ps(held8(from->c[i][h], 0, 1), _mm256_set1_ps(255)));
        v = _mm256_or_si256(v, _mm256_sll_epi32(b, _mm_cvtsi32_si128((int)begins(f, i))));
      }
      _mm256_store_si256((__m256i *)(void *)(to->at + h * 32), v);
    }
    return;
  case TENS:
    for (int h = 0; h < 2; h++) {
      __m256i v = _mm256_load_si256((const __m256i *)(const void *)(to->at + h * 32));
      for (int i = 0; i < 4; i++) {
        if (!(mask >> i & 1)) continue;
        const u32 all = i == 3 ? 3 : 1023;
        const __m128i by = _mm_cvtsi32_si128(i * 10);
        v = _mm256_or_si256(_mm256_andnot_si256(_mm256_sll_epi32(_mm256_set1_epi32((int)all), by), v), _mm256_sll_epi32(whole8(from->c[i][h], all), by));
      }
      _mm256_store_si256((__m256i *)(void *)(to->at + h * 32), v);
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
  case BYTES_SRGB:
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

bool fast_target(struct worker *w, const struct draw *d, const struct surface *t, const struct blend *b, u32 z, const struct square *q, const u16 *left,
                 u32 lanes, const u8 *const color[4], const u8 *const second[4]) {
  const u32 level = t->levels - 1;
  struct view v;
  if (b->logic || w->reach.faulted || !view_of(&v, t, z, level)) return false;
  const __m256i lefts = _mm256_loadu_si256((const __m256i *)(const void *)left);
  lanes &= ~(u32)_mm_movemask_epi8(_mm_packs_epi16(_mm256_castsi256_si128(_mm256_cmpeq_epi16(lefts, _mm256_setzero_si256())),
                                                   _mm256_extracti128_si256(_mm256_cmpeq_epi16(lefts, _mm256_setzero_si256()), 1)));
  // (What's beyond the target's edges isn't drawn.)
  const u32 width = minified(t->width, level), height = minified(t->height, level);
  for (u32 m = squares_of(lanes); m != 0; m &= m - 1) {
    const u32 i = (u32)__builtin_ctz(m), x = (u32)q[i].x, y = (u32)q[i].y;
    if (x + 1 < width && y + 1 < height) continue;
    const u32 in = (x < width && y < height ? 1u : 0) | (x + 1 < width && y < height ? 2u : 0) | (x < width && y + 1 < height ? 4u : 0) |
                   (x + 1 < width && y + 1 < height ? 8u : 0);
    lanes &= ~((15u & ~in) << i * 4);
  }
  if (lanes == 0) return true;

  const bool blends = b->blends && t->floats, reads = b->blends || b->mask != 15;
  // Where everything is, before anything is written.
  u8 *from[SAMPLES][4][2], *to[SAMPLES][4][2];
  u32 which[SAMPLES], samples = 0;
  for (u32 s = 0; s < t->samples; s++) {
    which[s] = with_sample(lefts, s) & lanes;
    if (which[s] == 0) continue;
    samples = s + 1;
    const u32 squares = squares_of(which[s]);
    if (reads && !all_at(&v, &w->reach, q, squares, s, false, from[s])) return false;
    if (!all_at(&v, &w->reach, q, squares, s, true, to[s])) return false;
  }
  const enum packing kind = packing_of(t->format);
  struct colors c, c1;
  for (int k = 0; k < 4; k++)
    for (int h = 0; h < 2; h++) {
      c.c[k][h] = _mm256_loadu_ps((const float *)(const void *)(color[k] + h * 32));
      c1.c[k][h] = second[k] == NULL ? _mm256_setzero_ps() : _mm256_loadu_ps((const float *)(const void *)(second[k] + h * 32));
    }
  if (!t->plain && !(t->select[0] == 4 && t->select[1] == 5 && t->select[2] == 6)) {
    const struct colors as_they_come = c;
    for (int i = 0; i < 4; i++)
      if (t->select[i] >= 4)
        for (int h = 0; h < 2; h++) c.c[t->select[i] - 4][h] = as_they_come.c[i][h];
  }
  if (t->floats && d->alpha_to_one) c.c[3][0] = c.c[3][1] = _mm256_set1_ps(1);
  struct texels texels;
  if (!reads) {
    memset(&texels, 0, sizeof texels);
    encode(t->format, kind, &c, lanes, 15, &texels);
    for (u32 s = 0; s < samples; s++)
      if (which[s] != 0) store(&v, to[s], which[s], &texels);
    return true;
  }
  for (u32 s = 0; s < samples; s++) {
    if (which[s] == 0) continue;
    load(&v, from[s], squares_of(which[s]), &texels);
    if (blends) {
      struct colors old, out;
      decode(t->format, kind, &texels, which[s], &old);
      blend(d, t, b, &c, &c1, &old, &out);
      encode(t->format, kind, &out, which[s], b->mask, &texels);
    } else
      encode(t->format, kind, &c, which[s], b->mask, &texels);
    store(&v, to[s], which[s], &texels);
  }
  return true;
}

#pragma clang attribute pop
#else
bool fast_there(void) { return false; }
i32 fast_cover(const struct draw *d, const struct prim *p, i32 tx, i32 ty, struct square *to) { return -1; }
bool fast_test(struct worker *w, const struct draw *d, const struct prim *p, const struct square *q, u32 n, const float *z, bool writes, u16 left[16]) {
  return false;
}
void fast_shares(const struct prim *p, const double *x, const double *y, bool perspective, float *one, float *two) {}
bool fast_target(struct worker *w, const struct draw *d, const struct surface *t, const struct blend *b, u32 z, const struct square *q, const u16 *left,
                 u32 lanes, const u8 *const color[4], const u8 *const second[4]) {
  return false;
}
#endif

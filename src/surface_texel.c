// What a texel's bytes say, by the hardware's formats, and the other way.
#include "render.h"
#include <math.h>

float half_to_float(u16 h) {
  const u32 sign = (u32)(h & 0x8000) << 16, e = h >> 10 & 31, m = h & 1023;
  if (e == 31) return as_float(sign | 0x7f800000 | m << 13);
  if (e == 0) return m == 0 ? as_float(sign) : (sign ? -1.0f : 1.0f) * (float)m * 0x1p-24f;
  return as_float(sign | (e + 112) << 23 | m << 13);
}
/** A float of `bits` bits of mantissa and five of exponent, without its sign; the nearest there is, an even one of two. */
static u32 small_float(u32 b, u32 bits) {
  const u32 e = b >> 23 & 255, m = b & 0x7fffff, infinite = 31u << bits;
  if (e == 255) return m == 0 ? infinite : infinite | 1u << (bits - 1);
  const i32 to = (i32)e - 112;
  if (to >= 31) return infinite;
  u32 all = m | 0x800000, down = 23 - bits;
  if (to <= 0) {
    // (One without a leading 1: it's shifted further.)
    down += (u32)(1 - to);
    if (down > 24) return 0;
  } else
    all = (u32)to << 23 | m;
  const u32 cut = all >> down, rest = all & ((1u << down) - 1), half = 1u << (down - 1);
  return cut + (rest > half || (rest == half && (cut & 1)));
}
u16 float_to_half(float f) {
  const u32 b = as_bits(f);
  return (u16)(b >> 16 & 0x8000) | (u16)small_float(b & 0x7fffffff, 10);
}
static float unsigned_small(u32 v, u32 bits) { return half_to_float((u16)(v << (10 - bits))); }

float srgb_to_linear(float x) { return x <= 0.04045f ? x / 12.92f : powf((x + 0.055f) / 1.055f, 2.4f); }
float linear_to_srgb(float x) { return x <= 0.0031308f ? x * 12.92f : 1.055f * powf(x, 1 / 2.4f) - 0.055f; }

bool format_is_float(const struct format *f) {
  for (int i = 0; i < 4; i++)
    if (f->c[i].type != CH_NONE) return f->c[i].type != CH_UI && f->c[i].type != CH_SI;
  return true;
}

/** Bits of a texel from `at` on. */
static u64 bits_at(const u8 *p, u32 at, u32 n) {
  u64 v = 0;
  const u32 bytes = (at % 8 + n + 7) / 8;
  memcpy(&v, p + at / 8, bytes > 8 ? 8 : bytes);
  v >>= at % 8;
  return n < 64 ? v & ((1ull << n) - 1) : v;
}
static void bits_put(u8 *p, u32 at, u32 n, u64 v) {
  const u32 bytes = (at % 8 + n + 7) / 8;
  const u64 mask = (n < 64 ? (1ull << n) - 1 : ~0ull) << at % 8;
  u64 was = 0;
  memcpy(&was, p + at / 8, bytes > 8 ? 8 : bytes);
  was = (was & ~mask) | (v << at % 8 & mask);
  memcpy(p + at / 8, &was, bytes > 8 ? 8 : bytes);
}
static u32 decode_channel(const struct channel *c, u64 v) {
  const u32 n = c->bits;
  // (A compressed format's channels have no bits: somebody reads one from a buffer.)
  const i64 s = n > 0 && n < 64 ? (i64)(v << (64 - n)) >> (64 - n) : (i64)v;
  switch (c->type) {
  case CH_UN: return as_bits((float)((double)v / (double)((1ull << n) - 1)));
  case CH_SN: {
    const double x = (double)s / (double)((1ull << ((n - 1) & 63)) - 1);
    return as_bits((float)(x < -1 ? -1 : x));
  }
  case CH_SF:
    if (n == 16) return as_bits(half_to_float((u16)v));
    if (n == 64) {
      double d;
      memcpy(&d, &v, 8);
      return as_bits((float)d);
    }
    return (u32)v;
  case CH_UF: return as_bits(unsigned_small((u32)v, n - 5));
  case CH_SI: return (u32)s;
  case CH_US: return as_bits((float)v);
  case CH_SS: return as_bits((float)s);
  case CH_SX: return as_bits((float)((double)s / 65536));
  default: return (u32)v;
  }
}
float texel_eighth[256], texel_linear[256];
static __attribute__((constructor)) void tables(void) {
  for (int i = 0; i < 256; i++) {
    texel_eighth[i] = (float)i / 255.0f;
    texel_linear[i] = srgb_to_linear(texel_eighth[i]);
  }
}

void texel_decode(const struct format *f, const u8 *p, union texel *t) {
  // (The ones there's most of.)
  switch (f->number) {
  case 0: memcpy(t, p, 16); return;
  case 132:
    for (int i = 0; i < 4; i++) {
      u16 h;
      memcpy(&h, p + i * 2, 2);
      t->f[i] = half_to_float(h);
    }
    return;
  case 192: *t = (union texel){{texel_eighth[p[2]], texel_eighth[p[1]], texel_eighth[p[0]], texel_eighth[p[3]]}}; return;
  case 193: *t = (union texel){{texel_linear[p[2]], texel_linear[p[1]], texel_linear[p[0]], texel_eighth[p[3]]}}; return;
  case 199: *t = (union texel){{texel_eighth[p[0]], texel_eighth[p[1]], texel_eighth[p[2]], texel_eighth[p[3]]}}; return;
  case 200: *t = (union texel){{texel_linear[p[0]], texel_linear[p[1]], texel_linear[p[2]], texel_eighth[p[3]]}}; return;
  case 216:
    *t = (union texel){{0, 0, 0, 1}};
    memcpy(t, p, 4);
    return;
  case 237: {
    // R9G9B9E5: three of nine bits, and one exponent for all.
    u32 v;
    memcpy(&v, p, 4);
    const float by = ldexpf(1, (int)(v >> 27) - 24);
    *t = (union texel){{(float)(v & 511) * by, (float)(v >> 9 & 511) * by, (float)(v >> 18 & 511) * by, 1}};
    return;
  }
  case 320: *t = (union texel){{texel_eighth[p[0]], 0, 0, 1}}; return;
  default: break;
  }
  const u32 one = format_is_float(f) ? as_bits(1) : 1;
  for (int i = 0; i < 4; i++) {
    const struct channel *c = &f->c[i];
    t->u[i] = c->type == CH_NONE ? (i == 3 ? one : 0) : decode_channel(c, bits_at(p, c->at, c->bits));
    if (f->srgb && i < 3 && c->type != CH_NONE) t->f[i] = srgb_to_linear(t->f[i]);
  }
  if (f->spread != SPREAD_NONE) t->u[1] = t->u[2] = t->u[0];
  if (f->spread == SPREAD_INTENSITY) t->u[3] = t->u[0];
}

static float held(float x, float low, float high) { return x > low ? (x < high ? x : high) : low; }
static u64 encode_channel(const struct channel *c, u32 v) {
  const u32 n = c->bits;
  const u64 all = n < 64 ? (1ull << n) - 1 : ~0ull;
  const float x = as_float(v);
  switch (c->type) {
  // (Not a number is 0.)
  case CH_UN: return (u64)rint((double)held(x, 0, 1) * (double)all);
  case CH_SN: return (u64)(i64)rint((double)held(x == x ? x : 0, -1, 1) * (double)(all >> 1)) & all;
  case CH_SF:
    if (n == 16) return float_to_half(x);
    if (n == 64) {
      const double d = x;
      u64 u;
      memcpy(&u, &d, 8);
      return u;
    }
    return v;
  case CH_UF: return v >> 31 && x == x ? 0 : small_float(v & 0x7fffffff, n - 5);
  case CH_UI: return v > all ? all : v;
  case CH_SI: {
    const i64 high = (i64)(all >> 1), s = (i32)v;
    return (u64)(s > high ? high : s < -high - 1 ? -high - 1 : s) & all;
  }
  case CH_US: return (u64)held(x, 0, (float)all);
  case CH_SS: return (u64)(i64)held(x, -(float)(all >> 1) - 1, (float)(all >> 1)) & all;
  case CH_SX: {
    // (Not a number is 0, and so is what's too large for any whole number of C's.)
    const double d = rint((double)x * 65536);
    return d >= -0x1p63 && d < 0x1p63 ? (u64)(i64)d & all : 0;
  }
  default: return v & all;
  }
}
void texel_encode(const struct format *f, const union texel *t, u8 *p, u32 mask) {
  if (mask == 15 && (f->number == 192 || f->number == 199)) {
    const int swap = f->number == 192 ? 2 : 0;
    for (int i = 0; i < 4; i++) p[i == 3 ? 3 : i ^ (i == 1 ? 0 : swap)] = (u8)lrintf(held(t->f[i], 0, 1) * 255);
    return;
  }
  if (f->number == 237) {
    // (EXT_texture_shared_exponent has how.)
    float m = 0, c[3];
    for (int i = 0; i < 3; i++) {
      c[i] = held(t->f[i], 0, 65408);
      m = c[i] > m ? c[i] : m;
    }
    int e = m > 0 ? (int)floorf(log2f(m)) + 1 : -15;
    if (e < -15) e = -15;
    if (floorf(m / ldexpf(1, e - 9) + 0.5f) >= 512) e++;
    u32 v = (u32)(e + 15) << 27;
    for (int i = 0; i < 3; i++) v |= (u32)floorf(c[i] / ldexpf(1, e - 9) + 0.5f) << 9 * i;
    memcpy(p, &v, 4);
    return;
  }
  for (int i = 0; i < 4; i++) {
    const struct channel *c = &f->c[i];
    if (c->type == CH_NONE || !(mask >> i & 1)) continue;
    u32 v = t->u[i];
    if (f->srgb && i < 3) v = as_bits(linear_to_srgb(held(t->f[i], 0, 1)));
    bits_put(p, c->at, c->bits, encode_channel(c, v));
  }
}

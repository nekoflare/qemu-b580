// The math unit's functions, and the systolic array.
//
// How far the unit's results are from the right ones isn't told anywhere we
// know of but for bounds (some units in the last place, more for sines of
// large numbers), so what's given here is the right one, rounded. It's
// computed in doubles, sixteen lanes at once: errors are below 2^-45, so that
// what comes of the rounding is wrong about once in millions.
#include "eu.h"
#include "eu_float.h"
#include <math.h>
#include <string.h>

#pragma STDC FP_CONTRACT OFF

typedef float floats __attribute__((vector_size(64), aligned(4)));
typedef double doubles __attribute__((vector_size(128), aligned(8)));
typedef i64 longs __attribute__((vector_size(128), aligned(8)));

/** a where the mask is, b elsewhere. */
static inline __attribute__((always_inline)) doubles pick(longs mask, doubles a, doubles b) { return (doubles)(((longs)a & mask) | ((longs)b & ~mask)); }
static inline __attribute__((always_inline)) doubles constant(double d) { return (doubles){0} + d; }

/** Logarithm to base 2, of what's positive. */
static inline __attribute__((always_inline)) doubles log_of(doubles x) {
  // x = m * 2^e, m from sqrt(1/2) to sqrt(2); log(m) is a series in (m - 1) / (m + 1).
  const longs b = (longs)x, off = b - 0x3fe6a09e667f3bcdll;
  const longs e = off >> 52;
  const doubles m = (doubles)(b - (e << 52));
  const doubles s = (m - 1) / (m + 1), q = s * s;
  static const double TERMS[] = {1. / 21, 1. / 19, 1. / 17, 1. / 15, 1. / 13, 1. / 11, 1. / 9, 1. / 7, 1. / 5, 1. / 3};
  doubles p = constant(1. / 23);
  for (u32 k = 0; k < COUNT(TERMS); k++) p = p * q + TERMS[k];
  return __builtin_convertvector(e, doubles) + (s + s * q * p) * 2.8853900817779268;
}
/** 2 to the power of it. */
static inline __attribute__((always_inline)) doubles exp_of(doubles x) {
  x = pick(x < 1100, x, constant(1100));
  x = pick(x > -1000, x, constant(-1000));
  const doubles k = __builtin_elementwise_roundeven(x), r = (x - k) * 0.6931471805599453;
  // e^r, by its series.
  doubles p = constant(1. / 6227020800);
  static const double TERMS[] = {1. / 479001600, 1. / 39916800, 1. / 3628800, 1. / 362880, 1. / 40320, 1. / 5040,
                                 1. / 720,       1. / 120,      1. / 24,      1. / 6,      1. / 2,     1,         1};
  for (u32 n = 0; n < COUNT(TERMS); n++) p = p * r + TERMS[n];
  // (In two steps, as 2^k alone may be none that there is.)
  const longs half = __builtin_convertvector(k, longs) >> 1, rest = __builtin_convertvector(k, longs) - half;
  return p * (doubles)((half + 1023) << 52) * (doubles)((rest + 1023) << 52);
}
static inline __attribute__((always_inline)) doubles sine_of(doubles x, int quarter) {
  const doubles k = __builtin_elementwise_roundeven(x * 0.6366197723675814);
  const doubles r = x - k * 1.57079632673412561417 - k * 6.07710050650619224932e-11, q = r * r;
  const longs n = __builtin_convertvector(k, longs) + quarter;
  static const double SINE[] = {-1. / 1307674368000, 1. / 6227020800, -1. / 39916800, 1. / 362880, -1. / 5040, 1. / 120, -1. / 6};
  static const double COSINE[] = {-1. / 87178291200, 1. / 479001600, -1. / 3628800, 1. / 40320, -1. / 720, 1. / 24, -1. / 2};
  doubles s = constant(1. / 355687428096000), c = constant(1. / 20922789888000);
  for (u32 t = 0; t < COUNT(SINE); t++) {
    s = s * q + SINE[t];
    c = c * q + COSINE[t];
  }
  s = r + r * q * s;
  c = 1 + q * c;
  const doubles one = pick((n & 1) == 0, s, c);
  return (doubles)((longs)one ^ ((n & 2) << 62));
}

static inline __attribute__((always_inline)) void math16(enum math f, float *to, const float *from) {
  floats x;
  memcpy(&x, from, 64);
  floats r = {0};
  // The results are rounded as cr0 says; what's between isn't: these are doubles.
  switch (f) {
  case M_INV: r = 1 / x; break;
  case M_SQRT: r = __builtin_elementwise_sqrt(x); break;
  case M_RSQ: r = __builtin_convertvector(1 / __builtin_elementwise_sqrt(__builtin_convertvector(x, doubles)), floats); break;
  // (For lanes that have nothing left to be done it gives the root itself: that's how Intel's compiler goes on.)
  case M_RSQRTM: r = __builtin_elementwise_sqrt(x); break;
  case M_LOG: {
    const doubles d = __builtin_elementwise_abs(__builtin_convertvector(x, doubles));
    doubles l = log_of(d);
    l = pick(d == 0, constant(-INFINITY), l);
    l = pick(d < INFINITY, l, d + d);
    r = __builtin_convertvector(l, floats);
    break;
  }
  case M_EXP: {
    const doubles d = __builtin_convertvector(x, doubles);
    r = __builtin_convertvector(pick(d == d, exp_of(d), d), floats);
    break;
  }
  case M_SIN:
  case M_COS: {
    const doubles d = __builtin_convertvector(x, doubles);
    // (Of -0 it's -0: r + r * ... keeps that.)
    r = __builtin_convertvector(sine_of(d, f == M_COS), floats);
    for (int n = 0; n < 16; n++)
      if (!(from[n] < 0x1p20f && from[n] > -0x1p20f)) r[n] = (float)(f == M_SIN ? sin(d[n]) : cos(d[n]));
    break;
  }
  default: break;
  }
  memcpy(to, &r, 64);
}
#ifdef __x86_64__
/** The same with AVX2: to the last bit, as products and sums aren't made one. */
__attribute__((target("arch=x86-64-v3"))) static void newer_math16(enum math f, float *to, const float *from) { math16(f, to, from); }
#endif
void eu_math16(enum math f, float *to, const float *from) {
#ifdef __x86_64__
  static int newer = -1;
  if (newer < 0) newer = __builtin_cpu_supports("x86-64-v3") != 0;
  if (newer) {
    newer_math16(f, to, from);
    return;
  }
#endif
  math16(f, to, from);
}

float eu_math(enum math f, float x, float y) {
  if (f == M_POW) {
    if (y == 0 || x == 1 || x == -1) return 1;
    if (x == 0) return y > 0 ? 0 : y < 0 ? INFINITY : y;
    if (isinf(x)) return y > 0 ? INFINITY : y < 0 ? 0 : y;
    if (x != x || y != y) return x + y;
    return (float)exp_of(log_of(constant(fabs((double)x))) * (double)y)[0];
  }
  float from[16], to[16];
  for (int n = 0; n < 16; n++) from[n] = x;
  eu_math16(f, to, from);
  return to[0];
}

// ------------------------------------------------------------ systolic array

/** One of its numbers: of a byte, or of 4 or 2 bits. */
static int part(const u8 *all, u32 n, u32 less, bool sign) {
  const u32 size = 8 >> less;
  const u32 v = all[n / (1u << less)] >> (n % (1u << less) * size) & (BIT(size) - 1);
  return sign && v >> (size - 1) ? (int)v - (int)BIT(size) : (int)v;
}
static float narrow_float(const u8 *all, u32 n, u32 type) {
  u16 b;
  memcpy(&b, all + 2 * n, 2);
  return type == BF ? from_bits((u32)b << 16) : from_half(b);
}

/**
 * dst += src1 * src2: each of `repeat` rows of the result (sixteen lanes) is src0's and, for each depth, products of the
 * lane's packed numbers in src1 (a register for each depth) with those of src2, which are the same for all lanes. As
 * brw_lower_dpas.cpp does it without the array. Where floats are rounded in between isn't known; here it's after each sum.
 */
void eu_dpas(struct thread *t, const struct inst *i) {
  const u32 lanes = i->lanes, size = type_size(i->dst.type);
  const bool floating = type_float(i->src[1].type);
  const bool null = i->src[0].file == ARF;
  const u32 less1 = i->part1 > 2 ? 2 : i->part1, less2 = i->part2 > 2 ? 2 : i->part2;
  // How many products there are in a lane, for each depth: 2 of 16 bits, 4 of 8 (or 8 of 4 and less).
  const u32 most = less1 < less2 ? less1 : less2;
  const u32 each = floating ? 2 : 4u << most;
  u8 one[8 * GRF_BYTES], two[8 * GRF_BYTES], was[8 * GRF_BYTES];
  const u8 *const all = registers(t);
  const u32 end = GRFS * GRF_BYTES;
  const u32 at0 = i->src[0].nr * GRF_BYTES + i->src[0].sub, at1 = i->src[1].nr * GRF_BYTES,
            at2 = i->src[2].nr * GRF_BYTES + i->src[2].sub, to = i->dst.nr * GRF_BYTES + i->dst.sub;
  const u32 rows = i->repeat, row = lanes * size, bytes1 = i->depth * lanes * 4;
  const u32 bytes2 = (rows * i->depth * each * (floating ? 16 : 8 >> less2) + 7) / 8;
  const u32 size0 = type_size(i->src[0].type);
  if (bytes1 > sizeof one || bytes2 > sizeof two || rows * lanes * size0 > sizeof was) return;
  if (at0 + rows * lanes * size0 > end || at1 + bytes1 > end || at2 + bytes2 > end || to + rows * row > end) return;
  memcpy(one, all + at1, bytes1);
  memcpy(two, all + at2, bytes2);
  // (Of types that aren't for it, less is there than what's added up below: that's 0, and not anything.)
  memset(was, 0, sizeof was);
  if (!null) memcpy(was, all + at0, rows * lanes * size0);

  for (u32 r = 0; r < rows; r++)
    for (u32 n = 0; n < lanes; n++) {
      u8 *const out = registers(t) + to + r * row + n * size;
      if (floating) {
        float sum = 0;
        for (u32 d = 0; d < i->depth; d++)
          for (u32 k = 0; k < each; k++)
            sum = fmaf(narrow_float(one + d * lanes * 4, n * each + k, i->src[1].type),
                       narrow_float(two, (r * i->depth + d) * each + k, i->src[2].type), sum);
        if (!null) {
          float before;
          if (size0 == 4) memcpy(&before, was + (r * lanes + n) * 4, 4);
          else before = narrow_float(was, r * lanes + n, i->src[0].type);
          sum += before;
        }
        if (i->saturate) sum = sum > 0 ? sum < 1 ? sum : 1 : 0;
        if (size == 4) memcpy(out, &sum, 4);
        else {
          const u16 h = (u16)(i->dst.type == BF ? to_brain(sum, 0) : to_half(sum, 0));
          memcpy(out, &h, 2);
        }
        continue;
      }
      i64 sum = 0;
      u32 before = 0;
      if (!null) memcpy(&before, was + (r * lanes + n) * 4, 4);
      const bool sign = i->dst.type == D;
      sum = sign ? (i32)before : (i64)before;
      for (u32 d = 0; d < i->depth; d++) {
        for (u32 k = 0; k < each; k++)
          sum += part(one + (d * lanes + n) * 4, k, less1, i->src[1].type == B) *
                 part(two, (r * i->depth + d) * each + k, less2, i->src[2].type == B);
        if (i->saturate) sum = sign ? sum < INT32_MIN ? INT32_MIN : sum > INT32_MAX ? INT32_MAX : sum
                                    : sum < 0 ? 0 : sum > UINT32_MAX ? UINT32_MAX : sum;
        else sum = sign ? (i32)sum : (i64)(u32)sum;
      }
      const u32 v = (u32)sum;
      memcpy(out, &v, 4);
    }
}

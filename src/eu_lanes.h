// Arithmetic for sixteen lanes at once: what's usual of eu_slow.c's, which has
// to come to the same (tests/eu.c). It's compiled twice, for any x86-64 and
// for those with AVX2, by eu_fast.c and eu_fast_v3.c.
//
// An instruction is made of pieces that are chosen once, when it's read: a
// load for each source, which makes sixteen numbers a row of it (floats, or
// integers of 32 or 64 bits), a kernel, and a store. Sources that are that
// already, and results that go to all lanes, are used where they lie.
#include "eu.h"
#include "eu_float.h"
#include <string.h>
#ifdef __SSE2__
#include <immintrin.h>
#endif

#pragma STDC FP_CONTRACT OFF

typedef float floats __attribute__((vector_size(64), aligned(1)));
typedef u32 uints __attribute__((vector_size(64), aligned(1)));
typedef i32 ints __attribute__((vector_size(64), aligned(1)));
typedef u16 shorts __attribute__((vector_size(32), aligned(1)));
typedef u8 tinies __attribute__((vector_size(16), aligned(1)));
typedef double doubles __attribute__((vector_size(128), aligned(1)));
typedef i64 longs __attribute__((vector_size(128), aligned(1)));
typedef u64 ulongs __attribute__((vector_size(128), aligned(1)));

/** What the numbers of an instruction are while it's done. */
enum sort { FLOATING, WHOLE, LONG };

static inline ints where(ints mask, ints a, ints b) { return (a & mask) | (b & ~mask); }
static inline floats choose(ints mask, floats a, floats b) { return (floats)where(mask, (ints)a, (ints)b); }

/** A lane's bit makes all of its number ones. */
static inline ints spread(u32 bits) {
  const uints one = {1, 2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384, 32768};
  return ((uints){0} + bits & one) == one;
}
static inline u32 gather(ints v) {
#ifdef __AVX2__
  __m256 a, b;
  memcpy(&a, &v, 32);
  memcpy(&b, (const u8 *)&v + 32, 32);
  return (u32)_mm256_movemask_ps(a) | (u32)_mm256_movemask_ps(b) << 8;
#elif defined(__SSE2__)
  __m128i q[4];
  memcpy(q, &v, 64);
  return (u32)_mm_movemask_epi8(_mm_packs_epi16(_mm_packs_epi32(q[0], q[1]), _mm_packs_epi32(q[2], q[3])));
#else
  u32 r = 0;
  for (int n = 0; n < 16; n++) r |= (u32)(v[n] < 0) << n;
  return r;
#endif
}

// -------------------------------------------------------------------- loads

/** One number, as it is in registers, made a float or an integer. */
static inline float float_at(const u8 *p, u32 type) {
  u16 h;
  if (type == F) {
    float f;
    memcpy(&f, p, 4);
    return f;
  }
  memcpy(&h, p, 2);
  return type == BF ? from_bits((u32)h << 16) : from_half(h);
}
static inline i64 whole_at(const u8 *p, u32 type) {
  u64 v = 0;
  memcpy(&v, p, type_size(type));
  switch (type) {
  case B: return (int8_t)v;
  case W: return (int16_t)v;
  case D: return (i32)v;
  }
  return (i64)v;
}
/** All of these are made for one type each: the compiler puts it in. */
static inline __attribute__((always_inline)) void one_float(const u8 *r, const struct input *in, void *to, u32 rows, u32 type) {
  // (By its bits: 0 + -0 is 0.)
  const uints v = (uints){0} + to_bits(float_at(r + in->at, type));
  for (u32 k = 0; k < rows; k++) ((uints *)to)[k] = v;
}
static inline __attribute__((always_inline)) void one_whole(const u8 *r, const struct input *in, void *to, u32 rows, u32 type) {
  const uints v = (uints){0} + (u32)whole_at(r + in->at, type);
  for (u32 k = 0; k < rows; k++) ((uints *)to)[k] = v;
}
static inline __attribute__((always_inline)) void one_long(const u8 *r, const struct input *in, void *to, u32 rows, u32 type) {
  const longs v = (longs){0} + whole_at(r + in->at, type);
  for (u32 k = 0; k < rows; k++) ((longs *)to)[k] = v;
}
static inline __attribute__((always_inline)) void many_float(const u8 *r, const struct input *in, void *to, u32 rows, u32 type) {
  for (u32 n = 0; n < rows * 16; n++) ((float *)to)[n] = float_at(r + in->at + n * in->stride, type);
}
static inline __attribute__((always_inline)) void many_whole(const u8 *r, const struct input *in, void *to, u32 rows, u32 type) {
  for (u32 n = 0; n < rows * 16; n++) ((u32 *)to)[n] = (u32)whole_at(r + in->at + n * in->stride, type);
}
static inline __attribute__((always_inline)) void many_long(const u8 *r, const struct input *in, void *to, u32 rows, u32 type) {
  for (u32 n = 0; n < rows * 16; n++) ((i64 *)to)[n] = whole_at(r + in->at + n * in->stride, type);
}
/** Rows and columns, each lane's place looked up. */
static inline __attribute__((always_inline)) void any_float(const u8 *r, const struct input *in, void *to, u32 rows, u32 type) {
  for (u32 n = 0; n < rows * 16; n++) ((float *)to)[n] = float_at(r + in->where[n], type);
}
static inline __attribute__((always_inline)) void any_whole(const u8 *r, const struct input *in, void *to, u32 rows, u32 type) {
  for (u32 n = 0; n < rows * 16; n++) ((u32 *)to)[n] = (u32)whole_at(r + in->where[n], type);
}
static inline __attribute__((always_inline)) void any_long(const u8 *r, const struct input *in, void *to, u32 rows, u32 type) {
  for (u32 n = 0; n < rows * 16; n++) ((i64 *)to)[n] = whole_at(r + in->where[n], type);
}
typedef void load_fn(const u8 *r, const struct input *in, void *to, u32 rows);
/** A function for a type: the name of one above, and the type. */
#define LOAD(HOW, TYPE) \
  static void HOW##_##TYPE(const u8 *r, const struct input *in, void *to, u32 rows) { HOW(r, in, to, rows, TYPE); }
#define LOADS_FLOAT(TYPE) LOAD(one_float, TYPE) LOAD(many_float, TYPE) LOAD(any_float, TYPE)
#define LOADS_WHOLE(TYPE) LOAD(one_whole, TYPE) LOAD(many_whole, TYPE) LOAD(any_whole, TYPE)
#define LOADS_LONG(TYPE) LOAD(one_long, TYPE) LOAD(many_long, TYPE) LOAD(any_long, TYPE)
LOADS_FLOAT(F) LOADS_FLOAT(HF) LOADS_FLOAT(BF)
LOADS_WHOLE(UB) LOADS_WHOLE(B) LOADS_WHOLE(UW) LOADS_WHOLE(W) LOADS_WHOLE(UD)
LOADS_LONG(UB) LOADS_LONG(B) LOADS_LONG(UW) LOADS_LONG(W) LOADS_LONG(UD) LOADS_LONG(D) LOADS_LONG(UQ)

/** 32 bits, with nothing between them, that have to be somewhere else as something's done to them. */
static void next_32(const u8 *r, const struct input *in, void *to, u32 rows) { memcpy(to, r + in->at, rows * 64); }
static void next_uw(const u8 *r, const struct input *in, void *to, u32 rows) {
  for (u32 k = 0; k < rows; k++) ((uints *)to)[k] = __builtin_convertvector(((const shorts *)(r + in->at))[k], uints);
}
static void next_ub(const u8 *r, const struct input *in, void *to, u32 rows) {
  for (u32 k = 0; k < rows; k++) ((uints *)to)[k] = __builtin_convertvector(((const tinies *)(r + in->at))[k], uints);
}
/** Every second word: half of a dword each. */
static void half_uw(const u8 *r, const struct input *in, void *to, u32 rows) {
  for (u32 k = 0; k < rows; k++) ((uints *)to)[k] = ((const uints *)(r + in->at))[k] & 0xffff;
}
static void half_w(const u8 *r, const struct input *in, void *to, u32 rows) {
  for (u32 k = 0; k < rows; k++) ((ints *)to)[k] = (ints)(((const uints *)(r + in->at))[k] << 16) >> 16;
}
static void next_hf(const u8 *r, const struct input *in, void *to, u32 rows) {
#ifdef __F16C__
  for (u32 k = 0; k < 2 * rows; k++)
    _mm256_storeu_ps((float *)to + 8 * k, _mm256_cvtph_ps(_mm_loadu_si128((const __m128i *)(r + in->at) + k)));
#else
  many_float(r, in, to, rows, HF);
#endif
}

// (Halves too small to be normal are nothing for arithmetic, unless cr0 says otherwise: as floats they're below 2^-14.)
static inline void no_small_halves(void *x, u32 rows) {
  for (u32 k = 0; k < rows; k++) {
    uints *const v = (uints *)x + k;
    *v = (uints)where((ints)((*v & 0x7fffffff) < 0x38800000), (ints)(*v & 0x80000000), (ints)*v);
  }
}
static void minus_float(void *x, u32 rows) { for (u32 k = 0; k < rows; k++) ((uints *)x)[k] ^= 0x80000000; }
static void abs_float(void *x, u32 rows) { for (u32 k = 0; k < rows; k++) ((uints *)x)[k] &= 0x7fffffff; }
static void minus_abs_float(void *x, u32 rows) { for (u32 k = 0; k < rows; k++) ((uints *)x)[k] |= 0x80000000; }
static void minus_whole(void *x, u32 rows) { for (u32 k = 0; k < rows; k++) ((uints *)x)[k] = -((uints *)x)[k]; }
static void abs_whole(void *x, u32 rows) {
  for (u32 k = 0; k < rows; k++) {
    const ints v = ((ints *)x)[k];
    ((uints *)x)[k] = (uints)where(v < 0, (ints)(-(uints)v), v);
  }
}
static void minus_abs_whole(void *x, u32 rows) {
  abs_whole(x, rows);
  minus_whole(x, rows);
}
static void not_whole(void *x, u32 rows) { for (u32 k = 0; k < rows; k++) ((uints *)x)[k] = ~((uints *)x)[k]; }
static void minus_long(void *x, u32 rows) { for (u32 k = 0; k < rows; k++) ((ulongs *)x)[k] = -((ulongs *)x)[k]; }
static void not_long(void *x, u32 rows) { for (u32 k = 0; k < rows; k++) ((ulongs *)x)[k] = ~((ulongs *)x)[k]; }

// ------------------------------------------------------------------ kernels

typedef void kernel_fn(void *to, const void *const *from, u32 rows, u32 pick);
/** A function that has EXPR of a, b and c, sixteen T each, for each row. (There's no other way in C to say it once.) */
#define KERNEL(NAME, T, EXPR)                                                        \
  static void NAME(void *to, const void *const *from, u32 rows, u32 pick) {          \
    for (u32 k = 0; k < rows; k++) {                                                 \
      const T a = ((const T *)from[0])[k];                                           \
      ((T *)to)[k] = (T)(EXPR);                                                      \
    }                                                                                \
  }
#define KERNEL2(NAME, T, EXPR)                                                       \
  static void NAME(void *to, const void *const *from, u32 rows, u32 pick) {          \
    for (u32 k = 0; k < rows; k++) {                                                 \
      const T a = ((const T *)from[0])[k], b = ((const T *)from[1])[k];              \
      ((T *)to)[k] = (T)(EXPR);                                                      \
    }                                                                                \
  }
#define KERNEL3(NAME, T, EXPR)                                                                                  \
  static void NAME(void *to, const void *const *from, u32 rows, u32 pick) {                                     \
    for (u32 k = 0; k < rows; k++) {                                                                            \
      const T a = ((const T *)from[0])[k], b = ((const T *)from[1])[k], c = ((const T *)from[2])[k];            \
      ((T *)to)[k] = (T)(EXPR);                                                                                 \
    }                                                                                                           \
  }
/** A comparison, whose result is all ones or none. */
#define COMPARE(NAME, T, EXPR)                                                       \
  static void NAME(void *to, const void *const *from, u32 rows, u32 pick) {          \
    for (u32 k = 0; k < rows; k++) {                                                 \
      const T a = ((const T *)from[0])[k], b = ((const T *)from[1])[k];              \
      ((ints *)to)[k] = (ints)(EXPR);                                                \
    }                                                                                \
  }

KERNEL(copy, uints, a)
KERNEL2(add_f, floats, a + b)
KERNEL2(mul_f, floats, a * b)
KERNEL3(mad_f, floats, __builtin_elementwise_fma(b, c, a))
KERNEL(frc_f, floats, a - __builtin_elementwise_floor(a))
KERNEL(rndd_f, floats, __builtin_elementwise_floor(a))
KERNEL(rndu_f, floats, __builtin_elementwise_ceil(a))
KERNEL(rndz_f, floats, __builtin_elementwise_trunc(a))
KERNEL(rnde_f, floats, __builtin_elementwise_roundeven(a))
KERNEL(inv_f, floats, 1 / a)
KERNEL(sqrt_f, floats, __builtin_elementwise_sqrt(a))
// (The number, if the other's none.)
KERNEL2(min_f, floats, choose((a < b) | (b != b), a, b))
KERNEL2(max_f, floats, choose((a >= b) | (b != b), a, b))
KERNEL2(pick_32, ints, where(spread(k == 0 ? pick : pick >> 16), a, b))

KERNEL2(add_i, uints, a + b)
KERNEL2(mul_i, uints, a * b)
KERNEL3(mad_i, uints, a + b * c)
KERNEL3(add3_i, uints, a + b + c)
KERNEL2(and_i, uints, a & b)
KERNEL2(or_i, uints, a | b)
KERNEL2(xor_i, uints, a ^ b)
KERNEL(not_i, uints, ~a)
KERNEL2(shl_i, uints, a << (b & 31))
KERNEL2(shr_i, uints, a >> (b & 31))
KERNEL2(asr_i, ints, a >> (b & 31))
KERNEL2(min_i, ints, where(a < b, a, b))
KERNEL2(max_i, ints, where(a >= b, a, b))
KERNEL2(min_u, uints, where((ints)(a < b), (ints)a, (ints)b))
KERNEL2(max_u, uints, where((ints)(a >= b), (ints)a, (ints)b))
KERNEL2(bfi1_i, uints, (((uints){0} + 1 << (a & 31)) - 1) << (b & 31))
// The part that's put in is moved to where the mask begins, first: so has NIR its bfi, which it hands to this as it is.
KERNEL3(bfi2_i, uints, (a & b * (a & (0 - a))) | (~a & c))

COMPARE(eq_f, floats, a == b)
COMPARE(ne_f, floats, a != b)
COMPARE(gt_f, floats, a > b)
COMPARE(ge_f, floats, a >= b)
COMPARE(lt_f, floats, a < b)
COMPARE(le_f, floats, a <= b)
COMPARE(un_f, floats, (a != a) | (b != b))
COMPARE(eq_i, ints, a == b)
COMPARE(ne_i, ints, a != b)
COMPARE(gt_i, ints, a > b)
COMPARE(ge_i, ints, a >= b)
COMPARE(lt_i, ints, a < b)
COMPARE(le_i, ints, a <= b)
COMPARE(gt_u, uints, a > b)
COMPARE(ge_u, uints, a >= b)
COMPARE(lt_u, uints, a < b)
COMPARE(le_u, uints, a <= b)

KERNEL(copy_l, ulongs, a)
KERNEL2(add_l, ulongs, a + b)
KERNEL2(mul_l, ulongs, a * b)
KERNEL2(and_l, ulongs, a & b)
KERNEL2(or_l, ulongs, a | b)
KERNEL2(xor_l, ulongs, a ^ b)
KERNEL2(shl_l, ulongs, a << (b & 63))
KERNEL2(shr_l, ulongs, a >> (b & 63))
KERNEL2(asr_l, longs, a >> (b & 63))

static kernel_fn *const COMPARES_F[] = {
    [C_Z] = eq_f, [C_NZ] = ne_f, [C_G] = gt_f, [C_GE] = ge_f, [C_L] = lt_f, [C_LE] = le_f, [C_U] = un_f};
static kernel_fn *const COMPARES_I[] = {
    [C_Z] = eq_i, [C_NZ] = ne_i, [C_G] = gt_i, [C_GE] = ge_i, [C_L] = lt_i, [C_LE] = le_i, [C_U] = NULL};
static kernel_fn *const COMPARES_U[] = {
    [C_Z] = eq_i, [C_NZ] = ne_i, [C_G] = gt_u, [C_GE] = ge_u, [C_L] = lt_u, [C_LE] = le_u, [C_U] = NULL};

/** csel: a or b, as c is to 0. */
static void csel_f(void *to, const void *const *from, u32 rows, u32 cond) {
  const floats none = {0};
  for (u32 k = 0; k < rows; k++) {
    const floats c = ((const floats *)from[2])[k];
    const void *const two[2] = {&c, &none};
    ints m;
    COMPARES_F[cond](&m, two, 1, 0);
    ((ints *)to)[k] = where(m, ((const ints *)from[0])[k], ((const ints *)from[1])[k]);
  }
}
static void csel_i(void *to, const void *const *from, u32 rows, u32 cond) {
  const ints none = {0};
  for (u32 k = 0; k < rows; k++) {
    const ints c = ((const ints *)from[2])[k];
    const void *const two[2] = {&c, &none};
    ints m;
    COMPARES_I[cond](&m, two, 1, 0);
    ((ints *)to)[k] = where(m, ((const ints *)from[0])[k], ((const ints *)from[1])[k]);
  }
}
static void csel_u(void *to, const void *const *from, u32 rows, u32 cond) {
  const ints none = {0};
  for (u32 k = 0; k < rows; k++) {
    const ints c = ((const ints *)from[2])[k];
    const void *const two[2] = {&c, &none};
    ints m;
    COMPARES_U[cond](&m, two, 1, 0);
    ((ints *)to)[k] = where(m, ((const ints *)from[0])[k], ((const ints *)from[1])[k]);
  }
}
/** Any function of three bits. */
static void bfn_i(void *to, const void *const *from, u32 rows, u32 table) {
  for (u32 k = 0; k < rows; k++) {
    const uints a = ((const uints *)from[0])[k], b = ((const uints *)from[1])[k], c = ((const uints *)from[2])[k];
    uints r = {0};
    for (u32 n = 0; n < 8; n++)
      if (table >> n & 1) r |= (n & 1 ? a : ~a) & (n & 2 ? b : ~b) & (n & 4 ? c : ~c);
    ((uints *)to)[k] = r;
  }
}

static void of_signed(void *to, const void *const *from, u32 rows, u32 pick) {
  for (u32 k = 0; k < rows; k++) ((floats *)to)[k] = __builtin_convertvector(((const ints *)from[0])[k], floats);
}
static void of_unsigned(void *to, const void *const *from, u32 rows, u32 pick) {
  // (Two halves, whose sum is right as a double: so it's rounded once, as cr0 has it, and 0 is never -0.)
  for (u32 k = 0; k < rows; k++) {
    const uints v = ((const uints *)from[0])[k];
    const doubles high = __builtin_convertvector((ints)(v >> 16), doubles), low = __builtin_convertvector((ints)(v & 0xffff), doubles);
    ((floats *)to)[k] = __builtin_convertvector(high * 65536 + low, floats);
  }
}
/** To an integer: towards zero, no more than there is; NaN is 0. */
static inline __attribute__((always_inline)) void to_whole(void *to, const void *from, u32 rows, float low, float high) {
  for (u32 k = 0; k < rows; k++) {
    floats a = ((const floats *)from)[k];
    a = choose(a == a, a, (floats){0});
    a = choose(a > low, a, (floats){0} + low);
    a = choose(a < high, a, (floats){0} + high);
    ((ints *)to)[k] = __builtin_convertvector(a, ints);
  }
}
static void to_ub(void *to, const void *const *from, u32 rows, u32 pick) { to_whole(to, from[0], rows, 0, 255); }
static void to_b(void *to, const void *const *from, u32 rows, u32 pick) { to_whole(to, from[0], rows, -128, 127); }
static void to_uw(void *to, const void *const *from, u32 rows, u32 pick) { to_whole(to, from[0], rows, 0, 65535); }
static void to_w(void *to, const void *const *from, u32 rows, u32 pick) { to_whole(to, from[0], rows, -32768, 32767); }
static void to_d(void *to, const void *const *from, u32 rows, u32 pick) {
  // (The largest float below 2^31, and 2^31 itself apart.)
  ints big[2];
  for (u32 k = 0; k < rows; k++) big[k] = ((const floats *)from[0])[k] >= 0x1p31f;
  to_whole(to, from[0], rows, -0x1p31f, 0x1.fffffep30f);
  for (u32 k = 0; k < rows; k++) ((ints *)to)[k] = where(big[k], (ints){0} + INT32_MAX, ((ints *)to)[k]);
}
static void to_ud(void *to, const void *const *from, u32 rows, u32 pick) {
  for (u32 n = 0; n < rows * 16; n++) {
    const float a = ((const float *)from[0])[n];
    ((u32 *)to)[n] = !(a > 0) ? 0 : a >= 0x1p32f ? ONES : (u32)(i64)a;
  }
}
static void math_of(void *to, const void *const *from, u32 rows, u32 function) {
  for (u32 k = 0; k < rows; k++) eu_math16(function, (float *)to + 16 * k, (const float *)from[0] + 16 * k);
}
static void counts(void *to, const void *const *from, u32 rows, u32 op) {
  for (u32 n = 0; n < rows * 16; n++) {
    const u32 a = ((const u32 *)from[0])[n];
    u32 r = 0;
    switch (op) {
    case OP_LZD: r = a == 0 ? 32 : (u32)__builtin_clz(a); break;
    case OP_FBL: r = a == 0 ? ONES : (u32)__builtin_ctz(a); break;
    case OP_CBIT: r = (u32)__builtin_popcount(a); break;
    case OP_BFREV: r = __builtin_bitreverse32(a); break;
    }
    ((u32 *)to)[n] = r;
  }
}
static void bfe_i(void *to, const void *const *from, u32 rows, u32 sign) {
  for (u32 n = 0; n < rows * 16; n++) {
    const u32 many = ((const u32 *)from[0])[n] & 31, at = ((const u32 *)from[1])[n] & 31, v = ((const u32 *)from[2])[n];
    const u32 drop = many + at < 32 ? 32 - many - at : 0, by = many + at < 32 ? 32 - many : at;
    ((u32 *)to)[n] = many == 0 ? 0 : sign ? (u32)((i32)(v << drop) >> by) : v << drop >> by;
  }
}

// ------------------------------------------------------- limits, conditions

static void limit_f(void *x, u32 rows) {
  for (u32 k = 0; k < rows; k++) {
    floats v = ((floats *)x)[k];
    v = choose(v > 0, v, (floats){0});
    ((floats *)x)[k] = choose(v < 1, v, (floats){0} + 1);
  }
}
#define CONDITION(NAME, T, EXPR)                                                          \
  static u32 NAME(const void *x, u32 rows) {                                              \
    u32 bits = 0;                                                                         \
    for (u32 k = 0; k < rows; k++) {                                                      \
      const T a = ((const T *)x)[k];                                                      \
      bits |= gather((ints)(EXPR)) << (16 * k);                                           \
    }                                                                                     \
    return bits;                                                                          \
  }
CONDITION(is_true, ints, a)
CONDITION(is_zero_f, floats, a == 0)
CONDITION(is_other_f, floats, a != 0)
CONDITION(is_more_f, floats, a > 0)
CONDITION(is_least_f, floats, a >= 0)
CONDITION(is_less_f, floats, a < 0)
CONDITION(is_most_f, floats, a <= 0)
CONDITION(is_none_f, floats, a != a)
CONDITION(is_zero, ints, a == 0)
CONDITION(is_other, ints, a != 0)
CONDITION(is_more, ints, a > 0)
CONDITION(is_least, ints, a >= 0)
CONDITION(is_less, ints, a < 0)
CONDITION(is_most, ints, a <= 0)
CONDITION(is_always, ints, a | -1)
CONDITION(is_never, ints, a & 0)
typedef u32 condition_fn(const void *x, u32 rows);
static condition_fn *const HOLDS_F[] = {[C_Z] = is_zero_f, [C_NZ] = is_other_f, [C_G] = is_more_f, [C_GE] = is_least_f,
                                        [C_L] = is_less_f, [C_LE] = is_most_f,  [C_U] = is_none_f};
static condition_fn *const HOLDS_I[] = {[C_Z] = is_zero, [C_NZ] = is_other, [C_G] = is_more, [C_GE] = is_least,
                                        [C_L] = is_less, [C_LE] = is_most,  [C_U] = is_never};
static condition_fn *const HOLDS_U[] = {[C_Z] = is_zero, [C_NZ] = is_other, [C_G] = is_other, [C_GE] = is_always,
                                        [C_L] = is_never, [C_LE] = is_zero, [C_U] = is_never};

// ------------------------------------------------------------------- stores

typedef void store_fn(u8 *r, const struct step *s, const void *from, u32 mask);
static void store_next_32(u8 *r, const struct step *s, const void *from, u32 mask) {
  // (Lanes there aren't have no bit in the mask, and are written as they are.)
  for (u32 k = 0; k < s->rows; k++) {
    ints *const to = (ints *)(r + s->to) + k;
    *to = where(spread(k == 0 ? mask : mask >> 16), ((const ints *)from)[k], *to);
  }
}
static void store_one_32(u8 *r, const struct step *s, const void *from, u32 mask) {
  if (mask & 1) memcpy(r + s->to, from, 4);
}
static inline __attribute__((always_inline)) void store_each(u8 *r, const struct step *s, const void *from, u32 mask, u32 size, u32 wide) {
  for (u32 m = mask; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    memcpy(r + s->to + n * s->to_stride, (const u8 *)from + n * wide, size);
  }
}
static void store_1(u8 *r, const struct step *s, const void *from, u32 mask) { store_each(r, s, from, mask, 1, 4); }
static void store_2(u8 *r, const struct step *s, const void *from, u32 mask) { store_each(r, s, from, mask, 2, 4); }
static void store_4(u8 *r, const struct step *s, const void *from, u32 mask) { store_each(r, s, from, mask, 4, 4); }
static void store_l1(u8 *r, const struct step *s, const void *from, u32 mask) { store_each(r, s, from, mask, 1, 8); }
static void store_l2(u8 *r, const struct step *s, const void *from, u32 mask) { store_each(r, s, from, mask, 2, 8); }
static void store_l4(u8 *r, const struct step *s, const void *from, u32 mask) { store_each(r, s, from, mask, 4, 8); }
static void store_l8(u8 *r, const struct step *s, const void *from, u32 mask) { store_each(r, s, from, mask, 8, 8); }
static void store_nowhere(u8 *r, const struct step *s, const void *from, u32 mask) {}
static void store_narrow(u8 *r, const struct step *s, const void *from, u32 mask) {
  u32 cr0;
  memcpy(&cr0, r + ARF0 + CONTROL, 4);
  const u32 round = cr0 >> CR_ROUND & 3;
  u16 h[32];
  if (s->i.dst.type == BF)
    for (u32 n = 0; n < s->i.lanes; n++) h[n] = (u16)to_brain(((const float *)from)[n], round);
  else {
#ifdef __F16C__
    for (u32 k = 0; k < 2u * s->rows; k++)
      _mm_storeu_si128((__m128i *)h + k, _mm256_cvtps_ph(_mm256_loadu_ps((const float *)from + 8 * k), _MM_FROUND_CUR_DIRECTION));
    // (Which leaves NaNs' upper bits, as to_half() does.)
#else
    for (u32 n = 0; n < s->i.lanes; n++) {
      const u32 bits = ((const u32 *)from)[n];
      h[n] = (u16)to_half(!(cr0 & CR_KEEP_F) && (bits & 0x7f800000) == 0 ? from_bits(bits & 0x80000000) : from_bits(bits), round);
    }
#endif
    if (s->i.op != OP_MOV && !(cr0 & CR_KEEP_HF))
      for (u32 n = 0; n < 32; n++) h[n] = (h[n] & 0x7c00) == 0 ? h[n] & 0x8000 : h[n];
  }
  for (u32 m = mask; m != 0; m &= m - 1) {
    const u32 n = (u32)__builtin_ctz(m);
    memcpy(r + s->to + n * s->to_stride, &h[n], 2);
  }
}

// ---------------------------------------------------------------- doing one

static inline const void *source(const u8 *r, const struct input *in, void *room, u32 rows) {
  if (in->all != NULL) return in->all;
  if (in->load == NULL) return r + in->at;
  in->load(r, in, room, rows);
  if (in->halves) {
    u32 cr0;
    memcpy(&cr0, r + ARF0 + CONTROL, 4);
    if (!(cr0 & CR_KEEP_HF)) no_small_halves(room, rows);
  }
  if (in->change != NULL) in->change(room, rows);
  return room;
}
/** What kernels are told besides, if it's the same each time. */
static u32 told(const struct inst *i) {
  switch (i->op) {
  case OP_SEL: return 0;
  case OP_CSEL: return i->cond;
  case OP_BFN:
  case OP_MATH: return i->function;
  case OP_BFE: return type_signed(i->src[2].type);
  }
  return i->op;
}
/** And of sel its predicate. */
static inline u32 picked(const struct thread *t, const struct step *s) {
  if (!s->picks) return s->pick;
  u32 flags;
  memcpy(&flags, t->arf + FLAGS + (s->i.flag >> 1) * 4, 4);
  flags = flags >> ((s->i.flag & 1) * 16) >> s->i.first;
  return s->i.inverse ? ~flags : flags;
}
static void run_any(struct thread *t, const struct step *s, u32 mask) {
  u8 *const r = registers(t);
  _Alignas(64) u8 room[3][256];
  _Alignas(64) u8 out[256];
  const void *from[3];
  for (u32 k = 0; k < s->i.sources; k++) from[k] = source(r, &s->src[k], room[k], s->rows);
  const u32 pick = picked(t, s);
  if (s->direct && mask == s->all) {
    s->kernel(r + s->to, from, s->rows, pick);
    return;
  }
  s->kernel(out, from, s->rows, pick);
  if (s->limit != NULL) s->limit(out, s->rows);
  const u32 shift = (s->i.flag & 1) * 16 + s->i.first;
  if (s->condition != NULL && shift < 32) {
    const u32 holds = s->condition(out, s->rows) & mask;
    u32 flags;
    memcpy(&flags, t->arf + FLAGS + (s->i.flag >> 1) * 4, 4);
    flags = (flags & ~(mask << shift)) | holds << shift;
    memcpy(t->arf + FLAGS + (s->i.flag >> 1) * 4, &flags, 4);
  }
  s->store(r, s, out, mask);
}

/** A source that's a number for all lanes needs no call for that. */
static inline const void *near(const u8 *r, const struct input *in, void *room, u32 rows) {
  if (in->all != NULL) return in->all;
  if (in->load == NULL) return r + in->at;
  if (!in->one) return source(r, in, room, rows);
  u32 v;
  memcpy(&v, r + in->at, 4);
  const uints all = (uints){0} + v;
  ((uints *)room)[0] = all;
  if (rows > 1) ((uints *)room)[1] = all;
  return room;
}
/** What most of them are: for all lanes, of a register or two, one lane after the other, with nothing to be done to it any more. */
static void run_plain(struct thread *t, const struct step *s, u32 mask) {
  if (mask != s->all) {
    run_any(t, s, mask);
    return;
  }
  u8 *const r = registers(t);
  _Alignas(64) u8 room[3][128];
  const void *from[3];
  const u32 rows = s->rows, sources = s->i.sources;
  from[0] = near(r, &s->src[0], room[0], rows);
  if (sources > 1) from[1] = near(r, &s->src[1], room[1], rows);
  if (sources > 2) from[2] = near(r, &s->src[2], room[2], rows);
  s->kernel(r + s->to, from, rows, picked(t, s));
}

/**
 * 32 bits by 32, which takes two instructions. The first multiplies by the lower half of the second factor: all 48 bits of that go to the
 * accumulator, whose upper halves are ACC_HIGH's. The other puts the upper half's product to it, and gives the lower or the upper 32 bits.
 */
static void run_wide(struct thread *t, const struct step *s, u32 mask) {
  const struct inst *const i = &s->i;
  u8 *const r = registers(t);
  _Alignas(64) u8 room[2][128];
  _Alignas(64) uints low[2], up[2];
  const uints *const a = source(r, &s->src[0], room[0], s->rows), *const b = source(r, &s->src[1], room[1], s->rows);
  const bool first = i->op == OP_MUL, sign_a = type_signed(i->src[0].type), sign_b = type_signed(i->src[1].type);
  const bool half = first && type_size(i->src[1].type) == 4 && i->src[1].file != IMM;
  uints *const sum = (uints *)(r + ARF0 + ACC + s->pick), *const sum_up = (uints *)(r + ARF0 + ACC_HIGH + s->pick);
  for (u32 k = 0; k < s->rows; k++) {
    const uints y = half ? b[k] & 0xffff : first ? b[k] : sign_b ? (uints)((ints)b[k] >> 16) : b[k] >> 16;
    const ulongs p = sign_a ? (ulongs)__builtin_convertvector((ints)a[k], longs) : __builtin_convertvector(a[k], ulongs);
    const ulongs q = sign_b && !half ? (ulongs)__builtin_convertvector((ints)y, longs) : __builtin_convertvector(y, ulongs);
    ulongs all = p * q;
    if (!first) all = (all << 16) + (__builtin_convertvector(sum[k], ulongs) | __builtin_convertvector(sum_up[k], ulongs) << 32);
    low[k] = __builtin_convertvector(all, uints);
    up[k] = __builtin_convertvector(all >> 32, uints);
    const ints m = spread(k == 0 ? mask : mask >> 16);
    sum[k] = (uints)where(m, (ints)low[k], (ints)sum[k]);
    sum_up[k] = (uints)where(m, (ints)up[k], (ints)sum_up[k]);
  }
  if (!first) s->store(r, s, i->op == OP_MACH ? up : low, mask);
}

// ------------------------------------------------------------- choosing them

/** Where each lane is, if all of them are there; and whether they're equally far from each other. */
static bool places(const struct operand *o, u32 lanes, u32 grfs, u16 *at, bool *even) {
  i32 end;
  const i32 first = eu_place(o, grfs, &end), size = (i32)type_size(o->type);
  if (first < 0 || o->vstride == VXH || o->width == 0) return false;
  *even = true;
  for (u32 n = 0; n < lanes; n++) {
    const i32 p = first + (i32)(n / o->width * o->vstride + n % o->width * o->hstride) * size;
    if (p + size > end) return false;
    at[n] = (u16)p;
    if (n > 1 && at[n] - at[n - 1] != at[1] - at[0]) *even = false;
  }
  // (Rows are of sixteen, whoever runs: what's read for the rest is anything there is.)
  for (u32 n = lanes; n < 32; n++) at[n] = at[0];
  return true;
}
struct loads {
  load_fn *one, *many, *any;
};
static struct loads loads_of(enum sort sort, u32 type) {
  if (sort == FLOATING) switch (type) {
    case F: return (struct loads){one_float_F, many_float_F, any_float_F};
    case HF: return (struct loads){one_float_HF, many_float_HF, any_float_HF};
    case BF: return (struct loads){one_float_BF, many_float_BF, any_float_BF};
    default: return (struct loads){0};
    }
  if (sort == WHOLE) switch (type) {
    case UB: return (struct loads){one_whole_UB, many_whole_UB, any_whole_UB};
    case B: return (struct loads){one_whole_B, many_whole_B, any_whole_B};
    case UW: return (struct loads){one_whole_UW, many_whole_UW, any_whole_UW};
    case W: return (struct loads){one_whole_W, many_whole_W, any_whole_W};
    case UD:
    case D: return (struct loads){one_whole_UD, many_whole_UD, any_whole_UD};
    default: return (struct loads){0};
    }
  switch (type) {
  case UB: return (struct loads){one_long_UB, many_long_UB, any_long_UB};
  case B: return (struct loads){one_long_B, many_long_B, any_long_B};
  case UW: return (struct loads){one_long_UW, many_long_UW, any_long_UW};
  case W: return (struct loads){one_long_W, many_long_W, any_long_W};
  case UD: return (struct loads){one_long_UD, many_long_UD, any_long_UD};
  case D: return (struct loads){one_long_D, many_long_D, any_long_D};
  case UQ:
  case Q: return (struct loads){one_long_UQ, many_long_UQ, any_long_UQ};
  default: return (struct loads){0};
  }
}
/** An immediate, 32 times. */
static const void *immediates(const struct operand *o, enum sort sort) {
  u8 *const all = eu_keep(256);
  for (u32 n = 0; n < 32; n++) {
    i64 whole = 0;
    u32 bits = 0;
    switch (o->type) {
    case UV: whole = (i64)(o->imm >> 4 * (n & 7) & 15); break;
    case V: whole = (i32)((u32)(o->imm >> 4 * (n & 7)) << 28) >> 28; break;
    case VF: {
      const u32 x = (u32)(o->imm >> 8 * (n & 3)) & 255;
      bits = (x & 128) << 24 | ((x & 127) == 0 ? 0 : ((x >> 4 & 7) + 124) << 23 | (x & 15) << 19);
      break;
    }
    case F:
    case HF:
    case BF: {
      const float f = float_at((const u8 *)&o->imm, o->type);
      bits = to_bits(f);
      break;
    }
    default: whole = whole_at((const u8 *)&o->imm, o->type);
    }
    if (sort == LONG) memcpy(all + 8 * n, &whole, 8);
    else {
      if (sort == WHOLE) bits = (u32)whole;
      memcpy(all + 4 * n, &bits, 4);
    }
  }
  return all;
}
static bool prepare_source(struct step *s, u32 k, enum sort sort, u32 grfs) {
  const struct operand *const o = &s->i.src[k];
  struct input *const in = &s->src[k];
  *in = (struct input){0};
  if (o->indirect || o->type == BAD_TYPE) return false;
  in->halves = o->type == HF && s->i.op != OP_MOV && s->i.op != OP_SEL && s->i.op != OP_CSEL;
  if (o->file == IMM) {
    if (in->halves && (o->imm & 0x7c00) == 0) return false;
    in->all = immediates(o, sort);
    return true;
  }
  // (Of what has no sign the absolute value is itself.)
  const bool abs = o->abs && (type_float(o->type) || type_signed(o->type));
  // (A minus is made in as many bits as the source has: here it would have more.)
  if (sort != FLOATING && (o->negate || abs) && type_signed(o->type) && type_size(o->type) < (sort == LONG ? 8u : 4u) && s->i.op != OP_AND &&
      s->i.op != OP_OR && s->i.op != OP_XOR && s->i.op != OP_NOT)
    return false;
  if (sort != FLOATING && (o->negate || abs) && o->file == ARF) return false;
  if (sort == FLOATING) in->change = !abs ? o->negate ? minus_float : NULL : o->negate ? minus_abs_float : abs_float;
  else if (s->i.op == OP_AND || s->i.op == OP_OR || s->i.op == OP_XOR || s->i.op == OP_NOT) {
    // A minus turns the bits around of what's there, before it's made any longer.
    if (o->negate && type_size(o->type) < type_size(s->i.dst.type)) return false;
    in->change = !o->negate ? NULL : sort == WHOLE ? not_whole : not_long;
  } else if (sort == LONG) {
    if (abs) return false;
    in->change = o->negate ? minus_long : NULL;
  } else in->change = !abs ? o->negate ? minus_whole : NULL : o->negate ? minus_abs_whole : abs_whole;
  u16 at[32];
  bool even;
  if (!places(o, s->i.lanes, grfs, at, &even) || at[0] % type_size(o->type) != 0) return false;
  const struct loads l = loads_of(sort, o->type);
  if (l.one == NULL) return false;
  in->at = at[0];
  const u32 size = type_size(o->type);
  in->stride = s->i.lanes == 1 || at[1] < at[0] ? 0 : at[1] - at[0];
  if (!even) {
    u16 *const all = eu_keep(sizeof at);
    memcpy(all, at, sizeof at);
    in->where = all;
    in->load = l.any;
  } else if (in->stride == 0) {
    in->load = l.one;
    in->one = size == 4 && sort != LONG && in->change == NULL;
  }
  else if (in->stride == size && size == 4 && sort != LONG) in->load = in->change == NULL ? NULL : next_32;
  else if (in->stride == 2 && o->type == HF) in->load = next_hf;
  else if (in->stride == 2 && o->type == UW && sort == WHOLE) in->load = next_uw;
  else if (in->stride == 1 && o->type == UB && sort == WHOLE) in->load = next_ub;
  else if (in->stride == 4 && o->type == UW && sort == WHOLE) in->load = half_uw;
  else if (in->stride == 4 && o->type == W && sort == WHOLE) in->load = half_w;
  else in->load = l.many;
  return true;
}
static bool overlap(const struct step *s) {
  const u32 to = s->to, end = to + s->rows * 64u;
  for (u32 k = 0; k < s->i.sources; k++) {
    const struct input *const in = &s->src[k];
    if (in->all != NULL || in->load != NULL || in->at == to) continue;
    if (in->at < end && to < in->at + s->rows * 64u) return true;
  }
  return false;
}
/** The kernel of integers; NULL: there's none. */
static kernel_fn *whole_kernel(const struct inst *i) {
  bool sign = true, none = true, changed = false;
  for (u32 k = 0; k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    const bool narrow = type_size(o->type) < 4 || o->type == UV || o->type == V;
    if (!narrow && !type_signed(o->type)) sign = false;
    if (!narrow && type_signed(o->type)) none = false;
    // (A minus makes of 32 bits without a sign what has no room in them.)
    if ((o->negate || o->abs) && !narrow && !type_signed(o->type)) changed = true;
    if ((o->negate || o->abs) && narrow && !type_signed(o->type)) none = false;
    if (narrow && (type_signed(o->type) || o->type == V)) none = false;
  }
  switch (i->op) {
  case OP_MOV: return copy;
  case OP_ADD: return add_i;
  case OP_MUL:
    // (32 by 32 bits isn't what it does.)
    return type_size(i->src[0].type) == 4 && type_size(i->src[1].type) == 4 && i->src[1].file != IMM ? NULL : mul_i;
  case OP_MAD: return mad_i;
  case OP_ADD3: return add3_i;
  case OP_AND: return and_i;
  case OP_OR: return or_i;
  case OP_XOR: return xor_i;
  case OP_NOT: return not_i;
  case OP_SHL: return shl_i;
  case OP_SHR: return changed || (type_size(i->src[0].type) < 4 && (type_signed(i->src[0].type) || i->src[0].negate)) ? NULL : shr_i;
  case OP_ASR: return changed || i->src[0].type == UV ? NULL : type_signed(i->src[0].type) || type_size(i->src[0].type) < 4 ? asr_i : shr_i;
  case OP_CMP: return changed ? NULL : sign ? COMPARES_I[i->cond] : none ? COMPARES_U[i->cond] : NULL;
  case OP_SEL:
    if (i->cond == C_NONE) return pick_32;
    if (changed) return NULL;
    if (i->cond == C_L) return sign ? min_i : none ? min_u : NULL;
    return i->cond != C_GE ? NULL : sign ? max_i : none ? max_u : NULL;
  case OP_CSEL:
    if (changed || i->cond > C_LE) return NULL;
    return type_size(i->src[2].type) < 4 || type_signed(i->src[2].type) ? csel_i : csel_u;
  case OP_BFN: return bfn_i;
  case OP_BFI1: return bfi1_i;
  case OP_BFI2: return bfi2_i;
  case OP_BFE: return changed || type_size(i->src[2].type) < 4 ? NULL : bfe_i;
  case OP_LZD:
  case OP_FBL:
  case OP_CBIT:
  case OP_BFREV: return changed || type_size(i->src[0].type) < 4 || i->src[0].file == IMM ? NULL : counts;
  }
  return NULL;
}
static kernel_fn *long_kernel(const struct inst *i) {
  switch (i->op) {
  case OP_MOV: return copy_l;
  case OP_ADD: return add_l;
  case OP_MUL: return type_size(i->src[0].type) == 4 && type_size(i->src[1].type) >= 4 ? NULL : mul_l;
  case OP_AND: return and_l;
  case OP_OR: return or_l;
  case OP_XOR: return xor_l;
  case OP_SHL: return shl_l;
  case OP_SHR: return type_signed(i->src[0].type) || i->src[0].negate ? NULL : shr_l;
  case OP_ASR: return type_signed(i->src[0].type) ? asr_l : NULL;
  }
  return NULL;
}
static kernel_fn *float_kernel(const struct inst *i) {
  switch (i->op) {
  case OP_MOV: return copy;
  case OP_ADD: return add_f;
  case OP_MUL: return mul_f;
  case OP_MAD: return mad_f;
  case OP_FRC: return frc_f;
  case OP_RNDD: return rndd_f;
  case OP_RNDU: return rndu_f;
  case OP_RNDZ: return rndz_f;
  case OP_RNDE: return rnde_f;
  case OP_SEL: return i->cond == C_NONE ? pick_32 : i->cond == C_L ? min_f : i->cond == C_GE ? max_f : NULL;
  case OP_CSEL: return i->cond > C_LE && i->cond != C_U ? NULL : csel_f;
  case OP_CMP: return i->cond > C_U ? NULL : COMPARES_F[i->cond];
  case OP_MATH:
    switch (i->function) {
    case M_INV: return inv_f;
    case M_SQRT: return sqrt_f;
    case M_LOG:
    case M_EXP:
    case M_RSQ:
    case M_SIN:
    case M_COS: return math_of;
    }
  }
  return NULL;
}

static bool prepare_wide(struct step *s, u32 grfs) {
  const struct inst *const i = &s->i;
  const struct operand *const d = &i->dst;
  const bool first = i->op == OP_MUL, null = d->file == ARF && d->nr >> 4 == A_NULL;
  if (d->indirect || (d->type != D && d->type != UD) || i->saturate || i->cond != C_NONE) return false;
  for (u32 k = 0; k < 2; k++) {
    const u32 type = i->src[k].type, size = type_size(type);
    // (What a lane puts to the accumulator the next one would read there.)
    if (!first && i->src[k].file == ARF) return false;
    if (type_float(type) || i->src[k].negate || i->src[k].abs || size == 8 || (size != 4 && (k == 0 || !first || size != 2))) return false;
  }
  s->rows = i->lanes > 16 ? 2 : 1;
  i32 end;
  const i32 at = null ? 0 : eu_place(d, grfs, &end);
  if (at < 0) return false;
  // Rows are of sixteen lanes, and only the first two accumulators have upper halves.
  s->pick = first ? (u32)(at - ARF0 - ACC) : i->first % 16 * 4;
  if (first && (null || d->file != ARF || d->nr >> 4 != A_ACC || (i->lanes > 1 && d->hstride != 1))) return false;
  if (s->pick % 4 != 0 || s->pick + s->rows * 64u > 128) return false;
  if (!first) {
    s->to_stride = (u16)(d->hstride * 4);
    if (null) s->store = store_nowhere;
    else {
      if (d->file != GRF || at + (i->lanes - 1) * s->to_stride + 4 > end || at % 4 != 0) return false;
      s->store = i->lanes == 1 ? store_one_32 : s->to_stride == 4 && i->lanes >= 8 && at + 64 * s->rows <= end ? store_next_32 : store_4;
    }
    s->to = (u16)at;
  }
  if (!prepare_source(s, 0, WHOLE, grfs) || !prepare_source(s, 1, WHOLE, grfs)) return false;
  s->run = run_wide;
  s->kernel = NULL;
  s->wide = true;
  return true;
}

bool THIS_FAST(struct step *s, u32 grfs) {
  struct inst *const i = &s->i;
  const u32 op = i->op, type = i->dst.type;
  s->wide = false;
  if (op == OP_MACL || op == OP_MACH || (op == OP_MUL && i->dst.file == ARF && i->dst.nr >> 4 == A_ACC && !type_float(type))) return prepare_wide(s, grfs);
  if (i->form != FORM_ONE && i->form != FORM_TWO && i->form != FORM_THREE) return false;
  if (op == OP_SYNC || op == OP_MOVI || op == OP_SMOV || op == OP_MADM || op == OP_CMPN) return false;
  if ((op == OP_CSEL || op == OP_CMP) && i->cond == C_NONE) return false;
  if (i->dst.indirect || type == DF || type == BAD_TYPE) return false;
  // (Of two of math's sources the second is nothing for these.)
  const u32 sources = op == OP_MATH ? 1 : i->sources;
  u32 floating = 0, widest = 0, brains = 0;
  for (u32 k = 0; k < sources; k++) {
    const u32 from = i->src[k].type;
    if (from == DF || from == BAD_TYPE) return false;
    floating += type_float(from);
    brains += from == BF;
    if (type_size(from) > widest) widest = type_size(from);
  }
  if (floating != 0 && floating != sources) return false;
  const u32 size = type_size(type);
  const bool null = i->dst.file == ARF && i->dst.nr >> 4 == A_NULL;
  const bool compares = op == OP_CMP;
  const bool conditional = i->cond != C_NONE && op != OP_SEL && op != OP_CSEL;
  enum sort sort = floating != 0 ? FLOATING : widest == 8 || size == 8 ? LONG : WHOLE;
  // Accumulators have more of integers than eu_fast.c gives them.
  if (!null && !type_float(type) && i->dst.file == ARF && i->dst.nr >> 4 != A_FLAG && i->dst.nr >> 4 != A_ADDRESS) return false;

  s->limit = NULL;
  s->condition = NULL;
  s->rows = i->lanes > 16 ? 2 : 1;
  kernel_fn *kernel = sort == FLOATING ? float_kernel(i) : sort == LONG ? long_kernel(i) : whole_kernel(i);
  if (compares) {
    if (sort == LONG || kernel == NULL) return false;
    s->condition = is_true;
  } else if (sort == FLOATING && !type_float(type)) {
    if (op != OP_MOV || conditional) return false;
    kernel = type == UB ? to_ub : type == B ? to_b : type == UW ? to_uw : type == W ? to_w : type == UD ? to_ud : type == D ? to_d : NULL;
  } else if (sort != FLOATING && type_float(type)) {
    const struct operand *const o = &i->src[0];
    if (op != OP_MOV || sort == LONG || conditional || type == BF) return false;
    if (o->type == UD && (o->negate || o->abs)) return false;
    if (o->type == D && (o->negate || o->abs)) return false;
    kernel = o->type == UD ? of_unsigned : of_signed;
    if (i->saturate) s->limit = limit_f;
  } else if (sort == FLOATING) {
    // Bits that are only moved stay as they are, NaNs too: floats go through unchanged, halves don't always.
    if ((type == HF || type == BF) && (op == OP_SEL || op == OP_CSEL || (op == OP_MOV && i->src[0].type == type))) return false;
    if (brains != 0 && (op == OP_SEL || op == OP_CSEL)) return false;
    if (i->saturate) s->limit = limit_f;
    if (conditional) {
      if (type != F || i->cond > C_U) return false;
      s->condition = HOLDS_F[i->cond];
    }
  } else {
    // What's more than 32 bits have, or 64, is asked for only by these.
    if (i->saturate && !(op == OP_MOV && widest < size)) return false;
    if (i->saturate && !type_signed(type)) return false;
    if (conditional) {
      const bool plain = op == OP_AND || op == OP_OR || op == OP_XOR || op == OP_NOT || op == OP_BFN || op == OP_MOV;
      if (!plain || size != 4 || sort == LONG) return false;
      if (op == OP_MOV && (i->src[0].type != type || i->src[0].negate || i->src[0].abs)) return false;
      if ((op == OP_NOT || i->src[0].negate || (sources > 1 && i->src[1].negate)) && i->cond != C_Z && i->cond != C_NZ) return false;
      if (op != OP_MOV && i->cond != C_Z && i->cond != C_NZ) return false;
      s->condition = (type_signed(type) ? HOLDS_I : HOLDS_U)[i->cond];
    }
    // Shifts take what counts for them of 64 bits, if either has them.
    if (sort == LONG && (op == OP_SHL || op == OP_SHR || op == OP_ASR) && size != 8 && type_size(i->src[0].type) != 8) return false;
    if (op == OP_SHR && sort == LONG && type_size(i->src[0].type) != 8 && type_signed(i->src[0].type)) return false;
  }
  if (conditional && s->condition == NULL) return false;
  if (kernel == NULL) return false;
  s->kernel = kernel;
  for (u32 k = 0; k < sources; k++)
    if (!prepare_source(s, k, sort, grfs)) return false;
  if (op == OP_MATH) {
    static const u8 NOTHING[256];
    s->src[1] = (struct input){.all = NOTHING};
  }

  // Where it goes.
  s->to = 0;
  s->to_stride = (u16)(i->dst.hstride * size);
  if (null) {
    s->store = store_nowhere;
    s->direct = false;
  } else {
    i32 end;
    const i32 at = eu_place(&i->dst, grfs, &end);
    if (at < 0 || at + (i->lanes - 1) * s->to_stride + (i32)size > end || at % (i32)size != 0) return false;
    s->to = (u16)at;
    const bool next = s->to_stride == 4 && size == 4;
    if (type == HF || type == BF) s->store = store_narrow;
    else if (sort == LONG) s->store = size == 1 ? store_l1 : size == 2 ? store_l2 : size == 4 ? store_l4 : store_l8;
    else if (compares && size == 8) return false;
    else s->store = size == 1 ? store_1 : size == 2 ? store_2 : i->lanes == 1 ? store_one_32 : next && i->lanes >= 8 && at + 64 * s->rows <= end ? store_next_32 : store_4;
    s->direct = next && (i->lanes == 16 || i->lanes == 32) && type != HF && type != BF && sort != LONG && s->limit == NULL &&
                s->condition == NULL && !overlap(s);
  }
  s->picks = op == OP_SEL && i->cond == C_NONE;
  s->pick = told(i);
  s->run = s->direct ? run_plain : run_any;
  return true;
}

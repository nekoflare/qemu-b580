// Arithmetic, one lane after the other: every instruction with every type,
// region and modifier. What's usual is done by eu_fast.c, sixteen lanes at
// once, and has to come to the same: tests/eu.c tries both.
//
// What's done is the PRM's (volume "Execution Unit", which Mesa's comments
// quote), and where that's vague what Mesa's authors measured:
//  - a float becomes an integer towards zero, and the nearest there is; NaN 0
//  - a condition goes by the result as it's written, after saturation and
//    conversion (brw_opt_cmod_propagation.cpp: "testing it on actual GPUs");
//    an integer's sign is that of the whole sum, not of what's left of it
//  - integers are written to accumulators with 64 bits
#include "eu.h"
#include "eu_float.h"
#include <math.h>
#include <string.h>
#ifdef __SSE2__
#include <immintrin.h>
#endif

#pragma STDC FP_CONTRACT OFF

typedef __int128 wide;

// ----------------------------------------------------------- floats' manners

u32 eu_enter(u32 cr0, bool doubles) {
#ifdef __SSE2__
  // Rounding: nearest, up, down, to zero; the CPU's order is another.
  static const u32 ROUND[4] = {0, 0x4000, 0x2000, 0x6000};
  const u32 was = _mm_getcsr();
  u32 now = 0x1f80 | ROUND[cr0 >> CR_ROUND & 3];
  if (!(cr0 & (doubles ? CR_KEEP_DF : CR_KEEP_F))) now |= 0x8040;
  _mm_setcsr(now);
  return was;
#else
  return 0;
#endif
}
void eu_leave(u32 was) {
#ifdef __SSE2__
  _mm_setcsr(was & ~63u);
#endif
}

// ------------------------------------------------------------------ numbers

struct number {
  enum { INTEGER, SINGLE, DOUBLE } is;
  wide i;
  float f;
  double d;
  /** As it was, but for modifiers: a move of the same type changes nothing. */
  u64 raw;
};

i32 eu_place(const struct operand *o, u32 grfs, i32 *end) {
  if (o->file == GRF) {
    *end = (i32)grfs * GRF_BYTES;
    return o->nr * GRF_BYTES + o->sub;
  }
  const u32 n = o->nr & 15;
  static const struct {
    int16_t at, each, many;
  } KINDS[16] = {
      [A_ADDRESS] = {ADDRESS, 32, 1}, [A_ACC] = {ACC, 64, 16},     [A_FLAG] = {FLAGS, 4, 4}, [A_MASK] = {MASK, 16, 1}, [A_STACK] = {STACK, 16, 1},
      [A_STATE] = {STATE, 16, 1},     [A_CONTROL] = {CONTROL, 16, 1}, [A_NOTIFY] = {NOTIFY, 16, 1},
      [A_IP] = {IP, 16, 1},           [A_TDR] = {TDR, 16, 1},      [A_TIME] = {TIME, 32, 1},
  };
  const u32 kind = o->nr >> 4;
  if (o->file != ARF || KINDS[kind].many == 0 || n >= (u32)KINDS[kind].many) return -1;
  *end = ARF0 + KINDS[kind].at + KINDS[kind].each * KINDS[kind].many;
  // (32 bits of f3.1, which jay reads for the lower 16 of them: eu_wonders().)
  if (kind == A_FLAG) *end += 2;
  return ARF0 + KINDS[kind].at + (i32)n * KINDS[kind].each + o->sub;
}
i32 eu_lane(const struct thread *t, const struct inst *i, const struct operand *o, bool source, u32 lane) {
  const i32 size = (i32)type_size(o->type);
  const u32 width = o->width == 0 ? 1 : o->width, row = source ? lane / width : 0, column = source ? lane % width : lane;
  i32 end, at;
  if (o->indirect) {
    const u32 which = (o->sub + (source && (o->vstride == VXH || i->op == OP_MOVI) ? row : 0)) & 15;
    u16 a;
    memcpy(&a, t->arf + ADDRESS + 2 * which, 2);
    end = (i32)(t->grfs == 0 ? 128 : t->grfs) * GRF_BYTES;
    at = a + o->add;
    // (movi's lanes are all of the register that the first of them says.)
    if (i->op == OP_MOVI) {
      memcpy(&a, t->arf + ADDRESS + 2 * o->sub, 2);
      at = ((a + o->add) & ~63) | (at & 63);
    }
  } else at = eu_place(o, t->grfs == 0 ? 128 : t->grfs, &end);
  if (at < 0) return -1;
  if (source && o->vstride != VXH && !(i->op == OP_MOVI && o->indirect)) at += (i32)row * o->vstride * size;
  at += (i32)column * o->hstride * size;
  return at < 0 || at + size > end ? -1 : at;
}
u32 eu_bytes(const struct thread *t, const struct inst *i, const struct operand *o, bool source, u32 mask, u16 *at) {
  u32 n = 0;
  if (o->file == IMM || (o->file == ARF && o->nr >> 4 == A_NULL && !o->indirect)) return 0;
  const u32 size = type_size(o->type), lanes = source && o->vstride == 0 && o->hstride == 0 ? 1 : i->lanes;
  for (u32 lane = 0; lane < lanes; lane++) {
    if (lanes > 1 && !(mask >> lane & 1)) continue;
    const i32 p = eu_lane(t, i, o, source, lane);
    for (u32 b = 0; p >= 0 && b < size; b++) at[n++] = (u16)((u32)p + b);
  }
  return n;
}
static u64 raw_bits(const u8 *from, u32 size) {
  u64 v = 0;
  memcpy(&v, from, size);
  return v;
}
/** An immediate's, for a lane. */
static u64 immediate(const struct operand *o, u32 lane, u32 *type) {
  switch (o->type) {
  case UV: *type = UW; return o->imm >> 4 * (lane & 7) & 15;
  case V: *type = W; return (u16)((i32)(o->imm >> 4 * (lane & 7) << 28) >> 28);
  case VF: {
    // A sign, three bits of exponent, four more: PRM, "Restricted Float".
    const u32 x = (u32)(o->imm >> 8 * (lane & 3)) & 255;
    *type = F;
    return (x & 128) << 24 | ((x & 127) == 0 ? 0 : ((x >> 4 & 7) + 124) << 23 | (x & 15) << 19);
  }
  }
  *type = o->type;
  return type_size(o->type) == 8 ? o->imm : o->imm & ((1ull << 8 * type_size(o->type)) - 1);
}
static wide integer(u64 raw, u32 type) {
  switch (type) {
  case UB: return (u8)raw;
  case UW: return (u16)raw;
  case UD: return (u32)raw;
  case UQ: return raw;
  case B: return (int8_t)raw;
  case W: return (int16_t)raw;
  case D: return (i32)raw;
  default: return (i64)raw;
  }
}
static bool small_half(u64 raw) { return (raw & 0x7c00) == 0; }

static bool logic(u32 op) { return op == OP_AND || op == OP_OR || op == OP_XOR || op == OP_NOT; }
/** Those that take bits as they are. */
static bool copies(u32 op) { return op == OP_MOV || op == OP_SEL || op == OP_CSEL || op == OP_MOVI || op == OP_SMOV; }

static struct number number_of(u64 raw, u32 type, bool negate, bool abs, bool bits, bool flush, bool wide_one) {
  struct number x = {0};
  const u32 size = type_size(type);
  if (type_float(type)) {
    const u64 sign = 1ull << (8 * size - 1);
    if (flush && type == HF && small_half(raw)) raw &= sign;
    if (abs) raw &= ~sign;
    if (negate) raw ^= sign;
    x.raw = raw;
    if (type == DF) {
      x.is = DOUBLE;
      memcpy(&x.d, &raw, 8);
    } else {
      x.is = SINGLE;
      x.f = type == F ? from_bits((u32)raw) : type == BF ? from_bits((u32)raw << 16) : from_half((u32)raw);
    }
    return x;
  }
  x.i = integer(raw, type);
  if (bits) {
    if (negate) x.i = integer(~raw, type);
  } else {
    // The smallest number there is of a type with a sign is its own minus: it's made in as many bits as the source has, as
    // brw_lower_sub_sat() found. (One without a sign becomes less than 0, though: brw_opt_copy_propagation.cpp, "33-bit".)
    // An accumulator has more bits than 32.
    const bool same = type_signed(type) && !wide_one;
    if (abs && x.i < 0) x.i = same ? integer((u64)(i64)-x.i, type) : -x.i;
    if (negate) x.i = same ? integer((u64)(i64)-x.i, type) : -x.i;
  }
  x.raw = (u64)x.i;
  return x;
}
static struct number read(const struct thread *t, const struct inst *i, u32 k, u32 lane) {
  const struct operand *const o = &i->src[k];
  u32 type;
  u64 raw = 0;
  if (o->file == IMM) raw = immediate(o, lane, &type);
  else {
    const i32 at = eu_lane(t, i, o, true, lane);
    type = o->type;
    if (at >= 0) raw = raw_bits((const u8 *)t + at, type_size(type));
  }
  u32 cr0;
  memcpy(&cr0, t->arf + CONTROL, 4);
  return number_of(raw, type, o->negate, o->abs, logic(i->op), !copies(i->op) && !(cr0 & CR_KEEP_HF),
                   o->file == ARF && o->nr >> 4 == A_ACC && !o->indirect);
}
static float single(const struct number *x) {
  return x->is == SINGLE ? x->f : x->is == DOUBLE ? (float)x->d : x->i > INT64_MAX ? (float)(u64)x->i : (float)(i64)x->i;
}
static double twice(const struct number *x) {
  if (x->is == DOUBLE) return x->d;
  if (x->is == SINGLE) return x->f;
  return x->i > INT64_MAX ? (double)(u64)x->i : (double)(i64)x->i;
}
static struct number of_single(float f) { return (struct number){.is = SINGLE, .f = f}; }
static struct number of_double(double d) { return (struct number){.is = DOUBLE, .d = d}; }
static struct number of_integer(wide i) { return (struct number){.is = INTEGER, .i = i, .raw = (u64)i}; }

static wide least(u32 type) { return type_signed(type) ? -((wide)1 << (8 * type_size(type) - 1)) : 0; }
static wide most(u32 type) { return ((wide)1 << (8 * type_size(type) - type_signed(type))) - 1; }

/** What the condition goes by. */
struct flags {
  bool zero, negative, none, over;
};
/** A result as its destination has it. */
static u64 finish(const struct inst *i, const struct number *x, u32 cr0, bool flush, struct flags *f) {
  const u32 type = i->dst.type, size = type_size(type), round = cr0 >> CR_ROUND & 3;
  *f = (struct flags){0};
  if (type_float(type)) {
    u64 raw;
    if (type == DF) {
      double d = twice(x);
      if (i->saturate) d = d > 0 ? d < 1 ? d : 1 : 0;
      memcpy(&raw, &d, 8);
      *f = (struct flags){d == 0, d < 0, d != d, isinf(d)};
      return raw;
    }
    float v = single(x);
    // (Floats that are nothing by cr0 are that to a conversion, too: nothing's rounded up from them.)
    const bool small = !(cr0 & CR_KEEP_F) && fabsf(v) < 0x1p-126f;
    f->over = isinf(v);
    if (i->saturate) v = v > 0 ? v < 1 ? v : 1 : 0;
    if (type == F) raw = to_bits(v);
    else if (type == BF) {
      raw = to_brain(v, round);
      v = from_bits((u32)raw << 16);
    } else {
      raw = to_half(small ? copysignf(0, v) : v, round);
      if (flush && small_half(raw)) raw &= 0x8000;
      v = from_half((u32)raw);
      f->over |= isinf(v);
    }
    f->zero = v == 0;
    f->negative = v < 0;
    f->none = v != v;
    return raw;
  }
  wide v = x->i;
  if (x->is != INTEGER) {
    // (The nearest there is, whether that's asked for or not.)
    const double d = x->is == SINGLE ? x->f : x->d;
    f->none = d != d;
    if (d != d) v = 0;
    else if (d >= 0x1p63) v = d >= 0x1p64 ? ((wide)1 << 64) : (wide)(u64)d;
    else v = d <= -0x1p63 ? -((wide)1 << 63) : (wide)(i64)d;
  }
  f->over = v < least(type) || v > most(type);
  if (i->saturate || x->is != INTEGER) v = v < least(type) ? least(type) : v > most(type) ? most(type) : v;
  f->negative = v < 0;
  const u64 raw = (u64)v & (size == 8 ? ~0ull : (1ull << 8 * size) - 1);
  f->zero = raw == 0;
  return raw;
}
static bool holds(u32 cond, struct flags f) {
  switch (cond) {
  case C_Z: return f.zero;
  case C_NZ: return !f.zero;
  case C_G: return !f.zero && !f.negative && !f.none;
  case C_GE: return !f.negative && !f.none;
  case C_L: return f.negative;
  case C_LE: return f.negative || f.zero;
  case C_O: return f.over;
  case C_U: return f.none;
  }
  return false;
}
static struct flags compared(const struct number *a, const struct number *b) {
  if (a->is == INTEGER && b->is == INTEGER) return (struct flags){a->i == b->i, a->i < b->i, false, false};
  if (a->is == SINGLE && b->is == SINGLE) {
    return (struct flags){a->f == b->f, a->f < b->f, a->f != a->f || b->f != b->f, false};
  }
  const double x = twice(a), y = twice(b);
  return (struct flags){x == y, x < y, x != x || y != y, false};
}

// ------------------------------------------------------------- instructions

static u32 shifts(const struct inst *i) { return type_size(i->dst.type) == 8 || type_size(i->src[0].type) == 8 ? 63 : 31; }
/** An integer's bits, as many as its type has, with nothing above them. */
static u64 plain(const struct number *x, u32 type) {
  const u32 size = type_size(type);
  return (u64)x->i & (size == 8 ? ~0ull : (1ull << 8 * size) - 1);
}
static u32 reversed(u32 x) {
  u32 r = 0;
  for (int k = 0; k < 32; k++) r = r << 1 | (x >> k & 1);
  return r;
}
/** Four products of bytes, and what they're added to. */
static wide dot(const struct inst *i, const struct number *x) {
  wide sum = x[0].i;
  for (int k = 0; k < 4; k++) {
    const u32 a = (u32)x[1].i >> 8 * k & 255, b = (u32)x[2].i >> 8 * k & 255;
    sum += (wide)(i->src[1].type == D ? (int8_t)a : (int)a) * (i->src[2].type == D ? (int8_t)b : (int)b);
  }
  return sum;
}

static wide times(wide a, wide b) { return (wide)((unsigned __int128)a * (unsigned __int128)b); }

/** The accumulator an instruction takes without saying so: where a lane's is. */
static u32 accumulator(const struct inst *i, u32 lane, u32 size) { return ACC + ((lane + i->first % 16) * size) % 1024; }
static wide accumulated(const struct thread *t, u32 at, u32 type) {
  u64 low = raw_bits(t->arf + at, 4), high = raw_bits(t->arf + ACC_HIGH + (at - ACC) % 128, 4);
  const u64 all = low | high << 32;
  return type_signed(type) ? (wide)(i64)all : (wide)all;
}

/** Of a result that's no number, which one it is: the first of what it's made of that's none, whatever order the compiler has them in. */
static float none_of(float r, float x, float y, float z) {
  if (r == r) return r;
  const float all[3] = {x, y, z};
  for (int n = 0; n < 3; n++)
    if (all[n] != all[n]) return from_bits(to_bits(all[n]) | 0x400000);
  return r;
}
static float sum_of(float a, float b) { return none_of(a + b, a, b, 0); }
static float product_of(float a, float b) { return none_of(a * b, a, b, 0); }
static float both_of(float b, float c, float a) { return none_of(fmaf(b, c, a), b, c, a); }

static struct number compute(struct thread *t, const struct inst *i, const struct number *x, u32 lane, bool chosen) {
  const struct number *const a = &x[0], *const b = &x[1], *const c = &x[2];
  bool doubles = false, floats = false;
  for (u32 k = 0; k < i->sources; k++) {
    doubles |= x[k].is == DOUBLE;
    floats |= x[k].is != INTEGER;
  }
  const u32 count = (u32)b->i & shifts(i);
  switch (i->op) {
  case OP_MOV:
  case OP_MOVI:
  case OP_SMOV: return *a;
  case OP_SEL: {
    if (i->cond == C_NONE) return chosen ? *a : *b;
    // The number, if the other is none.
    struct flags f = compared(a, b);
    if (f.none) return b->is == SINGLE ? (b->f != b->f ? *a : *b) : b->is == DOUBLE ? (b->d != b->d ? *a : *b) : *b;
    return holds(i->cond, f) ? *a : *b;
  }
  case OP_CSEL: {
    const struct number zero = c->is == SINGLE ? of_single(0) : c->is == DOUBLE ? of_double(0) : of_integer(0);
    return holds(i->cond, compared(c, &zero)) ? *a : *b;
  }
  case OP_CMP:
  case OP_CMPN: return *a;
  case OP_NOT: return of_integer(~a->i);
  case OP_AND: return of_integer(a->i & b->i);
  case OP_OR: return of_integer(a->i | b->i);
  case OP_XOR: return of_integer(a->i ^ b->i);
  case OP_BFN: {
    const u32 p = (u32)a->i, q = (u32)b->i, s = (u32)c->i;
    u32 r = 0;
    for (u32 k = 0; k < 8; k++)
      if (i->function >> k & 1) r |= (k & 1 ? p : ~p) & (k & 2 ? q : ~q) & (k & 4 ? s : ~s);
    return of_integer(type_size(i->dst.type) == 2 ? (u16)r : r);
  }
  case OP_SHL: return of_integer((wide)((unsigned __int128)a->i << count));
  case OP_SHR: return of_integer(plain(a, i->src[0].type) >> count);
  case OP_ASR: return of_integer(a->i >> count);
  case OP_ROL:
  case OP_ROR: {
    const u32 n = 8 * type_size(i->dst.type);
    const u64 v = plain(a, i->src[0].type);
    const u32 left = (i->op == OP_ROL ? (u32)b->i : n - (u32)b->i % n) % n;
    return of_integer(left == 0 ? v : (v << left | v >> (n - left)) & (n == 64 ? ~0ull : (1ull << n) - 1));
  }
  case OP_BFREV: return of_integer(reversed((u32)a->i));
  case OP_CBIT: return of_integer(__builtin_popcountll(plain(a, i->src[0].type)));
  case OP_LZD: return of_integer((u32)a->i == 0 ? 32 : __builtin_clz((u32)a->i));
  case OP_FBH: {
    const u32 v = type_signed(i->src[0].type) && a->i < 0 ? ~(u32)a->i : (u32)a->i;
    return of_integer(v == 0 ? ONES : (u32)__builtin_clz(v));
  }
  case OP_FBL: return of_integer((u32)a->i == 0 ? ONES : (u32)__builtin_ctz((u32)a->i));
  case OP_BFE: {
    // How many, from where on, of what.
    const u32 many = (u32)a->i & 31, from = (u32)b->i & 31, v = (u32)c->i;
    if (many == 0) return of_integer(0);
    const u32 drop = many + from < 32 ? 32 - many - from : 0, by = many + from < 32 ? 32 - many : from;
    return type_signed(i->src[2].type) ? of_integer((i32)(v << drop) >> by) : of_integer(v << drop >> by);
  }
  case OP_BFI1: return of_integer((BIT((u32)a->i & 31) - 1) << ((u32)b->i & 31));
  // The part that's put in is moved to where the mask begins, first: so has NIR its bfi, which it hands to this as it is.
  case OP_BFI2: return of_integer(((u32)a->i & (u32)b->i * ((u32)a->i & (0 - (u32)a->i))) | (~(u32)a->i & (u32)c->i));
  case OP_AVG: return of_integer((a->i + b->i + 1) >> 1);
  case OP_ADD3: return of_integer(a->i + b->i + c->i);
  case OP_DP4A: return of_integer(dot(i, x));
  case OP_ADDC: {
    const u64 sum = (u64)(u32)a->i + (u32)b->i;
    const u32 at = accumulator(i, lane, 4), carry = sum >> 32, none = 0;
    memcpy(t->arf + at, &carry, 4);
    memcpy(t->arf + ACC_HIGH + (at - ACC) % 128, &none, 4);
    return of_integer((u32)sum);
  }
  case OP_SUBB: {
    const u32 at = accumulator(i, lane, 4), borrow = (u32)a->i < (u32)b->i, none = 0;
    memcpy(t->arf + at, &borrow, 4);
    memcpy(t->arf + ACC_HIGH + (at - ACC) % 128, &none, 4);
    return of_integer((u32)a->i - (u32)b->i);
  }
  case OP_ADD:
    if (doubles) return of_double(twice(a) + twice(b));
    if (floats) return of_single(sum_of(single(a), single(b)));
    return of_integer(a->i + b->i);
  case OP_MUL:
    if (doubles) return of_double(twice(a) * twice(b));
    if (floats) return of_single(product_of(single(a), single(b)));
    // (Of a second factor with 32 bits it takes the lower half: brw_lower_mul_dword_inst()'s comment.)
    if (type_size(i->src[0].type) == 4 && type_size(i->src[1].type) == 4 && i->src[1].file != IMM)
      return of_integer(times(a->i, (u16)b->i));
    return of_integer(times(a->i, b->i));
  case OP_MAD:
  case OP_MADM:
    if (doubles) return of_double(fma(twice(b), twice(c), twice(a)));
    if (floats) return of_single(both_of(single(b), single(c), single(a)));
    return of_integer((wide)((unsigned __int128)a->i + (unsigned __int128)times(b->i, c->i)));
  case OP_MAC: {
    if (doubles) {
      double was;
      memcpy(&was, t->arf + accumulator(i, lane, 8), 8);
      return of_double(fma(twice(a), twice(b), was));
    }
    if (floats) {
      // (Of halves accumulators have floats: hf16_using_alu() in brw_lower_dpas.cpp.)
      const bool halves = i->src[0].type == HF && i->src[1].type == HF && i->dst.type == HF;
      const u64 raw = raw_bits(t->arf + accumulator(i, lane, halves ? 2 : 4), halves ? 2 : 4);
      return of_single(fmaf(single(a), single(b), halves ? from_half((u32)raw) : from_bits((u32)raw)));
    }
    return of_integer(accumulated(t, accumulator(i, lane, 4), i->src[0].type) + (i64)times(a->i, b->i));
  }
  case OP_MACH:
  case OP_MACL: {
    // After a mul by the lower half of the second factor: the upper one's product comes to that.
    const u32 at = accumulator(i, lane, 4);
    const wide upper = type_signed(i->src[1].type) ? (wide)((i32)b->i >> 16) : (wide)((u32)b->i >> 16);
    const u64 all = (u64)(accumulated(t, at, i->src[0].type) + (wide)((unsigned __int128)times(a->i, upper) << 16));
    const u32 low = (u32)all, high = (u32)(all >> 32);
    memcpy(t->arf + at, &low, 4);
    memcpy(t->arf + ACC_HIGH + (at - ACC) % 128, &high, 4);
    const u32 r = i->op == OP_MACL ? low : high;
    return of_integer(type_signed(i->dst.type) ? (wide)(i32)r : (wide)r);
  }
  case OP_FRC:
    if (doubles) return of_double(a->d - floor(a->d));
    return of_single(single(a) - floorf(single(a)));
  case OP_RNDD: return doubles ? of_double(floor(a->d)) : of_single(floorf(single(a)));
  case OP_RNDU: return doubles ? of_double(ceil(a->d)) : of_single(ceilf(single(a)));
  case OP_RNDZ: return doubles ? of_double(trunc(a->d)) : of_single(truncf(single(a)));
  case OP_RNDE: return doubles ? of_double(__builtin_roundeven(a->d)) : of_single(__builtin_roundevenf(single(a)));
  case OP_SRND: {
    // Up, away from zero, as often as what goes is a part of what it's rounded to: by the random number's lower bits.
    const u32 v = to_bits(single(a)), rest = v & 0x1fff, chance = to_bits(single(b)) & 0x1fff;
    if ((v & 0x7f800000) == 0x7f800000 || (v & 0x7fffffff) < 0x38800000) return *a;
    return of_single(from_bits((v & ~0x1fffu) + (rest > chance ? 0x2000 : 0)));
  }
  case OP_MATH:
    // (Of doubles there are only the two that begin a division or a root: they say here that they're through with it.)
    if (i->function == M_INVM) return doubles ? of_double(twice(a) / twice(b)) : of_single((float)(twice(a) / twice(b)));
    if (i->function == M_RSQRTM && doubles) return of_double(sqrt(twice(a)));
    return of_single(eu_math(i->function, single(a), i->sources > 1 ? single(b) : 0));
  }
  return of_integer(0);
}

void eu_slow(struct thread *t, const struct step *s, u32 mask) {
  const struct inst *const i = &s->i;
  u8 *const all = registers(t);
  u32 cr0, flags;
  memcpy(&cr0, t->arf + CONTROL, 4);
  const bool flush = !(cr0 & CR_KEEP_HF) && !copies(i->op);
  const u32 flag_at = FLAGS + (i->flag >> 1) * 4, shift = (i->flag & 1) * 16 + i->first;
  memcpy(&flags, t->arf + flag_at, 4);
  const u32 chosen = i->predicate == P_NONE ? 0 : (shift < 32 ? flags >> shift : 0) ^ (i->inverse ? ONES : 0);
  const bool compares = i->op == OP_CMP || i->op == OP_CMPN;
  const bool conditional = i->cond != C_NONE && i->op != OP_SEL && i->op != OP_CSEL;
  // (invm and rsqrtm say by the flag whether they're through: "early out".)
  const bool through = i->op == OP_MATH && (i->function == M_INVM || i->function == M_RSQRTM);
  const bool null = i->dst.file == ARF && i->dst.nr >> 4 == A_NULL && !i->dst.indirect;

  u64 raw[LANES];
  u32 high[LANES], holding = 0;
  bool dbl = i->dst.type == DF;
  for (u32 k = 0; k < i->sources; k++) dbl |= i->src[k].type == DF;
  const u32 was = dbl ? eu_enter(cr0, true) : 0;
  for (u32 n = 0; n < i->lanes; n++) {
    if (!(mask >> n & 1)) continue;
    struct number x[3];
    for (u32 k = 0; k < i->sources; k++) x[k] = read(t, i, k, n);
    if (compares) {
      struct flags f = compared(&x[0], &x[1]);
      bool yes = holds(i->cond, f);
      // cmpn: as sel would choose, where the second is no number.
      if (i->op == OP_CMPN && (i->cond == C_GE || i->cond == C_L))
        yes |= x[1].is == SINGLE ? x[1].f != x[1].f : x[1].is == DOUBLE && x[1].d != x[1].d;
      holding |= (u32)yes << n;
      raw[n] = yes ? ~0ull : 0;
      high[n] = yes ? ONES : 0;
      continue;
    }
    const struct number r = compute(t, i, x, n, chosen >> n & 1);
    struct flags f;
    // Bits that only go from one place to another stay as they are.
    const bool same = copies(i->op) && !i->saturate && r.is != INTEGER &&
                      i->dst.type == i->src[i->op == OP_CSEL || i->op == OP_SEL ? 1 : 0].type;
    raw[n] = finish(i, &r, cr0, flush, &f);
    if (same && i->src[0].type == i->dst.type) raw[n] = r.raw;
    high[n] = r.is == INTEGER ? (u32)((u64)r.i >> 32) : 0;
    if (conditional && holds(i->cond, f)) holding |= BIT(n);
  }
  if (dbl) eu_leave(was);

  const u32 size = type_size(i->dst.type);
  for (u32 n = 0; n < i->lanes && !null; n++) {
    if (!(mask >> n & 1)) continue;
    const i32 at = eu_lane(t, i, &i->dst, false, n);
    if (at < 0) continue;
    memcpy(all + at, &raw[n], size);
    // Accumulators have more of integers than their 32 bits.
    if (at >= ARF0 + ACC && at < ARF0 + ACC + 128 && !type_float(i->dst.type)) {
      const u32 h = size == 4 ? high[n] : type_signed(i->dst.type) && size < 8 && (i64)(raw[n] << (64 - 8 * size)) < 0 ? ONES : 0;
      if (size == 8) continue;
      memcpy(t->arf + ACC_HIGH + ((u32)(at - ARF0 - ACC) & ~3u), &h, 4);
    }
  }
  if ((conditional || through) && shift < 32) {
    if (through) holding = mask;
    if (shift < 32) flags = (flags & ~(mask << shift)) | ((holding & mask) << shift);
    memcpy(t->arf + flag_at, &flags, 4);
  }
}

// Arithmetic of an execution unit as SPIR-V, for one lane at a time: each
// instruction does what eu_slow.c has it do, to the last bit, but for the math
// unit's functions, which are the device's own. What can't be had so on a
// device is said (`cannot`), and the thread stops there.
//
// eu_slow.c computes integers with 128 bits, so that conditions and limits go
// by the whole result. Here it's 32 bits where that's all the same, and 64
// where they are enough, which val.fits keeps track of.
#include "gpu_code.h"
#include "eu_float.h"
#include <math.h>
#include <string.h>

enum { WHOLE, SINGLE, DOUBLE };
/** An integer lies within what has so many bits, with a sign or without. */
enum { S32 = 1, U32 = 2, S64 = 4, U64 = 8 };
struct val {
  /** What its bits are of, and what it's computed with. */
  u8 type, is;
  /** Of an integer: which of the above it's within (none: only its lower 64 bits are known), and how many bits it takes at the most. */
  u8 fits, bits;
  /** Its bits, modifiers and all: a u32 or a u64. 0: it was computed. */
  u32 raw;
  /** Each when it was asked for: its lower 32 bits, 64 of them, floats. */
  u32 low, wide, single, twice;
};
/** While an instruction is made. */
struct making {
  struct gc *g;
  struct spirv *s;
  const struct inst *i;
  /** Which of the program's it is; NULL: it's only tried. */
  const struct gc_step *step;
  u32 cr0;
  /** Denormals become 0 by what's written here: of floats, halves, doubles. */
  bool flush, flush_half, flush_twice;
  /** The whole of an integer's result matters, not only what's written of it. */
  bool exact;
  /** Each lane does its own: whatever's asked for by a lane is this invocation's then. */
  bool own;
  const char *cannot;
};
#define T(name) spv_type(m->s, name)
#define N(v) spv_u32(m->s, v)

static u32 cannot(struct making *m, const char *why, enum spv_type as) {
  if (m->cannot == NULL) m->cannot = why;
  return spv_undef(m->s, T(as));
}

/** All of 64 bits turned around: spv_not() says why it's done so. */
static u32 not_wide(struct making *m, u32 v) {
  struct spirv *const s = m->s;
  if (s->ones == 0) return MAKE(s, OpNot, T(U64_), v);
  return MAKE(s, OpBitwiseXor, T(U64_), v, MAKE(s, OpBitcast, T(U64_), MAKE(s, OpCompositeConstruct, T(V2_), s->ones, s->ones)));
}

static bool copies(u32 op) { return op == OP_MOV || op == OP_SEL || op == OP_CSEL || op == OP_SMOV; }
static bool logic(u32 op) { return op == OP_AND || op == OP_OR || op == OP_XOR || op == OP_NOT; }
static bool is_null(const struct operand *o) { return o->file == ARF && o->nr >> 4 == A_NULL && !o->indirect; }
static bool is_acc(const struct operand *o) { return o->file == ARF && o->nr >> 4 == A_ACC && !o->indirect; }

// ------------------------------------------------------------------- floats

/** One whose result isn't to be put together with another's by the driver. */
static u32 plainly(struct making *m, u32 id) {
  PUT(m->s, MARKS, OpDecorate, id, MarkNoContraction);
  return id;
}
static u32 bits_of(struct making *m, u32 f) { return MAKE(m->s, OpBitcast, T(U32_), f); }
static u32 float_of(struct making *m, u32 bits) {
  u32 v;
  return spv_known(m->s, bits, &v) ? spv_f32(m->s, from_bits(v)) : MAKE(m->s, OpBitcast, T(F32_), bits);
}
/** Denormals to 0, of bits. */
static u32 flushed_bits(struct making *m, u32 bits, u32 exponent, u32 sign) {
  return spv_select(m->s, T(U32_), spv_compare(m->s, OpIEqual, spv_and(m->s, bits, N(exponent)), N(0)), spv_and(m->s, bits, N(sign)), bits);
}
static u32 flushed(struct making *m, u32 f) {
  return m->flush ? float_of(m, flushed_bits(m, bits_of(m, f), 0x7f800000, 0x80000000)) : f;
}
static u32 flushed_twice(struct making *m, u32 d) {
  if (!m->flush_twice) return d;
  struct spirv *const s = m->s;
  const u32 v = MAKE(s, OpBitcast, T(V2_), d), high = MAKE(s, OpCompositeExtract, T(U32_), v, 1);
  const u32 none = MAKE(s, OpBitcast, T(F64_), MAKE(s, OpCompositeConstruct, T(V2_), N(0), spv_and(s, high, N(0x80000000))));
  return spv_select(s, T(F64_), spv_compare(s, OpIEqual, spv_and(s, high, N(0x7ff00000)), N(0)), none, d);
}
/** from_half(): denormals are ordinary floats. */
static u32 single_of_half(struct making *m, u32 raw) {
  struct spirv *const s = m->s;
  const u32 f = MAKE(s, OpFConvert, T(F32_), MAKE(s, OpBitcast, T(F16_), MAKE(s, OpUConvert, T(U16_), raw)));
  if (m->g->a->can->keeps16 || m->flush_half) return f;
  // 2^-24 for each of its lowest bits.
  const u32 tiny = plainly(m, MAKE(s, OpFMul, T(F32_), MAKE(s, OpConvertUToF, T(F32_), spv_and(s, raw, N(0x3ff))), spv_f32(s, 0x1p-24f)));
  const u32 with_sign = float_of(m, spv_or(s, bits_of(m, tiny), spv_shl(s, spv_and(s, raw, N(0x8000)), N(16))));
  return spv_select(s, T(F32_), spv_compare(s, OpIEqual, spv_and(s, raw, N(0x7c00)), N(0)), with_sign, f);
}
/** to_half(): its bits. */
static u32 half_of_single(struct making *m, u32 f) {
  struct spirv *const s = m->s;
  const u32 raw = MAKE(s, OpUConvert, T(U32_), MAKE(s, OpBitcast, T(U16_), MAKE(s, OpFConvert, T(F16_), f)));
  if (m->flush_half || m->g->a->can->keeps16) return raw;
  // (Their bits are how many times 2^-24 it is; and one more than the most of them is the first that's normal.)
  const u32 size = spv_glsl1(s, T(F32_), GlFAbs, f);
  const u32 whole = plainly(m, MAKE(s, OpFMul, T(F32_), size, spv_f32(s, 0x1p24f)));
  const bool even = (m->cr0 >> CR_ROUND & 3) == 0;
  const u32 small = MAKE(s, OpFOrdLessThan, T(BOOL_), size, spv_f32(s, 0x1p-14f));
  const u32 rounded = spv_glsl1(s, T(F32_), even ? GlRoundEven : GlTrunc, spv_select(s, T(F32_), small, whole, spv_f32(s, 0)));
  const u32 with_sign = spv_or(s, MAKE(s, OpConvertFToU, T(U32_), rounded), spv_and(s, spv_shr(s, bits_of(m, f), N(16)), N(0x8000)));
  return spv_select(s, T(U32_), small, with_sign, raw);
}
u32 gc_single_of_half(struct gc *g, u32 raw) {
  struct making m = {.g = g, .s = &g->s, .cr0 = g->cr0};
  return single_of_half(&m, raw);
}
u32 gc_half_of_single(struct gc *g, u32 f) {
  struct making m = {.g = g, .s = &g->s, .cr0 = g->cr0};
  return half_of_single(&m, f);
}
/** to_brain(). */
static u32 brain_of_single(struct making *m, u32 f) {
  struct spirv *const s = m->s;
  const u32 b = bits_of(m, f), high = spv_shr(s, b, N(16)), rest = spv_and(s, b, N(0xffff));
  const u32 none = MAKE(s, OpFUnordNotEqual, T(BOOL_), f, f);
  u32 up = spv_bool(s, false);
  if ((m->cr0 >> CR_ROUND & 3) == 0)
    // More than half, or half and it's odd.
    up = spv_compare(s, OpUGreaterThan, spv_add(s, rest, spv_and(s, high, N(1))), N(0x8000));
  return spv_select(s, T(U32_), none, spv_or(s, high, N(0x40)), spv_add(s, high, spv_select(s, T(U32_), up, N(1), N(0))));
}

// ------------------------------------------------------------------- values

static struct val integer(u32 low, u32 fits, u32 bits) { return (struct val){.is = WHOLE, .low = low, .fits = (u8)fits, .bits = (u8)bits}; }
static struct val integer64(u32 wide, u32 fits, u32 bits) { return (struct val){.is = WHOLE, .wide = wide, .fits = (u8)fits, .bits = (u8)bits}; }
static struct val of_single(u32 f) { return (struct val){.is = SINGLE, .type = F, .single = f}; }
static struct val of_double(u32 d) { return (struct val){.is = DOUBLE, .type = DF, .twice = d}; }

static u32 low(struct making *m, struct val *v) {
  if (v->is != WHOLE) return cannot(m, "a float where an integer is due", U32_);
  if (v->low == 0) v->low = MAKE(m->s, OpUConvert, T(U32_), v->wide);
  return v->low;
}
static u32 wide(struct making *m, struct val *v) {
  if (v->is != WHOLE) return cannot(m, "a float where an integer is due", U64_);
  if (v->wide != 0) return v->wide;
  u32 k;
  if (spv_known(m->s, v->low, &k)) v->wide = spv_u64(m->s, v->fits & S32 ? (u64)(i64)(i32)k : k);
  else v->wide = MAKE(m->s, v->fits & S32 ? OpSConvert : OpUConvert, T(U64_), v->low);
  return v->wide;
}
/** Computing with 64 bits by hand is dear: whether it has to be. */
static bool needs_wide(const struct val *v) { return !(v->fits & (S32 | U32)); }

/** (An Arc leaves what becomes too small by this as it is, whatever it's told of denormals.) */
static u32 single_of_double(struct making *m, u32 d) {
  const u32 f = MAKE(m->s, OpFConvert, T(F32_), d);
  return m->cr0 & CR_KEEP_F ? f : float_of(m, flushed_bits(m, bits_of(m, f), 0x7f800000, 0x80000000));
}
static u32 single(struct making *m, struct val *v) {
  if (v->single != 0) return v->single;
  struct spirv *const s = m->s;
  if (v->is == DOUBLE) v->single = single_of_double(m, v->twice);
  else if (v->is == WHOLE) {
    u32 k;
    // (Drivers work constants out as if all was rounded to the nearest.)
    if ((v->fits & (S32 | U32)) && spv_known(s, low(m, v), &k)) {
      const i64 whole = v->fits & S32 ? (i64)(i32)k : k;
      float f = (float)whole;
      if ((m->cr0 >> CR_ROUND & 3) == 3 && fabs((double)f) > fabs((double)whole)) f = from_bits(to_bits(f) - 1);
      v->single = spv_f32(s, f);
    } else if (v->fits & (S32 | U32)) v->single = MAKE(s, v->fits & S32 ? OpConvertSToF : OpConvertUToF, T(F32_), low(m, v));
    else if (v->fits & (S64 | U64)) v->single = MAKE(s, v->fits & S64 ? OpConvertSToF : OpConvertUToF, T(F32_), v->wide);
    else v->single = cannot(m, "an integer of more than 64 bits", F32_);
  } else if (v->type == HF) v->single = single_of_half(m, v->raw);
  else v->single = flushed(m, float_of(m, v->type == BF ? spv_shl(s, v->raw, N(16)) : v->raw));
  return v->single;
}
/** The bits of it as a float, if it's only moved. */
static u32 single_bits(struct making *m, struct val *v) {
  if (v->is == SINGLE && v->raw != 0 && v->type != HF) return v->type == BF ? spv_shl(m->s, v->raw, N(16)) : v->raw;
  return bits_of(m, single(m, v));
}
static u32 twice(struct making *m, struct val *v) {
  if (v->twice != 0) return v->twice;
  struct spirv *const s = m->s;
  if (!m->g->a->can->float64) return cannot(m, "the device has no floats of 64 bits", F32_);
  if (v->is == SINGLE) {
    // (An Arc keeps denormals that become doubles, whatever it's told of either.)
    u32 f = single(m, v);
    if (!(m->cr0 & CR_KEEP_F) && v->type != HF && !m->flush) f = float_of(m, flushed_bits(m, bits_of(m, f), 0x7f800000, 0x80000000));
    v->twice = MAKE(s, OpFConvert, T(F64_), f);
  }
  else if (v->is == WHOLE) {
    if (v->fits & (S32 | U32)) v->twice = MAKE(s, v->fits & S32 ? OpConvertSToF : OpConvertUToF, T(F64_), low(m, v));
    else if (v->fits & (S64 | U64)) v->twice = MAKE(s, v->fits & S64 ? OpConvertSToF : OpConvertUToF, T(F64_), v->wide);
    else v->twice = cannot(m, "an integer of more than 64 bits", F64_);
  }
  return v->twice;
}

/** An immediate's, for a lane: eu_slow.c's. */
static u64 immediate(const struct operand *o, u32 lane, u32 *type) {
  switch (o->type) {
  case UV: *type = UW; return o->imm >> 4 * (lane & 7) & 15;
  case V: *type = W; return (u16)((i32)(o->imm >> 4 * (lane & 7) << 28) >> 28);
  case VF: {
    const u32 x = (u32)(o->imm >> 8 * (lane & 3)) & 255;
    *type = F;
    return (x & 128) << 24 | ((x & 127) == 0 ? 0 : ((x >> 4 & 7) + 124) << 23 | (x & 15) << 19);
  }
  }
  *type = o->type;
  return type_size(o->type) == 8 ? o->imm : o->imm & ((1ull << 8 * type_size(o->type)) - 1);
}
/** The lower so many bits of 32, with their sign or without. */
static u32 narrowed(struct making *m, u32 v, u32 size, bool sign) {
  if (size >= 4) return v;
  if (!sign) return spv_and(m->s, v, N((1u << 8 * size) - 1));
  u32 k;
  if (spv_known(m->s, v, &k)) return N(size == 1 ? (u32)(int8_t)k : (u32)(int16_t)k);
  return MAKE(m->s, OpBitFieldSExtract, T(U32_), v, N(0), N(8 * size));
}
static struct val read(struct making *m, u32 k, u32 lane) {
  struct spirv *const s = m->s;
  const struct operand *const o = &m->i->src[k];
  u32 type = o->type, raw;
  if (o->file == IMM) {
    const u64 v = immediate(o, lane, &type);
    raw = type_size(type) == 8 ? spv_u64(s, v) : N((u32)v);
    if (m->own && (o->type == UV || o->type == V || o->type == VF)) {
      i32 all[LANES];
      for (u32 n = 0; n < LANES; n++) all[n] = (i32)immediate(o, (n - m->i->first) & 31, &type);
      raw = gl_by_lane(m->g, all);
    }
  } else if (m->own) {
    i32 at[LANES];
    gl_places(m->g, m->i, o, true, at);
    // (What isn't a register that's kept here is the same for all: gl_own() sees to it.)
    raw = at[m->i->first] >= GC_BYTES ? gc_bits(m->g, at[m->i->first], type_size(type)) : gl_read(m->g, at, type_size(type));
  } else raw = gc_bits(m->g, eu_lane(m->g->who, m->i, o, true, lane), type_size(type));
  struct val v = {.type = (u8)type, .bits = (u8)(8 * type_size(type))};
  const u32 size = type_size(type);
  if (type_float(type)) {
    v.is = type == DF ? DOUBLE : SINGLE;
    if (type == DF) {
      u32 pair = MAKE(s, OpBitcast, T(V2_), raw);
      if (o->abs || o->negate) {
        u32 high = MAKE(s, OpCompositeExtract, T(U32_), pair, 1);
        if (o->abs) high = spv_and(s, high, N(0x7fffffff));
        if (o->negate) high = spv_xor(s, high, N(0x80000000));
        pair = MAKE(s, OpCompositeConstruct, T(V2_), MAKE(s, OpCompositeExtract, T(U32_), pair, 0), high);
        raw = MAKE(s, OpBitcast, T(U64_), pair);
      }
      v.raw = raw;
      if (!m->g->a->can->float64) v.twice = cannot(m, "the device has no floats of 64 bits", F32_);
      else v.twice = flushed_twice(m, MAKE(s, OpBitcast, T(F64_), raw));
      return v;
    }
    const u32 sign = 1u << (8 * size - 1);
    if (type == HF && m->flush_half && !copies(m->i->op)) raw = flushed_bits(m, raw, 0x7c00, 0x8000);
    if (o->abs) raw = spv_and(s, raw, N(sign - 1));
    if (o->negate) raw = spv_xor(s, raw, N(sign));
    v.raw = raw;
    return v;
  }
  const bool sign = type_signed(type), wide_one = is_acc(o);
  const bool turned = logic(m->i->op);
  if (size == 8) {
    v.wide = raw;
    v.fits = sign ? S64 : U64;
    if (turned) {
      if (o->negate) v.wide = not_wide(m, raw);
      return v;
    }
    if (o->abs && sign) {
      if (wide_one) cannot(m, "an accumulator of 64 bits with an absolute value", U32_);
      v.wide = spv_select(s, T(U64_), MAKE(s, OpSLessThan, T(BOOL_), raw, spv_u64(s, 0)), MAKE(s, OpISub, T(U64_), spv_u64(s, 0), raw), raw);
    }
    if (o->negate) {
      v.wide = MAKE(s, OpISub, T(U64_), spv_u64(s, 0), v.wide);
      if (!sign || wide_one) v.fits = 0;
    }
    return v;
  }
  v.low = narrowed(m, raw, size, sign);
  v.fits = sign ? S32 | S64 : size == 4 ? U32 | S64 | U64 : S32 | U32 | S64 | U64;
  if (turned) {
    if (o->negate) v.low = narrowed(m, spv_not(s, v.low), size, sign);
    return v;
  }
  if (o->abs && sign) {
    const u32 less = spv_compare(s, OpSLessThan, v.low, N(0));
    v.low = spv_select(s, T(U32_), less, spv_sub(s, N(0), v.low), v.low);
    // The smallest there is stays as it is; but an accumulator has more bits.
    if (!wide_one) v.low = narrowed(m, v.low, size, true);
    else v.fits = size == 4 ? U32 | S64 | U64 : S32 | U32 | S64 | U64;
  }
  if (o->negate) {
    const bool same = sign && !wide_one;
    if (same || size < 4) {
      v.low = spv_sub(s, N(0), v.low);
      if (same) v.low = narrowed(m, v.low, size, true);
      v.fits = S32 | S64;
      v.bits = same ? v.bits : 17;
    } else {
      v.wide = MAKE(s, OpISub, T(U64_), spv_u64(s, 0), wide(m, &v));
      v.low = spv_sub(s, N(0), v.low);
      v.fits = S64;
      v.bits = 33;
    }
  }
  return v;
}

// -------------------------------------------------------- arithmetic's pieces

static u32 wide2(struct making *m, u32 op, u32 a, u32 b) { return MAKE(m->s, op, T(U64_), a, b); }
static u32 most_bits(u32 a, u32 b) { return a > b ? a : b; }
/** Of both: what they both fit into, and what comes of that if it's one bit more. */
static struct val sum(struct making *m, struct val *a, struct val *b) {
  const u32 bits = most_bits(a->bits, b->bits) + 1;
  if (!m->exact && type_size(m->i->dst.type) < 8) return integer(spv_add(m->s, low(m, a), low(m, b)), 0, bits);
  if (bits <= 31) return integer(spv_add(m->s, low(m, a), low(m, b)), S32 | S64, bits);
  const u32 all = wide2(m, OpIAdd, wide(m, a), wide(m, b));
  if (bits < 64) return integer64(all, S64, bits);
  return integer64(all, 0, 64);
}
/** 64 bits of a product: of two numbers of 32 each the device has it at once. */
static u32 long_product(struct making *m, struct val *a, struct val *b) {
  struct spirv *const s = m->s;
  const u32 both = a->fits & b->fits & (S32 | U32);
  if (both == 0) return wide2(m, OpIMul, wide(m, a), wide(m, b));
  u32 half[2];
  spv_mul_whole(s, low(m, a), low(m, b), !(both & U32), half);
  return MAKE(s, OpBitcast, T(U64_), MAKE(s, OpCompositeConstruct, T(V2_), half[0], half[1]));
}
static struct val product(struct making *m, struct val *a, struct val *b) {
  const u32 bits = a->bits + b->bits;
  if (!m->exact && type_size(m->i->dst.type) < 8) return integer(spv_mul(m->s, low(m, a), low(m, b)), 0, bits > 64 ? 64 : bits);
  if (bits <= 31) return integer(spv_mul(m->s, low(m, a), low(m, b)), S32 | S64, bits);
  const u32 all = long_product(m, a, b);
  return integer64(all, bits < 64 ? S64 : 0, bits > 64 ? 64 : bits);
}

/** Of floats: + and *, rounded once. */
static u32 float2(struct making *m, u32 op, u32 a, u32 b) { return flushed(m, plainly(m, MAKE(m->s, op, T(F32_), a, b))); }
static u32 double2(struct making *m, u32 op, u32 a, u32 b) { return flushed_twice(m, plainly(m, MAKE(m->s, op, T(F64_), a, b))); }
/** a * b + c, rounded once. */
static u32 fused(struct making *m, u32 a, u32 b, u32 c) {
  struct spirv *const s = m->s;
  if (m->g->a->can->fma32) {
    spv_capability(s, CanFma);
    spv_extension(s, "SPV_KHR_fma");
    return flushed(m, plainly(m, MAKE(s, OpFmaKHR, T(F32_), a, b, c)));
  }
  if (!m->g->a->can->float64) return cannot(m, "the device has no fused multiply-add", F32_);
  // With 64 bits the product is exact, and the sum is too but for what's lost at its end: that's made to count for the last rounding
  // by its lowest bit ("round to odd").
  const u32 F64 = T(F64_);
  const u32 p = plainly(m, MAKE(s, OpFMul, F64, MAKE(s, OpFConvert, F64, a), MAKE(s, OpFConvert, F64, b))), q = MAKE(s, OpFConvert, F64, c);
  const u32 r = plainly(m, MAKE(s, OpFAdd, F64, p, q));
  const u32 of_q = plainly(m, MAKE(s, OpFSub, F64, r, p)), of_p = plainly(m, MAKE(s, OpFSub, F64, r, of_q));
  const u32 lost_p = plainly(m, MAKE(s, OpFSub, F64, p, of_p)), lost_q = plainly(m, MAKE(s, OpFSub, F64, q, of_q));
  const u32 lost = plainly(m, MAKE(s, OpFAdd, F64, lost_p, lost_q)), zero = spv_f64(s, 0);
  // (What isn't a number or without end has nothing lost that could be compared.)
  const u32 some = spv_either(s, MAKE(s, OpFOrdLessThan, T(BOOL_), lost, zero), MAKE(s, OpFOrdGreaterThan, T(BOOL_), lost, zero));
  const u32 pair = MAKE(s, OpBitcast, T(V2_), r), low_half = MAKE(s, OpCompositeExtract, T(U32_), pair, 0), high = MAKE(s, OpCompositeExtract, T(U32_), pair, 1);
  // If its lowest bit is 0 it goes one step towards what was lost, which makes that 1.
  const u32 even = spv_compare(s, OpIEqual, spv_and(s, low_half, N(1)), N(0));
  const u32 below = MAKE(s, OpLogicalNotEqual, T(BOOL_), MAKE(s, OpFOrdLessThan, T(BOOL_), lost, zero), MAKE(s, OpFOrdLessThan, T(BOOL_), r, zero));
  const u32 all = MAKE(s, OpBitcast, T(U64_), MAKE(s, OpCompositeConstruct, T(V2_), low_half, high));
  const u32 stepped = spv_select(s, T(U64_), below, wide2(m, OpISub, all, spv_u64(s, 1)), wide2(m, OpIAdd, all, spv_u64(s, 1)));
  const u32 odd = spv_select(s, T(U64_), spv_both(s, some, even), stepped, all);
  return flushed(m, MAKE(s, OpFConvert, T(F32_), MAKE(s, OpBitcast, F64, odd)));
}
static u32 fused_twice(struct making *m, u32 a, u32 b, u32 c) {
  if (!m->g->a->can->fma64) return cannot(m, "the device has no fused multiply-add of 64 bits", F64_);
  spv_capability(m->s, CanFma);
  spv_extension(m->s, "SPV_KHR_fma");
  return flushed_twice(m, plainly(m, MAKE(m->s, OpFmaKHR, T(F64_), a, b, c)));
}

/** compared(), and whether a condition holds for that. */
static u32 holds_for(struct making *m, u32 cond, struct val *a, struct val *b) {
  struct spirv *const s = m->s;
  if (cond == C_O) return spv_bool(s, false);
  if (a->is == WHOLE && b->is == WHOLE) {
    if (cond == C_U) return spv_bool(s, false);
    static const u16 SIGNED[] = {[C_Z] = OpIEqual, [C_NZ] = OpINotEqual, [C_G] = OpSGreaterThan, [C_GE] = OpSGreaterThanEqual,
                                 [C_L] = OpSLessThan, [C_LE] = OpSLessThanEqual},
                     UNSIGNED[] = {[C_Z] = OpIEqual, [C_NZ] = OpINotEqual, [C_G] = OpUGreaterThan, [C_GE] = OpUGreaterThanEqual,
                                   [C_L] = OpULessThan, [C_LE] = OpULessThanEqual};
    const u32 both = a->fits & b->fits;
    if (both & S32) return spv_compare(s, SIGNED[cond], low(m, a), low(m, b));
    if (both & U32) return spv_compare(s, UNSIGNED[cond], low(m, a), low(m, b));
    if (both & S64) return MAKE(s, SIGNED[cond], T(BOOL_), wide(m, a), wide(m, b));
    if (both & U64) return MAKE(s, UNSIGNED[cond], T(BOOL_), wide(m, a), wide(m, b));
    return cannot(m, "integers of 64 bits are compared, one with a sign and one without", BOOL_);
  }
  const bool doubles = a->is != SINGLE || b->is != SINGLE;
  const u32 x = doubles ? twice(m, a) : single(m, a), y = doubles ? twice(m, b) : single(m, b);
  static const u16 FLOATING[] = {[C_Z] = OpFOrdEqual, [C_NZ] = OpFUnordNotEqual, [C_G] = OpFOrdGreaterThan, [C_GE] = OpFOrdGreaterThanEqual,
                                 [C_L] = OpFOrdLessThan, [C_LE] = OpFOrdLessThanEqual};
  if (cond == C_U) return spv_either(s, MAKE(s, OpFUnordNotEqual, T(BOOL_), x, x), MAKE(s, OpFUnordNotEqual, T(BOOL_), y, y));
  return MAKE(s, FLOATING[cond], T(BOOL_), x, y);
}
static u32 is_none(struct making *m, struct val *v) {
  if (v->is == WHOLE) return spv_bool(m->s, false);
  const u32 x = v->is == DOUBLE ? v->twice : single(m, v);
  return MAKE(m->s, OpFUnordNotEqual, T(BOOL_), x, x);
}

// ------------------------------------------------------------------ results

static i64 least(u32 type) { return type_signed(type) ? -(1ll << (8 * type_size(type) - 1)) : 0; }
static u64 most(u32 type) { return ~0ull >> (64 - 8 * type_size(type) + type_signed(type)); }

/** A result as it's written: a u32 with nothing above its bits, or a u64. holds: whether the condition does, if there's one. */
static u32 limited(struct making *m, u32 v, struct val *was) {
  // (To between 0 and 1; and what's none becomes 0.)
  struct spirv *const s = m->s;
  const bool doubles = was->is == DOUBLE && m->i->dst.type == DF;
  const u32 type = T(doubles ? F64_ : F32_), zero = doubles ? spv_f64(s, 0) : spv_f32(s, 0), one = doubles ? spv_f64(s, 1) : spv_f32(s, 1);
  const u32 below = spv_select(s, type, MAKE(s, OpFOrdLessThan, T(BOOL_), v, one), v, one);
  return spv_select(s, type, MAKE(s, OpFOrdGreaterThan, T(BOOL_), v, zero), below, zero);
}
/** By bits: zero, less than zero, none. small: denormals count as 0. */
static u32 holds_for_bits(struct making *m, u32 cond, u32 raw, u32 type, bool small) {
  struct spirv *const s = m->s;
  const u32 sign = type == F ? 0x80000000 : 0x8000, end = type == HF ? 0x7c00 : type == BF ? 0x7f80 : 0x7f800000;
  const u32 size = spv_and(s, raw, N(sign - 1)), zero = spv_compare(s, OpIEqual, small ? spv_and(s, raw, N(end)) : size, N(0));
  const u32 none = spv_compare(s, OpUGreaterThan, size, N(end)), negative = spv_compare(s, OpINotEqual, spv_and(s, raw, N(sign)), N(0));
  const u32 some = spv_never(s, none), other = spv_never(s, zero);
  switch (cond) {
  case C_Z: return zero;
  case C_NZ: return other;
  case C_G: return spv_both(s, some, spv_both(s, other, spv_never(s, negative)));
  case C_GE: return spv_both(s, some, spv_either(s, zero, spv_never(s, negative)));
  case C_L: return spv_both(s, some, spv_both(s, other, negative));
  case C_LE: return spv_either(s, zero, spv_both(s, some, negative));
  case C_U: return none;
  }
  return spv_bool(s, false);
}
static u32 without_end(struct making *m, u32 f) {
  return spv_compare(m->s, OpIEqual, spv_and(m->s, bits_of(m, f), N(0x7fffffff)), N(0x7f800000));
}
/** Whole numbers of a float: towards zero, and the nearest there is. Of a type of 32 bits and less as a value within that. */
static struct val whole_of(struct making *m, struct val *x, u32 type) {
  struct spirv *const s = m->s;
  const bool doubles = x->is == DOUBLE, sign = type_signed(type), large = type_size(type) == 8;
  const u32 v = doubles ? x->twice : single(m, x), FT = T(doubles ? F64_ : F32_), IT = T(large ? U64_ : U32_);
  const double end = ldexp(1, (int)(8 * type_size(type) - sign));
  const u32 top = doubles ? spv_f64(s, end) : spv_f32(s, (float)end), bottom = doubles ? spv_f64(s, sign ? -end : 0) : spv_f32(s, sign ? -(float)end : 0);
  const u32 zero = doubles ? spv_f64(s, 0) : spv_f32(s, 0);
  const u32 above = MAKE(s, OpFOrdGreaterThanEqual, T(BOOL_), v, top), below = MAKE(s, OpFOrdLessThanEqual, T(BOOL_), v, bottom);
  // (What a conversion gives for others is anything. For what's none all comparisons are false but the last.)
  const u32 within = spv_both(s, MAKE(s, OpFOrdLessThan, T(BOOL_), v, top), MAKE(s, OpFOrdGreaterThan, T(BOOL_), v, bottom));
  u32 r = MAKE(s, sign ? OpConvertFToS : OpConvertFToU, IT, spv_select(s, FT, within, v, zero));
  r = spv_select(s, IT, above, large ? spv_u64(s, most(type)) : N((u32)most(type)), r);
  if (sign) r = spv_select(s, IT, below, large ? spv_u64(s, (u64)least(type)) : N((u32)least(type)), r);
  if (large) return integer64(r, sign ? S64 : U64, 64);
  return integer(r, sign ? S32 | S64 : type_size(type) == 4 ? U32 | S64 | U64 : S32 | U32 | S64 | U64, 8 * type_size(type));
}
/** The nearest within a type. */
static struct val clamped(struct making *m, struct val v, u32 type) {
  struct spirv *const s = m->s;
  const u32 size = type_size(type);
  const bool sign = type_signed(type);
  if (v.fits == 0) {
    cannot(m, "a limited result of more than 64 bits", U32_);
    return v;
  }
  if (v.fits & S32) {
    u32 x = low(m, &v);
    if (!sign) x = spv_glsl2(s, T(U32_), GlSMax, x, N(0));
    else if (size < 4) x = spv_glsl2(s, T(U32_), GlSMax, x, N((u32)least(type)));
    if (size < 4) x = spv_glsl2(s, T(U32_), GlSMin, x, N((u32)most(type)));
    return integer(x, sign ? S32 | S64 : S32 | U32 | S64 | U64, 32);
  }
  if (v.fits & U32) {
    if (size == 8 || type == UD) return v;
    return integer(spv_glsl2(s, T(U32_), GlUMin, low(m, &v), N((u32)most(type))), S32 | U32 | S64 | U64, 32);
  }
  u32 x = v.wide;
  if (v.fits & S64) {
    if (!sign || size < 8) x = spv_select(s, T(U64_), MAKE(s, OpSLessThan, T(BOOL_), x, spv_u64(s, (u64)least(type))), spv_u64(s, (u64)least(type)), x);
    if (size < 8) x = spv_select(s, T(U64_), MAKE(s, OpSGreaterThan, T(BOOL_), x, spv_u64(s, most(type))), spv_u64(s, most(type)), x);
  } else if (type != UQ) x = spv_select(s, T(U64_), MAKE(s, OpUGreaterThan, T(BOOL_), x, spv_u64(s, most(type))), spv_u64(s, most(type)), x);
  return integer64(x, sign ? S64 : S64 | U64, 64);
}
/** Whether an integer is beyond a type. */
static u32 beyond(struct making *m, struct val v, u32 type) {
  struct spirv *const s = m->s;
  if (type_size(type) == 8 && !(v.fits & (type == Q ? S64 : U64))) return cannot(m, "a condition of whether a result has more than 64 bits", BOOL_);
  if (type_size(type) == 8) return spv_bool(s, false);
  if (v.fits == 0) return cannot(m, "a condition of a result of more than 64 bits", BOOL_);
  const u32 x = wide(m, &v), above = MAKE(s, v.fits & S64 ? OpSGreaterThan : OpUGreaterThan, T(BOOL_), x, spv_u64(s, most(type)));
  if (!(v.fits & S64)) return above;
  return spv_either(s, above, MAKE(s, OpSLessThan, T(BOOL_), x, spv_u64(s, (u64)least(type))));
}

static u32 finish(struct making *m, struct val x, u32 cond, u32 *holds) {
  struct spirv *const s = m->s;
  const struct inst *const i = m->i;
  const u32 type = i->dst.type, size = type_size(type);
  if (type == DF) {
    u32 d = twice(m, &x);
    if (i->saturate) d = limited(m, d, &(struct val){.is = DOUBLE});
    if (cond != C_NONE) {
      struct val a = of_double(d), b = of_double(spv_f64(s, 0));
      if (cond == C_O) *holds = cannot(m, "whether a double has no end", BOOL_);
      else *holds = holds_for(m, cond, &a, &b);
    }
    if (copies(i->op) && x.raw != 0 && !i->saturate && x.is == DOUBLE) return x.raw;
    return MAKE(s, OpBitcast, T(U64_), d);
  }
  if (type_float(type)) {
    if (type != F && x.is == DOUBLE) return cannot(m, "a double becomes a half", U32_);
    const u32 over = cond == C_O ? without_end(m, single(m, &x)) : 0;
    u32 raw;
    if (i->saturate) {
      const u32 v = limited(m, single(m, &x), &x);
      raw = type == F ? bits_of(m, v) : type == BF ? brain_of_single(m, v) : half_of_single(m, v);
    } else if (type == F) raw = copies(i->op) ? single_bits(m, &x) : bits_of(m, single(m, &x));
    else if (x.type == type && x.raw != 0 && copies(i->op)) raw = x.raw;
    else raw = type == BF ? brain_of_single(m, single(m, &x)) : half_of_single(m, single(m, &x));
    if (type == HF && m->flush_half && !copies(i->op)) raw = flushed_bits(m, raw, 0x7c00, 0x8000);
    if (cond == C_O) {
      *holds = over;
      if (type == HF) *holds = spv_either(s, over, spv_compare(s, OpIEqual, spv_and(s, raw, N(0x7fff)), N(0x7c00)));
    } else if (cond != C_NONE) *holds = holds_for_bits(m, cond, raw, type, type != HF && !(m->cr0 & CR_KEEP_F));
    return raw;
  }
  // An integer.
  struct val v = x;
  u32 none = 0;
  if (x.is != WHOLE) {
    if (cond == C_O) *holds = cannot(m, "whether a float is beyond an integer", BOOL_);
    if (cond != C_NONE) none = is_none(m, &x);
    v = whole_of(m, &x, type);
  } else {
    if (cond == C_O) *holds = beyond(m, v, type);
    if (i->saturate) v = clamped(m, v, type);
  }
  const u32 raw = size == 8 ? wide(m, &v) : narrowed(m, low(m, &v), size, false);
  if (cond == C_NONE || cond == C_O) return raw;
  const u32 zero = size == 8 ? MAKE(s, OpIEqual, T(BOOL_), raw, spv_u64(s, 0)) : spv_compare(s, OpIEqual, raw, N(0));
  const u32 other = spv_never(s, zero);
  if (cond == C_Z) *holds = zero;
  else if (cond == C_NZ) *holds = other;
  else if (cond == C_U) *holds = none != 0 ? none : spv_bool(s, false);
  else {
    u32 negative;
    if (v.fits & S32) negative = spv_compare(s, OpSLessThan, low(m, &v), N(0));
    else if (v.fits & (U32 | U64)) negative = spv_bool(s, false);
    else if (v.fits & S64) negative = MAKE(s, OpSLessThan, T(BOOL_), wide(m, &v), spv_u64(s, 0));
    else negative = cannot(m, "the sign of a result of more than 64 bits", BOOL_);
    const u32 not_negative = none != 0 ? spv_both(s, spv_never(s, none), spv_never(s, negative)) : spv_never(s, negative);
    *holds = cond == C_G ? spv_both(s, other, not_negative) : cond == C_GE ? not_negative : cond == C_L ? negative : spv_either(s, negative, zero);
  }
  return raw;
}

// ------------------------------------------------------------- instructions

/** An integer's bits, as many as its type has, with nothing above them: a val without a sign. */
static struct val plain(struct making *m, struct val *v, u32 type) {
  if (type_size(type) == 8) return integer64(wide(m, v), U64, 64);
  const u32 size = type_size(type);
  return integer(narrowed(m, low(m, v), size, false), size == 4 ? U32 | S64 | U64 : S32 | U32 | S64 | U64, 8 * size);
}
/** Any function of three bits: one of eight by them. */
static u32 table_of_bits(struct making *m, u32 f, u32 p, u32 q, u32 r) {
  struct spirv *const s = m->s;
  // Of p and q alone, where r's bits are 0, and where they are 1.
  u32 half[2];
  for (u32 k = 0; k < 2; k++) {
    const u32 g = f >> 4 * k & 15;
    const u32 both = g == 8 || g == 7 ? spv_and(s, p, q) : g == 14 || g == 1 ? spv_or(s, p, q) : g == 6 || g == 9 ? spv_xor(s, p, q) : 0;
    switch (g) {
    case 0: half[k] = N(0); break;
    case 15: half[k] = N(ONES); break;
    case 10: half[k] = p; break;
    case 5: half[k] = spv_not(s, p); break;
    case 12: half[k] = q; break;
    case 3: half[k] = spv_not(s, q); break;
    case 2: half[k] = spv_and(s, p, spv_not(s, q)); break;
    case 4: half[k] = spv_and(s, spv_not(s, p), q); break;
    case 11: half[k] = spv_or(s, p, spv_not(s, q)); break;
    case 13: half[k] = spv_or(s, spv_not(s, p), q); break;
    case 8:
    case 14:
    case 6: half[k] = both; break;
    default: half[k] = spv_not(s, both);
    }
  }
  if (half[0] == half[1]) return half[0];
  if ((f >> 4 ^ f) % 16 == 15) return spv_xor(s, half[0], r);
  return spv_or(s, spv_and(s, half[1], r), spv_and(s, half[0], spv_not(s, r)));
}
/** Where the accumulator is that an instruction takes without saying so. */
static u32 accumulator(const struct inst *i, u32 lane, u32 size) { return ACC + ((lane + i->first % 16) * size) % 1024; }
static u32 high_part(u32 at) { return ARF0 + ACC_HIGH + (at - ACC) % 128; }
/** The same for all lanes, if each does its own. high: what it has above 32 bits. */
static void accumulators(const struct making *m, u32 size, bool high, i32 *at) {
  const struct inst *const i = m->i;
  for (u32 n = 0; n < LANES; n++) {
    const bool there = n >= i->first && n < (u32)i->first + i->lanes;
    const u32 mine = there ? accumulator(i, n - i->first, size) : 0;
    at[n] = !there ? -1 : (i32)(high ? high_part(mine) : ARF0 + mine);
  }
}
/** What an accumulator has, of a lane: size bytes of it. */
static u32 accumulator_bits(struct making *m, u32 at, u32 size, bool high) {
  if (!m->own) return gc_bits(m->g, (i32)(high ? high_part(at) : ARF0 + at), size);
  i32 all[LANES];
  accumulators(m, size, high, all);
  return gl_read(m->g, all, size);
}
static u32 accumulated(struct making *m, u32 at) {
  struct spirv *const s = m->s;
  const u32 a = accumulator_bits(m, at, 4, false), b = accumulator_bits(m, at, 4, true);
  return MAKE(s, OpBitcast, T(U64_), MAKE(s, OpCompositeConstruct, T(V2_), a, b));
}
static void accumulate(struct making *m, u32 at, u32 low_part, u32 high, u32 runs) {
  if (m->own) {
    i32 all[LANES];
    accumulators(m, 4, false, all);
    gl_write(m->g, all, 4, low_part, runs);
    accumulators(m, 4, true, all);
    gl_write(m->g, all, 4, high, runs);
    return;
  }
  gc_put(m->g, (i32)(ARF0 + at), 4, low_part, runs);
  gc_put(m->g, (i32)high_part(at), 4, high, runs);
}

static bool same_operand(const struct operand *a, const struct operand *b) {
  return a->file == b->file && a->type == b->type && a->negate == b->negate && a->abs == b->abs && !a->indirect && !b->indirect &&
         (a->file == IMM ? (u32)a->imm == (u32)b->imm : a->nr == b->nr && a->sub == b->sub && a->vstride == b->vstride && a->width == b->width && a->hstride == b->hstride);
}
/** What a step writes, by bytes, if that's known at a glance: no more than registers' and accumulators'. */
static bool writes_to(const struct making *m, const struct gc_step *step, u16 *at, u32 *many) {
  const struct inst *const i = &step->i;
  *many = 0;
  if (i->form == FORM_NOP) return true;
  if (step->stops != NULL || i->form == FORM_SEND || i->form == FORM_BRANCH || i->form == FORM_DPAS || i->op == OP_SYNC || i->dst.indirect) return false;
  if (i->op == OP_ADDC || i->op == OP_SUBB || i->op == OP_MACH || i->op == OP_MACL) return false;
  *many = eu_bytes(m->g->who, i, &i->dst, false, ONES, at);
  return true;
}
/**
 * A mach or macl that's the second half of a multiplication of 32 bits: a mul put the product by the second factor's lower half into the
 * accumulator, and nobody has changed that since, nor the factors.
 */
static bool is_second(const struct making *m) {
  const struct inst *const i = m->i;
  const struct gc_step *const step = m->step;
  if (step == NULL || i->predicate != P_NONE || type_size(i->src[0].type) != 4 || i->src[0].type != i->src[1].type || i->src[1].negate || i->src[1].abs || i->lanes > 32) return false;
  i32 factor[2][LANES], acc[LANES];
  for (u32 n = 0; n < i->lanes; n++) {
    for (u32 k = 0; k < 2; k++) factor[k][n] = i->src[k].file == IMM ? -1 : eu_lane(m->g->who, i, &i->src[k], true, n);
    acc[n] = (i32)(ARF0 + accumulator(i, n, 4));
  }
  // (Not beyond where its block begins: somebody may come there another way.)
  const struct gc_step *const first = gc_first_of_block(m->g, step);
  for (const struct gc_step *p = step; p > first && step - p < 12;) {
    const struct inst *const x = &(--p)->i;
    u16 at[256];
    u32 many;
    if (!writes_to(m, p, at, &many)) return false;
    bool acc_too = false;
    for (u32 k = 0; k < many; k++) {
      for (u32 n = 0; n < i->lanes; n++) {
        for (u32 f = 0; f < 2; f++)
          if (factor[f][n] >= 0 && at[k] >= factor[f][n] && at[k] < factor[f][n] + 4) return false;
        acc_too |= at[k] >= acc[n] && at[k] < acc[n] + 4;
      }
    }
    if (!acc_too) continue;
    if (x->op != OP_MUL || x->lanes != i->lanes || x->first != i->first || x->no_mask != i->no_mask || x->predicate != P_NONE || x->saturate || p->halves != step->halves) return false;
    if (type_float(x->dst.type) || type_size(x->dst.type) != 4 || !same_operand(&x->src[0], &i->src[0])) return false;
    for (u32 n = 0; n < i->lanes; n++)
      if (eu_lane(m->g->who, x, &x->dst, false, n) != acc[n]) return false;
    const struct operand *const o = &x->src[1];
    if (same_operand(o, &i->src[1])) return o->file != IMM;
    if (o->type != UW || o->negate || o->abs || o->indirect || o->file != i->src[1].file) return false;
    if (o->file == IMM) return (o->imm & 0xffff) == (i->src[1].imm & 0xffff);
    for (u32 n = 0; n < i->lanes; n++)
      if (eu_lane(m->g->who, x, o, true, n) != factor[1][n]) return false;
    return true;
  }
  return false;
}

static struct val math(struct making *m, struct val *a, struct val *b, bool doubles) {
  struct spirv *const s = m->s;
  const enum math f = m->i->function;
  if (f == M_INVM) {
    if (!m->g->a->can->float64) return of_single(cannot(m, "invm without floats of 64 bits", F32_));
    const u32 d = plainly(m, MAKE(s, OpFDiv, T(F64_), twice(m, a), twice(m, b)));
    return doubles ? of_double(flushed_twice(m, d)) : of_single(single_of_double(m, d));
  }
  if (doubles && f != M_RSQRTM) return of_single(cannot(m, "a math function of doubles", F32_));
  if (doubles) return of_double(spv_glsl1(s, T(F64_), GlSqrt, twice(m, a)));
  const u32 x = single(m, a), FT = T(F32_);
  switch (f) {
  case M_INV: return of_single(float2(m, OpFDiv, spv_f32(s, 1), x));
  case M_LOG: return of_single(flushed(m, spv_glsl1(s, FT, GlLog2, spv_glsl1(s, FT, GlFAbs, x))));
  case M_EXP: return of_single(flushed(m, spv_glsl1(s, FT, GlExp2, x)));
  case M_SQRT:
  case M_RSQRTM: return of_single(flushed(m, spv_glsl1(s, FT, GlSqrt, x)));
  case M_RSQ: return of_single(flushed(m, spv_glsl1(s, FT, GlInverseSqrt, x)));
  case M_SIN: return of_single(flushed(m, spv_glsl1(s, FT, GlSin, x)));
  case M_COS: return of_single(flushed(m, spv_glsl1(s, FT, GlCos, x)));
  default: return of_single(cannot(m, "a function of the math unit's that Xe2 hasn't", F32_));
  }
}

/** eu_slow.c's. chosen: of a sel, whether its predicate has the first source. */
static struct val compute(struct making *m, struct val *x, u32 lane, u32 runs) {
  struct spirv *const s = m->s;
  const struct inst *const i = m->i;
  struct val *const a = &x[0], *const b = &x[1], *const c = &x[2];
  bool doubles = false, floats = false;
  for (u32 k = 0; k < i->sources; k++) {
    doubles |= x[k].is == DOUBLE;
    floats |= x[k].is != WHOLE;
  }
  const u32 shifts = type_size(i->dst.type) == 8 || type_size(i->src[0].type) == 8 ? 63 : 31;
  const u32 to = i->dst.type;
  const bool large = type_size(to) == 8;
  switch (i->op) {
  case OP_MOV:
  case OP_SMOV: return *a;
  case OP_NOT:
    if (!m->exact && !large) return integer(spv_not(s, low(m, a)), 0, 64);
    if (a->fits & S32) return integer(spv_not(s, low(m, a)), S32 | S64, a->bits);
    // (Of one without a sign all above it are ones then.)
    return integer64(not_wide(m, wide(m, a)), a->fits & S64, 64);
  case OP_AND:
  case OP_OR:
  case OP_XOR: {
    const u32 both = a->fits & b->fits;
    if ((!m->exact && !large) || (both & (S32 | U32))) {
      const u32 p = low(m, a), q = low(m, b);
      const u32 r = i->op == OP_AND ? spv_and(s, p, q) : i->op == OP_OR ? spv_or(s, p, q) : spv_xor(s, p, q);
      return integer(r, both & (S32 | U32) ? both : 0, 32);
    }
    const u32 r = wide2(m, i->op == OP_AND ? OpBitwiseAnd : i->op == OP_OR ? OpBitwiseOr : OpBitwiseXor, wide(m, a), wide(m, b));
    if (both & S64) return integer64(r, S64, 64);
    return integer64(r, both & U64 ? U64 : 0, 64);
  }
  case OP_BFN: {
    const u32 r = table_of_bits(m, i->function, low(m, a), low(m, b), low(m, c));
    const bool two = type_size(to) == 2;
    return integer(two ? spv_and(s, r, N(0xffff)) : r, two ? S32 | U32 | S64 | U64 : U32 | S64 | U64, 32);
  }
  case OP_SHL: {
    const u32 count = spv_and(s, low(m, b), N(shifts));
    if (!m->exact && !large && !(shifts == 63)) return integer(spv_shl(s, low(m, a), count), 0, 64);
    const u32 r = wide2(m, OpShiftLeftLogical, wide(m, a), count);
    // Of 32 bits there are 64 at the most, sign and all; of 33 (a minus without a sign's) there may be one more.
    return integer64(r, shifts == 31 && a->bits <= 32 && (a->fits & (S32 | U32)) ? a->fits & S32 ? S64 : S64 | U64 : 0, 64);
  }
  case OP_SHR: {
    const u32 count = spv_and(s, low(m, b), N(shifts));
    struct val v = plain(m, a, i->src[0].type);
    if (needs_wide(&v)) return integer64(wide2(m, OpShiftRightLogical, wide(m, &v), count), U64, 64);
    // (By more than 31 only if the result has 64 bits.)
    if (shifts == 63) return integer64(wide2(m, OpShiftRightLogical, wide(m, &v), count), S64 | U64, 32);
    return integer(spv_shr(s, low(m, &v), count), v.fits, 32);
  }
  case OP_ASR: {
    const u32 count = spv_and(s, low(m, b), N(shifts));
    if (!needs_wide(a) && shifts == 31) return integer(a->fits & S32 ? spv_sar(s, low(m, a), count) : spv_shr(s, low(m, a), count), a->fits, a->bits);
    if (a->fits & S64) return integer64(wide2(m, OpShiftRightArithmetic, wide(m, a), count), S64, a->bits);
    if (a->fits & U64) return integer64(wide2(m, OpShiftRightLogical, wide(m, a), count), U64, 64);
    return integer64(cannot(m, "asr of more than 64 bits", U64_), S64, 64);
  }
  case OP_ROL:
  case OP_ROR: {
    const u32 n = 8 * type_size(to);
    struct val v = plain(m, a, i->src[0].type);
    if (n < 16 || type_size(i->src[0].type) != type_size(to)) return integer(cannot(m, "rol or ror of two sizes", U32_), S32, 32);
    // (n is a power of two: what's left of a count is its lower bits.)
    const u32 count = spv_and(s, low(m, b), N(n - 1)), left = i->op == OP_ROL ? count : spv_and(s, spv_sub(s, N(0), count), N(n - 1));
    const u32 right = spv_and(s, spv_sub(s, N(0), left), N(n - 1));
    if (n == 64) {
      const u32 w = wide(m, &v);
      return integer64(wide2(m, OpBitwiseOr, wide2(m, OpShiftLeftLogical, w, left), wide2(m, OpShiftRightLogical, w, right)), U64, 64);
    }
    const u32 l = low(m, &v), r = spv_or(s, spv_shl(s, l, left), spv_shr(s, l, right));
    return integer(n == 16 ? spv_and(s, r, N(0xffff)) : r, v.fits, 32);
  }
  case OP_BFREV: return integer(MAKE(s, OpBitReverse, T(U32_), low(m, a)), U32 | S64 | U64, 32);
  case OP_CBIT: {
    struct val v = plain(m, a, i->src[0].type);
    u32 n = MAKE(s, OpBitCount, T(U32_), low(m, &v));
    if (type_size(i->src[0].type) == 8) {
      const u32 upper = MAKE(s, OpUConvert, T(U32_), wide2(m, OpShiftRightLogical, wide(m, &v), N(32)));
      n = spv_add(s, n, MAKE(s, OpBitCount, T(U32_), upper));
    }
    return integer(n, S32 | U32 | S64 | U64, 8);
  }
  case OP_LZD: return integer(spv_sub(s, N(31), spv_glsl1(s, T(U32_), GlFindUMsb, low(m, a))), S32 | U32 | S64 | U64, 8);
  case OP_FBH: {
    u32 v = low(m, a);
    if (type_signed(i->src[0].type)) {
      if (!(a->fits & (S32 | S64))) return integer(cannot(m, "fbh of 64 bits", U32_), S32, 32);
      const u32 less = a->fits & S32 ? spv_compare(s, OpSLessThan, v, N(0)) : MAKE(s, OpSLessThan, T(BOOL_), wide(m, a), spv_u64(s, 0));
      v = spv_select(s, T(U32_), less, spv_not(s, v), v);
    }
    const u32 n = spv_glsl1(s, T(U32_), GlFindUMsb, v);
    return integer(spv_select(s, T(U32_), spv_compare(s, OpIEqual, v, N(0)), N(ONES), spv_sub(s, N(31), n)), U32 | S64 | U64, 32);
  }
  case OP_FBL: return integer(spv_glsl1(s, T(U32_), GlFindILsb, low(m, a)), U32 | S64 | U64, 32);
  case OP_BFE: {
    const u32 many = spv_and(s, low(m, a), N(31)), from = spv_and(s, low(m, b), N(31)), v = low(m, c), end = spv_add(s, many, from);
    const u32 inside = spv_compare(s, OpULessThan, end, N(32)), none = spv_compare(s, OpIEqual, many, N(0));
    const u32 drop = spv_select(s, T(U32_), inside, spv_sub(s, N(32), end), N(0));
    // (With none of them it'd be by 32: 0 comes of it in any case, below.)
    const u32 by = spv_select(s, T(U32_), inside, spv_and(s, spv_sub(s, N(32), many), N(31)), from);
    const u32 up = spv_shl(s, v, spv_and(s, drop, N(31)));
    const bool sign = type_signed(i->src[2].type);
    const u32 r = sign ? spv_sar(s, up, by) : spv_shr(s, up, by);
    return integer(spv_select(s, T(U32_), none, N(0), r), sign ? S32 | S64 : U32 | S64 | U64, 32);
  }
  case OP_BFI1: {
    const u32 ones = spv_sub(s, spv_shl(s, N(1), spv_and(s, low(m, a), N(31))), N(1));
    return integer(spv_shl(s, ones, spv_and(s, low(m, b), N(31))), U32 | S64 | U64, 32);
  }
  case OP_BFI2: {
    const u32 mask = low(m, a), first = spv_and(s, mask, spv_sub(s, N(0), mask));
    const u32 put = spv_and(s, mask, spv_mul(s, low(m, b), first)), rest = spv_and(s, spv_not(s, mask), low(m, c));
    return integer(spv_or(s, put, rest), U32 | S64 | U64, 32);
  }
  case OP_AVG: {
    const u32 bits = most_bits(a->bits, b->bits);
    if (bits <= 29) return integer(spv_sar(s, spv_add(s, spv_add(s, low(m, a), low(m, b)), N(1)), N(1)), S32 | S64, bits);
    if (bits > 60) return integer(cannot(m, "avg of 64 bits", U32_), S32, 32);
    return integer64(wide2(m, OpShiftRightArithmetic, wide2(m, OpIAdd, wide2(m, OpIAdd, wide(m, a), wide(m, b)), spv_u64(s, 1)), N(1)), S64, 33);
  }
  case OP_ADD3: {
    struct val ab = sum(m, a, b);
    return sum(m, &ab, c);
  }
  case OP_DP4A: {
    u32 r = 0;
    for (u32 k = 0; k < 4; k++) {
      u32 factor[2];
      for (u32 f = 0; f < 2; f++) {
        const u32 v = low(m, &x[1 + f]);
        factor[f] = i->src[1 + f].type == D ? MAKE(s, OpBitFieldSExtract, T(U32_), v, N(8 * k), N(8)) : spv_and(s, spv_shr(s, v, N(8 * k)), N(255));
      }
      const u32 p = spv_mul(s, factor[0], factor[1]);
      r = k == 0 ? p : spv_add(s, r, p);
    }
    struct val products = integer(r, S32 | S64, 20);
    return sum(m, a, &products);
  }
  case OP_ADDC:
  case OP_SUBB: {
    const u32 p = low(m, a), q = low(m, b), r = i->op == OP_ADDC ? spv_add(s, p, q) : spv_sub(s, p, q);
    const u32 carry = i->op == OP_ADDC ? spv_compare(s, OpULessThan, r, p) : spv_compare(s, OpULessThan, p, q);
    accumulate(m, accumulator(i, lane, 4), spv_select(s, T(U32_), carry, N(1), N(0)), N(0), runs);
    return integer(r, U32 | S64 | U64, 32);
  }
  case OP_ADD:
    if (doubles) return of_double(double2(m, OpFAdd, twice(m, a), twice(m, b)));
    if (floats) return of_single(float2(m, OpFAdd, single(m, a), single(m, b)));
    return sum(m, a, b);
  case OP_MUL:
    if (doubles) return of_double(double2(m, OpFMul, twice(m, a), twice(m, b)));
    if (floats) return of_single(float2(m, OpFMul, single(m, a), single(m, b)));
    if (type_size(i->src[0].type) == 4 && type_size(i->src[1].type) == 4 && i->src[1].file != IMM) {
      struct val half = integer(spv_and(s, low(m, b), N(0xffff)), S32 | U32 | S64 | U64, 16);
      return product(m, a, &half);
    }
    return product(m, a, b);
  case OP_MAD:
  case OP_MADM: {
    if (doubles) return of_double(fused_twice(m, twice(m, b), twice(m, c), twice(m, a)));
    if (floats) return of_single(fused(m, single(m, b), single(m, c), single(m, a)));
    struct val p = product(m, b, c);
    return sum(m, a, &p);
  }
  case OP_MAC: {
    if (doubles) return of_double(cannot(m, "mac of doubles", F64_));
    if (floats) {
      const bool halves = i->src[0].type == HF && i->src[1].type == HF && to == HF;
      const u32 raw = accumulator_bits(m, accumulator(i, lane, halves ? 2 : 4), halves ? 2 : 4, false);
      struct val was = {.type = halves ? HF : F, .is = SINGLE, .raw = raw};
      return of_single(fused(m, single(m, a), single(m, b), single(m, &was)));
    }
    const u32 r = wide2(m, OpIAdd, accumulated(m, accumulator(i, lane, 4)), long_product(m, a, b));
    if (m->exact && (m->i->saturate || m->i->cond != C_NONE)) return integer64(cannot(m, "a limited mac of integers", U64_), S64, 64);
    return integer64(r, S64, 64);
  }
  case OP_MACH:
  case OP_MACL: {
    const u32 at = accumulator(i, lane, 4), v = low(m, b);
    struct val upper = integer(type_signed(i->src[1].type) ? spv_sar(s, v, N(16)) : spv_shr(s, v, N(16)), S32 | S64, 17);
    u32 below, above;
    if (is_second(m)) {
      // The accumulator has the product by the lower half: all of it is one multiplication.
      u32 half[2];
      spv_mul_whole(s, low(m, a), v, type_signed(i->src[0].type), half);
      below = half[0], above = half[1];
    } else {
      const u32 p = wide2(m, OpShiftLeftLogical, long_product(m, a, &upper), N(16)), all = MAKE(s, OpBitcast, T(V2_), wide2(m, OpIAdd, accumulated(m, at), p));
      below = MAKE(s, OpCompositeExtract, T(U32_), all, 0), above = MAKE(s, OpCompositeExtract, T(U32_), all, 1);
    }
    accumulate(m, at, below, above, runs);
    return integer(i->op == OP_MACL ? below : above, type_signed(to) ? S32 | S64 : U32 | S64 | U64, 32);
  }
  case OP_FRC:
  case OP_RNDD:
  case OP_RNDU:
  case OP_RNDZ:
  case OP_RNDE: {
    if (!floats) return of_single(cannot(m, "rounding an integer", F32_));
    const enum spv_glsl f = i->op == OP_RNDU ? GlCeil : i->op == OP_RNDZ ? GlTrunc : i->op == OP_RNDE ? GlRoundEven : GlFloor;
    if (doubles) {
      const u32 v = twice(m, a), r = spv_glsl1(s, T(F64_), f, v);
      return of_double(i->op == OP_FRC ? double2(m, OpFSub, v, r) : r);
    }
    const u32 v = single(m, a);
    u32 r = spv_glsl1(s, T(F32_), f, v);
    if (i->op == OP_FRC) return of_single(float2(m, OpFSub, v, r));
    // (0 has the sign of what it was made of, whatever the device makes of that.)
    r = float_of(m, spv_or(s, spv_and(s, bits_of(m, r), N(0x7fffffff)), spv_and(s, bits_of(m, v), N(0x80000000))));
    return of_single(r);
  }
  case OP_SRND: {
    // (The second is a number of random bits, whatever they'd be as a float: it isn't flushed.)
    const u32 v = bits_of(m, single(m, a)), rest = spv_and(s, v, N(0x1fff)), chance = spv_and(s, b->raw != 0 && b->type == F ? b->raw : bits_of(m, single(m, b)), N(0x1fff));
    const u32 size = spv_and(s, v, N(0x7fffffff));
    const u32 stays = spv_either(s, spv_compare(s, OpUGreaterThanEqual, size, N(0x7f800000)), spv_compare(s, OpULessThan, size, N(0x38800000)));
    const u32 up = spv_select(s, T(U32_), spv_compare(s, OpUGreaterThan, rest, chance), N(0x2000), N(0));
    return of_single(float_of(m, spv_select(s, T(U32_), stays, v, spv_add(s, spv_and(s, v, N(~0x1fffu)), up))));
  }
  case OP_MATH: return math(m, a, b, doubles);
  }
  return integer(cannot(m, "that isn't translated", U32_), S32, 32);
}

// ------------------------------------------------------------ a whole one

/** Which of the first two sources: sel and csel, whose results are made of each for itself, and one of them is taken. */
static u32 choose(struct making *m, struct val *x, u32 chosen) {
  struct spirv *const s = m->s;
  const struct inst *const i = m->i;
  struct val *const a = &x[0], *const b = &x[1];
  u32 first;
  if (i->op == OP_CSEL) {
    struct val zero = x[2].is == WHOLE ? integer(N(0), S32 | U32 | S64 | U64, 1) : x[2].is == DOUBLE ? of_double(spv_f64(s, 0)) : of_single(spv_f32(s, 0));
    first = holds_for(m, i->cond, &x[2], &zero);
  } else if (i->cond == C_NONE) first = chosen;
  else {
    first = holds_for(m, i->cond, a, b);
    // The number, if the other is none.
    if (a->is != WHOLE || b->is != WHOLE) first = spv_select(s, T(BOOL_), spv_either(s, is_none(m, a), is_none(m, b)), is_none(m, b), first);
  }
  const u32 type = T(type_size(i->dst.type) == 8 ? U64_ : U32_);
  return spv_select(s, type, first, finish(m, *a, C_NONE, NULL), finish(m, *b, C_NONE, NULL));
}

/** What comes of a lane: its result as it's written, what an accumulator has above that, and whether the condition holds. */
struct done {
  u32 raw, high, yes;
};
/** chosen: of a sel with a predicate, whether it's the first source. */
static struct done lane_done(struct making *m, u32 n, u32 runs, u32 chosen) {
  struct spirv *const s = m->s;
  const struct inst *const i = m->i;
  const bool compares = i->op == OP_CMP || i->op == OP_CMPN, chooses = i->op == OP_SEL || i->op == OP_CSEL;
  const bool conditional = i->cond != C_NONE && !chooses, null = is_null(&i->dst), acc = is_acc(&i->dst) && !type_float(i->dst.type);
  const u32 size = type_size(i->dst.type);
  struct done d = {.high = N(0)};
  struct val x[3] = {0};
  for (u32 k = 0; k < i->sources; k++)
    if (k == 0 || !is_null(&i->src[k])) x[k] = read(m, k, n);
    else x[k] = i->op == OP_MATH ? of_single(spv_f32(s, 0)) : integer(N(0), S32 | U32 | S64 | U64, 1);
  if (compares) {
    d.yes = holds_for(m, i->cond, &x[0], &x[1]);
    if (i->op == OP_CMPN && (i->cond == C_GE || i->cond == C_L)) d.yes = spv_either(s, d.yes, is_none(m, &x[1]));
    if (!null)
      d.raw = size == 8 ? spv_select(s, T(U64_), d.yes, spv_u64(s, ~0ull), spv_u64(s, 0)) : spv_select(s, T(U32_), d.yes, N((u32)(~0ull >> (64 - 8 * size))), N(0));
    if (acc) d.high = spv_select(s, T(U32_), d.yes, N(ONES), N(0));
  } else if (chooses) {
    if (i->op == OP_SEL && i->cond == C_NONE && chosen == 0) chosen = cannot(m, "sel without a condition or a predicate", BOOL_);
    d.raw = choose(m, x, chosen);
    if (acc) d.high = cannot(m, "sel to an accumulator", U32_);
  } else {
    struct val r = compute(m, x, n, runs);
    if (acc && size == 4)
      d.high = r.is != WHOLE ? N(0) : r.fits == 0 ? cannot(m, "an accumulator's upper bits", U32_) : MAKE(s, OpCompositeExtract, T(U32_), MAKE(s, OpBitcast, T(V2_), wide(m, &r)), 1);
    d.raw = finish(m, r, conditional ? i->cond : C_NONE, &d.yes);
  }
  if (acc && size < 4 && !compares) d.high = type_signed(i->dst.type) ? spv_sar(s, narrowed(m, d.raw, size, true), N(31)) : N(0);
  return d;
}
/** All lanes from one to another, by whoever does them all: one after the other, and written once they're all known. runs: which do (0: it does). */
static void lanes_done(struct making *m, u32 from, u32 to, const u32 *runs) {
  struct gc *const g = m->g;
  struct spirv *const s = m->s;
  const struct inst *const i = m->i;
  const bool conditional = i->cond != C_NONE && i->op != OP_SEL && i->op != OP_CSEL;
  const bool through = i->op == OP_MATH && (i->function == M_INVM || i->function == M_RSQRTM);
  const bool acc = is_acc(&i->dst) && !type_float(i->dst.type);
  const u32 size = type_size(i->dst.type), flag = (ARF0 + FLAGS) / 4 + (i->flag >> 1), shift = (i->flag & 1) * 16 + i->first;
  const u32 flags = i->op == OP_SEL && i->predicate != P_NONE ? gc_get(g, flag) : 0;
  u32 holding = N(0), mask = N(0);
  struct done d[LANES];
  for (u32 n = from; n < to; n++) {
    u32 chosen = 0;
    if (flags != 0) {
      chosen = spv_compare(s, OpINotEqual, spv_and(s, flags, N(shift + n < 32 ? BIT(shift + n) : 0)), N(0));
      if (i->inverse) chosen = spv_never(s, chosen);
    }
    d[n] = lane_done(m, n, runs[n], chosen);
    if (shift + n >= 32) continue;
    if (conditional) holding = spv_or(s, holding, spv_select(s, T(U32_), d[n].yes, N(BIT(shift + n)), N(0)));
    if (conditional || through) mask = spv_or(s, mask, runs[n] == 0 ? N(BIT(shift + n)) : spv_select(s, T(U32_), runs[n], N(BIT(shift + n)), N(0)));
  }
  for (u32 n = from; n < to && !is_null(&i->dst); n++) {
    const i32 at = eu_lane(g->who, i, &i->dst, false, n);
    if (at < 0) continue;
    gc_put(g, at, size, d[n].raw, runs[n]);
    if (acc && at < ARF0 + ACC + 128 && size < 8) gc_put(g, ARF0 + ACC_HIGH + ((at - ARF0 - ACC) & ~3), 4, d[n].high, runs[n]);
  }
  if ((conditional || through) && shift < 32) {
    if (through) holding = mask;
    const u32 was = gc_get(g, flag);
    gc_set(g, flag, spv_or(s, spv_and(s, was, spv_not(s, mask)), spv_and(s, holding, mask)), 0);
  }
}
/** By each lane for itself (gpu_code_lane.c). What lanes had that don't run is only kept if somebody wants it. */
static void own_done(struct making *m, const struct gc_step *step) {
  struct gc *const g = m->g;
  struct spirv *const s = m->s;
  const struct inst *const i = m->i;
  const bool through = i->op == OP_MATH && (i->function == M_INVM || i->function == M_RSQRTM);
  const u32 active = gl_runs(g, i), predicate = i->op == OP_SEL ? 0 : gl_predicate(g, i);
  const u32 parts[2] = {step->idle_kept ? active : 0, step->off_kept ? predicate : 0}, of_flags[2] = {step->idle_flags ? active : 0, step->off_flags ? predicate : 0};
  const u32 runs = parts[0] != 0 && parts[1] != 0 ? spv_both(s, parts[0], parts[1]) : parts[0] | parts[1];
  const u32 changes = of_flags[0] != 0 && of_flags[1] != 0 ? spv_both(s, of_flags[0], of_flags[1]) : of_flags[0] | of_flags[1];
  const struct done d = lane_done(m, 0, runs, i->op == OP_SEL && i->predicate != P_NONE ? gl_predicate(g, i) : 0);
  if (m->cannot != NULL) return;
  if (!is_null(&i->dst)) {
    i32 at[LANES];
    gl_places(g, i, &i->dst, false, at);
    gl_write(g, at, type_size(i->dst.type), d.raw, runs);
    if (is_acc(&i->dst) && !type_float(i->dst.type) && type_size(i->dst.type) < 8) {
      for (u32 n = 0; n < LANES; n++) at[n] = at[n] < 0 || at[n] >= ARF0 + ACC + 128 ? -1 : ARF0 + ACC_HIGH + ((at[n] - ARF0 - ACC) & ~3);
      gl_write(g, at, 4, d.high, runs);
    }
  }
  if (through) gl_set_flag(g, i, spv_bool(s, true), changes);
  else if (gc_sets_flags(i)) gl_set_flag(g, i, d.yes, changes);
}

bool gc_alu_floats(const struct inst *i) {
  if (i->form == FORM_SEND || i->form == FORM_BRANCH || i->form == FORM_NOP || i->op == OP_SYNC) return false;
  bool any = type_float(i->dst.type), same = true;
  for (u32 k = 0; k < i->sources; k++) {
    any |= type_float(i->src[k].type);
    same &= i->src[k].type == i->dst.type;
  }
  return any && !(i->op == OP_MOV && same && !i->saturate && i->cond == C_NONE);
}
static const char *make(struct gc *g, const struct gc_step *step, bool really) {
  const struct inst *const i = &step->i;
  const struct gpu_can *const can = g->a->can;
  struct making made = {.g = g, .s = &g->s, .i = i, .step = really ? step : NULL, .cr0 = step->cr0}, *const m = &made;
  if (i->dst.indirect) return "a destination by an address register isn't translated";
  if (i->dst.file == ARF && i->dst.nr >> 4 != A_NULL && i->dst.nr >> 4 != A_ACC && i->dst.nr >> 4 != A_FLAG && i->dst.nr >> 4 != A_ADDRESS)
    return "a special register is written to";
  bool doubles = i->dst.type == DF, halves = i->dst.type == HF || i->dst.type == BF;
  for (u32 k = 0; k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    if (o->file == IMM) continue;
    if (o->indirect) return "a source by an address register isn't translated";
    if (o->file == ARF && (o->nr >> 4 == A_IP || o->nr >> 4 == A_TIME || o->nr >> 4 == A_NOTIFY)) return "a register that changes by itself is read";
    doubles |= o->type == DF;
    halves |= o->type == HF || o->type == BF;
  }
  if (gc_alu_floats(i)) {
    const u32 round = m->cr0 >> CR_ROUND & 3;
    if (round != (g->cr0 >> CR_ROUND & 3)) return "floats are rounded another way there than elsewhere";
    if (round != 0 && (round != 3 || !can->to_zero32 || (halves && !can->to_zero16) || (doubles && !can->to_zero64))) return "the device doesn't round so";
    // What the module's flushed by itself, and what by hand.
    const bool keep = m->cr0 & CR_KEEP_F, module_keeps = g->cr0 & CR_KEEP_F;
    if (keep && (!module_keeps || !can->keeps32)) return "the device doesn't keep denormals there";
    m->flush = !keep && (module_keeps || !can->flushes32);
    m->flush_half = !(m->cr0 & CR_KEEP_HF);
    if (doubles) {
      const bool keep_twice = m->cr0 & CR_KEEP_DF, module_twice = g->cr0 & CR_KEEP_DF;
      if (!can->float64) return "the device has no floats of 64 bits";
      if (keep_twice && (!module_twice || !can->keeps64)) return "the device doesn't keep denormals of 64 bits there";
      m->flush_twice = !keep_twice && (module_twice || !can->flushes64);
      // (eu_slow.c has all of an instruction with a double go by what cr0 says of doubles.)
      if (!keep_twice != !keep) return "cr0 has denormals of 32 and of 64 bits apart, and an instruction has both";
    }
  }
  const bool sums = i->op != OP_SEL && i->op != OP_CSEL && i->op != OP_CMP && i->op != OP_CMPN;
  m->exact = sums && !type_float(i->dst.type) && (i->saturate || (i->cond != C_NONE && i->cond != C_Z && i->cond != C_NZ) || is_acc(&i->dst));
  // An integer that becomes a float does so whole.
  m->exact |= sums && type_float(i->dst.type);
  const u32 body = g->s.part[BODY].n, marks = g->s.part[MARKS].n;
  m->own = g->lane && gl_own(g, step);
  if (m->own) own_done(m, step);
  else {
    // (Who runs is known before anything's written: the first half may write the flag.)
    u32 runs[LANES];
    for (u32 n = 0; n < i->lanes; n++) runs[n] = gc_runs(g, i, n, i->op != OP_SEL);
    lanes_done(m, 0, step->halves ? 16 : i->lanes, runs);
    if (step->halves) lanes_done(m, 16, 32, runs);
  }
  if (!really) {
    g->s.part[BODY].n = body;
    g->s.part[MARKS].n = marks;
  }
  return m->cannot;
}
const char *gc_alu_cannot(const struct gc *g, const struct inst *i, u32 cr0) {
  // It's made, for one lane, and taken back again.
  struct gc_step step = {.i = *i, .cr0 = cr0};
  step.i.lanes = 1;
  return make((struct gc *)(uintptr_t)g, &step, false);
}
void gc_alu(struct gc *g, const struct gc_step *step) {
  const char *const why = make(g, step, true);
  if (why != NULL) gc_fail(g, "%s", why);
}

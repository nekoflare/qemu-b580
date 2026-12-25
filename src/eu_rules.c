// What the execution unit doesn't do as it's written: types that don't go
// together, regions it can't read or write, and so on. The card says nothing of
// these: the instruction does something else, or the thread hangs. They're
// those rules of Mesa's gen_validate.cpp that hold for Xe2, which has them
// from the PRM's chapters on regions and on each instruction, and
// brw_workaround.cpp.
#include "eu.h"

static bool null(const struct operand *o) { return o->file == ARF && o->nr >> 4 == A_NULL && !o->indirect; }
static bool acc(const struct operand *o) { return o->file == ARF && o->nr >> 4 == A_ACC && !o->indirect; }
static bool byte(u32 t) { return type_size(t) == 1 && !(t & 16); }
static bool vector(u32 t) { return (t & 16) != 0; }
static bool scalar(const struct operand *o) { return o->vstride == 0 && o->width == 1 && o->hstride == 0; }
static bool packed(u32 v, u32 w, u32 h) { return v == w && (v == 1 ? h == 0 : h == 1); }
static bool linear(const struct operand *o) { return o->vstride == o->width * o->hstride || (o->hstride == 0 && o->width == 1); }
/** Reads its second source: not all of math's do. */
static bool second(const struct inst *i) {
  if (i->sources < 2) return false;
  return i->op != OP_MATH || i->function == M_POW || i->function == M_INVM || (i->function >= M_IDIV && i->function <= M_IREM);
}
/** What it computes with for an operand of a type. */
static u32 computes(u32 t) {
  switch (t) {
  case VF:
  case BF: return F;
  case Q:
  case UQ: return Q;
  case D:
  case UD: return D;
  case HF:
  case F:
  case DF: return t;
  }
  return W;
}
static bool mixed_pair(u32 a, u32 b) { return (a == F && b == HF) || (a == HF && b == F); }
static bool mixed_halves(const struct inst *i) {
  const u32 d = i->dst.type, a = i->src[0].type;
  if (!second(i) || null(&i->src[1])) return mixed_pair(a, d);
  return mixed_pair(a, i->src[1].type) || mixed_pair(a, d) || mixed_pair(i->src[1].type, d);
}
static u32 execution_type(const struct inst *i) {
  const u32 a = computes(i->src[0].type);
  if (!second(i) || null(&i->src[1])) return a == HF ? i->dst.type : a;
  const u32 b = computes(i->src[1].type);
  if (mixed_pair(a, b) || mixed_pair(a, i->dst.type) || mixed_pair(b, i->dst.type)) return F;
  if (a == b) return a;
  static const u8 ORDER[] = {Q, D, W, DF};
  for (u32 k = 0; k < COUNT(ORDER); k++)
    if (a == ORDER[k] || b == ORDER[k]) return ORDER[k];
  return a;
}
static bool multiplies(const struct inst *i) {
  return i->op == OP_MUL || i->op == OP_MAC || i->op == OP_MACH || i->op == OP_MACL || i->op == OP_MAD;
}

// ------------------------------------------------------ types and registers

static const char *types(const struct inst *i) {
  const u32 d = i->dst.type;
  const struct operand *const s = i->src;
  if (d == BAD_TYPE) return "its destination's type is none of Xe2's";
  for (u32 k = 0; k < i->sources; k++)
    if (s[k].type == BAD_TYPE && !(k == 1 && !second(i))) return "a source's type is none of Xe2's";
  if (i->sources == 3) {
    if (byte(s[1].type) || byte(s[2].type)) return "bytes can only be source 0";
    for (u32 k = 0; k < 3; k++)
      if (s[k].file == IMM && i->op == OP_BFI2) return "bfi2 takes no immediates";
    if (i->op == OP_MAD && (d == D || d == UD) && s[2].type != W && s[2].type != UW)
      return "of a mad of dwords source 2 has to be words";
  } else if (second(i) && !null(&s[1]) && byte(s[1].type)) return "bytes can only be source 0";
  if (i->op == OP_SRND && (d != HF || s[0].type != F || s[1].type != F)) return "srnd makes hf of f";
  if (i->sources == 3 || i->lanes == 1) return NULL;

  const u32 a = s[0].type, b = second(i) && !null(&s[1]) ? s[1].type : a, h = i->dst.hstride, size = type_size(d);
  // A move of bits: bytes may lie next to each other then.
  const bool raw = i->op == OP_MOV && !i->saturate && !s[0].negate && !s[0].abs && !vector(a) &&
                   (d == a || (!type_float(d) && !type_float(a) && (d & 3) == (a & 3)));
  if (byte(d) && h == 1 && !raw) return "bytes one next to the other can only be moved to, not computed (stride 2 or 4)";
  if ((byte(d) && (type_size(a) == 8 || type_size(b) == 8)) || (size == 8 && (byte(a) || byte(b))))
    return "there's no conversion between bytes and 64 bits";
  if (d != a || d != b) {
    if (d == HF && (type_size(a) == 8 || type_size(b) == 8)) return "there's no conversion of 64 bits to hf";
    if (size == 8 && (a == HF || b == HF)) return "there's no conversion of hf to 64 bits";
    const bool to = d == HF && (!type_float(a) || !type_float(b)), from = !type_float(d) && (a == HF || b == HF);
    if (to || from) {
      if (h * size != 4) return "between hf and integers results have to be a dword from each other";
      if (i->dst.sub % 4 != 0) return "between hf and integers results have to be at whole dwords";
    } else if (d == HF && (a != HF || b != HF) && h != 2 && !(mixed_halves(i) && h == 1 && i->dst.sub % 16 == 0))
      return "hf that's converted to has to be of stride 2, or packed from a sixteenth byte on";
  }
  const u32 e = type_size(execution_type(i));
  bool brains = d == BF, all = d == BF;
  for (u32 k = 0; k < i->sources; k++) {
    brains |= s[k].type == BF;
    all &= s[k].type == BF;
  }
  if (!mixed_halves(i) && !(brains && !all) && e > size) {
    if (!(byte(d) && raw) && h * size < e) return "results have to be as far apart as what it computes with is large";
    if (!i->dst.indirect && i->dst.sub % e != 0 && !(byte(d) && i->dst.sub % e == 1))
      return "its destination doesn't lie at a multiple of the size it computes with";
  }
  return NULL;
}

static const char *regions(const struct inst *i) {
  if (i->form != FORM_ONE && i->form != FORM_TWO) return NULL;
  const u32 sources = second(i) ? 2 : 1;
  for (u32 k = 0; k < sources; k++) {
    const struct operand *const o = &i->src[k];
    if (o->file == IMM || null(o)) continue;
    const u32 size = type_size(o->type), v = o->vstride, w = o->width, h = o->hstride;
    if (i->lanes < w) return "a row of a source is wider than the instruction";
    if (w == 1 && h != 0) return "a row of one has a horizontal stride";
    if (v != VXH) {
      if (i->lanes == w && h != 0 && v != w * h) return "of a single row the vertical stride has to be its width times the horizontal one";
      if (i->lanes == 1 && w == 1 && (v != 0 || h != 0)) return "one lane reads by <0;1,0>";
      // (The PRM wants a scalar to be <0;1,0>. Intel's own compiler writes <0;16,0>, too, so the card takes it.)
    }
    if (o->file != GRF || o->indirect) continue;
    u32 last = 0;
    for (u32 y = 0; y < i->lanes / w; y++) {
      const u32 row = o->sub + y * v * size;
      if ((row + (w - 1) * h * size + size - 1) / GRF_BYTES != row / GRF_BYTES) return "a row of a source goes over the end of a register";
      if (row + (w - 1) * h * size > last) last = row + (w - 1) * h * size;
    }
    if (last >= 2 * GRF_BYTES) return "a source spans more than two registers";
  }
  if (i->dst.hstride == 0) return "its destination's stride is 0";
  if (null(&i->dst) || i->dst.file != GRF || i->dst.indirect) return NULL;
  const u32 step = i->dst.hstride * type_size(i->dst.type), last = (i->lanes - 1u) * step + i->dst.sub;
  if (last >= 2 * GRF_BYTES) return "its destination spans more than two registers";
  if (i->op == OP_MATH && last >= GRF_BYTES) {
    u32 lower = 0;
    for (u32 n = 0; n < i->lanes; n++) lower += i->dst.sub + n * step < GRF_BYTES;
    if (lower * 2 != i->lanes) return "math has to write as many lanes to its second register as to the first";
  }
  return NULL;
}

/** Floats, and 64 bits: each lane has to stay where it is within registers. */
static const char *lanes_stay(const struct inst *i) {
  if (i->form != FORM_ONE && i->form != FORM_TWO) return NULL;
  const u32 d = i->dst.type, sources = second(i) ? 2 : 1;
  const struct operand *const s = i->src;
  const bool dwords = i->op == OP_MUL && (s[0].type == D || s[0].type == UD) && (s[1].type == D || s[1].type == UD);
  const bool twice = type_size(d) == 8 || type_size(execution_type(i)) == 8 || dwords;
  for (u32 k = 0; k < sources; k++) {
    const struct operand *const o = &s[k];
    if (o->file == IMM || null(o)) continue;
    const u32 size = type_size(o->type);
    // (Mesa's validator doesn't let packed halves become floats, or the other way round. Intel's own compiler does it all the time.)
    if (i->op == OP_MOV && ((d == F && o->type == HF) || (d == HF && o->type == F)) && !o->indirect && linear(o)) continue;
    if (o->indirect && o->vstride == VXH && (type_float(o->type) || size == 8))
      return "floats and 64 bits can't be read by an address for each lane";
    if (!(type_float(d) && d != BF) && !twice) continue;
    if (!o->indirect && o->type != BF && !scalar(o)) {
      const u32 step = (o->hstride != 0 ? o->hstride : o->vstride) * size, to = i->dst.hstride * type_size(d);
      if (!linear(o) || (i->lanes > 1 && (step != to || o->sub != i->dst.sub)))
        return "of floats and of 64 bits a source's lanes have to lie as the destination's do (or be one for all)";
    }
    if ((o->file == ARF && !o->indirect && !acc(o)) || (i->dst.file == ARF && !null(&i->dst) && !acc(&i->dst) && i->dst.nr >> 4 != A_ADDRESS))
      return "with floats and 64 bits only accumulators can be used of the special registers";
  }
  return NULL;
}

/** Words and bytes: the table of the PRM's "Register Region Restrictions" that's new with Xe2. */
static const char *narrow_lanes(const struct inst *i) {
  if (i->form != FORM_ONE && i->form != FORM_TWO && i->form != FORM_THREE) return NULL;
  const u32 to = type_size(i->dst.type), step = i->dst.hstride, at = i->dst.sub / to;
  for (u32 k = 0; k < 2 && k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    if (o->file != GRF) continue;
    const u32 v = o->vstride, w = o->width, h = o->hstride, size = type_size(o->type), from = o->sub / size;
    const bool each = o->indirect && v == VXH && w == 1, rows = o->indirect && v == VXH && w != 1;
    if (to >= 4 || size >= 4 || (to == 2 && step > 1) || (to == 1 && step > 2) || (k == 0 && each)) continue;
    const u32 stride = w == 1 ? v : h;
    const bool even = w == 1 || h * w == v || rows;
    const bool whole = (to == 2 && at % 2 == 0) || (to == 1 && at % 4 == 0);
    bool good = false;
    if (even || whole) {
      if (size == 2 && to == 2) good = stride < 2 || (stride == 2 && even && at % 16 == from / 2);
      else if (size == 2 && step == 2) good = stride < 2 || (stride == 2 && even && at % 32 == from);
      else if (k == 0 && size == 1 && to == 2)
        good = stride < 4 || (stride == 4 && even && 2 * at % 16 == from / 2) || (stride == 8 && even && 2 * at % 8 == from / 4);
      else if (k == 0 && size == 1 && step == 2)
        good = stride < 4 || (stride == 4 && even && at % 32 == from / 2) || (stride == 8 && even && at % 16 == from / 4);
      else if (k == 0 && size == 1 && step == 1 && w != 2)
        good = stride < 2 || (stride == 2 && even && at % 32 == from / 2) || (stride == 4 && even && at % 16 == from / 4);
      else if (k == 0 && size == 1 && step == 1)
        good = (h <= 1 && v < 4) || (h == 2 && v < 2) || (h == 1 && v == 4 && at % 32 == 2 * (from / 4) && from % 2 == 0) ||
               (h == 2 && v == 4 && at % 32 == from / 2) || (h == 4 && v == 8 && at % 16 == from / 4);
    }
    if (!good) return "words and bytes of a source can't be brought to where the destination has them (convert by way of dwords)";
  }
  return NULL;
}

static const char *small_floats(const struct inst *i) {
  if (i->op == OP_SRND || i->op == OP_DPAS) return NULL;
  u32 brains = 0;
  const u32 sources = i->sources > 1 && !second(i) ? 1 : i->sources, d = i->dst.type, h = i->dst.hstride;
  for (u32 k = 0; k < sources; k++) brains += i->src[k].type == BF;
  if (brains == sources && d == BF) return "bf alone can't be computed with: some operand has to be f";
  if (brains != 0 || d == BF) {
    if (i->lanes > 16) return "with bf there can be 16 lanes";
    if (multiplies(i) && i->src[sources - 1].type == BF) return "of a product the last source can't be bf";
    if (d == BF && h == 1 && i->dst.sub != 0 && i->dst.sub != 32) return "bf that's packed goes to a register's beginning, or its middle";
    if (d == BF && h != 1 && (h != 2 || i->dst.sub > 2)) return "bf goes to every word or every second one, from a register's beginning on";
    for (u32 k = 0; k < sources; k++) {
      const struct operand *const o = &i->src[k];
      if (o->type != BF || o->file == IMM) continue;
      if (scalar(o)) return "bf can't be one for all lanes";
      if (k < 2 && !packed(o->vstride, o->width, o->hstride)) return "bf that's read has to be packed";
      if (o->sub != 0 && o->sub != 32) return "bf that's read has to begin at a register's beginning, or its middle";
    }
  }
  if (sources == 3 || !mixed_halves(i)) return NULL;
  if (i->src[0].indirect || (sources > 1 && i->src[1].indirect)) return "f and hf together can't be read by an address register";
  if (d != HF || h != 1) return NULL;
  if (i->lanes > (i->op == OP_MOV ? 16 : 8)) return "f and hf that become packed hf can be 8 lanes, or 16 of a mov";
  if (i->lanes > 1 && i->dst.sub % 16 != 0) return "f and hf that become packed hf have to go to a sixteenth byte";
  return NULL;
}

// ------------------------------------------------------- each instruction's

static const char *own(const struct inst *i, u32 grfs) {
  const struct operand *const s = i->src;
  const u32 d = i->dst.type, a = s[0].type, b = s[1].type;
  switch (i->op) {
  case OP_MUL: {
    const bool dword = !type_float(execution_type(i)) && type_size(execution_type(i)) == 4;
    if (dword && ((type_size(a) < 4 && (s[0].negate || s[0].abs)) || (type_size(b) < 4 && s[1].file != IMM && (s[1].negate || s[1].abs))))
      return "a dword times something smaller can't have a minus or an absolute value on the smaller one";
    if (type_float(d) && (!type_float(a) || !type_float(b))) return "a product of integers can't be a float";
    if ((!type_float(a) && acc(&s[0])) || (!type_float(b) && acc(&s[1]))) return "an accumulator can't be a factor of integers";
    if (!type_float(b) && type_size(a) < 4 && type_size(b) == 4) return "of a dword and a word the dword has to be source 0";
    if ((a == D || a == UD || b == D || b == UD) && type_size(d) <= 4 && !type_float(d) && !byte(d) && (i->saturate || i->cond != C_NONE))
      return "a product with a dword can't be limited or set flags, if it's no larger";
    if (type_size(a) == 4 && type_size(b) == 4 && !type_float(a) && !type_float(b) && s[1].file != IMM)
      return "it multiplies 32 by 16 bits only: the upper half of source 1 is left out (take mul with uw, and macl or mach)";
    break;
  }
  case OP_CMP:
  case OP_CMPN:
    if (i->cond == C_NONE) return "a comparison without a condition";
    break;
  case OP_SEL:
    if ((i->cond != C_NONE) == (i->predicate != P_NONE)) return "sel has either a condition or a predicate";
    break;
  case OP_CSEL:
    if (i->predicate != P_NONE) return "csel can't have a predicate";
    if (i->cond == C_NONE) return "csel without a condition";
    if (d != F && d != HF && d != D && d != UD && d != W && d != UW) return "csel is of f, hf, dwords and words";
    for (u32 k = 0; k < 3; k++)
      if (type_float(s[k].type) != type_float(d) || type_size(s[k].type) != type_size(d)) return "csel's operands have to be of a kind and a size";
    break;
  case OP_MATH: {
    if (i->function == 0 || i->function == 8 || i->function == 9) return "math has no such function on Xe2";
    if (i->function == M_POW) return "math has no pow since Xe-HPG: take log, mul and exp";
    if (i->function >= M_IDIV && i->function <= M_IREM) return "math doesn't divide integers since Xe-HPG";
    const bool macro = i->function == M_INVM || i->function == M_RSQRTM;
    if (a != F && a != HF && !(macro && a == DF)) return "math is of f and hf";
    if (a != d || (second(i) && b != a)) return "math's types have to be the same";
    if (i->dst.file != GRF) return "math can only write to general registers";
    if (acc(&s[0]) || (second(i) && acc(&s[1]))) return "math can't read accumulators";
    if (i->lanes > 1 && ((a == HF && scalar(&s[0])) || (second(i) && b == HF && scalar(&s[1]))))
      return "math can't take one hf for all lanes (Wa_22016140776)";
    break;
  }
  case OP_BFN:
    for (u32 k = 0; k < 3; k++)
      if (s[k].type != UD && s[k].type != UW && s[k].type != D && s[k].type != W) return "bfn is of dwords and words";
    break;
  case OP_AVG:
    if (type_float(d) || type_float(a) || type_float(b) || type_size(d) == 8 || type_size(a) == 8 || type_size(b) == 8)
      return "avg is of integers, up to 32 bits";
    break;
  case OP_ADD:
    if (type_float(a) != type_float(b)) return "a float and an integer can't be added";
    break;
  case OP_ROL:
  case OP_ROR:
    if (d != a || (d != UD && d != UW && d != UQ)) return "rol and ror are of uw, ud and uq";
    break;
  case OP_AND:
  case OP_OR:
  case OP_XOR:
  case OP_NOT:
    if (type_float(d) || type_float(a) || (i->op != OP_NOT && type_float(b))) return "logic is of integers";
    if (s[0].abs || (i->op != OP_NOT && s[1].file != IMM && s[1].abs)) return "logic has no absolute values";
    if ((s[0].negate && acc(&s[0])) || (i->op != OP_NOT && s[1].negate && acc(&s[1]))) return "logic can't turn an accumulator's bits around";
    if (i->cond == C_O || i->cond == C_U) return "logic has no such condition";
    break;
  case OP_BFI2:
    if (i->cond != C_NONE || i->saturate) return "bfi2 has no conditions, and can't be limited";
    if ((d != D && d != UD) || a != d || b != d || s[2].type != d) return "bfi2 is of dwords, all the same";
    break;
  case OP_ADD3:
    for (u32 k = 0; k < 3; k++)
      if (type_float(s[k].type) || type_size(s[k].type) == 1 || type_size(s[k].type) == 8) return "add3 is of words and dwords";
    if (type_float(d) || type_size(d) == 1 || type_size(d) == 8) return "add3 is of words and dwords";
    break;
  case OP_DP4A:
    if (acc(&s[0]) && acc(&s[1])) return "dp4a can have one accumulator";
    break;
  case OP_DPAS: {
    if (i->depth != 8) return "the systolic array is 8 deep";
    if (i->lanes != 16) return "dpas has 16 lanes on Xe2";
    if (s[1].file != GRF || s[2].file != GRF) return "dpas's sources 1 and 2 have to be general registers";
    if (s[1].sub != 0) return "dpas's source 1 has to begin at a register's beginning";
    if (i->part1 > 2 || i->part2 > 2) return "dpas has no such numbers";
    const u32 x = s[1].type, y = s[2].type;
    if (type_float(d)) {
      if ((x != HF && x != BF) || x != y) return "dpas of floats is of hf, or of bf";
      if ((d != F && d != x) || (a != F && a != x)) return "dpas of floats gives f, or what it's of";
    } else {
      if ((d != D && d != UD) || (a != D && a != UD) || !byte(x) || !byte(y)) return "dpas of integers makes dwords of bytes";
      if (d == UD && (a != UD || x != UB || y != UB)) return "an unsigned dpas has to be unsigned throughout";
    }
    if (i->dst.sub % (16 * type_size(d)) != 0 || (s[0].file == GRF && s[0].sub % (16 * type_size(a)) != 0))
      return "dpas's rows have to begin where a row can";
    // Its rows are done one after the other (brw_reg_allocate.cpp says so).
    const u32 to = i->dst.nr * 64u + i->dst.sub, end = to + i->repeat * 16u * type_size(d);
    const u32 of[3] = {s[0].nr * 64u + s[0].sub, s[1].nr * 64u, s[2].nr * 64u + s[2].sub};
    const u32 many[3] = {i->repeat * 16u * type_size(a), 8 * 64, i->repeat * 32u};
    for (u32 k = s[0].file == GRF ? 0 : 1; k < 3 && i->repeat > 1; k++)
      if (of[k] < end && to < of[k] + many[k] && !(k == 0 && of[0] == to && many[0] == end - to))
        return "dpas writes a row where it still has to read what's for those after it";
    if (i->dst.nr + i->repeat * 16 * type_size(d) / 64 > grfs || s[2].nr + i->repeat / 2 > grfs || s[1].nr + 8u > grfs) return "dpas reads or writes beyond the last register";
    break;
  }
  }
  return NULL;
}

static const char *sends(const struct inst *i, u32 grfs) {
  const struct operand *const s = i->src;
  if (s[0].file != GRF) return "a message's payload has to be in general registers";
  if (s[1].file != GRF && !null(&s[1])) return "a message's second payload has to be in general registers, or null";
  if (i->descriptor_in_a0) return NULL;
  const u32 many = i->descriptor >> 25 & 15, back = i->descriptor >> 20 & 31;
  const u32 more = i->bindless || !i->extended_in_a0 ? i->second_length : 0;
  if (many == 0) return "a message without a payload";
  if (s[0].nr + many > grfs || (s[1].file == GRF && s[1].nr + more > grfs)) return "a message's payload goes beyond the last register";
  if (i->dst.file == GRF && i->dst.nr + back > grfs) return "what comes back goes beyond the last register";
  if (s[1].file == GRF && more != 0 && s[0].nr < s[1].nr + more && s[1].nr < s[0].nr + many) return "a message's two payloads overlap";
  if (null(&s[1]) && more != 0) return "a message's second payload has a length, and is null";
  return NULL;
}

const char *eu_refuses(const struct inst *i, u32 grfs) {
  if (i->form == FORM_NOP || i->op == OP_SYNC) return NULL;
  if (i->first % i->lanes != 0 && i->first != 0) return "its first lane isn't a multiple of how many it has";
  if (i->first + i->lanes > LANES) return "it has lanes beyond the 32nd";
  const bool flags = i->predicate != P_NONE || (i->cond != C_NONE && i->op != OP_SEL && i->op != OP_CSEL);
  if (flags && (i->flag & 1) * 16u + i->first + i->lanes > 32) return "its lanes have no flags there: a flag register has 32";
  if (i->form == FORM_SEND) return sends(i, grfs);
  if (i->form == FORM_BRANCH) return NULL;
  const char *why;
  i32 end;
  if (i->dst.file == GRF && !i->dst.indirect && i->dst.nr >= grfs) return "its destination is beyond the last register";
  if (i->dst.file == ARF && i->dst.nr >> 4 != A_NULL && eu_place(&i->dst, grfs, &end) < 0) return "its destination is no register of Xe2's";
  for (u32 k = 0; k < i->sources; k++) {
    const struct operand *const o = &i->src[k];
    if (o->file == GRF && !o->indirect && o->nr >= grfs) return "a source is beyond the last register";
    if (o->file == ARF && o->nr >> 4 != A_NULL && eu_place(o, grfs, &end) < 0) return "a source is no register of Xe2's";
    const bool needed = k == 0 || i->sources == 3 || second(i);
    // (Intel's compiler has an add of null to null, which is only there to be waited for.)
    if (needed && null(o) && !(k == 0 && null(&i->dst)) && i->form != FORM_DPAS && i->form != FORM_THREE) return "a source is null";
    if (o->file != IMM || !vector(o->type) || i->form == FORM_THREE) continue;
    if (i->dst.sub % 16 != 0) return "a vector immediate has to go to a sixteenth byte";
    if (type_size(i->dst.type) * i->dst.hstride != (o->type == VF ? 4u : 2u))
      return "results of a vector immediate have to be a word from each other (a dword of vf)";
  }
  if (i->form == FORM_THREE) {
    if (i->dst.file != GRF && !acc(&i->dst) && !null(&i->dst)) return "with three sources the destination has to be a general register or an accumulator";
    for (u32 k = 0; k < 3; k++)
      if (type_float(i->dst.type) != type_float(i->src[k].type) && i->src[k].type != BAD_TYPE) return "three sources have to be all floats, or none";
  }
  // (Of these what'd be a byte within the register is something else.)
  const bool special = i->op == OP_MADM || (i->op == OP_MATH && (i->function == M_INVM || i->function == M_RSQRTM));
  for (u32 k = 0; k <= i->sources && !special && i->form != FORM_DPAS; k++) {
    const struct operand *const o = k == 0 ? &i->dst : &i->src[k - 1];
    // (Of flags: eu_wonders().)
    if (o->file == IMM || o->indirect || null(o) || type_size(o->type) == 0 || (o->file == ARF && o->nr >> 4 == A_FLAG)) continue;
    if (o->sub % type_size(o->type) != 0) return "it's of a register from the middle of a number on: a number has to begin at a multiple of its size";
  }
  if ((why = own(i, grfs)) != NULL) return why;
  if (i->form == FORM_DPAS || i->op == OP_MOVI || i->op == OP_SMOV) return NULL;
  if ((why = types(i)) != NULL) return why;
  if ((why = regions(i)) != NULL) return why;
  if ((why = small_floats(i)) != NULL) return why;
  if ((why = lanes_stay(i)) != NULL) return why;
  return narrow_lanes(i);
}

// ----------------------------------------------- two, one right after the other

static u32 factor(const struct inst *i) {
  return i->op == OP_MUL || i->op == OP_MAC ? 1 : i->op == OP_MACH || i->op == OP_MACL ? 2 : 0;
}
/** A whole register from where the destination begins in its own. */
static bool flat(const struct inst *i, const struct operand *o) {
  return i->lanes > 1 && packed(o->vstride, o->width, o->hstride) && o->sub == i->dst.sub;
}

const char *eu_quarrel(const struct inst *a, const struct inst *b) {
  if (b->op == OP_WHILE && a->form == FORM_BRANCH) return "a loop's end can't come right after another branch (Wa_22020521218): put a nop between";
  // Wa_18035690555, as brw_workaround_emit_dummy_mov_mulmac() has it.
  if (factor(b) == 0 || a->sources < 2 || a->form == FORM_SEND || a->form == FORM_BRANCH || a->form == FORM_DPAS) return NULL;
  if (a->op == OP_MATH || type_float(a->dst.type) != type_float(b->dst.type) || (a->dst.type == DF) != (b->dst.type == DF)) return NULL;
  const struct operand *const p = &a->src[1], *const q = &b->src[1];
  if (p->file != GRF || q->file != GRF || p->indirect || q->indirect || p->nr != q->nr || !flat(b, q)) return NULL;
  if (factor(a) == factor(b) ? !flat(a, p) : factor(a) == 0 && factor(b) == 2)
    return "the multiplier takes the last instruction's source 1 for this one's (Wa_18035690555): put a mov between";
  return NULL;
}

const char *eu_wonders(const struct inst *i) {
  if (i->form != FORM_ONE && i->form != FORM_TWO && i->form != FORM_THREE) return NULL;
  for (u32 k = 0; k <= i->sources; k++) {
    const struct operand *const o = k == 0 ? &i->dst : &i->src[k - 1];
    // Mesa's jay does this, with f1.1 as a ud, and wants what's in f1.1 in the lower half.
    if (o->file == ARF && !o->indirect && o->nr >> 4 == A_FLAG && type_size(o->type) == 4 && o->sub % 4 != 0)
      return "32 bits from the middle of a flag register on: whether that's what the card takes, or all of the register, isn't known";
  }
  return NULL;
}

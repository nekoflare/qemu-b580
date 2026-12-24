// An instruction's bytes, taken apart: 16 of them, or 8, most of which are
// numbers of lines in tables that say what bits of the 16 are. Where fields
// are is from Mesa's gen/xe.json ("Xe2") and gen_encoding.cpp, the tables are
// from gen_compact.cpp.
#include "eu.h"
#include <string.h>

/** Bits high to low of 128; no field lies across the middle. */
static u64 bits(const u64 w[2], u32 high, u32 low) {
  const u32 n = high - low + 1;
  return w[low / 64] >> (low % 64) & (n == 64 ? ~0ull : (1ull << n) - 1);
}
static void put(u64 w[2], u32 high, u32 low, u64 v) {
  const u32 n = high - low + 1;
  w[low / 64] |= (v & (n == 64 ? ~0ull : (1ull << n) - 1)) << (low % 64);
}

static const struct {
  u8 op, form, sources;
  const char *name;
} OPS[] = {
    {OP_ILLEGAL, FORM_NONE, 0, "illegal"}, {OP_SYNC, FORM_ONE, 1, "sync"},
    {OP_JMPI, FORM_BRANCH, 1, "jmpi"},     {OP_BRD, FORM_BRANCH, 1, "brd"},
    {OP_IF, FORM_BRANCH, 2, "if"},         {OP_BRC, FORM_BRANCH, 2, "brc"},
    {OP_ELSE, FORM_BRANCH, 2, "else"},     {OP_ENDIF, FORM_BRANCH, 1, "endif"},
    {OP_WHILE, FORM_BRANCH, 1, "while"},   {OP_BREAK, FORM_BRANCH, 2, "break"},
    {OP_CONT, FORM_BRANCH, 2, "cont"},     {OP_HALT, FORM_BRANCH, 2, "halt"},
    {OP_CALLA, FORM_BRANCH, 1, "calla"},   {OP_CALL, FORM_BRANCH, 1, "call"},
    {OP_RET, FORM_BRANCH, 1, "ret"},       {OP_GOTO, FORM_BRANCH, 2, "goto"},
    {OP_JOIN, FORM_BRANCH, 1, "join"},     {OP_SEND, FORM_SEND, 2, "send"},
    {OP_SENDC, FORM_SEND, 2, "sendc"},     {OP_MATH, FORM_TWO, 2, "math"},
    {OP_ADD, FORM_TWO, 2, "add"},          {OP_MUL, FORM_TWO, 2, "mul"},
    {OP_AVG, FORM_TWO, 2, "avg"},          {OP_FRC, FORM_ONE, 1, "frc"},
    {OP_RNDU, FORM_ONE, 1, "rndu"},        {OP_RNDD, FORM_ONE, 1, "rndd"},
    {OP_RNDE, FORM_ONE, 1, "rnde"},        {OP_RNDZ, FORM_ONE, 1, "rndz"},
    {OP_MAC, FORM_TWO, 2, "mac"},          {OP_MACH, FORM_TWO, 2, "mach"},
    {OP_LZD, FORM_ONE, 1, "lzd"},          {OP_FBH, FORM_ONE, 1, "fbh"},
    {OP_FBL, FORM_ONE, 1, "fbl"},          {OP_CBIT, FORM_ONE, 1, "cbit"},
    {OP_ADDC, FORM_TWO, 2, "addc"},        {OP_SUBB, FORM_TWO, 2, "subb"},
    {OP_ADD3, FORM_THREE, 3, "add3"},      {OP_MACL, FORM_TWO, 2, "macl"},
    {OP_SRND, FORM_TWO, 2, "srnd"},        {OP_DP4A, FORM_THREE, 3, "dp4a"},
    {OP_DPAS, FORM_DPAS, 3, "dpas"},       {OP_MAD, FORM_THREE, 3, "mad"},
    {OP_MADM, FORM_THREE, 3, "madm"},      {OP_NOP, FORM_NOP, 0, "nop"},
    {OP_MOV, FORM_ONE, 1, "mov"},          {OP_SEL, FORM_TWO, 2, "sel"},
    {OP_MOVI, FORM_TWO, 2, "movi"},        {OP_NOT, FORM_ONE, 1, "not"},
    {OP_AND, FORM_TWO, 2, "and"},          {OP_OR, FORM_TWO, 2, "or"},
    {OP_XOR, FORM_TWO, 2, "xor"},          {OP_SHR, FORM_TWO, 2, "shr"},
    {OP_SHL, FORM_TWO, 2, "shl"},          {OP_SMOV, FORM_TWO, 2, "smov"},
    {OP_BFN, FORM_THREE, 3, "bfn"},        {OP_ASR, FORM_TWO, 2, "asr"},
    {OP_ROR, FORM_TWO, 2, "ror"},          {OP_ROL, FORM_TWO, 2, "rol"},
    {OP_CMP, FORM_TWO, 2, "cmp"},          {OP_CMPN, FORM_TWO, 2, "cmpn"},
    {OP_CSEL, FORM_THREE, 3, "csel"},      {OP_BFREV, FORM_ONE, 1, "bfrev"},
    {OP_BFE, FORM_THREE, 3, "bfe"},        {OP_BFI1, FORM_TWO, 2, "bfi1"},
    {OP_BFI2, FORM_THREE, 3, "bfi2"},
};
static int find(u32 op) {
  for (u32 n = 0; n < COUNT(OPS); n++)
    if (OPS[n].op == op) return (int)n;
  return -1;
}
const char *eu_opcode_name(enum opcode op) {
  const int n = find(op);
  return n < 0 ? "?" : OPS[n].name;
}
enum form eu_form(enum opcode op, u32 *sources) {
  const int n = find(op);
  if (sources != NULL) *sources = n < 0 ? 0 : OPS[n].sources;
  return n < 0 ? FORM_NONE : OPS[n].form;
}

// --------------------------------------------------------- compacted ones

struct range {
  u8 high, low;
};
/** Bits of an instruction that go together, highest first, and what they can be. */
struct table {
  struct range bits[13];
  u32 lines[32];
};
static const struct table CONTROL_BITS = {
    {{95, 92}, {34, 34}, {32, 31}, {28, 18}},
    {0x4,    0x800,  0x84,   0x0,     0x804,   0x10004, 0x14004, 0x802,  0x5,     0x803, 0xc800,
     0x2004, 0x4004, 0x801,  0xc004,  0x4800,  0x14802, 0x10800, 0x10802, 0x14800, 0x8004, 0x124,
     0x14803, 0x11c, 0x10803, 0x10c,  0x114,   0x134,   0x13c,   0x12c,  0x104,   0x14024}};
static const struct table TYPE_BITS = {
    {{98, 98}, {91, 88}, {66, 66}, {50, 46}, {43, 35}},
    {0xd6954, 0xd4954, 0x6954,  0x6844,  0x56d54, 0xd2954, 0xbe8ee, 0x800,   0x56954, 0x2a44, 0x2eccc,
     0xd0954, 0x54954, 0x54d54, 0x2b54,  0x68cc,  0x2ecee, 0x6866,  0x50954, 0xb68cc, 0x52954, 0x7044,
     0x36cce, 0x2cccc, 0xde976, 0x52d54, 0x96844, 0x2844,  0xec44,  0x2aac,  0x50d54, 0x4844}};
static const struct table PLACE_BITS = {{{87, 87}, {71, 67}, {55, 51}, {33, 33}},
                                        {0x0, 0x80, 0x4, 0x400, 0x200, 0x8, 0x100, 0x500, 0x600, 0x180, 0x10,
                                         0x680, 0x300, 0x700, 0x580, 0x480}};
static const struct table SRC0_BITS = {{{86, 80}, {65, 64}, {45, 44}},
                                       {0x100, 0x0, 0x200, 0x102, 0x300, 0x101, 0x2, 0x240}};
static const struct table SRC1_BITS = {{{121, 120}, {118, 112}, {103, 99}, {97, 96}},
                                       {0x800, 0x0, 0x8800, 0x10, 0x8, 0x18, 0x50, 0x40, 0x20, 0x78, 0x38, 0x28,
                                        0x58, 0x48, 0x70, 0x30}};
static const struct table CONTROL3_BITS = {
    {{95, 92}, {90, 88}, {82, 80}, {50, 48}, {42, 36}, {34, 34}, {32, 31}, {28, 18}},
    {0x128a8004, 0x120a8004, 0x128a8804, 0x120a8804, 0x1b8ec004, 0x1b8ec084, 0x1b0ec004, 0x128a8005,
     0x120a8005, 0x120aa004, 0x128aa004, 0x1b0ec084, 0x128a8800, 0x12888004, 0x36998005, 0x1b0ec003}};
static const struct table SOURCE3_BITS = {
    {{114, 112}, {98, 96}, {91, 91}, {87, 83}, {66, 64}, {47, 43}, {35, 35}},
    {0x160301, 0x160201, 0x120300, 0x120201, 0x120301, 0x100300, 0x100301, 0x160b01, 0x140301, 0x140201,
     0x100201, 0x120100, 0x120101, 0x160a01, 0x122301, 0x122201}};
static const struct table PLACE3_BITS = {
    {{119, 115}, {103, 99}, {71, 67}, {55, 51}},
    {0x0,     0x20000, 0x80000, 0x10000, 0xe0000, 0x50000, 0xb0000, 0x400c0, 0x60000, 0xa0000, 0xc0000,
     0x40000, 0x70180, 0xa0240, 0xd0300, 0x70000, 0xf0000, 0x90000, 0x30000, 0x20080, 0x10040, 0x300c0,
     0xd0000, 0x40,    0x5800,  0x4000,  0x80,    0x300,   0x340,   0x6800,  0x200,   0x3c0}};
static const struct table DPAS_CONTROL_BITS = {
    {{95, 92}, {90, 88}, {82, 80}, {50, 48}, {42, 36}, {34, 34}, {32, 31}, {28, 18}},
    {0x00f99004, 0x04f99004, 0x20f99004, 0x24f99004, 0x00f98004, 0x24f98004, 0x2dea9004, 0x2df69004,
     0x2deb5004, 0x2df75004, 0x2dea8004, 0x09ea9004, 0x09e69004, 0x09ea5004, 0x09e65004, 0x09ea8004}};
static const struct table DPAS_SOURCE_BITS = {
    {{114, 112}, {98, 96}, {91, 91}, {87, 83}, {66, 64}, {47, 43}, {35, 35}},
    {0x120100, 0x120500, 0x120900, 0x121100, 0x121500, 0x121900, 0x122100, 0x122500, 0x122900, 0x120102,
     0x120502, 0x121102, 0x121502, 0x122902, 0x12010e, 0x12150e}};

static void spread(u64 w[2], const struct table *t, u32 line) {
  u64 rest = t->lines[line];
  for (int n = COUNT(t->bits) - 1; n >= 0; n--) {
    const struct range r = t->bits[n];
    if (r.high == 0) continue;
    put(w, r.high, r.low, rest);
    rest >>= r.high - r.low + 1;
  }
}

bool eu_uncompact(const u32 *from, u32 *to) {
  const u64 c[2] = {from[0] | (u64)from[1] << 32, 0};
  u64 w[2] = {0};
  const u32 op = (u32)bits(c, 6, 0);
  const enum form form = eu_form(op, NULL);
  put(w, 6, 0, op);
  put(w, 30, 30, bits(c, 7, 7));
  put(w, 17, 8, bits(c, 17, 8));
  const u32 five = (u32)(bits(c, 31, 30) << 3 | bits(c, 28, 26));
  // (Registers' numbers are the upper bits of where an operand is.)
  if (form == FORM_THREE || form == FORM_DPAS) {
    const bool dpas = form == FORM_DPAS;
    spread(w, dpas ? &DPAS_CONTROL_BITS : &CONTROL3_BITS, (u32)bits(c, 21, 18));
    spread(w, dpas ? &DPAS_SOURCE_BITS : &SOURCE3_BITS, (u32)bits(c, 25, 22));
    spread(w, &PLACE3_BITS, five);
    put(w, 63, 56, bits(c, 39, 32));
    put(w, 79, 72, bits(c, 47, 40));
    put(w, 111, 104, bits(c, 63, 56));
    put(w, 127, 120, bits(c, 55, 48));
  } else if (form == FORM_ONE || form == FORM_TWO || form == FORM_NOP) {
    spread(w, &CONTROL_BITS, (u32)bits(c, 22, 18));
    spread(w, &TYPE_BITS, five);
    spread(w, &PLACE_BITS, (u32)bits(c, 51, 48));
    spread(w, &SRC0_BITS, (u32)bits(c, 25, 23));
    const bool first = bits(w, 46, 46), second = bits(w, 47, 47);
    if (first || second) {
      const u32 v = (u32)bits(c, 63, 52);
      const i32 s = (i32)(v << 20) >> 20;
      u32 imm;
      switch (first ? bits(w, 43, 40) : bits(w, 91, 88)) {
      case F: imm = v << 20; break;
      case HF: imm = v << 20 | v << 4; break;
      case D: imm = (u32)s; break;
      case UW: imm = v << 16 | v; break;
      case W: imm = (u32)s << 16 | ((u32)s & 0xffff); break;
      // (Of UB, B and BF8 immediates are vectors.)
      case UD:
      case UB:
      case B:
      case 8: imm = v; break;
      default: return false;
      }
      put(w, 127, 96, imm);
    } else {
      spread(w, &SRC1_BITS, (u32)bits(c, 55, 52));
      put(w, 111, 104, bits(c, 63, 56));
    }
    put(w, 63, 56, bits(c, 39, 32));
    put(w, 79, 72, bits(c, 47, 40));
  } else return false;
  memcpy(to, w, 16);
  return true;
}

// ----------------------------------------------------------------- operands

static u8 real_type(u64 t, bool immediate) {
  if (immediate && t == 0) return UV;
  if (immediate && t == 4) return V;
  if (immediate && (t == 8 || t == 12)) return VF;
  // (Floats of 8 bits are Xe3P's.)
  return t == 8 || t == 12 || t >= 14 ? BAD_TYPE : (u8)t;
}
/** Where there are three sources a type has three bits, and one bit says whether all are floats. */
static u8 short_type(u64 t, bool floats) {
  static const u8 FLOATS_THERE[8] = {BAD_TYPE, HF, F, DF, BAD_TYPE, BF, BAD_TYPE, BAD_TYPE};
  return floats ? FLOATS_THERE[t] : (u8)t;
}
static u8 stride(u64 v) { return v == 0 ? 0 : (u8)(1u << (v - 1)); }
static void direct(struct operand *o, u64 fourteen) {
  o->file = fourteen & 1 ? GRF : ARF;
  o->sub = (u8)((fourteen >> 1 & 31) << 1);
  o->nr = (u8)(fourteen >> 6);
}
/** more: a byte's lowest bit, which has a place of its own. */
static void place(struct operand *o, u64 fourteen, u64 more, bool indirect) {
  if (!indirect) {
    direct(o, fourteen);
    o->sub |= (u8)more;
    return;
  }
  o->file = GRF;
  o->indirect = true;
  o->add = (int16_t)((i32)(((u32)(fourteen & 0x3ff) << 1 | (u32)more) << 21) >> 21);
  o->sub = (u8)(fourteen >> 10);
}
static struct wait waits(u32 x, u32 op) {
  const u8 token = x & 31, distance = x >> 5 & 7;
  const u32 mode = x >> 8 & 3;
  if (mode != 0) {
    if (op == OP_SEND || op == OP_SENDC)
      return (struct wait){distance, mode == 3 ? INTS : mode == 2 ? FLOATS : ALL_PIPES, T_SET, token};
    if (op == OP_DPAS) return (struct wait){distance, NO_PIPE, mode == 3 ? T_DST : mode == 2 ? T_SRC : T_SET, token};
    return (struct wait){distance, mode == 3 ? ALL_PIPES : NO_PIPE, mode == 2 ? T_SRC : T_DST, token};
  }
  switch (x >> 5) {
  case 4: return (struct wait){0, NO_PIPE, T_DST, token};
  case 5: return (struct wait){0, NO_PIPE, T_SRC, token};
  case 6: return (struct wait){0, NO_PIPE, T_SET, token};
  }
  static const u8 WHICH[8] = {NO_PIPE, ALL_PIPES, FLOATS, INTS, LONGS, MATHS, NO_PIPE, NO_PIPE};
  return (struct wait){x & 7, WHICH[x >> 3 & 7], T_NONE, 0};
}

const char *eu_decode(const u32 *words, struct inst *i) {
  *i = (struct inst){.bytes = 16};
  u32 whole[4];
  if (words[0] & BIT(29)) {
    i->bytes = 8;
    i->op = words[0] & 127;
    if (!eu_uncompact(words, whole)) return "it says it's compacted, and there's no such instruction";
  } else memcpy(whole, words, 16);
  u64 w[2];
  memcpy(w, whole, 16);

  i->op = (u8)bits(w, 6, 0);
  const int known = find(i->op);
  if (known < 0) return "there's no such opcode on Xe2";
  i->form = OPS[known].form;
  i->sources = OPS[known].sources;
  i->wait = waits((u32)bits(w, 17, 8), i->op);
  const u32 size = (u32)bits(w, 20, 18);
  if (size > 5) return "its execution size is none";
  i->lanes = (u8)(1 << size);
  i->flag = (u8)bits(w, 23, 21);
  i->first = (u8)(bits(w, 25, 24) * 8);
  i->predicate = (u8)bits(w, 27, 26);
  i->inverse = bits(w, 28, 28);
  i->no_mask = bits(w, 31, 31);
  i->atomic = bits(w, 32, 32);
  struct operand *const s = i->src;

  switch (i->form) {
  case FORM_NONE: return "it's the illegal instruction";
  case FORM_NOP: return NULL;

  case FORM_ONE:
  case FORM_TWO: {
    i->saturate = bits(w, 34, 34);
    place(&i->dst, bits(w, 63, 50), bits(w, 33, 33), bits(w, 35, 35));
    i->dst.type = real_type(bits(w, 39, 36), false);
    i->dst.hstride = stride(bits(w, 49, 48));
    const bool imm0 = bits(w, 46, 46), imm1 = i->form == FORM_TWO && bits(w, 47, 47);
    s[0].type = real_type(bits(w, 43, 40), imm0);
    if (imm0) {
      s[0].file = IMM;
      s[0].imm = bits(w, 127, 96);
      if (type_size(s[0].type) == 8) s[0].imm |= bits(w, 95, 64) << 32;
    } else {
      place(&s[0], bits(w, 79, 66), bits(w, 87, 87), bits(w, 80, 80));
      s[0].abs = bits(w, 44, 44);
      s[0].negate = bits(w, 45, 45);
      s[0].hstride = stride(bits(w, 65, 64));
      s[0].width = (u8)(1 << bits(w, 83, 81));
      s[0].vstride = bits(w, 86, 84) == 7 ? VXH : stride(bits(w, 86, 84));
    }
    // (64 bits of an immediate lie where the condition would.)
    if (!imm0 || type_size(s[0].type) < 8 || i->op == OP_SYNC || i->op == OP_MATH) i->cond = (u8)bits(w, 95, 92);
    if (i->op == OP_MATH || i->op == OP_SYNC) {
      i->function = i->cond;
      i->cond = C_NONE;
    }
    if (i->cond == 7 || i->cond > C_U) return "there's no such condition";
    if (i->form == FORM_ONE) break;
    s[1].type = real_type(bits(w, 91, 88), imm1);
    if (imm1) {
      s[1].file = IMM;
      s[1].imm = bits(w, 127, 96);
    } else if (imm0) return "both of its sources are immediate";
    else {
      place(&s[1], bits(w, 111, 98), 0, bits(w, 112, 112));
      s[1].abs = bits(w, 120, 120);
      s[1].negate = bits(w, 121, 121);
      s[1].hstride = stride(bits(w, 97, 96));
      s[1].width = (u8)(1 << bits(w, 115, 113));
      s[1].vstride = bits(w, 118, 116) == 7 ? VXH : stride(bits(w, 118, 116));
    }
    break;
  }

  case FORM_THREE: {
    const bool floats = bits(w, 39, 39);
    i->saturate = bits(w, 34, 34) && i->op != OP_BFN;
    direct(&i->dst, bits(w, 63, 50));
    i->dst.type = short_type(bits(w, 38, 36), floats);
    i->dst.hstride = (u8)(1 + bits(w, 48, 48));
    s[0].type = short_type(bits(w, 42, 40), floats);
    s[1].type = short_type(bits(w, 90, 88), floats);
    s[2].type = short_type(bits(w, 82, 80), floats);
    // Rows are said by their strides alone: gen_implied_width_for_3src_a1().
    static const u8 ROWS[4] = {0, 1, 4, 8};
    if (bits(w, 46, 46)) {
      s[0].file = IMM;
      s[0].imm = bits(w, 79, 64);
    } else {
      direct(&s[0], bits(w, 79, 66));
      s[0].vstride = ROWS[bits(w, 43, 43) << 1 | bits(w, 35, 35)];
      s[0].hstride = stride(bits(w, 65, 64));
    }
    direct(&s[1], bits(w, 111, 98));
    s[1].vstride = ROWS[bits(w, 91, 91) << 1 | bits(w, 83, 83)];
    s[1].hstride = stride(bits(w, 97, 96));
    if (bits(w, 47, 47)) {
      s[2].file = IMM;
      s[2].imm = bits(w, 127, 112);
    } else {
      direct(&s[2], bits(w, 127, 114));
      s[2].vstride = stride(bits(w, 113, 112));
    }
    for (int n = 0; n < 2; n++) {
      const u8 v = s[n].vstride, h = s[n].hstride;
      s[n].width = v == 0 ? 1 : h == 0 ? v : v / h > 0 ? v / h : 1;
    }
    s[2].width = 1;
    if (i->op == OP_BFN) {
      static const u8 CONDITIONS[4] = {C_NONE, C_Z, C_G, C_L};
      i->cond = CONDITIONS[bits(w, 45, 44)];
      i->function = (u8)(bits(w, 95, 92) << 4 | bits(w, 87, 84));
      break;
    }
    i->cond = (u8)bits(w, 95, 92);
    if (i->cond == 7 || i->cond > C_U) return "there's no such condition";
    s[0].abs = bits(w, 44, 44);
    s[0].negate = bits(w, 45, 45);
    s[1].abs = bits(w, 86, 86);
    s[1].negate = bits(w, 87, 87);
    s[2].abs = bits(w, 84, 84);
    s[2].negate = bits(w, 85, 85);
    break;
  }

  case FORM_DPAS: {
    const bool floats = bits(w, 39, 39);
    static const u8 DEPTHS[4] = {16, 2, 4, 8};
    i->saturate = bits(w, 34, 34);
    i->cond = (u8)bits(w, 95, 92);
    i->depth = DEPTHS[bits(w, 49, 48)];
    i->repeat = (u8)(1 + bits(w, 45, 43));
    i->part1 = (u8)bits(w, 87, 86);
    i->part2 = (u8)bits(w, 85, 84);
    direct(&i->dst, bits(w, 63, 50));
    direct(&s[0], bits(w, 79, 66));
    direct(&s[1], bits(w, 111, 98));
    direct(&s[2], bits(w, 127, 114));
    i->dst.type = short_type(bits(w, 38, 36), floats);
    s[0].type = short_type(bits(w, 42, 40), floats);
    s[1].type = short_type(bits(w, 90, 88), floats);
    s[2].type = short_type(bits(w, 82, 80), floats);
    i->dst.hstride = 1;
    break;
  }

  case FORM_SEND:
    i->ends = bits(w, 34, 34);
    i->function = (u8)bits(w, 95, 92);
    direct(&i->dst, bits(w, 63, 50));
    direct(&s[0], bits(w, 79, 66));
    direct(&s[1], bits(w, 111, 98));
    // (What would be the byte in them are bits of the descriptors.)
    i->dst.sub = s[0].sub = s[1].sub = 0;
    i->dst.type = s[0].type = s[1].type = UD;
    i->dst.hstride = 1;
    i->descriptor_in_a0 = bits(w, 48, 48);
    i->extended_in_a0 = bits(w, 49, 49);
    // What's said by the bit of the bindless ones is said by the unit for UGM: gen_encoding.cpp, "Bspec 56890". (Without a0 it's one of the
    // descriptor's own, 15: of a render target write, that the first target's alpha is in it.)
    i->bindless = i->function == TO_UGM || (i->extended_in_a0 && bits(w, 39, 39));
    if (!i->descriptor_in_a0)
      i->descriptor = (u32)(bits(w, 123, 122) << 30 | bits(w, 71, 67) << 25 | bits(w, 55, 51) << 20 |
                            bits(w, 121, 113) << 11 | bits(w, 91, 81));
    i->second_length = (u8)bits(w, 103, 99);
    if (i->extended_in_a0) {
      i->extended_from = (u8)(bits(w, 42, 40) * 4);
      i->extra = (u32)(bits(w, 127, 124) << 28 | bits(w, 97, 96) << 26 | bits(w, 65, 64) << 24 |
                       bits(w, 47, 43) << 19 | bits(w, 39, 36) << 12);
    } else
      i->extended = (u32)(bits(w, 127, 124) << 28 | bits(w, 97, 96) << 26 | bits(w, 65, 64) << 24 |
                          bits(w, 47, 35) << 11);
    break;

  case FORM_BRANCH:
    i->branch_control = i->op != OP_JOIN && bits(w, 33, 33);
    if (i->op == OP_CALL || i->op == OP_CALLA) {
      direct(&i->dst, bits(w, 63, 50));
      i->dst.type = UD;
      i->dst.hstride = 1;
    }
    if (bits(w, 46, 46)) {
      s[0].file = IMM;
      s[0].type = D;
      i->jip = (i32)bits(w, 127, 96);
      i->uip = i->sources == 2 ? (i32)bits(w, 95, 64) : i->jip;
    } else {
      direct(&s[0], bits(w, 79, 66));
      s[0].type = real_type(bits(w, 43, 40), false);
    }
    break;
  }
  // (Of these the bits where a byte would be are numbers of special accumulators.)
  if (i->op == OP_MADM || (i->op == OP_MATH && (i->function == M_INVM || i->function == M_RSQRTM)))
    i->dst.sub = s[0].sub = s[1].sub = s[2].sub = 0;
  return NULL;
}

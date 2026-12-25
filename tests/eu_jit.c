// Translated code against what it's translated from: programs made at random,
// with jumps, are run one by one by eu_slow(), and by src/eu_jit*.c. After
// each turn all of the thread has to be the same, to the last bit: registers,
// flags, where each lane waits, and how many instructions it was.
//
//   eu_jit            some programs, and what's wild
//   eu_jit N [SEED]   N programs
//   SHOW=1            shows the program that went wrong
#include "../src/eu.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static u64 seed = 1;
static u32 any(u32 below) {
  seed = seed * 6364136223846793005ull + 1442695040888963407ull;
  return (u32)((seed >> 33) % below);
}
static u32 bits32(void) { return any(1u << 16) << 16 | any(1u << 16); }

// ------------------------------------------------------- what eu.c asks for

/** Of all that's said: it has to be the same, too. */
static u32 said_sum;
void say(struct card *c, enum kind kind, const char *fmt, ...) {
  char text[600];
  va_list args;
  va_start(args, fmt);
  vsnprintf(text, sizeof text, fmt, args);
  va_end(args);
  if (getenv("SAID") != NULL) printf("  %s\n", text);
  for (const char *p = text; *p != 0; p++) said_sum = said_sum * 31 + (u8)*p;
}
_Noreturn void bug(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  vfprintf(stderr, fmt, args);
  va_end(args);
  fputc('\n', stderr);
  abort();
}
u64 now_ns(struct card *c) { return 1000; }

/** (Those made at random are at the beginning of it.) */
enum { CODE = 0x100000, CODE_BYTES = 128 * PAGE, RANDOM_BYTES = 8 * PAGE, MEMORY = 0x200000, MEMORY_BYTES = 0x10000 };
static u8 *code_there, *memory_there;
u8 *space_at(struct card *c, const struct space *s, u64 va, u64 *left, u32 *pat, bool write, who_t who) {
  if (va >= CODE && va < CODE + CODE_BYTES) {
    *left = CODE + CODE_BYTES - va;
    return code_there + (va - CODE);
  }
  if (va < MEMORY || va >= MEMORY + MEMORY_BYTES) return NULL;
  *left = MEMORY + MEMORY_BYTES - va;
  return memory_there + (va - MEMORY);
}
bool space_read(struct card *c, const struct space *s, u64 va, void *to, u64 n, who_t who, u64 *fault) {
  u64 left;
  u32 pat;
  const u8 *from = space_at(c, s, va, &left, &pat, false, who);
  if (from == NULL || left < n) {
    *fault = va;
    return false;
  }
  memcpy(to, from, n);
  return true;
}
/** A unit that gives back what it was sent, turned around a little, for lanes that run. */
static bool echo(struct card *c, struct thread *t, const struct message *m) {
  u32 to = 0;
  for (u32 k = 0; k < 2; k++)
    for (u32 n = 0; n < m->from_grfs[k] && to < m->to_grfs; n++, to++)
      for (u32 l = 0; l < 16; l++) {
        u32 v;
        memcpy(&v, m->from[k] + 64 * n + 4 * l, 4);
        v ^= 0x10101;
        if (m->lanes >> l & 1) memcpy(m->to + 64 * to + 4 * l, &v, 4);
      }
  return true;
}

// --------------------------------------------------------- instructions as bits

static void put(u64 w[2], u32 high, u32 low, u64 v) {
  const u32 n = high - low + 1;
  const u64 mask = n == 64 ? ~0ull : (1ull << n) - 1;
  w[low / 64] = (w[low / 64] & ~(mask << low % 64)) | (v & mask) << low % 64;
}
static u64 fourteen(const struct operand *o) { return (u64)o->nr << 6 | (u64)(o->sub >> 1) << 1 | (o->file == GRF); }
static u64 stride(u32 v) { return v == 0 ? 0 : 1 + (u32)__builtin_ctz(v); }
static u64 real_type(u32 t) { return t == UV ? 0 : t == V ? 4 : t == VF ? 8 : t; }
static u64 short_type(u32 t) { return t == HF ? 1 : t == F ? 2 : t == DF ? 3 : t == BF ? 5 : t; }
static u64 row(u32 v) { return v == 8 ? 3 : v == 4 ? 2 : v; }
/** The way back from eu_decode(). false: it has no bits for that. */
static bool encode(const struct inst *i, u32 *words) {
  u64 w[2] = {0};
  put(w, 6, 0, i->op);
  put(w, 20, 18, (u32)__builtin_ctz(i->lanes));
  put(w, 23, 21, i->flag);
  put(w, 25, 24, i->first / 8);
  put(w, 27, 26, i->predicate);
  put(w, 28, 28, i->inverse);
  put(w, 31, 31, i->no_mask);
  const struct operand *const s = i->src, *const d = &i->dst;
  switch (i->form) {
  case FORM_ONE:
  case FORM_TWO:
    put(w, 34, 34, i->saturate);
    put(w, 63, 50, fourteen(d));
    put(w, 33, 33, d->sub & 1);
    put(w, 39, 36, d->type);
    put(w, 49, 48, stride(d->hstride));
    put(w, 95, 92, i->op == OP_MATH ? i->function : i->cond);
    put(w, 43, 40, real_type(s[0].type));
    if (s[0].file == IMM) {
      if (i->form == FORM_TWO) return false;
      put(w, 46, 46, 1);
      put(w, 127, 96, s[0].imm);
    } else {
      put(w, 79, 66, fourteen(&s[0]));
      put(w, 87, 87, s[0].sub & 1);
      put(w, 44, 44, s[0].abs);
      put(w, 45, 45, s[0].negate);
      put(w, 65, 64, stride(s[0].hstride));
      put(w, 83, 81, (u32)__builtin_ctz(s[0].width));
      put(w, 86, 84, stride(s[0].vstride));
    }
    if (i->form == FORM_ONE) break;
    put(w, 91, 88, real_type(s[1].type));
    if (s[1].file == IMM) {
      put(w, 47, 47, 1);
      put(w, 127, 96, s[1].imm);
    } else {
      if (s[1].sub & 1) return false;
      put(w, 111, 98, fourteen(&s[1]));
      put(w, 120, 120, s[1].abs);
      put(w, 121, 121, s[1].negate);
      put(w, 97, 96, stride(s[1].hstride));
      put(w, 115, 113, (u32)__builtin_ctz(s[1].width));
      put(w, 118, 116, stride(s[1].vstride));
    }
    break;
  case FORM_THREE:
    put(w, 39, 39, type_float(d->type));
    for (u32 k = 0; k < 3; k++)
      if (type_float(s[k].type) != type_float(d->type) || s[k].type > 15) return false;
    if ((d->sub | s[0].sub | s[1].sub | s[2].sub) & 1 || d->hstride > 2) return false;
    put(w, 34, 34, i->saturate);
    put(w, 63, 50, fourteen(d));
    put(w, 38, 36, short_type(d->type));
    put(w, 48, 48, d->hstride - 1);
    put(w, 42, 40, short_type(s[0].type));
    put(w, 90, 88, short_type(s[1].type));
    put(w, 82, 80, short_type(s[2].type));
    if (s[0].file == IMM) put(w, 46, 46, 1), put(w, 79, 64, s[0].imm);
    else {
      put(w, 79, 66, fourteen(&s[0]));
      put(w, 43, 43, row(s[0].vstride) >> 1);
      put(w, 35, 35, row(s[0].vstride));
      put(w, 65, 64, stride(s[0].hstride));
    }
    put(w, 111, 98, fourteen(&s[1]));
    put(w, 91, 91, row(s[1].vstride) >> 1);
    put(w, 83, 83, row(s[1].vstride));
    put(w, 97, 96, stride(s[1].hstride));
    if (s[2].file == IMM) put(w, 47, 47, 1), put(w, 127, 112, s[2].imm);
    else put(w, 127, 114, fourteen(&s[2])), put(w, 113, 112, stride(s[2].vstride));
    if (i->op == OP_BFN) {
      put(w, 95, 92, i->function >> 4);
      put(w, 87, 84, i->function);
      break;
    }
    put(w, 95, 92, i->cond);
    for (u32 k = 0; k < 3; k++) {
      static const u8 ABS[3] = {44, 86, 84};
      put(w, ABS[k], ABS[k], s[k].abs);
      put(w, ABS[k] + 1u, ABS[k] + 1u, s[k].negate);
    }
    break;
  case FORM_BRANCH:
    put(w, 33, 33, i->branch_control);
    put(w, 46, 46, 1);
    put(w, 127, 96, (u32)i->jip);
    put(w, 95, 64, (u32)i->uip);
    break;
  case FORM_SEND:
    put(w, 34, 34, i->ends);
    put(w, 95, 92, i->function);
    put(w, 63, 50, fourteen(d));
    put(w, 79, 66, fourteen(&s[0]));
    put(w, 111, 98, fourteen(&s[1]));
    put(w, 123, 122, i->descriptor >> 30);
    put(w, 71, 67, i->descriptor >> 25);
    put(w, 55, 51, i->descriptor >> 20);
    put(w, 121, 113, i->descriptor >> 11);
    put(w, 91, 81, i->descriptor);
    put(w, 103, 99, i->second_length);
    break;
  default: break;
  }
  memcpy(words, w, 16);
  return true;
}

// ---------------------------------------------------------------- at random

static u32 number(u32 type) {
  static const u32 FLOATS_THERE[] = {0,          0x80000000, 0x3f800000, 0xbf800000, 0x7f800000, 0xff800000, 0x7fc00000, 0x00000001,
                                     0x007fffff, 0x00800000, 0x7f7fffff, 0x4f000000, 0xcf000000, 0x4f800000, 0x3f000000, 0x40200000,
                                     0x477fe000, 0x477ff000, 0x33800000, 0x38800000, 0x387fc000, 0x3effffff, 0x4b000001, 0x42ff0000,
                                     0x80000001, 0xffc12345, 0x7f812345, 0x4effffff, 0x4f7fffff, 0x437f0000};
  static const u32 WHOLE_ONES[] = {0, 1, ONES, 0x7fffffff, 0x80000000, 0x8000, 0x7fff, 0xffff, 0x80, 0x7f, 0xff, 31, 32, 33, 0x10000};
  const u32 how = any(4);
  if (type == HF && how < 3) {
    const u16 a = (u16)(how == 0 ? any(65536) : 0x3000 + any(0x2000));
    return a | (u32)(how == 0 ? any(65536) : 0x3000 + any(0x2000)) << 16;
  }
  if (type_float(type)) return how == 0 ? FLOATS_THERE[any(COUNT(FLOATS_THERE))] : how == 1 ? bits32() : (0x3c000000 + any(0x08000000)) | any(2) << 31;
  return how == 0 ? WHOLE_ONES[any(COUNT(WHOLE_ONES))] : how == 1 ? any(1000) : bits32();
}
/** What the program that's made is like: how wide its thread, and registers of which it uses few. */
static u32 width, few;
static u8 some_register(void) { return (u8)(10 + any(few) * 2); }
static void source(struct operand *o, const struct inst *i, u32 k, u32 common) {
  static const u8 TYPES[] = {F, F, F, F, F, F, UD, UD, UD, D, D, D, UW, W, HF, HF, UB, B, UQ, Q, BF};
  o->type = (u8)(any(6) ? common : TYPES[any(COUNT(TYPES))]);
  o->file = GRF;
  o->nr = some_register();
  const u32 size = type_size(o->type);
  o->negate = any(6) == 0;
  o->abs = any(8) == 0;
  if (any(4) == 0 && k == i->sources - 1u) {
    o->file = IMM;
    o->negate = o->abs = false;
    if (any(6) == 0 && i->sources < 3) o->type = type_float(o->type) ? VF : any(2) ? V : UV;
    o->imm = number(o->type);
    if (size == 2 || i->sources == 3) o->imm = (o->imm & 0xffff) * 0x10001;
    if (i->sources == 3) o->type = type_float(o->type) ? HF : any(2) ? W : UW, o->imm &= 0xffff;
    return;
  }
  if (any(12) == 0) o->file = ARF, o->nr = (u8)(A_ACC << 4 | any(3) * 2);
  if (any(5) == 0) o->sub = (u8)(any(64) / size * size);
  const u32 how = any(12);
  if (how < 3 || i->lanes == 1) {
    o->vstride = 0, o->width = 1, o->hstride = 0;
    o->sub = (u8)(any(64) / size * size);
  } else if (how == 3) {
    static const u8 ROWS[][3] = {{8, 8, 1}, {1, 4, 0}, {4, 2, 2}, {2, 2, 1}, {16, 8, 2}, {4, 4, 1}, {0, 4, 1}, {8, 4, 2}, {8, 8, 1}, {2, 8, 0}, {1, 8, 0}, {2, 8, 0}};
    const u32 r = any(COUNT(ROWS));
    o->vstride = ROWS[r][0], o->width = ROWS[r][1], o->hstride = ROWS[r][2];
  } else o->vstride = (u8)(size < 4 && any(2) ? 4 / size : any(8) ? 1 : 1u << any(4)), o->width = 1, o->hstride = 0;
}
/** One that isn't a jump, as the hardware takes it. */
static bool make(struct inst *i) {
  static const u8 OPS[] = {OP_ADD,  OP_ADD, OP_ADD, OP_MUL,  OP_MUL,  OP_MAD,  OP_MAD,  OP_MAD,  OP_MOV,  OP_MOV,  OP_MOV,  OP_MOV,
                           OP_SEL,  OP_SEL, OP_SEL, OP_CMP,  OP_CMP,  OP_CMP,  OP_CMP,  OP_AND,  OP_OR,   OP_XOR,  OP_NOT,  OP_SHL,
                           OP_SHR,  OP_ASR, OP_FRC, OP_RNDD, OP_RNDU, OP_RNDZ, OP_RNDE, OP_MATH, OP_BFE,  OP_BFI1, OP_BFI2, OP_BFN,
                           OP_LZD,  OP_FBL, OP_CSEL, OP_CSEL, OP_ADD3, OP_AVG, OP_ROL, OP_MACL, OP_MACH, OP_MAC};
  static const u8 TYPES[] = {F, F, F, F, F, F, F, F, UD, UD, UD, UD, D, D, D, D, UW, W, HF, HF, UB, UQ, Q, BF};
  static const u8 FUNCTIONS[] = {M_INV, M_INV, M_SQRT, M_SQRT, M_EXP, M_RSQ};
  *i = (struct inst){.op = OPS[any(COUNT(OPS))], .bytes = 16};
  u32 sources;
  i->form = (u8)eu_form(i->op, &sources);
  i->sources = (u8)sources;
  i->lanes = (u8)(any(5) == 0 ? 1 : any(12) == 0 ? 1u << any(6) : width);
  if (i->lanes <= 16 && width == 32 && any(3) == 0) i->first = 16;
  if (i->lanes <= 8 && any(6) == 0) i->first = 8;
  i->no_mask = any(i->lanes == 1 ? 8 : 5) == 0 ? i->lanes != 1 : i->lanes == 1;
  i->saturate = any(8) == 0;
  if (i->op == OP_CMP || i->op == OP_CSEL || any(6) == 0) i->cond = (u8)(1 + any(6));
  if (i->cond != C_NONE && any(12) == 0) i->cond = any(2) ? C_U : C_O;
  if (i->op == OP_SEL) {
    if (any(2)) i->cond = C_NONE, i->predicate = P_NORMAL;
    else i->cond = any(2) ? C_GE : C_L;
  } else if (any(6) == 0) i->predicate = (u8)(any(4) ? P_NORMAL : 1 + any(3));
  i->inverse = i->predicate != P_NONE && any(2);
  i->flag = (u8)(i->lanes == 32 || i->first == 16 ? any(2) * 2 : any(3));
  if (i->op == OP_MATH) i->function = FUNCTIONS[any(COUNT(FUNCTIONS))], i->cond = C_NONE;
  if (i->op == OP_BFN) i->function = (u8)any(256), i->cond = C_NONE, i->saturate = false;
  const u32 common = TYPES[any(COUNT(TYPES))];
  struct operand *const d = &i->dst;
  d->type = (u8)(any(5) ? common : TYPES[any(COUNT(TYPES))]);
  const u32 size = type_size(d->type);
  d->file = GRF;
  d->nr = some_register();
  d->hstride = (u8)(size < 4 && any(2) ? 4 / size : any(12) ? 1 : 1u << any(3));
  if (i->lanes == 1) d->sub = (u8)(any(64) / size * size);
  else if (any(10) == 0) d->sub = (u8)(any(64) / size * size);
  if (any(8) == 0 || (i->op == OP_CMP && any(3))) d->file = ARF, d->nr = A_NULL << 4, d->sub = 0;
  else if (any(12) == 0) d->file = ARF, d->nr = (u8)(A_ACC << 4 | any(3) * 2);
  for (u32 k = 0; k < sources; k++) source(&i->src[k], i, k, common);
  return eu_refuses(i, 128) == NULL;
}

struct program {
  u32 words[4096][4];
  u32 n;
  /** Instructions, for who wants to see them. */
  bool one_lane;
};
static struct program made;
static void add(const struct inst *i) {
  struct inst again;
  if (made.n >= COUNT(made.words) - 8) return;
  if (!encode(i, made.words[made.n])) return;
  if (eu_decode(made.words[made.n], &again) != NULL || eu_refuses(&again, 128) != NULL) return;
  made.n++;
}
/** 32 bits by 32: two instructions. */
static void multiply(void) {
  struct inst i = {.op = OP_MUL, .form = FORM_TWO, .sources = 2, .bytes = 16, .lanes = (u8)(width == 32 ? 16 : width), .no_mask = any(4) == 0};
  const u8 type = any(2) ? UD : D;
  const u8 a = some_register(), b = some_register(), sub = (u8)(any(16) * 4);
  const bool one = any(2), other = any(8) == 0, known = any(3) == 0;
  const u32 factor = bits32();
  i.dst = (struct operand){.file = ARF, .type = type, .nr = A_ACC << 4, .hstride = 1};
  i.src[0] = (struct operand){.file = GRF, .type = type, .nr = a, .vstride = 1, .width = 1};
  i.src[1] = (struct operand){.file = GRF, .type = UW, .nr = b, .sub = one ? sub : 0, .vstride = one ? 0 : 2, .width = 1};
  if (known) i.src[1] = (struct operand){.file = IMM, .type = UW, .imm = (factor & 0xffff) * 0x10001};
  add(&i);
  i.op = any(8) ? OP_MACL : OP_MACH;
  i.dst = (struct operand){.file = GRF, .type = type, .nr = any(3) == 0 ? a : some_register(), .hstride = 1};
  if (other) i.src[0].nr = some_register();
  i.src[1].type = type;
  i.src[1].vstride = one ? 0 : 1;
  if (known) i.src[1].imm = any(8) ? factor : bits32();
  add(&i);
}
static void message(void) {
  struct inst i = {.op = OP_SEND, .form = FORM_SEND, .sources = 2, .bytes = 16, .lanes = (u8)width, .no_mask = any(6) == 0, .function = any(3) ? TO_SAMPLER : TO_SLM};
  if (width == 32) i.function = TO_SAMPLER;
  i.dst = (struct operand){.file = GRF, .type = UD, .nr = some_register(), .hstride = 1};
  i.src[0] = (struct operand){.file = GRF, .type = UD, .nr = some_register()};
  i.src[1] = (struct operand){.file = GRF, .type = UD, .nr = some_register()};
  if (any(5) == 0) i.predicate = P_NORMAL, i.flag = (u8)any(3);
  if (i.function == TO_SAMPLER) {
    i.second_length = (u8)any(2);
    i.descriptor = (1 + any(2)) << 25 | (1 + any(2)) << 20;
  } else {
    // A number of 32 bits for each lane, by an address of 32 bits.
    const bool write = any(2);
    i.second_length = write;
    i.descriptor = 1u << 25 | (write ? 0 : 1u << 20) | 2u << 9 | 2u << 7 | (write ? 4 : 0);
    if (write) i.dst = (struct operand){.file = ARF, .type = UD, .hstride = 1};
  }
  add(&i);
}
static struct inst jump(u32 op) {
  u32 sources;
  struct inst i = {.op = (u8)op, .bytes = 16, .lanes = (u8)width};
  i.form = (u8)eu_form(op, &sources);
  i.sources = (u8)sources;
  if (any(4) != 0) {
    i.predicate = any(12) ? P_NORMAL : (u8)(2 + any(2));
    i.inverse = any(2);
    i.flag = (u8)(width == 32 ? any(2) * 2 : any(3));
  }
  return i;
}
static void place(u32 at, u32 op, const struct inst *how, u32 jip, u32 uip) {
  struct inst i = *how;
  i.op = (u8)op;
  i.jip = (i32)(jip - at) * 16;
  i.uip = (i32)(uip - at) * 16;
  encode(&i, made.words[at]);
}
/**
 * One that nobody writes, now and then, and which the hardware takes: jip is anywhere from an instruction on, backwards too, and isn't uip;
 * an else has a predicate; or it's for fewer lanes than the thread has.
 */
static void place_any(u32 at, u32 op, const struct inst *how, u32 jip, u32 uip, u32 from) {
  struct inst i = *how;
  if (any(5) == 0) jip = from + any(uip + 1 - from);
  if (any(5) == 0) i.predicate = any(6) ? P_NORMAL : (u8)(2 + any(2)), i.inverse = any(2), i.flag = (u8)(width == 32 ? any(2) * 2 : any(3));
  if (any(12) == 0) i.lanes = (u8)(width / 2), i.first = (u8)(width > 8 && any(2) ? width / 2 : 0);
  if (any(12) == 0) i.no_mask = true;
  place(at, op, &i, jip, uip);
}
/** A comparison, most often, so that flags are what jumps want. */
static void decide(void) {
  struct inst i;
  for (u32 n = 0; n < 40; n++)
    if (make(&i) && i.op == OP_CMP && i.lanes == width && i.predicate == P_NONE) {
      add(&i);
      return;
    }
}
/** What's in a loop that jumps out of it, or to its end: told later where that is. */
struct open {
  u32 at[64], op[64], n;
};
static void statements(u32 depth, struct open *loop, u32 many) {
  for (u32 n = 0; n < many; n++) {
    const u32 what = any(24);
    struct inst i;
    if (made.n > COUNT(made.words) / 2) return;
    if (what < 14 || depth > 4) {
      if (make(&i)) add(&i);
    } else if (what == 14) message();
    else if (what == 15) multiply();
    else if (what < 19) {
      // if, else, endif
      if (any(3)) decide();
      const struct inst how = jump(OP_IF);
      const u32 begin = made.n++;
      statements(depth + 1, loop, any(6));
      const bool other = any(2);
      u32 middle = 0;
      if (other) {
        middle = made.n++;
        statements(depth + 1, loop, any(6));
      }
      const u32 end = made.n++;
      place(begin, OP_IF, &how, other ? middle + 1 : end, end);
      struct inst all = jump(OP_ELSE);
      all.predicate = P_NONE;
      if (other) place_any(middle, OP_ELSE, &all, end, end, begin);
      place(end, OP_ENDIF, &all, end + 1, end + 1);
    } else if (what < 21) {
      // A loop, which ends most often: there's a limit to what's run.
      struct open inside = {0};
      const u32 begin = made.n;
      statements(depth + 1, &inside, 1 + any(6));
      decide();
      if (any(4) != 0) {
        inside.op[inside.n] = OP_BREAK;
        inside.at[inside.n++] = made.n++;
      }
      statements(depth + 1, &inside, any(4));
      const struct inst how = jump(OP_WHILE);
      const u32 end = made.n++;
      place(end, OP_WHILE, &how, begin, begin);
      for (u32 k = 0; k < inside.n; k++) {
        const struct inst out = jump(inside.op[k]);
        // (The next end of an if would be right for the first; that of the loop is it, too.)
        place_any(inside.at[k], inside.op[k], &out, end, end, begin);
      }
    } else if (what == 21 && loop != NULL && loop->n < 60) {
      decide();
      loop->op[loop->n] = any(3) ? OP_BREAK : OP_CONT;
      loop->at[loop->n++] = made.n++;
    } else if (what == 22) {
      // goto, and join.
      const u32 begin = made.n++;
      statements(depth + 1, NULL, any(5));
      const u32 end = made.n++;
      static const u8 FAR[] = {OP_GOTO, OP_GOTO, OP_HALT, OP_BRC};
      struct inst how = jump(FAR[any(COUNT(FAR))]);
      how.branch_control = how.op == OP_GOTO && any(6) == 0;
      place_any(begin, how.op, &how, end, end, begin > 8 ? begin - 8 : 0);
      how.predicate = P_NONE;
      how.branch_control = false;
      place(end, OP_JOIN, &how, end + 1, end + 1);
    } else if (what == 23) {
      const u32 begin = made.n++;
      statements(depth + 1, NULL, any(4));
      struct inst how = jump(any(3) ? OP_JMPI : OP_BRD);
      if (how.op == OP_JMPI) how.lanes = 1, how.no_mask = true;
      if (how.op == OP_JMPI && how.predicate != P_NONE) how.predicate = P_NORMAL;
      place(begin, how.op, &how, made.n, made.n);
    }
  }
}
static void whole_program(void) {
  static const u8 WIDTHS[] = {16, 16, 16, 16, 8, 32};
  made.n = 0;
  width = WIDTHS[any(COUNT(WIDTHS))];
  few = 4 + any(12);
  statements(0, NULL, 4 + any(40));
  struct inst last = {.op = OP_SEND, .form = FORM_SEND, .lanes = 8, .no_mask = true, .ends = true, .function = TO_GATEWAY, .descriptor = 0x02000010,
                      .bytes = 16, .sources = 2};
  last.src[0].file = GRF;
  encode(&last, made.words[made.n++]);
}

// ------------------------------------------------------------------ both ways

static struct card card;
static const struct job job = {.who = "rcs0", .space = {.root = 1}};
static struct thread one, other;
static u8 slm[2][4096];
static u64 done;
static bool quiet;
static void show(void) {
  for (u32 n = 0; n < made.n; n++) {
    struct inst i;
    if (made.words[n][0] == OP_NOP) continue;
    char text[200] = "?";
    if (eu_decode(made.words[n], &i) == NULL) eu_text(&i, text, sizeof text);
    printf("  %4x  %s\n", n * 16, text);
  }
}
/** Whether threads are the same; what isn't is told. */
static bool same(const char *which, u32 turn) {
  static const struct {
    const char *name;
    u32 at, n;
  } PARTS[] = {{"the general registers", 0, ARF0},
               {"an accumulator", ARF0 + ACC, 128},
               {"accumulators' upper bits", ARF0 + ACC_HIGH, 128},
               {"accumulators", ARF0 + ACC, ACC_HIGH},
               {"flags", ARF0 + FLAGS, 16},
               {"other registers", ARF0 + ADDRESS, ARF_END - ADDRESS},
               // (Nobody writes there.)
               {"what's behind the registers", ARF0 + ARF_END, ARF_BYTES - ARF_END + sizeof one.written}};
  const u8 *const a = registers(&one), *const b = registers(&other);
  bool good = true;
  for (u32 k = 0; k < COUNT(PARTS) && good; k++)
    for (u32 n = 0; n < PARTS[k].n; n += 4) {
      const u32 at = PARTS[k].at + n;
      if (memcmp(a + at, b + at, 4) == 0) continue;
      u32 x, y;
      memcpy(&x, a + at, 4);
      memcpy(&y, b + at, 4);
      if (!quiet) printf("%s, turn %u: %s: byte %u (r%u.%u) is %08x, not %08x\n", which, turn, PARTS[k].name, at, at / 64, at % 64, y, x);
      good = false;
      break;
    }
  if (one.ip != other.ip || one.ran != other.ran || one.left != other.left || memcmp(one.at, other.at, sizeof one.at) != 0 ||
      one.faulted != other.faulted || one.ended != other.ended) {
    if (!quiet) printf("%s, turn %u: at byte 0x%x after %llu, left %x, not 0x%x after %llu, left %x\n", which, turn, other.ip, (unsigned long long)other.ran, other.left,
           one.ip, (unsigned long long)one.ran, one.left);
    for (u32 n = 0; n < LANES; n++)
      if (one.at[n] != other.at[n] && !quiet) printf("  lane %u is at 0x%x, not 0x%x\n", n, other.at[n], one.at[n]);
    good = false;
  }
  if (memcmp(slm[0], slm[1], sizeof slm[0]) != 0) {
    if (!quiet) printf("%s, turn %u: shared memory isn't the same\n", which, turn);
    good = false;
  }
  return good;
}
static void prepare(struct thread *t, u32 lanes, u32 cr0, u32 n) {
  eu_begin(t);
  t->job = &job;
  t->kind = "shader";
  t->instructions = CODE;
  t->instruction_base = CODE;
  t->grfs = 128;
  t->lanes = lanes;
  t->cr0 = cr0;
  t->slm = slm[n];
  t->slm_bytes = sizeof slm[n];
  t->number = 3;
  t->sampler = t->pixel = t->typed = t->urb = t->rays = echo;
}
static u32 some_cr0(void) { return any(3) == 0 ? CR_KEEP_F | CR_KEEP_HF | CR_KEEP_DF : any(4) == 0 ? any(4) << CR_ROUND | any(2) << 10 | any(2) << 7 : 0; }
/** The program that's in memory, by both ways, with several threads. */
static bool both(const char *which, u32 threads, u32 longest, bool wild) {
  eu_look(&card);
  eu_invalidate(&card);
  const u32 all = width == 32 ? ONES : BIT(width) - 1, cr0 = some_cr0();
  for (u32 k = 0; k < threads; k++) {
    const u32 lanes = any(3) ? all : wild ? bits32() : (bits32() & all) == 0 ? 1 : bits32() & all;
    if (lanes == 0) continue;
    for (u32 n = 0; n < sizeof one.grf / 4; n++) ((u32 *)one.grf)[n] = wild && any(4) ? MEMORY + any(0x4000) * 4 : number(any(3) ? F : UD);
    for (u32 n = 0; n < FLAGS / 4; n++) ((u32 *)one.arf)[n] = number(F);
    for (u32 n = 0; n < 4; n++) ((u32 *)(one.arf + FLAGS))[n] = any(3) ? bits32() : ONES;
    for (u32 n = 0; n < 8; n++) ((u32 *)(one.arf + ADDRESS))[n] = any(0x2000) | any(0x2000) << 16;
    for (u32 n = 0; n < sizeof slm[0] / 4; n++) ((u32 *)slm[0])[n] = number(F);
    memcpy(slm[1], slm[0], sizeof slm[0]);
    memcpy(other.grf, one.grf, sizeof one.grf);
    memcpy(other.arf, one.arf, sizeof one.arf);
    prepare(&one, lanes, cr0, 0);
    prepare(&other, lanes, cr0, 1);
    enum ran a = RUNS;
    for (u32 turn = 0; a == RUNS && one.ran < longest; turn++) {
      const u32 most = any(4) ? 1 + any(400) : 1 + any(30);
      eu_ways.jit = TRANSLATED_AT_ONCE;
      const enum ran b = eu_run(&card, &other, most);
      // (Translated code ends a turn where a block does.)
      const u64 these = other.ran - one.ran;
      if (these > most) printf("%s, turn %u: %llu instructions, where %u are the most\n", which, turn, (unsigned long long)these, most);
      eu_ways.jit = NOT_TRANSLATED;
      a = eu_run(&card, &one, these == 0 ? 1 : these);
      bool good = same(which, turn);
      if (a != b && !quiet) printf("%s, turn %u: it's %u, not %u\n", which, turn, b, a);
      good &= a == b && these <= most;
      if (!good) return false;
      if (a == WAITS) break;
    }
    done += one.ran;
  }
  return true;
}
/** Code with bits of it turned around. */
static void spoil(void) {
  for (u32 n = 1 + any(6); n > 0; n--) {
    u32 *const w = made.words[any(made.n)];
    w[any(4)] ^= BIT(any(32));
  }
}
static void write_code(void) {
  memset(code_there, 0, RANDOM_BYTES);
  // (So that it's always other code.)
  static u32 serial;
  serial++;
  memcpy(code_there, made.words, made.n * 16 < RANDOM_BYTES - 16 ? made.n * 16 : RANDOM_BYTES - 16);
  memcpy(code_there + PAGE - 4, &serial, made.n * 16 < PAGE ? 4 : 0);
}

/** Leaves out whatever it goes wrong without, too. */
static void shrink(const char *which, u64 from, bool wild) {
  quiet = true;
  for (u32 size = 16; size > 0; size /= 2)
    for (u32 n = 0; n + size < made.n; n += size) {
      u32 was[16][4];
      memcpy(was, made.words[n], size * 16);
      for (u32 k = n; k < n + size; k++) {
        struct inst i;
        if (eu_decode(made.words[k], &i) == NULL && i.form == FORM_BRANCH && size > 1) continue;
        memset(made.words[k], 0, 16);
        made.words[k][0] = OP_NOP;
      }
      write_code();
      seed = from;
      if (both(which, 6, 3000, wild)) memcpy(made.words[n], was, size * 16);
    }
  quiet = false;
  write_code();
  seed = from;
  both(which, 6, 3000, wild);
}

// ------------------------------------------------------------------ large ones

/** A program that's in memory from an instruction on, once, whatever its registers and flags are (0), and once more when it's translated. */
static bool translated(const char *which, u32 at, u32 instructions) {
  u64 ran[2];
  for (u32 k = 0; k < 2; k++) {
    memset(&other, 0, sizeof other);
    prepare(&other, 0xffff, 0, 1);
    other.instructions = other.instruction_base = CODE + at * 16;
    eu_ways.jit = TRANSLATED_AT_ONCE;
    const enum ran how = eu_run(&card, &other, 1000000);
    ran[k] = other.ran;
    if (how != ENDED) return printf("%s: it's %u after %llu instructions\n", which, how, (unsigned long long)other.ran), false;
  }
  if (ran[0] != instructions || ran[1] != instructions)
    return printf("%s: %llu and %llu instructions, not %u\n", which, (unsigned long long)ran[0], (unsigned long long)ran[1], instructions), false;
  return true;
}
static void too_long(int n) {
  static const char words[] = "eu_jit: a large program isn't translated in a minute\n";
  (void)!write(1, words, sizeof words - 1);
  _exit(1);
}
/** What a program can have most of: numbers of its own, for which there's a table; and jumps over places where others wait. */
static bool large(void) {
  u32 (*const to)[4] = (u32(*)[4])(void *)code_there;
  struct inst last = {.op = OP_SEND, .form = FORM_SEND, .lanes = 8, .no_mask = true, .ends = true, .function = TO_GATEWAY, .descriptor = 0x02000010,
                      .bytes = 16, .sources = 2};
  last.src[0].file = GRF;
  signal(SIGALRM, too_long);
  alarm(60);
  bool good = true;
  eu_look(&card);
  eu_invalidate(&card);
  memset(code_there, 0, CODE_BYTES);
  enum { EACH = 2500, PROGRAMS = 8 };
  for (u32 p = 0; p < PROGRAMS; p++) {
    for (u32 n = 0; n < EACH; n++) {
      struct inst i = {.op = OP_MOV, .form = FORM_ONE, .lanes = 16, .bytes = 16, .sources = 1};
      i.dst = (struct operand){.file = GRF, .type = UD, .nr = (u8)(10 + n % 100), .hstride = 1};
      i.src[0] = (struct operand){.file = IMM, .type = UD, .imm = 0x1000000 + p * EACH + n};
      encode(&i, to[p * (EACH + 1) + n]);
    }
    encode(&last, to[p * (EACH + 1) + EACH]);
  }
  for (u32 p = 0; p < PROGRAMS && good; p++) good = translated("many numbers", p * (EACH + 1), EACH + 1);

  // Each goto is taken by nobody, and would go over all places that those after it have made.
  eu_look(&card);
  eu_invalidate(&card);
  memset(code_there, 0, CODE_BYTES);
  enum { JUMPS = 1700 };
  for (u32 n = 0; n < JUMPS; n++) {
    struct inst i = {.op = OP_GOTO, .form = FORM_BRANCH, .lanes = 16, .bytes = 16, .predicate = P_NORMAL, .branch_control = true};
    i.jip = i.uip = JUMPS * 16;
    u32 sources;
    i.form = (u8)eu_form(OP_GOTO, &sources);
    encode(&i, to[n]);
    i = (struct inst){.op = OP_JOIN, .form = i.form, .lanes = 16, .bytes = 16, .jip = 16, .uip = 16};
    encode(&i, to[JUMPS + n]);
  }
  encode(&last, to[2 * JUMPS]);
  const u64 had = eu_jit_counts(eu_jit_mine()).programs;
  good &= translated("many jumps", 0, 2 * JUMPS + 1);
  if (eu_jit_mine() != NULL && eu_jit_counts(eu_jit_mine()).programs == had) good = false, printf("many jumps: they aren't translated\n");
  alarm(0);
  return good;
}

int main(int argc, char **argv) {
  const u32 many = argc > 1 ? (u32)atol(argv[1]) : 2000;
  const u64 first = argc > 2 ? (u64)atol(argv[2]) : 1;
  code_there = aligned_alloc(PAGE, CODE_BYTES);
  memory_there = aligned_alloc(PAGE, MEMORY_BYTES);
  memset(memory_there, 0, MEMORY_BYTES);
  card.o.shaders = SHADERS_NONE;
  eu_ways.slow = true;
  eu_new(&card);
  int bad = argc > 1 ? 0 : !large();
  for (u64 n = first; n < first + many && bad < 5; n++) {
    seed = n * 0x9e3779b97f4a7c15ull + 12345;
    whole_program();
    const bool wild = n % 8 == 7;
    if (wild) spoil();
    write_code();
    char which[60];
    snprintf(which, sizeof which, "program %llu%s", (unsigned long long)n, wild ? " (spoiled)" : "");
    const u64 from = seed;
    if (both(which, 6, 3000, wild)) continue;
    bad++;
    if (getenv("SHOW") == NULL) continue;
    shrink(which, from, wild);
    show();
  }
  printf("eu_jit: %u programs, %.1f million instructions, %d of them wrong\n", many, (double)done * 1e-6, bad);
  if (eu_jit_mine() == NULL) return printf("nothing's translated on this host\n"), bad != 0;
  const struct eu_jit_counts n = eu_jit_counts(eu_jit_mine());
  const double part = (double)n.done / (double)done, calls = (double)n.calls / (double)n.instructions;
  printf("  %.0f %% of them in translated code, of which %.0f %% are left to C\n", 100 * part, 100 * calls);
  if (part < 0.5 || calls > 0.5) bad++, printf("  that's too little to say anything\n");
  return bad != 0;
}

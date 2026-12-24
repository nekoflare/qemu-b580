// The Xtensa in GuC, one instruction at a time. xtensa.h says what of an
// Xtensa it is. xtensa_jit.c has to do the same as this does, and
// tests/xtensa.c sees to that.
#include "xtensa.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

/**
 * The vectors are where GuC 70.72.1 has code for them, from its VECBASE (a400): levels 2 to 5 at a404, a428, a468 and
 * a4a8, an exception at a50c. Guesses: which interrupt has which level, and EXCM's level (Tensilica's own cores have 3).
 */
const struct xt_config XT_GUC = {
    .exception = 0x10c, .level = {0, 0, 0x004, 0x028, 0x068, 0x0a8}, .interrupts = {0, 0, ONES}, .excm_level = 3,
};

enum { PAGES = 1 << 20 };
enum { CODE_BYTES = 1 << 23 };

static void *zeroes(size_t n) {
  void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p == MAP_FAILED) bug("no memory for an Xtensa");
  return p;
}
struct xt *xt_new(const struct xt_config *config, struct xt_bus bus, bool jit) {
  struct xt *x = calloc(1, sizeof *x);
  x->config = *config;
  x->bus = bus;
  // (One after the other: the translated code has one register for the first, and knows how far the second is.)
  x->read = zeroes(3 * PAGES * sizeof(u8 *));
  x->write = x->read + PAGES;
  x->ram = x->write + PAGES;
  x->code = zeroes(CODE_BYTES);
  if (jit) x->jit = xt_jit_new(x);
  xt_reset(x, 0);
  return x;
}
void xt_free(struct xt *x) {
  if (x->jit != NULL) xt_jit_free(x->jit);
  munmap(x->read, 3 * PAGES * sizeof(u8 *));
  munmap(x->code, CODE_BYTES);
  free(x);
}

/** Has any of these bytes been translated? */
static bool translated(struct xt *x, u32 at, u32 n) {
  for (u32 l = at / 64; l <= (at + n - 1) / 64; l++)
    if (x->code[l / 64] >> l % 64 & 1) return true;
  return false;
}
void xt_changed(struct xt *x, u32 at, u32 n) {
  if (x->jit != NULL && n > 0 && translated(x, at, n)) xt_jit_forget(x);
}
void xt_map(struct xt *x, u32 at, u32 n, void *memory, bool writable) {
  for (u32 p = at / PAGE, i = 0; i < n / PAGE; p++, i++) {
    xt_changed(x, p * PAGE, PAGE);
    x->read[p] = memory == NULL ? NULL : (u8 *)memory + (size_t)i * PAGE - (size_t)p * PAGE;
    x->write[p] = x->ram[p] = writable ? x->read[p] : NULL;
  }
}

void xt_reset(struct xt *x, u32 pc) {
  if (x->jit != NULL) xt_jit_forget(x);
  memset(x->a, 0, sizeof x->a);
  memset(x->epc, 0, sizeof x->epc);
  memset(x->eps, 0, sizeof x->eps);
  memset(x->excsave, 0, sizeof x->excsave);
  memset(x->mpu_at, 0, sizeof x->mpu_at);
  memset(x->mpu_what, 0, sizeof x->mpu_what);
  x->pc = pc;
  x->sar = x->vecbase = x->exccause = x->excvaddr = x->intenable = x->interrupt = x->scompare1 = x->cacheadrdis = 0;
  x->ps = XT_PS_EXCM | 0xf;
  x->budget = 0;
  x->left = 0;
  x->waiting = false;
  x->stopped = NULL;
}

void xt_look(struct xt *x) {
  x->left += x->budget;
  x->budget = 0;
  x->looks = true;
}
static void stops(struct xt *x, const char *what, u32 v) {
  snprintf(x->why, sizeof x->why, "%s (%x) at %08x", what, v, x->pc);
  x->stopped = x->why;
  xt_look(x);
}
/** An exception; pc is the instruction's. */
static void raises(struct xt *x, u32 cause, u32 at) {
  if (x->ps & XT_PS_EXCM) {
    stops(x, "an exception in an exception", cause);
    return;
  }
  x->epc[1] = x->pc;
  x->exccause = cause;
  x->excvaddr = at;
  x->ps |= XT_PS_EXCM;
  x->pc = x->vecbase + x->config.exception;
  xt_look(x);
}
void xt_interrupt(struct xt *x, u32 which, bool on) {
  x->interrupt = on ? x->interrupt | BIT(which) : x->interrupt & ~BIT(which);
  xt_look(x);
}
static bool interrupted(struct xt *x) {
  const u32 there = x->interrupt & x->intenable;
  if (there == 0) return false;
  u32 now = x->ps & XT_PS_LEVEL;
  if (x->ps & XT_PS_EXCM && now < x->config.excm_level) now = x->config.excm_level;
  for (u32 l = 7; l > now && l >= 2; l--)
    if (there & x->config.interrupts[l]) {
      x->epc[l] = x->pc;
      x->eps[l] = x->ps;
      x->ps = (x->ps & ~XT_PS_LEVEL) | l | XT_PS_EXCM;
      x->pc = x->vecbase + x->config.level[l];
      x->waiting = false;
      return true;
    }
  return false;
}

// ------------------------------------------------------------------ memory

bool xt_load(struct xt *x, u32 at, u32 n, u32 *v) {
  if (at % n != 0) {
    raises(x, XT_UNALIGNED, at);
    return false;
  }
  const u8 *page = x->read[at / PAGE];
  *v = 0;
  if (page != NULL)
    memcpy(v, page + at, n);
  else if (!x->bus.load(x->bus.arg, at, n, v)) {
    raises(x, XT_BUS_ERROR, at);
    return false;
  }
  return true;
}
bool xt_store(struct xt *x, u32 at, u32 n, u32 v) {
  if (at % n != 0) {
    raises(x, XT_UNALIGNED, at);
    return false;
  }
  u8 *page = x->write[at / PAGE];
  // (A page with translated code isn't to be written without a look at what's written: xtensa_jit.c takes it from `write`.)
  if (page == NULL && (page = x->ram[at / PAGE]) != NULL) xt_changed(x, at, n);
  if (page != NULL)
    memcpy(page + at, &v, n);
  else if (!x->bus.store(x->bus.arg, at, n, v)) {
    raises(x, XT_BUS_ERROR, at);
    return false;
  }
  return true;
}

// ---------------------------------------------------------- what it means

static u32 extended(u32 v, u32 bits) { return (u32)((i32)(v << (32 - bits)) >> (32 - bits)); }
static bool byte(struct xt *x, u32 at, u32 *v) {
  const u8 *page = x->read[at / PAGE];
  if (page == NULL) return false;
  *v = page[at];
  return true;
}

/** Op 0: three registers, and all sorts. */
static void decode_zero(struct xt_insn *i, u32 w) {
  const u32 op1 = FIELD(w, 19, 16), op2 = FIELD(w, 23, 20), r = i->r, s = i->s, t = i->t;
  static const u8 ADDS[8] = {X_ADD, X_ADDX2, X_ADDX4, X_ADDX8, X_SUB, X_SUBX2, X_SUBX4, X_SUBX8};
  static const u8 MULS[16] = {[6] = X_SALTU, [7] = X_SALT, [8] = X_MULL, [10] = X_MULUH, [11] = X_MULSH, [12] = X_QUOU,
                              [13] = X_QUOS, [14] = X_REMU, [15] = X_REMS};
  static const u8 MOVES[16] = {[4] = X_MIN, [5] = X_MAX, [6] = X_MINU, [7] = X_MAXU, [8] = X_MOVEQZ, [9] = X_MOVNEZ,
                               [10] = X_MOVLTZ, [11] = X_MOVGEZ};
  switch (op1) {
  case 0:
    if (op2 >= 8) i->op = ADDS[op2 - 8];
    if (op2 >= 1 && op2 <= 3) i->op = op2 == 1 ? X_AND : op2 == 2 ? X_OR : X_XOR;
    if (op2 == 6 && s <= 1) i->op = s == 0 ? X_NEG : X_ABS;
    if (op2 == 4) {
      if (r == 0 && t == 0) i->op = X_SSR;
      if (r == 1 && t == 0) i->op = X_SSL;
      if (r == 2 && t == 0) i->op = X_SSA8L;
      if (r == 3 && t == 0) i->op = X_SSA8B;
      if (r == 4 && t <= 1) i->op = X_SSAI, i->imm = s | t << 4;
      if (r == 14) i->op = X_NSA;
      if (r == 15) i->op = X_NSAU;
    }
    if (op2 == 5) {
      if (r == 11) i->op = X_RPTLB0;
      if (r == 13) i->op = X_PPTLB;
      if (r == 14) i->op = X_WPTLB;
      if (r == 15) i->op = X_RPTLB1;
    }
    if (op2 == 0) {
      if (r == 0 && t == 0 && s == 0) i->op = X_ILL;
      if (r == 0 && t == 8 && s == 0) i->op = X_RET;
      if (r == 0 && t == 10) i->op = X_JX;
      if (r == 0 && t == 12) i->op = X_CALLX0;
      // ISYNC, RSYNC, ESYNC, DSYNC, EXCW, MEMW, EXTW, NOP: all is done in its order here anyway.
      if (r == 2 && s == 0 && (t <= 3 || t == 8 || t == 12 || t == 13 || t == 15)) i->op = X_NOP;
      if (r == 3 && t == 0 && s == 0) i->op = X_RFE;
      if (r == 3 && t == 1 && s >= 2 && s <= 7) i->op = X_RFI, i->imm = s;
      if (r == 4) i->op = X_BREAK;
      if (r == 5 && t == 0 && s == 0) i->op = X_SYSCALL;
      if (r == 6) i->op = X_RSIL, i->imm = s;
      if (r == 7 && t == 0) i->op = X_WAITI, i->imm = s;
    }
    break;
  case 1:
    if (op2 <= 1) i->op = X_SLLI, i->imm = 32 - (t | (op2 & 1) << 4);
    if (op2 == 2 || op2 == 3) i->op = X_SRAI, i->imm = s | (op2 & 1) << 4;
    if (op2 == 4) i->op = X_SRLI, i->imm = s;
    if (op2 == 6) i->op = X_XSR, i->imm = r << 4 | s;
    if (op2 == 8) i->op = X_SRC;
    if (op2 == 9 && s == 0) i->op = X_SRL;
    if (op2 == 10 && t == 0) i->op = X_SLL;
    if (op2 == 11 && s == 0) i->op = X_SRA;
    if (op2 == 12) i->op = X_MUL16U;
    if (op2 == 13) i->op = X_MUL16S;
    break;
  case 2:
    if (MULS[op2] != 0) i->op = MULS[op2];
    break;
  case 3:
    if (op2 <= 1) i->op = op2 == 0 ? X_RSR : X_WSR, i->imm = r << 4 | s;
    if (op2 == 2 || op2 == 3) i->op = op2 == 2 ? X_SEXT : X_CLAMPS, i->imm = t + 7;
    if (MOVES[op2] != 0) i->op = MOVES[op2];
    break;
  case 4:
  case 5: i->op = X_EXTUI, i->imm = (s | (op1 & 1) << 4) | ((2u << op2) - 1) << 8; break;
  }
}

/** Op 2: a register and 8 bits, mostly loads and stores. */
static void decode_two(struct xt_insn *i, u32 w) {
  const u32 imm = w >> 16;
  switch (i->r) {
  case 0: i->op = X_L8UI, i->imm = imm; break;
  case 1: i->op = X_L16UI, i->imm = imm * 2; break;
  case 9: i->op = X_L16SI, i->imm = imm * 2; break;
  case 2:
  case 11: i->op = X_L32I, i->imm = imm * 4; break; // (11: L32AI. Nothing's seen out of its order here.)
  case 4: i->op = X_S8I, i->imm = imm; break;
  case 5: i->op = X_S16I, i->imm = imm * 2; break;
  case 6:
  case 15: i->op = X_S32I, i->imm = imm * 4; break; // (15: S32RI)
  case 7: i->op = X_NOP; break;                      // The caches', of which there are none here.
  case 10: i->op = X_MOVI, i->imm = extended(i->s << 8 | imm, 12); break;
  case 12: i->op = X_ADDI, i->imm = extended(imm, 8); break;
  case 13: i->op = X_ADDI, i->imm = extended(imm, 8) << 8; break;
  case 14: i->op = X_S32C1I, i->imm = imm * 4; break;
  }
}

bool xt_decode(struct xt *x, u32 pc, struct xt_insn *i) {
  static const u32 B4[16] = {ONES, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 16, 32, 64, 128, 256};
  static const u8 REGISTERS[16] = {X_BNONE, X_BEQ, X_BLT, X_BLTU, X_BALL, X_BBC, X_BBCI, X_BBCI,
                                   X_BANY, X_BNE, X_BGE, X_BGEU, X_BNALL, X_BBS, X_BBSI, X_BBSI};
  u32 b0, b1, b2 = 0;
  if (!byte(x, pc, &b0) || !byte(x, pc + 1, &b1)) return false;
  const u32 op = b0 & 0xf;
  const bool narrow = op >= 8 && op <= 13;
  if (!narrow && !byte(x, pc + 2, &b2)) return false;
  const u32 w = b0 | b1 << 8 | b2 << 16;
  *i = (struct xt_insn){.op = X_UNKNOWN, .n = narrow ? 2 : 3, .t = b0 >> 4, .s = b1 & 0xf, .r = b1 >> 4};
  switch (op) {
  case 0: decode_zero(i, w); break;
  case 1: i->op = X_L32R, i->target = ((pc + 3) & ~3u) + (0xffff0000 | w >> 8) * 4; break;
  case 2: decode_two(i, w); break;
  case 5:
    if ((i->t & 3) == 0) i->op = X_CALL0, i->target = (pc & ~3u) + 4 + extended(w >> 6, 18) * 4;
    break;
  case 6: {
    const u32 m = i->t >> 2;
    i->target = pc + 4 + extended(b2, 8);
    if ((i->t & 3) == 0) i->op = X_J, i->target = pc + 4 + extended(w >> 6, 18);
    if ((i->t & 3) == 1) i->op = X_BEQZ + m, i->target = pc + 4 + extended(w >> 12, 12);
    if ((i->t & 3) == 2) i->op = X_BEQI + m, i->imm = B4[i->r];
    if ((i->t & 3) == 3 && m >= 2) i->op = X_BLTUI + m - 2, i->imm = i->r == 0 ? 32768 : i->r == 1 ? 65536 : B4[i->r];
    break;
  }
  case 7:
    i->op = REGISTERS[i->r];
    i->target = pc + 4 + extended(b2, 8);
    if ((i->r & 6) == 6) i->imm = i->t | (i->r & 1) << 4;
    break;
  case 8: i->op = X_L32I, i->imm = i->r * 4; break;
  case 9: i->op = X_S32I, i->imm = i->r * 4; break;
  case 10: i->op = X_ADD; break;
  case 11: i->op = X_ADDI, i->imm = i->t == 0 ? ONES : i->t, i->t = i->r; break;
  case 12:
    if (i->t & 8)
      i->op = i->t & 4 ? X_BNEZ : X_BEQZ, i->target = pc + 4 + ((i->t & 3) << 4 | i->r);
    else {
      const u32 v = (i->t & 7) << 4 | i->r;
      i->op = X_MOVI, i->imm = v >= 96 ? v - 128 : v, i->t = i->s;
    }
    break;
  case 13:
    if (i->r == 0) i->op = X_MOV;
    if (i->r == 15 && i->t == 0 && i->s == 0) i->op = X_RET;
    if (i->r == 15 && i->t == 2) i->op = X_BREAK;
    if (i->r == 15 && i->t == 3 && i->s == 0) i->op = X_NOP;
    if (i->r == 15 && i->t == 6 && i->s == 0) i->op = X_ILL;
    break;
  }
  return true;
}

// ------------------------------------------------------ special registers

static u32 *special(struct xt *x, u32 n) {
  switch (n) {
  case 3: return &x->sar;
  case 12: return &x->scompare1;
  case 98: return &x->cacheadrdis;
  case 226: return &x->interrupt;
  case 228: return &x->intenable;
  case 230: return &x->ps;
  case 231: return &x->vecbase;
  case 232: return &x->exccause;
  case 238: return &x->excvaddr;
  }
  if (n >= 177 && n <= 183) return &x->epc[n - 176];
  if (n >= 194 && n <= 199) return &x->eps[n - 192];
  if (n >= 209 && n <= 215) return &x->excsave[n - 208];
  return NULL;
}
static bool special_read(struct xt *x, u32 n, u32 *v) {
  const u32 *p = special(x, n);
  *v = 0;
  if (n == 90) return true; // MPUCFG or its like: only written here.
  if (n == 234)
    *v = (u32)x->done; // CCOUNT: an instruction a cycle.
  else if (p == NULL)
    return false;
  else
    *v = *p;
  return true;
}
static bool special_write(struct xt *x, u32 n, u32 v) {
  if (n == 90) return true;
  if (n == 226) { // INTSET
    x->interrupt |= v;
    return true;
  }
  if (n == 227) { // INTCLEAR
    x->interrupt &= ~v;
    return true;
  }
  u32 *p = special(x, n);
  if (p == NULL) return false;
  *p = n == 3 ? v & 0x3f : v;
  return true;
}

// The MPU only answers what it was told: nothing's kept from being read or written.
enum { PROBED_BACKGROUND = BIT(30), PROBED = BIT(31) };
static u32 mpu_probe(struct xt *x, u32 at) {
  for (int e = XT_MPU - 1; e >= 0; e--)
    if ((x->mpu_at[e] & 1) && (x->mpu_at[e] & ~0x1fu) <= at) return (x->mpu_what[e] & 0x1fff00) | (u32)e | PROBED;
  return PROBED_BACKGROUND | 0x006700; // (read, written and run by everybody, not cached)
}

// -------------------------------------------------------- and what it does

static u32 leading_zeroes(u32 v) { return v == 0 ? 32 : (u32)__builtin_clz(v); }

/** Of those that only calculate: into r, t or SAR. false: it isn't one of them. */
static bool calculates(struct xt *x, const struct xt_insn *i) {
  const u32 s = x->a[i->s], t = x->a[i->t];
  u32 *r = &x->a[i->r];
  switch (i->op) {
  case X_NOP: break;
  case X_ADD: *r = s + t; break;
  case X_ADDX2: *r = s * 2 + t; break;
  case X_ADDX4: *r = s * 4 + t; break;
  case X_ADDX8: *r = s * 8 + t; break;
  case X_SUB: *r = s - t; break;
  case X_SUBX2: *r = s * 2 - t; break;
  case X_SUBX4: *r = s * 4 - t; break;
  case X_SUBX8: *r = s * 8 - t; break;
  case X_AND: *r = s & t; break;
  case X_OR: *r = s | t; break;
  case X_XOR: *r = s ^ t; break;
  case X_NEG: *r = -t; break;
  case X_ABS: *r = (i32)t < 0 ? -t : t; break;
  case X_ADDI: x->a[i->t] = s + i->imm; break;
  case X_MOVI: x->a[i->t] = i->imm; break;
  case X_MOV: x->a[i->t] = s; break;
  case X_SLLI: *r = (u32)((u64)s << i->imm); break;
  case X_SRLI: *r = t >> i->imm; break;
  case X_SRAI: *r = (u32)((i32)t >> i->imm); break;
  case X_EXTUI: *r = t >> (i->imm & 31) & i->imm >> 8; break;
  case X_SEXT: *r = extended(s, i->imm + 1); break;
  // SAR is 0 to 32 (and up to 63 by a WSR): a pair of registers is moved right.
  case X_SLL: *r = (u32)((u64)s << 32 >> x->sar); break;
  case X_SRL: *r = (u32)((u64)t >> x->sar); break;
  case X_SRA: *r = (u32)((i64)(i32)t >> x->sar); break;
  case X_SRC: *r = (u32)(((u64)s << 32 | t) >> x->sar); break;
  case X_SSL: x->sar = 32 - (s & 31); break;
  case X_SSR: x->sar = s & 31; break;
  case X_SSA8L: x->sar = (s & 3) * 8; break;
  case X_SSA8B: x->sar = 32 - (s & 3) * 8; break;
  case X_SSAI: x->sar = i->imm; break;
  case X_MULL: *r = s * t; break;
  case X_MUL16U: *r = (s & 0xffff) * (t & 0xffff); break;
  case X_MUL16S: *r = (u32)((i32)(int16_t)s * (int16_t)t); break;
  case X_MULUH: *r = (u32)((u64)s * t >> 32); break;
  case X_MULSH: *r = (u32)((i64)(i32)s * (i32)t >> 32); break;
  case X_SALT: *r = (i32)s < (i32)t; break;
  case X_SALTU: *r = s < t; break;
  case X_MIN: *r = (i32)s < (i32)t ? s : t; break;
  case X_MAX: *r = (i32)s > (i32)t ? s : t; break;
  case X_MINU: *r = s < t ? s : t; break;
  case X_MAXU: *r = s > t ? s : t; break;
  case X_MOVEQZ: if (t == 0) *r = s; break;
  case X_MOVNEZ: if (t != 0) *r = s; break;
  case X_MOVLTZ: if ((i32)t < 0) *r = s; break;
  case X_MOVGEZ: if ((i32)t >= 0) *r = s; break;
  case X_NSAU: x->a[i->t] = leading_zeroes(s); break;
  case X_NSA: x->a[i->t] = leading_zeroes((i32)s < 0 ? ~s : s) - 1; break;
  case X_CLAMPS: {
    const i32 most = (i32)(BIT(i->imm) - 1);
    *r = (i32)s > most ? (u32)most : (i32)s < -most - 1 ? (u32)(-most - 1) : s;
    break;
  }
  default: return false;
  }
  return true;
}

static bool taken(const struct xt *x, const struct xt_insn *i) {
  const u32 s = x->a[i->s], t = x->a[i->t];
  switch (i->op) {
  case X_BEQZ: return s == 0;
  case X_BNEZ: return s != 0;
  case X_BLTZ: return (i32)s < 0;
  case X_BGEZ: return (i32)s >= 0;
  case X_BEQI: return s == i->imm;
  case X_BNEI: return s != i->imm;
  case X_BLTI: return (i32)s < (i32)i->imm;
  case X_BGEI: return (i32)s >= (i32)i->imm;
  case X_BLTUI: return s < i->imm;
  case X_BGEUI: return s >= i->imm;
  case X_BNONE: return (s & t) == 0;
  case X_BANY: return (s & t) != 0;
  case X_BALL: return (~s & t) == 0;
  case X_BNALL: return (~s & t) != 0;
  case X_BEQ: return s == t;
  case X_BNE: return s != t;
  case X_BLT: return (i32)s < (i32)t;
  case X_BGE: return (i32)s >= (i32)t;
  case X_BLTU: return s < t;
  case X_BGEU: return s >= t;
  case X_BBC: return !(s >> (t & 31) & 1);
  case X_BBS: return s >> (t & 31) & 1;
  case X_BBCI: return !(s >> i->imm & 1);
  default: return s >> i->imm & 1; // X_BBSI
  }
}

void xt_step(struct xt *x) {
  struct xt_insn i;
  if (!xt_decode(x, x->pc, &i)) {
    if (x->bus.call != NULL && x->bus.call(x->bus.arg, x->pc)) x->pc = x->a[0];
    else raises(x, XT_FETCH_ERROR, x->pc);
    return;
  }
  const u32 next = x->pc + i.n;
  const u32 s = x->a[i.s], t = x->a[i.t];
  u32 v = 0;
  if (calculates(x, &i)) {
    x->pc = next;
    return;
  }
  if (i.op >= X_BEQZ && i.op <= X_BBSI) {
    x->pc = taken(x, &i) ? i.target : next;
    return;
  }
  switch (i.op) {
  case X_L8UI:
  case X_L16UI:
  case X_L16SI:
  case X_L32I:
    if (!xt_load(x, s + i.imm, i.op == X_L8UI ? 1 : i.op == X_L32I ? 4 : 2, &v)) return;
    x->a[i.t] = i.op == X_L16SI ? extended(v, 16) : v;
    break;
  case X_L32R:
    if (!xt_load(x, i.target, 4, &v)) return;
    x->a[i.t] = v;
    break;
  case X_S8I:
  case X_S16I:
  case X_S32I:
    if (!xt_store(x, s + i.imm, i.op == X_S8I ? 1 : i.op == X_S32I ? 4 : 2, t)) return;
    break;
  case X_S32C1I:
    if (!xt_load(x, s + i.imm, 4, &v) || (v == x->scompare1 && !xt_store(x, s + i.imm, 4, t))) return;
    x->a[i.t] = v;
    break;

  case X_CALL0:
  case X_CALLX0: x->a[0] = next, x->pc = i.op == X_CALL0 ? i.target : s; return;
  case X_J: x->pc = i.target; return;
  case X_JX: x->pc = s; return;
  case X_RET: x->pc = x->a[0]; return;

  case X_QUOU:
  case X_QUOS:
  case X_REMU:
  case X_REMS: {
    if (t == 0) {
      raises(x, XT_DIVIDED_BY_ZERO, 0);
      return;
    }
    // (By 64 bits, as 80000000 / -1 isn't one of 32: it's 80000000, and nothing's left.)
    const i64 a = (i32)s, b = (i32)t;
    x->a[i.r] = i.op == X_QUOU ? s / t : i.op == X_REMU ? s % t : (u32)(i.op == X_QUOS ? a / b : a % b);
    break;
  }

  case X_RSR:
    if (!special_read(x, i.imm, &v)) {
      stops(x, "it reads a special register that isn't known here", i.imm);
      return;
    }
    x->a[i.t] = v;
    break;
  case X_WSR:
  case X_XSR:
    if ((i.op == X_XSR && !special_read(x, i.imm, &v)) || !special_write(x, i.imm, t)) {
      stops(x, "it writes a special register that isn't known here", i.imm);
      return;
    }
    if (i.op == X_XSR) x->a[i.t] = v;
    xt_look(x);
    break;
  case X_RSIL:
    x->a[i.t] = x->ps;
    x->ps = (x->ps & ~XT_PS_LEVEL) | i.imm;
    xt_look(x);
    break;
  case X_WAITI:
    x->ps = (x->ps & ~XT_PS_LEVEL) | i.imm;
    x->waiting = true;
    xt_look(x);
    break;
  case X_RFE:
    x->ps &= ~XT_PS_EXCM;
    x->pc = x->epc[1];
    xt_look(x);
    return;
  case X_RFI:
    x->ps = x->eps[i.imm];
    x->pc = x->epc[i.imm];
    xt_look(x);
    return;
  case X_WPTLB:
    x->mpu_at[t % XT_MPU] = s;
    x->mpu_what[t % XT_MPU] = t;
    break;
  case X_PPTLB: x->a[i.t] = mpu_probe(x, s); break;
  case X_RPTLB0: x->a[i.t] = x->mpu_at[s % XT_MPU]; break;
  case X_RPTLB1: x->a[i.t] = x->mpu_what[s % XT_MPU]; break;

  case X_SYSCALL: raises(x, XT_SYSCALL, 0); return;
  case X_ILL: raises(x, XT_ILLEGAL, 0); return;
  case X_BREAK: stops(x, "a breakpoint", 0); return;
  default: stops(x, "an instruction that isn't known here", 0); return;
  }
  x->pc = next;
}

u64 xt_run(struct xt *x, u64 n) {
  u64 done = 0;
  while (done < n && x->stopped == NULL) {
    if (interrupted(x)) continue;
    if (x->waiting) break;
    const u64 slice = n - done < 1u << 20 ? n - done : 1u << 20;
    x->left = 0;
    x->looks = false;
    x->budget = (i32)slice;
    // (What a slice ends with is too short for a block: it's done here.)
    if (x->jit != NULL && slice >= 64)
      xt_jit_run(x);
    else
      while (x->budget > 0) {
        x->budget--;
        xt_step(x);
      }
    const u64 did = slice - (u64)(x->left + x->budget);
    x->done += did;
    done += did;
    x->left = 0;
    x->budget = 0;
  }
  return done;
}

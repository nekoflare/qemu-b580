// The Xtensa in GuC, as x86-64 code. A block is what's between two jumps, at
// most BLOCK instructions. It's translated when it's first run, and jumps to
// the next one by itself once that's there. What xtensa.c does is right; this
// has to do the same, down to which instruction an exception is of.
//
// While translated code runs, rbx is the struct xt, r15 the pages' memory to
// read (and behind that, to write), ten of the sixteen registers are the
// host's (HOST), and rax, rcx and rdx are anybody's.
//
// Each block takes its instructions off the budget before it does them. If
// that isn't enough, it leaves: an interrupt or anything else that has to be
// looked at makes the budget 0 (xt_look).
#include "xtensa.h"
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#ifdef __x86_64__

enum { BLOCK = 48, BUFFER = 32 << 20, ROOM = 64 << 10, HASHES = 1 << 14 };
enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
/** Which of the host's a register is; 0: it stays in struct xt. Those GuC's code uses most. */
static const u8 HOST[16] = {R12, R13, RSI, RDI, R8, R9, R10, 0, 0, 0, 0, 0, RBP, R11, R14, 0};

struct block {
  u32 pc, end;
  u16 n;
  u8 *code;
  struct block *next;
};
struct jit {
  u8 *buffer, *at, *first;
  /** All of it was forgotten while it may have run. */
  bool stale;
  struct block *hash[HASHES];
  struct block *blocks;
  u32 count, room;
  /** Pages that aren't to be written straight. */
  u32 *pages;
  u32 paged, pages_room;
  /** Ways in and out, and to what's done in C. */
  void (*enter)(struct xt *x, const u8 *code);
  u8 *leave, *load, *store, *step;
  u64 blocks_made, bytes_made, forgotten;

  // The block that's being made.
  struct xt *x;
  /** What's behind it: the ways that are seldom gone. */
  struct seldom {
    enum { LOADS, STORES, STEPS } what;
    u8 *from[2], *back;
    /** Of a load or store: access(). */
    u32 how;
    u32 pc, undone;
  } seldom[BLOCK];
  u32 seldoms;
};

// ------------------------------------------------------------------ x86-64

static void b1(struct jit *j, u32 v) { *j->at++ = (u8)v; }
static void b4(struct jit *j, u32 v) { memcpy(j->at, &v, 4), j->at += 4; }
static void b8(struct jit *j, u64 v) { memcpy(j->at, &v, 8), j->at += 8; }
/** An opcode of one byte, or two (0fxx), or with a prefix (66xx). */
static void opcode(struct jit *j, u32 rex, u32 op) {
  if (rex != 0) b1(j, 0x40 | rex);
  if (op > 0xff) b1(j, op >> 8);
  b1(j, op & 0xff);
}
/** Two registers: reg, and rm, which most opcodes have as what's changed. */
static void rr(struct jit *j, u32 wide, u32 op, u32 reg, u32 rm) {
  opcode(j, wide << 3 | (reg >> 3) << 2 | rm >> 3, op);
  b1(j, 0xc0 | (reg & 7) << 3 | (rm & 7));
}
/** A register, and something in struct xt. */
static void rx(struct jit *j, u32 wide, u32 op, u32 reg, size_t offset) {
  opcode(j, wide << 3 | (reg >> 3) << 2, op);
  b1(j, 0x80 | (reg & 7) << 3 | RBX);
  b4(j, (u32)offset);
}
#define X(field) offsetof(struct xt, field)
/** op eax-like, with 32 bits: 0 add, 1 or, 4 and, 5 sub, 6 xor, 7 cmp. */
static void ri(struct jit *j, u32 which, u32 rm, u32 v) {
  const bool small = (i32)v >= -128 && (i32)v < 128;
  rr(j, 0, small ? 0x83 : 0x81, which, rm);
  if (small) b1(j, v);
  else b4(j, v);
}
static void xi(struct jit *j, size_t offset, u32 v) {
  rx(j, 0, 0xc7, 0, offset);
  b4(j, v);
}
enum { MOV_TO = 0x89, MOV_FROM = 0x8b, ADD = 0x01, OR = 0x09, AND = 0x21, SUB = 0x29, XOR = 0x31, CMP = 0x39, TEST = 0x85 };
enum { BELOW = 2, NOT_BELOW, EQUAL, NOT_EQUAL, SIGN = 8, NOT_SIGN, LESS = 12, NOT_LESS };
static void aim(u8 *from, const u8 *to) {
  const i32 d = (i32)(to - (from + 4));
  memcpy(from, &d, 4);
}
/** Jumps, whose place to be told later is given back. */
static u8 *jcc(struct jit *j, u32 cc) {
  b1(j, 0x0f), b1(j, 0x80 | cc), b4(j, 0);
  return j->at - 4;
}
static u8 *jmp(struct jit *j) {
  b1(j, 0xe9), b4(j, 0);
  return j->at - 4;
}
static void jump(struct jit *j, const u8 *to) { aim(jmp(j), to); }
static void call(struct jit *j, const u8 *to) { b1(j, 0xe8), b4(j, 0), aim(j->at - 4, to); }

// --------------------------------------------------------------- registers

/** Where a register is, or scratch, into which it's fetched. */
static u32 from(struct jit *j, u32 r, u32 scratch) {
  if (HOST[r] != 0) return HOST[r];
  rx(j, 0, MOV_FROM, scratch, X(a) + r * 4);
  return scratch;
}
static void fetch(struct jit *j, u32 r, u32 into) {
  if (HOST[r] != 0) rr(j, 0, MOV_TO, HOST[r], into);
  else rx(j, 0, MOV_FROM, into, X(a) + r * 4);
}
static void keep(struct jit *j, u32 r, u32 what) {
  if (HOST[r] != 0) {
    if (HOST[r] != what) rr(j, 0, MOV_TO, what, HOST[r]);
  } else
    rx(j, 0, MOV_TO, what, X(a) + r * 4);
}
static void constant(struct jit *j, u32 r, u32 v) {
  if (HOST[r] == 0) xi(j, X(a) + r * 4, v);
  else if (v == 0) rr(j, 0, XOR, HOST[r], HOST[r]);
  else opcode(j, HOST[r] >> 3, 0xb8 | (HOST[r] & 7)), b4(j, v);
}
static void all(struct jit *j, u32 op) {
  for (u32 r = 0; r < 16; r++)
    if (HOST[r] != 0) rx(j, 0, op, HOST[r], X(a) + r * 4);
}

// ------------------------------------------------------- in, out, and to C

/** What C is told of a load or a store, besides the address and what's stored. */
static u32 access(u32 size, u32 to, bool sign, u32 bytes) { return size | to << 8 | (u32)sign << 12 | bytes << 16; }
/** What C gives: whether it's to be left, with pc where it goes on. Also behind an access by which there's an interrupt. */
static u64 c_load(struct xt *x, u32 at, u32 how) {
  u32 v;
  if (!xt_load(x, at, how & 0xff, &v)) return 1;
  x->a[how >> 8 & 0xf] = how >> 12 & 1 ? (u32)(int16_t)v : v;
  x->pc += how >> 16;
  return x->looks;
}
static u64 c_store(struct xt *x, u32 at, u32 how, u32 v) {
  if (!xt_store(x, at, how & 0xff, v)) return 1;
  x->pc += how >> 16;
  return x->looks;
}
/** n: the instruction's bytes. */
static u64 c_step(struct xt *x, u32 n) {
  const u32 next = x->pc + n;
  xt_step(x);
  return x->pc != next || x->looks;
}
static u8 *through(struct jit *j, u64 f) {
  u8 *const at = j->at;
  // (From a call: the stack is 8 off what C wants.)
  opcode(j, 8, 0x83), b1(j, 0xec), b1(j, 8);
  all(j, MOV_TO);
  // eax and ecx are the address and what's stored, edx how; ecx and edx are where C has them.
  rr(j, 0, MOV_TO, f == (u64)c_step ? RDX : RAX, RSI);
  rr(j, 1, MOV_TO, RBX, RDI);
  b1(j, 0x48), b1(j, 0xb8), b8(j, f);
  rr(j, 0, 0xff, 2, RAX);
  all(j, MOV_FROM);
  opcode(j, 8, 0x83), b1(j, 0xc4), b1(j, 8);
  b1(j, 0xc3);
  return at;
}
static void ways(struct jit *j) {
  static const u8 SAVED[6] = {RBX, RBP, R12, R13, R14, R15};
  j->enter = (void (*)(struct xt *, const u8 *))j->at;
  for (int i = 0; i < 6; i++) opcode(j, SAVED[i] >> 3, 0x50 | (SAVED[i] & 7));
  opcode(j, 8, 0x83), b1(j, 0xec), b1(j, 8);
  rr(j, 1, MOV_TO, RDI, RBX);
  rr(j, 1, MOV_TO, RSI, RAX);
  rx(j, 1, MOV_FROM, R15, X(read));
  all(j, MOV_FROM);
  rr(j, 0, 0xff, 4, RAX);
  j->leave = j->at;
  all(j, MOV_TO);
  opcode(j, 8, 0x83), b1(j, 0xc4), b1(j, 8);
  for (int i = 5; i >= 0; i--) opcode(j, SAVED[i] >> 3, 0x58 | (SAVED[i] & 7));
  b1(j, 0xc3);
  j->load = through(j, (u64)c_load);
  j->store = through(j, (u64)c_store);
  j->step = through(j, (u64)c_step);
}

// --------------------------------------------------------------- one block

/** On to another block: by the way out the first time, which is then changed to a jump to its code. */
static void on_to(struct jit *j, u32 pc) {
  u8 *const site = jmp(j);
  aim(site, j->at);
  xi(j, X(pc), pc);
  // lea rax, [rip - ...]: the site's address
  b1(j, 0x48), b1(j, 0x8d), b1(j, 0x05), b4(j, (u32)(i32)(site - (j->at + 4)));
  rx(j, 1, MOV_TO, RAX, X(link));
  jump(j, j->leave);
}
/** On to where eax says. */
static void on_to_eax(struct jit *j) {
  rr(j, 0, MOV_TO, RAX, RCX);
  ri(j, 4, RCX, XT_JUMPS - 1);
  rr(j, 0, 0xc1, 4, RCX), b1(j, 4);
  // cmp rax, [rbx + rcx + jumps.pc]; jmp [rbx + rcx + jumps.code]
  b1(j, 0x48), b1(j, 0x3b), b1(j, 0x84), b1(j, 0x0b), b4(j, (u32)X(jumps));
  u8 *const other = jcc(j, NOT_EQUAL);
  b1(j, 0xff), b1(j, 0xa4), b1(j, 0x0b), b4(j, (u32)X(jumps) + 8);
  aim(other, j->at);
  rx(j, 0, MOV_TO, RAX, X(pc));
  jump(j, j->leave);
}

static struct seldom *seldom(struct jit *j, int what, u32 pc, u32 undone) {
  struct seldom *s = &j->seldom[j->seldoms++];
  *s = (struct seldom){.what = what, .pc = pc, .undone = undone};
  return s;
}
/** Into rdx the page of the address in eax; elsewhere if there's none, or it isn't aligned. */
static void page(struct jit *j, struct seldom *s, u32 size, bool write) {
  rr(j, 0, MOV_TO, RAX, RDX);
  rr(j, 0, 0xc1, 5, RDX), b1(j, 12);
  if (size > 1) {
    b1(j, 0xa8), b1(j, size - 1); // test al, size - 1
    s->from[1] = jcc(j, NOT_EQUAL);
  }
  // mov rdx, [r15 + rdx * 8 + ...]
  b1(j, 0x49), b1(j, 0x8b), b1(j, 0x94), b1(j, 0xd7), b4(j, write ? (u32)(1 << 20) * 8 : 0);
  rr(j, 1, TEST, RDX, RDX);
  s->from[0] = jcc(j, EQUAL);
}
static void address(struct jit *j, const struct xt_insn *i) {
  fetch(j, i->s, RAX);
  if (i->imm != 0) ri(j, 0, RAX, i->imm);
}
static void load(struct jit *j, const struct xt_insn *i, u32 pc, u32 undone) {
  const u32 size = i->op == X_L8UI ? 1 : i->op == X_L32I ? 4 : 2;
  struct seldom *s = seldom(j, LOADS, pc, undone);
  address(j, i);
  page(j, s, size, false);
  const u32 to = HOST[i->t] != 0 ? HOST[i->t] : RAX;
  opcode(j, (to >> 3) << 2, size == 1 ? 0x0fb6 : size == 4 ? 0x8b : i->op == X_L16SI ? 0x0fbf : 0x0fb7);
  b1(j, (to & 7) << 3 | 4), b1(j, 0x02); // [rdx + rax]
  keep(j, i->t, to);
  s->back = j->at;
  s->how = access(size, i->t, i->op == X_L16SI, i->n);
}
static void store(struct jit *j, const struct xt_insn *i, u32 pc, u32 undone) {
  const u32 size = i->op == X_S8I ? 1 : i->op == X_S32I ? 4 : 2;
  struct seldom *s = seldom(j, STORES, pc, undone);
  address(j, i);
  fetch(j, i->t, RCX);
  page(j, s, size, true);
  if (size == 2) b1(j, 0x66);
  b1(j, size == 1 ? 0x88 : 0x89), b1(j, 0x0c), b1(j, 0x02);
  s->back = j->at;
  s->how = access(size, 0, false, i->n);
}
/** The interpreter does it. */
static void step(struct jit *j, const struct xt_insn *i, u32 pc, u32 undone, bool ends) {
  xi(j, X(pc), pc);
  opcode(j, 0, 0xb8 | RDX), b4(j, i->n);
  call(j, j->step);
  if (ends) {
    if (undone != 0) bug("an Xtensa's block has something behind its end");
    jump(j, j->leave);
    return;
  }
  struct seldom *s = seldom(j, STEPS, pc, undone);
  rr(j, 0, TEST, RAX, RAX);
  s->from[0] = jcc(j, NOT_EQUAL);
}
static void seldoms(struct jit *j) {
  for (u32 k = 0; k < j->seldoms; k++) {
    struct seldom *s = &j->seldom[k];
    for (int f = 0; f < 2; f++)
      if (s->from[f] != NULL) aim(s->from[f], j->at);
    if (s->what != STEPS) {
      xi(j, X(pc), s->pc);
      opcode(j, 0, 0xb8 | RDX), b4(j, s->how);
      call(j, s->what == LOADS ? j->load : j->store); // (What's loaded is in its register then.)
      rr(j, 0, TEST, RAX, RAX);
      aim(jcc(j, EQUAL), s->back);
    }
    // An exception, or a look: what's behind it in the block isn't done.
    if (s->undone != 0) rx(j, 0, 0x81, 0, X(budget)), b4(j, s->undone);
    jump(j, j->leave);
  }
}

static void shift_imm(struct jit *j, u32 which, u32 rm, u32 n) {
  if (n != 0) rr(j, 0, 0xc1, which, rm), b1(j, n);
}
/** rax, moved right by SAR: all that shifts by a register does. */
static void by_sar(struct jit *j, const struct xt_insn *i, bool sign) {
  rx(j, 0, MOV_FROM, RCX, X(sar));
  rr(j, 1, 0xd3, sign ? 7 : 5, RAX);
  keep(j, i->r, RAX);
}
static void compare(struct jit *j, u32 a, u32 b) { rr(j, 0, CMP, b, a); }

/** Those that calculate. false: it isn't one of them. */
static bool calculates(struct jit *j, const struct xt_insn *i) {
  const u8 r = i->r, s = i->s, t = i->t;
  switch (i->op) {
  case X_NOP: break;
  case X_MOV: keep(j, t, from(j, s, RAX)); break;
  case X_MOVI: constant(j, t, i->imm); break;
  case X_ADDI:
    if (s == t && HOST[t] != 0)
      ri(j, 0, HOST[t], i->imm);
    else {
      fetch(j, s, RAX);
      ri(j, 0, RAX, i->imm);
      keep(j, t, RAX);
    }
    break;
  case X_ADD:
  case X_ADDX2:
  case X_ADDX4:
  case X_ADDX8:
  case X_SUB:
  case X_SUBX2:
  case X_SUBX4:
  case X_SUBX8: {
    const bool sub = i->op >= X_SUB;
    fetch(j, s, RAX);
    shift_imm(j, 4, RAX, i->op - (sub ? X_SUB : X_ADD));
    rr(j, 0, sub ? SUB : ADD, from(j, t, RCX), RAX);
    keep(j, r, RAX);
    break;
  }
  case X_AND:
  case X_OR:
  case X_XOR:
    if (i->op == X_OR && s == t) {
      keep(j, r, from(j, s, RAX));
      break;
    }
    fetch(j, s, RAX);
    rr(j, 0, i->op == X_AND ? AND : i->op == X_OR ? OR : XOR, from(j, t, RCX), RAX);
    keep(j, r, RAX);
    break;
  case X_NEG:
    fetch(j, t, RAX);
    rr(j, 0, 0xf7, 3, RAX);
    keep(j, r, RAX);
    break;
  case X_ABS:
    fetch(j, t, RAX);
    rr(j, 0, MOV_TO, RAX, RCX);
    rr(j, 0, 0xf7, 3, RAX);
    rr(j, 0, 0x0f40 | SIGN, RAX, RCX);
    keep(j, r, RAX);
    break;
  case X_SLLI:
    if (i->imm == 32) {
      constant(j, r, 0);
      break;
    }
    fetch(j, s, RAX);
    shift_imm(j, 4, RAX, i->imm);
    keep(j, r, RAX);
    break;
  case X_SRLI:
  case X_SRAI:
    fetch(j, t, RAX);
    shift_imm(j, i->op == X_SRLI ? 5 : 7, RAX, i->imm);
    keep(j, r, RAX);
    break;
  case X_EXTUI:
    fetch(j, t, RAX);
    shift_imm(j, 5, RAX, i->imm & 31);
    ri(j, 4, RAX, i->imm >> 8);
    keep(j, r, RAX);
    break;
  case X_SEXT:
    fetch(j, s, RAX);
    shift_imm(j, 4, RAX, 31 - i->imm);
    shift_imm(j, 7, RAX, 31 - i->imm);
    keep(j, r, RAX);
    break;
  case X_SLL:
    fetch(j, s, RAX);
    rr(j, 1, 0xc1, 4, RAX), b1(j, 32);
    by_sar(j, i, false);
    break;
  case X_SRL:
    fetch(j, t, RAX);
    by_sar(j, i, false);
    break;
  case X_SRA:
    rr(j, 1, 0x63, RAX, from(j, t, RAX));
    by_sar(j, i, true);
    break;
  case X_SRC:
    fetch(j, s, RAX);
    rr(j, 1, 0xc1, 4, RAX), b1(j, 32);
    fetch(j, t, RCX);
    rr(j, 1, OR, RCX, RAX);
    by_sar(j, i, false);
    break;
  case X_SSL:
  case X_SSR:
  case X_SSA8L:
    fetch(j, s, RAX);
    ri(j, 4, RAX, i->op == X_SSA8L ? 3 : 31);
    if (i->op == X_SSA8L) shift_imm(j, 4, RAX, 3);
    if (i->op == X_SSL) {
      rr(j, 0, 0xf7, 3, RAX);
      ri(j, 0, RAX, 32);
    }
    rx(j, 0, MOV_TO, RAX, X(sar));
    break;
  case X_SSAI: xi(j, X(sar), i->imm); break;
  case X_MULL:
    fetch(j, s, RAX);
    rr(j, 0, 0x0faf, RAX, from(j, t, RCX));
    keep(j, r, RAX);
    break;
  case X_MUL16U:
  case X_MUL16S: {
    const u32 op = i->op == X_MUL16U ? 0x0fb7 : 0x0fbf;
    rr(j, 0, op, RAX, from(j, s, RAX));
    rr(j, 0, op, RCX, from(j, t, RCX));
    rr(j, 0, 0x0faf, RAX, RCX);
    keep(j, r, RAX);
    break;
  }
  case X_SALT:
  case X_SALTU:
    compare(j, from(j, s, RAX), from(j, t, RCX));
    rr(j, 0, 0x0f90 | (i->op == X_SALT ? LESS : BELOW), 0, RAX);
    rr(j, 0, 0x0fb6, RAX, RAX);
    keep(j, r, RAX);
    break;
  case X_MIN:
  case X_MAX:
  case X_MINU:
  case X_MAXU: {
    // t, unless s is less (or isn't).
    static const u8 CC[4] = {LESS, NOT_LESS, BELOW, NOT_BELOW};
    fetch(j, s, RCX);
    fetch(j, t, RAX);
    compare(j, RCX, RAX);
    rr(j, 0, 0x0f40 | CC[i->op - X_MIN], RAX, RCX);
    keep(j, r, RAX);
    break;
  }
  case X_MOVEQZ:
  case X_MOVNEZ:
  case X_MOVLTZ:
  case X_MOVGEZ: {
    static const u8 CC[4] = {EQUAL, NOT_EQUAL, SIGN, NOT_SIGN};
    fetch(j, r, RAX);
    const u32 other = from(j, s, RCX), test = from(j, t, RDX);
    rr(j, 0, TEST, test, test);
    rr(j, 0, 0x0f40 | CC[i->op - X_MOVEQZ], RAX, other);
    keep(j, r, RAX);
    break;
  }
  case X_NSAU: {
    const u32 what = from(j, s, RCX);
    opcode(j, 0, 0xb8 | RAX), b4(j, 63);
    rr(j, 0, 0x0fbd, RCX, what);
    rr(j, 0, 0x0f40 | NOT_EQUAL, RAX, RCX);
    ri(j, 6, RAX, 31);
    keep(j, t, RAX);
    break;
  }
  default: return false;
  }
  return true;
}

/** Sets the flags for a branch; which condition it's taken by. */
static u32 condition(struct jit *j, const struct xt_insn *i) {
  const u32 s = from(j, i->s, RAX);
  if (i->op <= X_BGEZ) {
    static const u8 CC[4] = {EQUAL, NOT_EQUAL, SIGN, NOT_SIGN};
    rr(j, 0, TEST, s, s);
    return CC[i->op - X_BEQZ];
  }
  if (i->op <= X_BGEUI) {
    static const u8 CC[6] = {EQUAL, NOT_EQUAL, LESS, NOT_LESS, BELOW, NOT_BELOW};
    ri(j, 7, s, i->imm);
    return CC[i->op - X_BEQI];
  }
  if (i->op == X_BBCI || i->op == X_BBSI) {
    rr(j, 0, 0x0fba, 4, s), b1(j, i->imm);
    return i->op == X_BBSI ? BELOW : NOT_BELOW;
  }
  const u32 t = from(j, i->t, RCX);
  switch (i->op) {
  case X_BNONE:
  case X_BANY: rr(j, 0, TEST, t, s); return i->op == X_BNONE ? EQUAL : NOT_EQUAL;
  case X_BALL:
  case X_BNALL:
    if (s != RAX) rr(j, 0, MOV_TO, s, RAX);
    rr(j, 0, 0xf7, 2, RAX);
    rr(j, 0, TEST, t, RAX);
    return i->op == X_BALL ? EQUAL : NOT_EQUAL;
  case X_BBC:
  case X_BBS: rr(j, 0, 0x0fa3, t, s); return i->op == X_BBS ? BELOW : NOT_BELOW;
  }
  compare(j, s, t);
  return i->op == X_BEQ ? EQUAL : i->op == X_BNE ? NOT_EQUAL : i->op == X_BLT ? LESS : i->op == X_BGE ? NOT_LESS :
         i->op == X_BLTU ? BELOW : NOT_BELOW;
}

// -------------------------------------------------------------- all blocks

static u32 hashed(u32 pc) { return (pc ^ pc >> 14) % HASHES; }
static struct block *find(struct jit *j, u32 pc) {
  for (struct block *b = j->hash[hashed(pc)]; b != NULL; b = b->next)
    if (b->pc == pc) return b;
  return NULL;
}
/** These bytes are in translated code from now on: a write of them has to be noticed. */
static void depends(struct jit *j, u32 at, u32 n) {
  struct xt *x = j->x;
  for (u32 l = at / 64; l <= (at + n - 1) / 64; l++) x->code[l / 64] |= BIT64(l % 64);
  for (u32 p = at / PAGE; p <= (at + n - 1) / PAGE; p++) {
    if (x->write[p] == NULL) continue;
    x->write[p] = NULL;
    if (j->paged == j->pages_room) j->pages = realloc(j->pages, (j->pages_room = j->pages_room * 2 + 64) * sizeof(u32));
    j->pages[j->paged++] = p;
  }
}
static bool ends(u32 op) { return op >= X_ENDS || (op >= X_J && op <= X_BBSI); }

static struct block *translate(struct jit *j, u32 pc) {
  struct xt *x = j->x;
  struct xt_insn i[BLOCK];
  u32 n = 0, end = pc;
  while (n < BLOCK && xt_decode(x, end, &i[n])) {
    end += i[n].n;
    if (ends(i[n++].op)) break;
  }
  if (n == 0) return NULL;
  if (j->at + ROOM > j->buffer + BUFFER || j->count == j->room) {
    xt_jit_forget(x);
    // (It isn't running, and what's been looked for isn't lost: it can go on.)
    j->stale = false;
    j->at = j->first;
    x->link = NULL;
  }
  struct block *b = &j->blocks[j->count++];
  *b = (struct block){.pc = pc, .end = end, .n = (u16)n, .code = j->at, .next = j->hash[hashed(pc)]};
  j->hash[hashed(pc)] = b;
  j->seldoms = 0;
  depends(j, pc, end - pc);

  // sub [budget], n; if that's below 0, back, and out.
  rx(j, 0, 0x81, 5, X(budget)), b4(j, n);
  u8 *const spent = jcc(j, SIGN);
  bool done = false;
  for (u32 k = 0, at = pc; k < n; at += i[k++].n) {
    const struct xt_insn *const it = &i[k];
    const u32 next = at + it->n, undone = n - k - 1;
    if (calculates(j, it)) continue;
    if (it->op >= X_BEQZ && it->op <= X_BBSI) {
      u8 *const there = jcc(j, condition(j, it));
      on_to(j, next);
      aim(there, j->at);
      on_to(j, it->target);
      done = true;
      continue;
    }
    switch (it->op) {
    case X_L8UI:
    case X_L16UI:
    case X_L16SI:
    case X_L32I: load(j, it, at, undone); break;
    case X_S8I:
    case X_S16I:
    case X_S32I: store(j, it, at, undone); break;
    case X_L32R: {
      // What's there now, which is noticed if it changes, as code is.
      const u8 *const page_ = x->read[it->target / PAGE];
      if (page_ == NULL) {
        step(j, it, at, undone, false);
        break;
      }
      u32 v;
      memcpy(&v, page_ + it->target, 4);
      depends(j, it->target, 4);
      constant(j, it->t, v);
      break;
    }
    case X_J: on_to(j, it->target); done = true; break;
    case X_CALL0:
      constant(j, 0, next);
      on_to(j, it->target);
      done = true;
      break;
    case X_JX:
    case X_RET:
    case X_CALLX0:
      fetch(j, it->op == X_RET ? 0 : it->s, RAX);
      if (it->op == X_CALLX0) constant(j, 0, next);
      on_to_eax(j);
      done = true;
      break;
    default: step(j, it, at, undone, it->op >= X_ENDS); done = it->op >= X_ENDS; break;
    }
  }
  if (!done) on_to(j, end);
  seldoms(j);
  aim(spent, j->at);
  rx(j, 0, 0x81, 0, X(budget)), b4(j, n);
  xi(j, X(pc), pc);
  jump(j, j->leave);
  j->blocks_made++;
  j->bytes_made += (u64)(j->at - b->code);
  return b;
}

// (Clang's sanitizer looks for a function's type before its code, where translated code has none.)
#ifdef __clang__
__attribute__((no_sanitize("function")))
#endif
void xt_jit_run(struct xt *x) {
  struct jit *j = x->jit;
  for (;;) {
    if (j->stale) {
      j->stale = false;
      j->at = j->first;
      x->link = NULL;
    }
    struct block *b = find(j, x->pc);
    if (b == NULL) b = translate(j, x->pc);
    if (b == NULL) {
      // There's no code: the exception is the interpreter's.
      x->link = NULL;
      x->budget--;
      xt_step(x);
      return;
    }
    if (x->link != NULL) aim(x->link, b->code);
    else x->jumps[x->pc % XT_JUMPS] = (struct xt_jump){x->pc, b->code};
    x->link = NULL;
    if (b->n > x->budget) return;
    j->enter(x, b->code);
    if (x->looks || x->budget <= 0) return;
  }
}

void xt_jit_forget(struct xt *x) {
  struct jit *j = x->jit;
  for (u32 i = 0; i < j->paged; i++) {
    const u32 p = j->pages[i];
    x->write[p] = x->ram[p];
    memset(&x->code[p], 0, 8);
  }
  // (And pages that can't be written, or whose memory is another's by now.)
  for (u32 i = 0; i < j->count; i++)
    for (u32 p = j->blocks[i].pc / PAGE; p <= (j->blocks[i].end - 1) / PAGE; p++) x->code[p] = 0;
  j->paged = 0;
  j->count = 0;
  memset(j->hash, 0, sizeof j->hash);
  for (u32 i = 0; i < XT_JUMPS; i++) x->jumps[i].pc = ~0ull;
  j->stale = true;
  j->forgotten++;
  xt_look(x);
}

struct jit *xt_jit_new(struct xt *x) {
  u8 *const buffer = mmap(NULL, BUFFER, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  // (Some systems let nobody have memory that can be written and run: then it's interpreted.)
  if (buffer == MAP_FAILED) return NULL;
  struct jit *j = calloc(1, sizeof *j);
  j->x = x;
  j->buffer = j->at = buffer;
  j->room = 1 << 17;
  j->blocks = malloc(j->room * sizeof *j->blocks);
  ways(j);
  j->first = j->at;
  for (u32 i = 0; i < XT_JUMPS; i++) x->jumps[i].pc = ~0ull;
  return j;
}
void xt_jit_free(struct jit *j) {
  munmap(j->buffer, BUFFER);
  free(j->blocks);
  free(j->pages);
  free(j);
}
void xt_jit_counts(struct xt *x, u64 *bytes, u64 *blocks, u64 *forgotten) {
  *bytes = x->jit == NULL ? 0 : x->jit->bytes_made;
  *blocks = x->jit == NULL ? 0 : x->jit->blocks_made;
  *forgotten = x->jit == NULL ? 0 : x->jit->forgotten;
}

#else // Another host: it's interpreted.

struct jit *xt_jit_new(struct xt *x) { return NULL; }
void xt_jit_free(struct jit *j) {}
void xt_jit_run(struct xt *x) {}
void xt_jit_forget(struct xt *x) {}
void xt_jit_counts(struct xt *x, u64 *bytes, u64 *blocks, u64 *forgotten) { *bytes = *blocks = *forgotten = 0; }

#endif

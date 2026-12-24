// The processor in GuC: a Tensilica Xtensa, little-endian, without register
// windows (the CALL0 ABI), loops, coprocessors or wide instructions. What it
// has was read off GuC 70.72.1's code, where each instruction that's reached is
// one of those here. It knows nothing of the card: what isn't memory that was
// mapped is asked of whoever made it.
//
//   xtensa.c      what an instruction is, and an interpreter: that one's right
//   xtensa_jit.c  the same as x86-64 code, many times as fast; what it doesn't
//                 translate it has the interpreter do
//
// All of it is for one thread at a time.
#pragma once
#include "b580.h"

/** Causes of exceptions (EXCCAUSE). */
enum {
  XT_ILLEGAL = 0, XT_SYSCALL = 1, XT_FETCH_ERROR = 2, XT_BUS_ERROR = 3, XT_DIVIDED_BY_ZERO = 6, XT_UNALIGNED = 9,
};
/** PS. */
enum { XT_PS_LEVEL = 0xf, XT_PS_EXCM = BIT(4), XT_PS_USER = BIT(5) };

/** What differs from one Xtensa to the next, and isn't in its code: from the vectors' places in GuC's, or guessed (xtensa.c). */
struct xt_config {
  /** From VECBASE: an exception's vector, and those of interrupts by their level (2 to 5). */
  u32 exception, level[8];
  /** The interrupts of each level. */
  u32 interrupts[8];
  /** The level EXCM masks interrupts up to. */
  u32 excm_level;
};

struct xt;
/**
 * Memory that isn't mapped: n is 1, 2 or 4. false: there's nothing, a bus error. And a function at a place without code (call may
 * be NULL), done by whoever has the bus: what it's given and what it gives are in `a`, and it goes on where a0 says. false:
 * there's none, a fetch error.
 */
struct xt_bus {
  bool (*load)(void *arg, u32 at, u32 n, u32 *v);
  bool (*store)(void *arg, u32 at, u32 n, u32 v);
  void *arg;
  bool (*call)(void *arg, u32 at);
};

enum { XT_JUMPS = 1 << 12, XT_MPU = 16 };
struct xt {
  // (The translated code has these's offsets.)
  u32 a[16];
  u32 pc, sar;
  /** Instructions it may still do before it has to look up (what's behind that is in `left`); below 0: it's looking up. */
  i32 budget;
  /** Of a block that isn't finished: how many of its instructions weren't done. */
  u32 undone;
  /** The jump that's to lead to pc's code from now on; NULL: none. */
  u8 *link;
  /** Where the code of a jump's target is, by its lowest bits. */
  struct xt_jump { u64 pc; u8 *code; } jumps[XT_JUMPS];

  i64 left;
  /** It's to be looked whether there's an interrupt, or it's stopped. */
  bool looks;
  u32 ps, vecbase, exccause, excvaddr, intenable, interrupt, scompare1, cacheadrdis;
  /** [1] an exception's, the others by level. */
  u32 epc[8], eps[8], excsave[8];
  u32 mpu_at[XT_MPU], mpu_what[XT_MPU];
  /** WAITI: until there's an interrupt. */
  bool waiting;
  /** It can't go on: why. (An exception in an exception; something this doesn't have.) */
  const char *stopped;
  char why[96];

  /**
   * Pages' memory, less the page's own address, so that adding the address gives the byte: to read; to write;
   * to write, though it has translated code. */
  u8 **read, **write, **ram;
  /** Which 64 bytes have been translated (a bit each). */
  u64 *code;
  struct xt_bus bus;
  struct xt_config config;
  /** What's done, by whom. */
  u64 done;
  struct jit *jit;
};

/** What GuC 70.72.1 is run on. */
extern const struct xt_config XT_GUC;
struct xt *xt_new(const struct xt_config *config, struct xt_bus bus, bool jit);
void xt_free(struct xt *x);
/** Whole pages of memory at `at`; NULL: it's the bus's again. */
void xt_map(struct xt *x, u32 at, u32 n, void *memory, bool writable);
/** Somebody else has written there: what's translated of it isn't true any more. */
void xt_changed(struct xt *x, u32 at, u32 n);
/** As after a reset, to begin at pc. Memory stays. */
void xt_reset(struct xt *x, u32 pc);
/** At most n instructions, give or take none: how many it did. Less: it waits, or it's stopped. */
u64 xt_run(struct xt *x, u64 n);
/** An interrupt's line. */
void xt_interrupt(struct xt *x, u32 which, bool on);

// Between the two files.

enum xt_op {
  // Those that are translated.
  X_NOP, X_ADD, X_ADDX2, X_ADDX4, X_ADDX8, X_SUB, X_SUBX2, X_SUBX4, X_SUBX8, X_AND, X_OR, X_XOR, X_ADDI, X_MOVI, X_MOV,
  X_NEG, X_ABS, X_SLLI, X_SRLI, X_SRAI, X_EXTUI, X_SEXT, X_SLL, X_SRL, X_SRA, X_SRC, X_SSL, X_SSR, X_SSA8L, X_SSAI,
  X_MULL, X_MUL16U, X_MUL16S, X_SALT, X_SALTU, X_MIN, X_MAX, X_MINU, X_MAXU, X_MOVEQZ, X_MOVNEZ, X_MOVLTZ, X_MOVGEZ, X_NSAU,
  X_L8UI, X_L16UI, X_L16SI, X_L32I, X_S8I, X_S16I, X_S32I, X_L32R,
  X_J, X_JX, X_CALL0, X_CALLX0, X_RET,
  X_BEQZ, X_BNEZ, X_BLTZ, X_BGEZ, X_BEQI, X_BNEI, X_BLTI, X_BGEI, X_BLTUI, X_BGEUI,
  X_BNONE, X_BEQ, X_BLT, X_BLTU, X_BALL, X_BBC, X_BBCI, X_BANY, X_BNE, X_BGE, X_BGEU, X_BNALL, X_BBS, X_BBSI,
  // Those that aren't, but it goes on behind them.
  X_NSA, X_CLAMPS, X_MULUH, X_MULSH, X_QUOU, X_QUOS, X_REMU, X_REMS, X_SSA8B, X_S32C1I, X_RSR, X_WPTLB, X_PPTLB, X_RPTLB0,
  X_RPTLB1,
  // Those after which nothing is as it was: a block ends.
  X_ENDS, X_WSR = X_ENDS, X_XSR, X_RSIL, X_WAITI, X_SYSCALL, X_BREAK, X_RFE, X_RFI, X_ILL, X_UNKNOWN,
};
struct xt_insn {
  u8 op, n, r, s, t;
  /** What's in it, as it's used: an offset in bytes, a shift, a branch's constant; a jump's target; a special register. */
  u32 imm, target;
};
/** The instruction at pc; false: there's no memory. */
bool xt_decode(struct xt *x, u32 pc, struct xt_insn *i);
/** One instruction, whatever it is. */
void xt_step(struct xt *x);
/** Loads and stores as they really are, with exceptions (false: pc is at its vector). */
bool xt_load(struct xt *x, u32 at, u32 n, u32 *v);
bool xt_store(struct xt *x, u32 at, u32 n, u32 v);
/** It has to look up after this block. */
void xt_look(struct xt *x);

struct jit *xt_jit_new(struct xt *x);
void xt_jit_free(struct jit *j);
/** From pc on until the budget is used up, or somewhere it has to be looked up. */
void xt_jit_run(struct xt *x);
/** Nothing of what's translated is true any more. (It may be running: it's gone at the next look.) */
void xt_jit_forget(struct xt *x);
/** Bytes of code, blocks, and how often all of it was forgotten. */
void xt_jit_counts(struct xt *x, u64 *bytes, u64 *blocks, u64 *forgotten);

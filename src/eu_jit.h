// What the files of the execution units' translator share: x86-64 (with AVX2,
// FMA and halves: x86-64-v3) as bytes, and what's kept while a piece of a
// program is translated.
//
//   eu_jit.c        pieces of programs, control flow, in and out
//   eu_jit_lanes.c  arithmetic, and which registers are in the host's
//
// While translated code runs, rbx is the struct thread (its registers come
// first in it), r12d the lanes whose place is here, r13d how many instructions
// it may still do, and r14 a struct going. The others are anybody's. ymm0 and
// ymm1 are for a few instructions at a time, the rest is eu_jit_lanes.c's.
#pragma once
#include "eu.h"
#include <string.h>

enum { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
enum { ACTIVE = R12, BUDGET = R13 };

/** Places of a program that lanes may wait at, for all that's translated at once. */
enum { PLACES = 4096 };
/** While translated code runs. */
struct going {
  u32 active;
  /** Lanes the thread has, and those if all of what's translated is for just these: else what no lanes ever are. */
  u32 total, full;
  i32 budget;
  struct card *card;
  const struct program *program;
  /** eu.c's struct run. */
  void *run;
  /** Why it was left: an enum ran; and whether that was as the next block has more instructions than may still be done. */
  u32 ran, spent;
  /** Lanes that wait at a place; and of those that left a loop, at its end. */
  u32 waits[PLACES], gone[PLACES];
};

enum { NOBODY = 0xffff };
/** What's in one of the host's registers. */
struct hold {
  /** Of what: a chunk of the thread's registers (32 bytes), or below; NOBODY: nothing. */
  u16 key;
  /** Memory hasn't got it yet. */
  bool dirty;
  /** Only what lanes that run have in it is right: memory has the others'. By which mask, says `mask`. */
  bool partial;
  u8 mask;
  /** Which instruction of the block wants it next, or one of these. */
  u16 next;
};
/** It's not used any more in this block; or it's written before that, for those that run (+ by which mask), or for all lanes. */
enum { NOT_HERE = 0xffef, GONE_ACTIVE = 0xfff0, GONE_ALL = 0xffff };
enum {
  CHUNK = 32,
  CHUNKS = (ARF0 + ARF_BYTES) / CHUNK,
  /** Which lanes run, all ones or none for each: eight of 32 bits (4 of these), four of 64 (8). */
  KEY_MASK = CHUNKS,
  /** What a flag says of eight lanes: by its place among the flags' 16 bytes. */
  KEY_FLAG = KEY_MASK + 12,
  KEYS = KEY_FLAG + 16,
};

struct jit {
  /** Code that's there, from `first` on; constants are before it. */
  u8 *buffer, *at, *first;
  u32 constants;
  /** Where a constant is by its bytes: its number + 1. (Twice as much room as there can be constants, so that whoever looks for one finds an end.) */
  u16 hash[1 << 16];
  /** In, and out. */
  void (*enter)(struct thread *t, struct going *g, const u8 *code);
  u8 *leave;
  struct going going;
  struct building *building;
  struct eu_jit_counts counts;

  // What's translated now.
  u32 cr0;
  /** For all lanes; or for those in ACTIVE. And which those are that its program is for. */
  bool all;
  u32 need;
  struct hold hold[16];
  int8_t where[KEYS];
  /** Registers that the instruction at hand uses, and which of its block's that is. */
  u32 busy, now;
};

// ------------------------------------------------------------------- bytes

static inline void b1(struct jit *j, u32 v) { *j->at++ = (u8)v; }
static inline void b4(struct jit *j, u32 v) { memcpy(j->at, &v, 4), j->at += 4; }
static inline void b8(struct jit *j, u64 v) { memcpy(j->at, &v, 8), j->at += 8; }

/** Something an instruction reads or writes: a register, or bytes of the thread, the constants, or struct going. */
struct rm {
  enum { IN_REG, IN_THREAD, IN_CONST, IN_GOING } is;
  u32 n;
};
static inline struct rm host(u32 r) { return (struct rm){IN_REG, r}; }
static inline struct rm thread_at(u32 at) { return (struct rm){IN_THREAD, at}; }
static inline struct rm going_at(u32 at) { return (struct rm){IN_GOING, at}; }
#define G(field) going_at(offsetof(struct going, field))
#define T(field) thread_at(offsetof(struct thread, field))

static inline u32 high(struct rm m) { return m.is == IN_REG ? m.n >> 3 : m.is == IN_GOING; }
/** immediate: how many bytes follow it. */
static inline void modrm(struct jit *j, u32 r, struct rm m, u32 immediate) {
  r = (r & 7) << 3;
  switch (m.is) {
  case IN_REG: b1(j, 0xc0 | r | (m.n & 7)); break;
  case IN_THREAD: b1(j, 0x80 | r | RBX), b4(j, m.n); break;
  case IN_GOING: b1(j, 0x80 | r | (R14 & 7)), b4(j, m.n); break;
  case IN_CONST: b1(j, 0x05 | r), b4(j, (u32)(i32)(j->buffer + m.n - (j->at + 4 + immediate))); break;
  }
}

// ------------------------------------------------------- general registers

/** An opcode of a byte, or two (0fxx), of 32 bits, or 64 (wide). */
static inline void gm(struct jit *j, u32 wide, u32 op, u32 r, struct rm m, u32 immediate) {
  const u32 rex = wide << 3 | (r >> 3) << 2 | high(m);
  if (rex != 0) b1(j, 0x40 | rex);
  if (op > 0xff) b1(j, op >> 8);
  b1(j, op & 0xff);
  modrm(j, r, m, immediate);
}
static inline void gr(struct jit *j, u32 op, u32 r, struct rm m) { gm(j, 0, op, r, m, 0); }
/** The same with 16 bits. */
static inline void g16(struct jit *j, u32 op, u32 r, struct rm m) {
  b1(j, 0x66);
  gm(j, 0, op, r, m, 0);
}
/** As in Intel's order: MOV r, m; MOV_TO m, r; ADD r, m ... */
enum { MOV = 0x8b, MOV_TO = 0x89, MOV8_TO = 0x88, ADD = 0x03, OR = 0x0b, OR_TO = 0x09, AND = 0x23, SUB = 0x2b, XOR = 0x33, CMP = 0x3b, TEST = 0x85,
       MOVZX8 = 0x0fb6, MOVZX16 = 0x0fb7, MOVSX8 = 0x0fbe, MOVSX16 = 0x0fbf };
enum { I_ADD, I_OR, I_AND = 4, I_SUB, I_XOR, I_CMP };
static inline void gi(struct jit *j, u32 which, struct rm m, u32 v) {
  const bool small = (i32)v >= -128 && (i32)v < 128;
  gm(j, 0, small ? 0x83 : 0x81, which, m, small ? 1 : 4);
  if (small) b1(j, v);
  else b4(j, v);
}
enum { S_LEFT = 4, S_RIGHT, S_RIGHT_SIGN = 7 };
static inline void shift(struct jit *j, u32 which, u32 r, u32 n) {
  if (n != 0) gm(j, 0, 0xc1, which, host(r), 1), b1(j, n);
}
static inline void set(struct jit *j, u32 r, u32 v) {
  if (v == 0) {
    gr(j, XOR, r, host(r));
    return;
  }
  if (r > 7) b1(j, 0x41);
  b1(j, 0xb8 | (r & 7)), b4(j, v);
}
static inline void set64(struct jit *j, u32 r, u64 v) {
  if (v >> 32 == 0) {
    set(j, r, (u32)v);
    return;
  }
  b1(j, 0x48 | r >> 3), b1(j, 0xb8 | (r & 7)), b8(j, v);
}
static inline void store_constant(struct jit *j, struct rm m, u32 v) { gm(j, 0, 0xc7, 0, m, 4), b4(j, v); }

enum { BELOW = 2, NOT_BELOW, EQUAL, NOT_EQUAL, SIGN = 8, NOT_SIGN };
static inline void aim(u8 *from, const u8 *to) {
  const i32 d = (i32)(to - (from + 4));
  memcpy(from, &d, 4);
}
/** Jumps, whose place to be told later is given back. */
static inline u8 *jcc(struct jit *j, u32 cc) {
  b1(j, 0x0f), b1(j, 0x80 | cc), b4(j, 0);
  return j->at - 4;
}
static inline u8 *jmp(struct jit *j) {
  b1(j, 0xe9), b4(j, 0);
  return j->at - 4;
}
static inline void call_c(struct jit *j, const void *f) {
  b1(j, 0xc5), b1(j, 0xf8), b1(j, 0x77); // vzeroupper
  set64(j, RAX, (u64)f);
  gr(j, 0xff, 2, host(RAX));
}

// ------------------------------------------------------------------- lanes

/** An instruction for lanes: its prefix (none, 66, f3, f2), its table (0f, 0f38, 0f3a), W, and its byte. */
#define VEX(pp, map, w, op) ((pp) << 12 | (map) << 8 | (w) << 11 | (op))
enum {
  V_LOAD = VEX(0, 1, 0, 0x28), V_STORE = VEX(0, 1, 0, 0x29), V_LOADU = VEX(0, 1, 0, 0x10), V_STOREU = VEX(0, 1, 0, 0x11),
  V_LOAD1 = VEX(1, 1, 0, 0x6e), V_STORE1 = VEX(1, 1, 0, 0x7e),
  V_ADD = VEX(0, 1, 0, 0x58), V_MUL = VEX(0, 1, 0, 0x59), V_SUB = VEX(0, 1, 0, 0x5c), V_MIN = VEX(0, 1, 0, 0x5d), V_DIV = VEX(0, 1, 0, 0x5e),
  V_MAX = VEX(0, 1, 0, 0x5f), V_SQRT = VEX(0, 1, 0, 0x51), V_COMPARE = VEX(0, 1, 0, 0xc2),
  V_AND = VEX(0, 1, 0, 0x54), V_ANDN = VEX(0, 1, 0, 0x55), V_OR = VEX(0, 1, 0, 0x56), V_XOR = VEX(0, 1, 0, 0x57),
  V_MASK = VEX(0, 1, 0, 0x50), V_SHUFFLE2 = VEX(0, 1, 0, 0xc6), V_TO_F = VEX(0, 1, 0, 0x5b), V_TO_D = VEX(2, 1, 0, 0x5b),
  V_FMA132 = VEX(1, 2, 0, 0x98), V_FMA213 = VEX(1, 2, 0, 0xa8), V_FMA231 = VEX(1, 2, 0, 0xb8),
  V_ROUND = VEX(1, 3, 0, 0x08), V_BLEND = VEX(1, 3, 0, 0x4a), V_BLEND8 = VEX(1, 3, 0, 0x4c), V_BLEND_D = VEX(1, 3, 0, 0x02), V_BLEND_W = VEX(1, 3, 0, 0x0e),
  V_ONE = VEX(1, 2, 0, 0x18), V_ONE_D = VEX(1, 2, 0, 0x58), V_ONE_W = VEX(1, 2, 0, 0x79), V_ONE_Q = VEX(1, 2, 0, 0x59),
  V_FROM_HALF = VEX(1, 2, 0, 0x13), V_TO_HALF = VEX(1, 3, 0, 0x1d),
  VP_ADD = VEX(1, 1, 0, 0xfe), VP_SUB = VEX(1, 1, 0, 0xfa), VP_MUL = VEX(1, 2, 0, 0x40), VP_AND = VEX(1, 1, 0, 0xdb), VP_ANDN = VEX(1, 1, 0, 0xdf),
  VP_OR = VEX(1, 1, 0, 0xeb), VP_XOR = VEX(1, 1, 0, 0xef), VP_ADD64 = VEX(1, 1, 0, 0xd4), VP_SUB64 = VEX(1, 1, 0, 0xfb),
  VP_LEFT = VEX(1, 2, 0, 0x47), VP_RIGHT = VEX(1, 2, 0, 0x45), VP_RIGHT_SIGN = VEX(1, 2, 0, 0x46),
  VP_LEFT64 = VEX(1, 2, 1, 0x47), VP_RIGHT64 = VEX(1, 2, 1, 0x45),
  VP_BY = VEX(1, 1, 0, 0x72), VP_BY64 = VEX(1, 1, 0, 0x73),
  VP_SAME = VEX(1, 1, 0, 0x76), VP_MORE = VEX(1, 1, 0, 0x66), VP_SAME16 = VEX(1, 1, 0, 0x75),
  VP_MIN = VEX(1, 2, 0, 0x39), VP_MINU = VEX(1, 2, 0, 0x3b), VP_MAX = VEX(1, 2, 0, 0x3d), VP_MAXU = VEX(1, 2, 0, 0x3f), VP_ABS = VEX(1, 2, 0, 0x1e),
  VP_WORDS = VEX(1, 2, 0, 0x33), VP_WORDS_SIGN = VEX(1, 2, 0, 0x23), VP_BYTES = VEX(1, 2, 0, 0x31), VP_BYTES_SIGN = VEX(1, 2, 0, 0x21),
  VP_LONG = VEX(1, 2, 0, 0x35), VP_LONG_SIGN = VEX(1, 2, 0, 0x25),
  VP_PICK = VEX(1, 2, 0, 0x36), VP_PICK64 = VEX(1, 3, 1, 0x00), VP_UPPER = VEX(1, 3, 0, 0x39), VP_JOIN = VEX(1, 3, 0, 0x38),
  VP_PACK = VEX(1, 2, 0, 0x2b), VP_PACK_SIGN = VEX(1, 1, 0, 0x6b), VP_SHUFFLE = VEX(1, 1, 0, 0x70),
  VP_MUL64 = VEX(1, 1, 0, 0xf4), VP_MUL64_SIGN = VEX(1, 2, 0, 0x28),
  VP_TEST = VEX(1, 2, 0, 0x17),
  // Doubles, four at a time: out of 16 bytes of floats, and back.
  VD_FROM_F = VEX(0, 1, 0, 0x5a), VD_TO_F = VEX(1, 1, 0, 0x5a), VD_SQRT = VEX(1, 1, 0, 0x51), VD_DIV = VEX(1, 1, 0, 0x5e),
};
/** wide: 256 bits. v: the second register (or 0). */
static inline void vm(struct jit *j, u32 wide, u32 op, u32 r, u32 v, struct rm m, u32 immediate) {
  // Where registers are was looked at when the instruction was read. Should that ever be wrong, it's not a guest who gains by it.
  if (m.is == IN_THREAD && m.n > ARF0 + ARF_BYTES - 32) bug("translated code for byte %u of a thread's registers", m.n);
  const u32 b = high(m), map = op >> 8 & 7, w = op >> 11 & 1, last = (~v & 15) << 3 | wide << 2 | (op >> 12 & 3);
  if (b == 0 && map == 1 && w == 0) b1(j, 0xc5), b1(j, (~r >> 3 & 1) << 7 | last);
  else b1(j, 0xc4), b1(j, (~r >> 3 & 1) << 7 | 0x40 | (b ^ 1) << 5 | map), b1(j, w << 7 | last);
  b1(j, op & 0xff);
  modrm(j, r, m, immediate);
}
static inline void v3(struct jit *j, u32 op, u32 r, u32 v, struct rm m) { vm(j, 1, op, r, v, m, 0); }
static inline void v2(struct jit *j, u32 op, u32 r, struct rm m) { vm(j, 1, op, r, 0, m, 0); }
static inline void v3i(struct jit *j, u32 op, u32 r, u32 v, struct rm m, u32 imm) { vm(j, 1, op, r, v, m, 1), b1(j, imm); }
static inline void v2i(struct jit *j, u32 op, u32 r, struct rm m, u32 imm) { v3i(j, op, r, 0, m, imm); }
/** 128 bits. */
static inline void x2(struct jit *j, u32 op, u32 r, struct rm m) { vm(j, 0, op, r, 0, m, 0); }
static inline void x3(struct jit *j, u32 op, u32 r, u32 v, struct rm m) { vm(j, 0, op, r, v, m, 0); }
/** r = a where the mask is ones, b elsewhere. */
static inline void blend(struct jit *j, u32 r, struct rm a, u32 b, u32 mask) { v3i(j, V_BLEND, r, b, a, mask << 4); }
/** Shifts of 32 bits (which: 2 right, 4 with the sign, 6 left) by as many as are said, or of 64 (64). */
enum { BY_RIGHT = 2, BY_RIGHT_SIGN = 4, BY_LEFT = 6 };
static inline void by(struct jit *j, u32 which, u32 r, u32 from, u32 n) { vm(j, 1, VP_BY, which, r, host(from), 1), b1(j, n); }
static inline void by64(struct jit *j, u32 which, u32 r, u32 from, u32 n) { vm(j, 1, VP_BY64, which, r, host(from), 1), b1(j, n); }

/** 32 bytes that don't change, for code to read. */
struct rm constant(struct jit *j, const void *bytes);
/** 32 bits, eight times. */
struct rm constant32(struct jit *j, u32 v);

// --------------------------------------------------------- eu_jit_lanes.c

/** How a source is made eight numbers a time (or four, of 64 bits). */
enum how {
  /** One that's known; the same for all; 32 bits (or 64) one after the other, at whole chunks, or anywhere. */
  H_CONST, H_ONE, H_CHUNKS, H_NEAR,
  /** 16 bits one after the other; 8; 32 that are made 64. */
  H_WORDS, H_BYTES, H_DWORDS,
  /** A part of each of 32 bits; 32 bits that are anywhere in the same chunk for all eight. */
  H_PART, H_PICK,
  /** The same for each eight, wherever those are. */
  H_EACH,
  /** The only lane's. */
  H_LANE,
  /** Of a result: nowhere. */
  H_NOWHERE,
};
/** What's to be done for an instruction, as found before any code is made. */
struct plan {
  struct step *s;
  /** Not translated: its run() is called, or C does more than that. */
  enum { P_NOTHING, P_LANES, P_RUN, P_SPECIAL, P_SEND, P_BRANCH } what;
  enum { FLOATING, WHOLE, LONG, WIDE } sort;
  /** Of 8 lanes (4 of 64 bits) each. */
  u8 groups;
  enum how from[3], to;
  u16 to_at;
  /** Lanes that don't run are left out; and those whose flag says so. */
  bool masked, predicated;
  /** It writes a flag, by its result. */
  bool conditional;
  /** All its sources are the same for all lanes. */
  bool even;
  /** Integers are compared as if they had a sign. */
  bool sign;
  /** Two multiplications, of which this is the second, that are one: of 32 bits by 32. */
  bool pair;
  /** When each chunk that's read is wanted again, and that's written: the result, the flags, the accumulator (and its upper half). */
  u16 next[3][4], after[4], flags_after[4], acc_after[4], high_after[4];
};
/** Finds out how one is done, but for `next` and `after`. */
void jit_plan(struct plan *p, struct step *s, u32 grfs);
/** For a block's instructions, all there are, when registers are wanted again. */
void jit_look_ahead(struct jit *j, struct plan *p, u32 n);
/** Whether it's done by its run(). */
bool jit_calls(const struct plan *p, bool all);
void jit_nothing_held(struct jit *j);
/** One that's P_LANES, the block's nth, unless jit_calls(). */
void jit_lanes(struct jit *j, const struct plan *p, u32 n);
/** Memory has all that's in the host's registers then; they're forgotten, or kept. */
void jit_flush(struct jit *j, bool keep);
/** Into eax, which of an instruction's lanes run, from bit 0 on: by who runs, and its predicate. */
void jit_mask(struct jit *j, const struct inst *i, bool predicated);

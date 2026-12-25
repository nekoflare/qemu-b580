// What the files of an execution unit share.
//
//   eu.c         the thread: code that's kept, lanes, jumps, messages
//   eu_decode.c  an instruction's 8 or 16 bytes, taken apart
//   eu_rules.c   what the hardware doesn't allow of one
//   eu_text.c    one as text, for what's said
//   eu_slow.c    arithmetic, a lane at a time: every instruction and type
//   eu_fast.c    the same for sixteen lanes at once, for what's usual
//   eu_math.c    the math unit's functions, and the systolic array
//   eu_jit*.c    programs as the host's own code, for threads nobody looks at
//   eu_closely.c those threads that are looked at closely: registers nobody
//                wrote, and all that's asked of each instruction there
//   eu_waits.c   what has to be waited for, and whether it was
//   eu_mem.c     messages to memory (images are render.c's)
//   eu_mem_any.c the same for sixteen lanes at once, for what's usual
//
// Where facts are from is said by the names of Mesa's files
// (src/intel/compiler/gen, brw and jay) or of the PRM, Intel's manual.
#pragma once
#include "parts.h"

// ------------------------------------------------------------- instructions

/** Opcodes, as the hardware has them (gen_opcodes.py, "xe2"). */
enum opcode {
  OP_ILLEGAL = 0,
  OP_SYNC = 1,
  OP_JMPI = 32,
  OP_BRD,
  OP_IF,
  OP_BRC,
  OP_ELSE,
  OP_ENDIF,
  OP_WHILE = 39,
  OP_BREAK,
  OP_CONT,
  OP_HALT,
  OP_CALLA,
  OP_CALL,
  OP_RET,
  OP_GOTO,
  OP_JOIN,
  OP_SEND = 49,
  OP_SENDC,
  OP_MATH = 56,
  OP_ADD = 64,
  OP_MUL,
  OP_AVG,
  OP_FRC,
  OP_RNDU,
  OP_RNDD,
  OP_RNDE,
  OP_RNDZ,
  OP_MAC,
  OP_MACH,
  OP_LZD,
  OP_FBH,
  OP_FBL,
  OP_CBIT,
  OP_ADDC,
  OP_SUBB,
  OP_ADD3 = 82,
  OP_MACL,
  OP_SRND,
  OP_DP4A = 88,
  OP_DPAS,
  OP_MAD = 91,
  OP_MADM = 93,
  OP_NOP = 96,
  OP_MOV,
  OP_SEL,
  OP_MOVI,
  OP_NOT,
  OP_AND,
  OP_OR,
  OP_XOR,
  OP_SHR,
  OP_SHL,
  OP_SMOV,
  OP_BFN,
  OP_ASR,
  OP_ROR = 110,
  OP_ROL,
  OP_CMP,
  OP_CMPN,
  OP_CSEL,
  OP_BFREV = 119,
  OP_BFE,
  OP_BFI1,
  OP_BFI2,
};
/** What the rest of its bits are. */
enum form { FORM_NONE, FORM_ONE, FORM_TWO, FORM_THREE, FORM_DPAS, FORM_SEND, FORM_BRANCH, FORM_NOP };

/** The lowest two bits are the size: 1 << (t & 3). The numbers are the hardware's, but for vectors in immediates. */
enum type { UB, UW, UD, UQ, B, W, D, Q, HF = 9, F, DF, BF = 13, BAD_TYPE = 15, UV = 17, V = 21, VF = 26 };
static inline u32 type_size(enum type t) { return 1u << (t & 3); }
static inline bool type_float(enum type t) { return (t & 8) != 0; }
static inline bool type_signed(enum type t) { return (t & 12) == 4; }

enum file { ARF, GRF, IMM };
/** Registers that aren't general, by the upper four bits of their number. */
enum { A_NULL = 0, A_ADDRESS, A_ACC, A_FLAG, A_MASK, A_STACK, A_SCALAR, A_STATE, A_CONTROL, A_NOTIFY, A_IP, A_TDR, A_TIME };
/** A vertical stride: each row is where an address register of its own says. */
enum { VXH = 255 };
struct operand {
  u8 file, type;
  bool indirect, negate, abs;
  u8 nr;
  /** In bytes; of an indirect one it's which of a0's words. */
  u8 sub;
  /** <vstride; width, hstride>, in elements. */
  u8 vstride, width, hstride;
  int16_t add;
  u64 imm;
};

enum cond { C_NONE, C_Z, C_NZ, C_G, C_GE, C_L, C_LE, C_O = 8, C_U };
enum predicate { P_NONE, P_NORMAL, P_ANY, P_ALL };
enum math { M_INV = 1, M_LOG, M_EXP, M_SQRT, M_RSQ, M_SIN, M_COS, M_POW = 10, M_IDIV, M_IQUOT, M_IREM, M_INVM, M_RSQRTM };
enum sync { S_NOP, S_ALLRD = 2, S_ALLWR, S_FENCE = 13, S_BAR, S_HOST };
/** Units that messages go to. */
enum sfid {
  TO_NULL,
  TO_SAMPLER = 2,
  TO_GATEWAY,
  TO_RENDER = 5,
  TO_URB,
  TO_DISPATCH,
  TO_RAYS,
  TO_INTERPOLATOR = 11,
  TO_TGM = 13,
  TO_SLM,
  TO_UGM,
};

/** Pipes that do instructions in order, and all of them. NO_PIPE: messages, or that nothing's said. */
enum pipe { NO_PIPE, FLOATS, INTS, LONGS, MATHS, PIPES, ALL_PIPES = PIPES };
enum token { T_NONE, T_SRC, T_DST, T_SET };
struct wait {
  /** So many instructions back in that pipe; 0: none. */
  u8 distance, pipe;
  /** What of a message is waited for (or that this is its token). */
  u8 mode, token;
};

struct inst {
  u8 op, form;
  /** 8 or 16. */
  u8 bytes;
  /** Lanes, and which of the thread's is the first of them. */
  u8 lanes, first;
  u8 cond, predicate;
  /** f0.0, f0.1, f1.0 ... */
  u8 flag;
  bool inverse, no_mask, saturate, atomic;
  /** math's function, sync's, bfn's table, a send's unit. */
  u8 function;
  u8 sources;
  struct wait wait;
  struct operand dst, src[3];
  /** Of a branch: in bytes, from it. If src[0] is a register, they're in that. */
  i32 jip, uip;
  bool branch_control;
  // A send's.
  bool ends, descriptor_in_a0, extended_in_a0, bindless;
  u8 extended_from;
  u8 second_length;
  u32 descriptor, extended, extra;
  // dpas's: how deep, how often, and how much smaller than a byte its numbers are.
  u8 depth, repeat, part1, part2;
};
/** NULL, or why it's none. At least 16 bytes have to be there, but for one that says it has 8. */
const char *eu_decode(const u32 *words, struct inst *i);
/** Its 16 bytes, of 8 that are compacted. false: they stand for nothing. */
bool eu_uncompact(const u32 *from, u32 *to);
/** NULL, or why the hardware doesn't do it as it's written. */
const char *eu_refuses(const struct inst *i, u32 grfs);
/** NULL, or what of it nobody knows. */
const char *eu_wonders(const struct inst *i);
/** Two that lie one right after the other: NULL, or what goes wrong between them. */
const char *eu_quarrel(const struct inst *a, const struct inst *b);
/** As text, as Mesa's gentool writes them. */
void eu_text(const struct inst *i, char *to, size_t n);
const char *eu_opcode_name(enum opcode op);
enum form eu_form(enum opcode op, u32 *sources);

// ---------------------------------------------------------------- registers

/** Where the others are in thread.arf. All registers are one row of bytes for those who carry out instructions: arf begins at ARF0 in it. */
enum {
  ACC = 0,
  /** What accumulators 0 and 1 have of integers above their 32 bits. */
  ACC_HIGH = ACC + 16 * 64,
  FLAGS = ACC_HIGH + 128,
  ADDRESS = FLAGS + 16,
  MASK = ADDRESS + 32,
  STACK = MASK + 16,
  STATE = STACK + 16,
  CONTROL = STATE + 16,
  NOTIFY = CONTROL + 16,
  IP = NOTIFY + 16,
  TDR = IP + 16,
  TIME = TDR + 16,
  ARF_END = TIME + 32,
  ARF0 = GRFS * GRF_BYTES,
};
_Static_assert(ARF_END <= ARF_BYTES, "thread.arf is too small");
_Static_assert(offsetof(struct thread, arf) == ARF0, "registers aren't one row");
static inline u8 *registers(struct thread *t) { return t->grf[0]; }
/** Where a register's first byte is in that row, and where the last one's kind ends; -1: there's no such register. */
i32 eu_place(const struct operand *o, u32 grfs, i32 *end);

/** cr0.0's bits. */
enum { CR_ROUND = 4, CR_KEEP_DF = BIT(6), CR_KEEP_F = BIT(7), CR_KEEP_HF = BIT(10) };

// --------------------------------------------------------------- arithmetic

struct step;
struct sending;
/** A lane at a time, for lanes in mask. */
void eu_slow(struct thread *t, const struct step *s, u32 mask);
typedef void step_fn(struct thread *t, const struct step *s, u32 mask);
/**
 * Carries out a send, for lanes in mask: bit 0 is the first of the instruction's, and there's one at least, unless it's the thread's last
 * message. Whoever calls it has t->ip at the instruction (what's said tells it), all registers where they belong in *t, and goes on to the
 * next by itself. The CPU's float modes may be any, and are the same afterwards. Nothing changes but the registers that the answer goes to,
 * and memory. false: it can't be (a fault, or what was said), and the thread is stuck.
 */
typedef bool send_fn(struct card *c, struct thread *t, struct step *s, u32 mask);
/** Makes one ready for sixteen lanes at once: false if eu_slow() has to do it. */
bool eu_fast(struct step *s, u32 grfs);
/** The two there are: for any CPU, and for x86-64 ones with AVX2, FMA and halves. */
bool eu_fast_any(struct step *s, u32 grfs);
bool eu_fast_v3(struct step *s, u32 grfs);
/** Memory for as long as the step's code is kept: eu.c's. Aligned to 64 bytes, and zeros. */
void *eu_keep(size_t n);

float eu_math(enum math f, float x, float y);
/** For sixteen lanes. */
void eu_math16(enum math f, float *to, const float *x);
void eu_dpas(struct thread *t, const struct inst *i);

/** An operand of eu_fast.c's: how it's made sixteen numbers a row, which are all floats, or integers of 32 or 64 bits. */
struct input {
  /** Where its first lane is among the registers, and how far apart lanes are, in bytes. */
  u16 at, stride;
  /** NULL: they're right there, one after the other. */
  void (*load)(const u8 *registers, const struct input *in, void *to, u32 rows);
  /** They were halves, of which cr0 says whether very small ones are 0. */
  bool halves;
  /** What's done to them then (a minus, an absolute value); NULL: nothing. */
  void (*change)(void *numbers, u32 rows);
  /** Immediates, as load would give them. */
  const void *all;
  /** It's one of 32 bits for all lanes, as it is. */
  bool one;
  /** Where each lane is, if they aren't equally far from each other. */
  const u16 *where;
};
struct facts;
/** One that was read, made ready to be carried out many times. */
struct step {
  struct inst i;
  /** The one after it, if it's near and was there already; NULL: to be looked for. */
  struct step *next;
  step_fn *run;
  /** Of 32 lanes, the first sixteen of which write what the others read: run does it twice then, by this. */
  step_fn *half;
  /** Of a jump: the last place it went to, if that's in the same page, and what's there. */
  u32 far_ip;
  struct step *far;
  /** Lanes it has, as a mask. */
  u32 all;
  /** It isn't arithmetic, or it's of registers that change by themselves: run() alone doesn't do. */
  bool special;
  /** What was said of it so far: no more than a few times. */
  u8 said;
  /** Threads that began with it. */
  u32 threads;
  /** Of what a program begins with: instructions done one by one since it was last looked at whether to translate it, how many that takes, and
   * how many of the program were known then. */
  u32 slow, enough, known;
  /** Translated code begins here; NULL: it doesn't. */
  const struct landing *landing;
  /** Of a send, for threads that aren't looked at closely: eu_send(), or one that's quicker as it knows what the descriptor says. */
  send_fn *send;
  /** What that one knows: eu_mem.c's. */
  struct sending *sending;
  /** Of a send to another unit, what's the same each time, and where in struct thread the function that carries it out is; NULL: eu_send() does. */
  const struct message *message;
  u32 unit;
  // eu_fast.c's: NULL if it's nothing for that.
  void (*kernel)(void *to, const void *const *from, u32 rows, u32 pick);
  /** Which lanes' results hold for the condition; NULL: nobody asks. */
  u32 (*condition)(const void *result, u32 rows);
  void (*limit)(void *result, u32 rows);
  void (*store)(u8 *registers, const struct step *s, const void *from, u32 mask);
  /** What the kernel is told; or that's sel's predicate. */
  u32 pick;
  bool picks;
  struct input src[3];
  u16 to, to_stride;
  u8 rows;
  /** kernel can write where the result goes, if all lanes run. */
  bool direct;
  /** There's no kernel, but it's half of a multiplication of 32 bits by 32: a mul to the accumulator, or the macl (or mach) after it. */
  bool wide;
  /** eu_closely.c's, from when a thread that's looked at closely first came here. */
  struct facts *facts;
};
/** What each lane's flag says of an instruction: lanes it's for, counted from its first. */
u32 eu_predicated(const struct thread *t, const struct step *s);

/** What float arithmetic does with small numbers and halves, as cr0 has it: from here until eu_leave(). */
u32 eu_enter(u32 cr0, bool doubles);
void eu_leave(u32 was);

// --------------------------------------------------------------- translation

struct jit;
/** A host's thread's own; NULL: this one can't. */
struct jit *eu_jit_new(void);
/** Steps, and what was kept with them, are thrown away. */
void eu_jit_forget(struct jit *j);
/** Translates what's known of a thread's program, from an instruction on, if it ran often enough for that: ran instructions so far. */
enum built {
  BUILT,
  /** There's nothing new, or it's too early. */
  NOT_YET,
  /** It's not for this: too large, or too odd. */
  NEVER,
  /** All has to be thrown away first. */
  NO_ROOM,
} eu_jit_build(struct jit *j, struct card *c, struct thread *t, u32 root, u32 ran, u32 *known);
/** Lanes whose place is the thread's; that wait; and of those, that left a loop. */
struct whose {
  u32 active, waiting, left;
  /** What eu_special() is given. */
  void *run;
  /** Said by eu_jit_run(): it could go on, but not for so few instructions as are left. */
  bool spent;
};
/** Goes on in translated code, for `most` instructions at most. false: it can't, and nothing's changed. */
bool eu_jit_run(struct jit *j, struct card *c, struct thread *t, const struct landing *l, struct whose *w, u64 most, enum ran *ran);

/** What the host's thread that asks has translated so far: programs, instructions of theirs, those that are calls of C, bytes and nanoseconds; and
 * how many instructions were carried out so. */
struct eu_jit_counts {
  u64 programs, instructions, calls, bytes, ns, done;
};
struct eu_jit_counts eu_jit_counts(const struct jit *j);
struct jit *eu_jit_mine(void);

// (What that needs of eu.c.)
struct code_page;
/** An instruction of the thread's program that has been read, and is still there: with the page it's on, and the next if part of it is there. */
struct step *eu_known(struct card *c, struct thread *t, u32 ip, struct code_page *page[2]);
/** Whether pages are as they were read: looked says when that was found last. */
bool eu_same_pages(struct card *c, struct thread *t, struct code_page *const *pages, u32 n, u64 *looked);
/** One that isn't arithmetic: gives an enum ran. The thread's ip is at it. */
u64 eu_special(void *run, struct step *s, u32 active);
/** Tells that a jump goes over a place where a lane waits. */
void eu_passes_by(struct card *c, struct thread *t, struct step *s, u32 at, u32 lane);
/** How shaders are carried out, for tests: arithmetic by eu_slow() alone; and what's translated: as is best, nothing, or all at once. */
extern struct eu_ways {
  bool slow;
  enum { TRANSLATED, NOT_TRANSLATED, TRANSLATED_AT_ONCE } jit;
} eu_ways;

// ----------------------------------------------------------------- messages

/** Says something of an instruction: whose thread, where, the instruction, and then this. */
void eu_say(struct card *c, struct thread *t, struct step *s, enum kind kind, const char *fmt, ...)
    __attribute__((format(printf, 5, 6)));
/** One of any kind: takes it apart, and asks the unit it's for. */
send_fn eu_send;
/** One to UGM, SLM or the URB. false: it can't be, and has been said. */
bool eu_memory(struct card *c, struct thread *t, struct step *s, const struct message *m);
/** Works out what a send to memory says, once: gives it s->send and s->sending, if it's one of those that there's a quicker way for. */
void eu_memory_ready(struct step *s, u32 grfs);
/** The same of one to the sampler or the render cache, if there's nothing odd about it: s->message is what it says. */
void eu_unit_ready(struct step *s, u32 grfs);
/**
 * What was found by addresses is kept, by each of the host's threads for itself, from one shader's thread to the next: as long as it's for the
 * same address space, and eu_look() wasn't called. Whoever has threads run while the card goes on has to have it forgotten besides, before he
 * goes on himself: tables and surfaces may have changed.
 */
void eu_memory_for(struct card *c, const struct space *s, u64 looks);

// ---------------------------------------------------------- looking closely

/** Registers, all in one row, as thread.written has them: general ones, and then the others by 64 bytes each. */
enum { REGISTERS = GRFS + ARF_BYTES / GRF_BYTES };
/** Bytes of one of them, a bit each. */
struct piece {
  u64 bytes;
  u32 row;
};
struct pieces {
  const struct piece *p;
  u32 n;
};
/** The most an operand has: 32 lanes, each of which may lie across two registers. */
enum { PIECES = 2 * LANES };

/** What an operand is of, whichever lanes run. */
struct where {
  enum {
    /** No register. */
    NOWHERE,
    /** The same for all lanes, or there's only one. */
    SAME,
    /** Lanes are 1, 2, 4 or 8 bytes apart: `at` is where the first is, `size` how much of that each has. */
    EVENLY,
    /** Each lane is where `lanes` says; -1: nowhere. */
    ANYHOW,
    /** Where a0 says: it's asked each time. */
    INDIRECT,
  } how;
  u16 at;
  u8 apart, size;
  const i32 *lanes;
  /** For all of the instruction's lanes. */
  struct pieces all;
};
/** What's known of an instruction as soon as it's read, of all that's asked when it's looked at. */
struct facts {
  struct where src[3], dst;
  /** Where an indirect source's address is. */
  struct piece address[3];
  /** Of its predicate, or its condition. */
  struct piece flags;
  bool reads_flags, writes_flags;
  /** It adds to the accumulator, or writes a part of its result there (mac, mach, macl). */
  bool sums;
  u8 pipe;
  /** Pipes it waits for, if it says how far back; a bit each. */
  u8 waits;
  /** It may have more than FEW pieces. */
  bool large;
  /** It only moves what's there, whatever that is. */
  bool copies;
  /** Nothing comes of what its sources were. */
  bool blind;
  /** A source of which it's enough that some of it was written. */
  bool lenient[3];
  /** Some lanes of a source are of no register, or it's only known when it runs which. */
  bool unsure;
  /** What counts as written besides what its destination is. */
  struct piece also[2];
  u32 also_n;
  /** The one that was before it the last time, and what goes wrong between them. */
  const struct step *before;
  const char *quarrel;
};
enum {
  /** Pieces an instruction writes and reads at the most: each operand's, flags', the accumulator's; and how many usually do. */
  MOST = 4 * PIECES + 4,
  FEW = 14,
};
/** One that was begun: for the lanes that ran. */
struct begun {
  /** Its how manieth it is of its pipe. */
  u32 number;
  /** What it writes, the first `dst` of which are its destination; and after those what it reads, the first `src` of which are its sources. */
  u32 writes, dst, reads, src;
  struct piece *p;
  struct piece few[FEW];
};
/** Registers a message is of, in bytes of all registers: two payloads (how much of them the unit looks at first), and what comes back. */
struct sent {
  u32 sfid;
  u32 from[2], bytes[2], used[2];
  u32 to, to_bytes;
};

struct closely;
struct closely *closely_new(void);
/** Another thread begins, or one goes on after others ran. */
void closely_begin(struct closely *l, const struct thread *t);
/** One's about to be carried out. before: the one that lies right before it, if that ran, too. active: the thread's lanes that are here. */
void closely_before(struct closely *l, struct card *c, struct thread *t, struct step *s, const struct step *before, u32 mask, u32 active);
/** The same of one that isn't arithmetic, once it's known what a message is of: whether it waits for what it has to. */
void closely_waits(struct closely *l, struct card *c, struct thread *t, struct step *s, u32 mask, const struct sent *m);
/** Arithmetic was carried out. */
void closely_after(struct closely *l, struct thread *t, struct step *s, u32 mask);
/** So many registers were to be written by a message that wasn't sent, as it was for no lane. */
void closely_unsent(struct closely *l, u32 grf, u32 n);
void closely_jumped(struct closely *l);

// ------------------------------------------------------------------ waiting

struct board;
struct board *eu_board_new(void);
/** All that was begun is done. */
void eu_board_clear(struct board *b);
/** Where what the next arithmetic touches is to be put, before eu_board_step(). */
struct begun *eu_board_next(struct board *b, const struct facts *f);
/** One's about to be carried out: what it doesn't wait for though it should, in words (good until the next call); NULL: all's well. */
const char *eu_board_step(struct board *b, const struct thread *t, const struct step *s, u32 mask, const struct sent *m);
/** A jump was taken: that waits for all but messages. */
void eu_board_jumped(struct board *b);
/** Where a lane's part of an operand is, among all registers; -1: nowhere. */
i32 eu_lane(const struct thread *t, const struct inst *i, const struct operand *o, bool source, u32 lane);
/** Every byte an operand is of, for lanes in mask, among all registers: how many there are. at has room for 256. */
u32 eu_bytes(const struct thread *t, const struct inst *i, const struct operand *o, bool source, u32 mask, u16 *at);

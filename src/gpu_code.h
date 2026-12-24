// What the files share that make SPIR-V of an execution unit's code.
//
//   gpu_code.c         all of it together: threads, how they begin and end, jumps
//   gpu_code_read.c    the program: blocks, who may wait where, which registers are still wanted
//   gpu_code_alu.c     arithmetic, a lane at a time: what eu_slow.c does
//   gpu_code_lane.c    where registers are if an invocation is a lane
//   gpu_code_mem.c     messages to memory: what eu_mem.c does
//   gpu_code_sampler.c messages to the sampler, for the surfaces that are bound: what sampler.c does
//   gpu_code_spirv.c   the words themselves
//
// A thread is a subgroup, each of whose invocations is one of its lanes, if
// the device has subgroups of that size and the program's such that it can be;
// else it's one invocation, with a variable for each word of a register that
// the code has to do with, and its lanes are done one after the other. The
// thread goes through the code as eu.c has it go: lanes whose place is
// elsewhere wait in a mask of their own for each such place. A jump forward
// skips what's between (`to` says where it goes on), and jumps backwards are
// loops around what they jump over: gpu_code.c's flow().
#pragma once
#include "eu.h"
#include "gpu.h"
#include "gpu_code_spirv.h"

/** Bytes of registers it has to do with: the general ones, accumulators, flags and a0. */
enum { GC_BYTES = ARF0 + MASK, GC_WORDS = GC_BYTES / 4 };
/** So long a program may be, in instructions and in blocks. */
enum { GC_MOST = 20000, GC_BLOCKS = 4000, GC_NONE = 0xffffffff };

struct gc_step {
  u32 ip;
  struct inst i;
  /** cr0, as it's then; `lost`: nobody knows it. */
  u32 cr0;
  bool lost;
  /** 32 lanes, the first sixteen of which write what the others read. */
  bool halves;
  /** Not NULL: the thread stops before it, and this is why. */
  const char *stops;
  /** Nobody knows where it goes on. */
  bool lost_way;
  /** What lanes have that don't run, or are left out by a predicate, is wanted afterwards of what it writes: of registers, of flags. */
  bool idle_kept, off_kept, idle_flags, off_flags;
  /** No memory was written to before it, whichever way the thread came. */
  bool fresh;
  /** gpu_code_lane.c's: each lane does its own, or all do all of it. */
  enum { UNDECIDED, OWN, ALL } way;
};
struct gc_block {
  u32 ip;
  /** Its steps: from first on. Of them `done` are done here: the last of those may be one that every thread stops at. */
  u32 first, count, done;
  /** Where it goes on, here or on the CPU: blocks, or GC_NONE. next: what lies behind it; the others: if it ends with a jump. */
  u32 next, jip, uip;
  /** No thread comes out of it here: it stops, or its last message is sent. lost_way: nobody knows where it goes on after that. */
  bool ends, lost_way;
  /** It begins with the end of a loop, and those who left the loop wait there. */
  bool left;
  u32 cr0;
  bool lost, seen;
  /** A thread that begins where it's to begin may come here (and not only on the CPU). */
  bool reached;
  /** Which blocks lanes may wait at when it begins: a bit each; and then those who left a loop, by the block of its end. */
  u64 *waits;
  /** Each byte of registers, as it's wanted when it begins: 0: nobody reads it; 1 to 32: only that lane does, for itself; EACH: of flags,
   *  each lane its bit; ANY. */
  u8 *live;
  /** gpu_code_lane.c's: where each word of registers is when it begins, and each half of the flags; and where they are as it ends, if threads
   *  wait at a barrier there. */
  struct gc_home *homes, *waiting;
};
enum { EACH = 254, ANY = 255 };
/**
 * Where a word of registers is, if an invocation is a lane. FIRST: as the thread began. SHARED: all lanes have it. Else each lane has a part
 * of a block of registers, `stride` bytes for each, which begins at byte `base`: a word is part of one lane's, or of several's.
 */
struct gc_home {
  u8 kind, stride;
  int16_t base;
};
enum { GC_NOWHERE, FIRST_, SHARED, PARTED };
enum { GC_HOMES = GC_WORDS + 8 };

struct gc {
  struct spirv s;
  const struct gpu_ask *a;
  struct gpu_made *m;
  /** For tests: whoever stops leaves all registers that any instruction writes: these. */
  bool keep_all;
  u8 named[GC_BYTES];
  /** Messages to the sampler are done here, as far as gpu_ask's `textures` has them. */
  bool textured;
  /** It writes to scratch memory. */
  bool saves;
  /** It can't be: m->why says so. */
  bool failed;
  /** For eu_lane() and its like, which look at how many registers there are. */
  struct thread *who;

  struct gc_step *steps;
  u32 steps_n;
  struct gc_block *blocks;
  u32 blocks_n, waits_n;
  /** The one it begins with. */
  u32 from;

  /** cr0 as the module's float arithmetic has it. */
  u32 cr0;
  /** What's done to denormals by hand, as the device doesn't do it: of floats of 32 and 64 bits. */
  bool flush32, flush64;

  /** Variables: each word of the registers (0: none yet); lanes that run, all there are; where it goes on (a block); who waits at each
   *  block, as in gc_block.waits. */
  u32 word[GC_WORDS], active, lanes, to, *wait;
  /** cr0 for whoever reads it. */
  u32 cr0_now;
  /** How it ended: struct gpu_left's first words, and enum gpu_how. */
  u32 how, ip, why, address, more, cr0_left, budget;
  /** Of barriers: whether its message to the gateway wasn't answered yet. */
  u32 sent;
  /** Values that are the same all along: sr0.2, sr0.3, and the thread's number for scratch memory. */
  u32 dispatch, vector, number;
  /** The push constants, and which thread it is: of all, of its group; which group. */
  u32 push, thread, place, group;
  /** Which invocation of its workgroup; and the thread's number, or the last one's if there's no such thread: what's read by it is there. */
  u32 nth, known_thread;
  /** 0, or a u64 that's 0, but so that nobody can tell it's the same for all invocations: where the device is llvmpipe (gpu_can's `cpu`). */
  u32 apart;
  /** Where the innermost loop is left for; loops, each from its first block to its last, no two of which lie half over each other. */
  u32 leaving;
  struct gc_loop {
    u32 from, to;
  } *loops;
  u32 loops_n;
  /** gpu_code_mem.c's: the function that finds a page, and what it found last, for reading and for writing; buffers it has to do with, by
   *  what names them; arrays that lanes' addresses and numbers are in while a loop goes through them; shared memory. */
  u32 where, seen_page[2], seen_far[2], seen_size, missing;
  struct gc_buffer {
    /** Whether it's a slot's, or a state's; which one, if that's known; variables: which it was last, if not; what's wrong; where, how large. */
    u32 how, which;
    bool known;
    u32 last, bad, base, size, size32;
  } buffers[32];
  u32 buffers_n, at_long, at_short, there, numbers, slm;
  /** Registers that come back of whoever stops. */
  u64 kept[4];

  /** An invocation is a lane, and a subgroup a thread: gpu_code_lane.c. Else none of what follows is there. */
  bool lane;
  struct gc_lane *l;
  /** A block is made only to see what comes of it: it's taken back. */
  bool trying;
};

// ---------------------------------------------------------- gpu_code_lane.c

/** Whether it can be so. */
bool gl_can(const struct gpu_ask *a);
void gl_new(struct gc *g);
void gl_free(struct gc *g);
/** Which lane it is, and whether that's 0. */
u32 gl_lane(struct gc *g);
u32 gl_first(struct gc *g);
/** Said once each, where the program begins: which lane it is, and where registers are that are given (or were left: 0). */
void gl_begin(struct gc *g, u32 lane);
void gl_given(struct gc *g, u32 which, u32 address);
/** Works out where registers are when each block begins; and has them there, when the thread begins. */
void gl_homes(struct gc *g);
void gl_enter(struct gc *g);
/** Where registers are now, as a block ends where threads wait at a barrier; and to go by that again (false: it's no such block). */
void gl_remember(struct gc *g, u32 n);
bool gl_recall(struct gc *g, u32 n);
/** A block begins; and it ends: registers go where the blocks after it have them. */
void gl_block(struct gc *g, u32 n);
void gl_block_ends(struct gc *g, u32 n);
/** Whether each lane does its own of an instruction. */
bool gl_own(struct gc *g, const struct gc_step *s);
/** A word for all; and it's written by all. */
u32 gl_word(struct gc *g, u32 word);
void gl_set_word(struct gc *g, u32 word, u32 value);
/** This lane's of an operand of an instruction it does by itself, by where each lane's is (LANES of them, -1: nowhere). */
u32 gl_read(struct gc *g, const i32 *at, u32 size);
/** cond: 0, or whether it's written; if not, what was there is kept. */
void gl_write(struct gc *g, const i32 *at, u32 size, u32 value, u32 cond);
/** Where each of the thread's lanes has an operand. */
void gl_places(const struct gc *g, const struct inst *i, const struct operand *o, bool source, i32 *at);
/** Whether this lane runs, but for the predicate: a bool, or 0: it does. And the predicate, or 0. */
u32 gl_runs(struct gc *g, const struct inst *i);
u32 gl_predicate(struct gc *g, const struct inst *i);
/** This lane's flag of an instruction's, and it's written. */
u32 gl_flag(struct gc *g, const struct inst *i);
void gl_set_flag(struct gc *g, const struct inst *i, u32 value, u32 cond);
/** A number that depends on the lane alone. */
u32 gl_by_lane(struct gc *g, const i32 *v);
/** Whether it's one of a mask's lanes: a bool. */
u32 gl_among(struct gc *g, u32 mask);
/** A bool: whether any lane has it so; which one is the first; and a value (of any type) as one lane has it. */
u32 gl_any(struct gc *g, u32 c);
u32 gl_who(struct gc *g, u32 c);
u32 gl_of_lane(struct gc *g, u32 type, u32 value, u32 lane);
/** A thread that stops leaves its registers, as they're needed from there on. */
void gl_leave(struct gc *g, const u8 *live);

// ---------------------------------------------------------- gpu_code_read.c

/** false: failed. */
bool gc_read(struct gc *g);
bool gc_is_bar(const struct gc_step *s);
/** The first step of the block it's in. */
const struct gc_step *gc_first_of_block(const struct gc *g, const struct gc_step *step);
void gc_forget(struct gc *g);
/** What's still wanted right before step k of a block, for those who run and those who wait: GC_BYTES of them, nobody's but 0. */
void gc_wanted(struct gc *g, const struct gc_block *b, u32 k, u8 *live);
/** The same, but for those alone who run then: as if nobody waited anywhere. */
void gc_wanted_there(struct gc *g, const struct gc_block *b, u32 k, u8 *live);
bool gc_waits(const struct gc_block *b, u32 at);
bool gc_sets_flags(const struct inst *i);
bool gc_nobody_waits(const struct gc *g, const struct gc_block *b);
struct gc_way {
  u32 to, at[2], many;
};
u32 gc_ways(const struct gc *g, const struct gc_block *b, struct gc_way *ways);
/** Where the lanes wait that a break and its like send away. */
u32 gc_away(const struct gc *g, const struct gc_block *b);
void gc_fail(struct gc *g, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

// ----------------------------------------------------------- gpu_code_alu.c

/** NULL, or why it isn't done here. */
const char *gc_alu_cannot(const struct gc *g, const struct inst *i, u32 cr0);
void gc_alu(struct gc *g, const struct gc_step *s);
/** A float (F32_) of a half's bits, whatever's above them; and the bits of the half that a float becomes, by the module's rounding. */
u32 gc_single_of_half(struct gc *g, u32 raw);
u32 gc_half_of_single(struct gc *g, u32 f);
/** Whether float arithmetic is part of it, so that cr0 matters. */
bool gc_alu_floats(const struct inst *i);

// ----------------------------------------------------------- gpu_code_mem.c

/** A thread begins: looks for the buffers its program has. */
void gc_buffers(struct gc *g);
const char *gc_send_cannot(const struct gc *g, const struct inst *i, u32 ip);
void gc_send(struct gc *g, const struct gc_step *s, const struct gc_block *b, u32 k);
/** Of those where each lane has a variable with what's wrong with its part of a message (enum gpu_why, or ONES), and which address isn't there:
 *  the thread stops if any has. more: a u32. */
void gc_stop_if_any(struct gc *g, u32 bad, u32 missing, u32 more, const struct gc_block *b, u32 k);
/** A pointer to a word of shared memory. */
u32 gc_shared(struct gc *g, u32 word);

// ------------------------------------------------------- gpu_code_sampler.c

/** Whether it's a message to the sampler that's done here. */
bool gc_samples(const struct gc *g, const struct inst *i, u32 ip);
void gc_sample(struct gc *g, const struct gc_step *s, const struct gc_block *b, u32 k);
/** Whether its lanes look at what their neighbours ask, by its descriptor: also at that of those that don't run. */
bool gc_asks_neighbours(u32 descriptor);

// --------------------------------------------------------------- gpu_code.c

/** The variable a word of registers is in, if all of the thread's in it; whether a predicate of all lanes holds; where registers are left. */
u32 gc_word_of(struct gc *g, u32 word);
u32 gc_predicate_of_all(struct gc *g, const struct inst *i);
u32 gc_registers(struct gc *g);
/** Makes a block and takes it back. */
void gc_try_block(struct gc *g, u32 n);
/** A word of registers, by its number; and to write it (cond: a bool, or 0: in any case). */
u32 gc_get(struct gc *g, u32 word);
void gc_set(struct gc *g, u32 word, u32 value, u32 cond);
/** size bytes (at most 4) from a byte of the registers on, nothing above them; at may be less than 0: 0. Of 8 bytes: a u64. */
u32 gc_bits(struct gc *g, i32 at, u32 size);
void gc_put(struct gc *g, i32 at, u32 size, u32 value, u32 cond);
/** Whether a lane (of the instruction's) runs: a bool, or 0: it does in any case. */
u32 gc_runs(struct gc *g, const struct inst *i, u32 lane, bool predicated);
/** Lanes that run, as a mask counted from the instruction's first. */
u32 gc_mask(struct gc *g, const struct inst *i);
/** if (c) the thread stops, before that step of the block. address: a u64, or 0; more: a u32. */
void gc_stop_if(struct gc *g, u32 c, const struct gc_block *b, u32 k, enum gpu_why why, u32 address, u32 more);
/** The same, but why is a u32 of the module's. */
void gc_stop_if_told(struct gc *g, u32 c, const struct gc_block *b, u32 k, u32 why, u32 address, u32 more);
/** A member of struct gpu_push, by its offset. */
u32 gc_push(struct gc *g, u32 offset, enum spv_type type);
/** gpu_code(), for tests: whoever stops leaves all registers that are written anywhere; only the one form, or only the other. */
enum { GC_KEEP_ALL = 1, GC_LANES = 2, GC_THREADS = 4 };
bool gc_make(const struct gpu_ask *a, struct gpu_made *m, u32 how);

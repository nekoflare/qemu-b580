// Shaders on the host's GPU (--gpu): what those who make SPIR-V of an EU's code
// (gpu_code*.c: "the translator") and those who run it (gpu.c, gpu_*.c: "the
// runtime") have agreed on. SPIR-V 1.6 for Vulkan 1.3, whose GLCompute entry
// point is "main"; it has no descriptors: all it's told is in push constants,
// and all it reaches is by address (PhysicalStorageBuffer64).
//
// The one idea is that a thread may stop at any instruction, and the CPU goes
// on with it from there. So nothing has to be done twice or taken back, and
// whatever the GPU can't do at all, or not this time (a page it doesn't have,
// a message to the sampler, a loop that's too long for one dispatch) is no
// special case: the thread stops there, says where, and leaves its registers.
// A pixel's thread ends so, too: it stops at its message to the render target,
// which the CPU then carries out as always, with depth and blending. And one
// that asks the sampler stops, too: the runtime has a shader of its own do that
// for all threads, and another module of the program goes on (gpu_ask's `from`).
// But most such messages are done within the program, made for just the kind of
// surface that's bound there and the sampler's state (struct gpu_texture).
//
// An invocation is a thread of the EU's, with all its lanes, or one lane of
// it: struct gpu_made says how many make a thread. A thread's things are always
// found by its number, never by the invocation's.
//
//   - A workgroup is one group of `group` threads, and thread t of group g is
//     number g * group + t. Threads of no group (pixels', vertices') are
//     groups of any size the translator likes, as gpu_made says.
//   - g is gl_WorkGroupID.x + push.first: a batch may be done in several
//     dispatches. A thread whose number isn't below push.threads does nothing.
//   - Shared local memory is the Workgroup storage class; what's in it at first
//     is anything, as on the card.
#pragma once
#include "b580.h"

// ------------------------------------------------------- what a shader is told

/** Runs of registers a thread begins with: each thread has its own; those of the same place in their groups have the same; or all have. */
enum gpu_per { GPU_THREAD, GPU_PLACE, GPU_ALL };
enum { GPU_GIVEN = 4 };
struct gpu_given {
  u8 per;
  /** The first register of 64 bytes, and how many; 0: this one isn't there. No two are of the same register. */
  u8 first, count;
};
/** What a thread begins with besides registers. The array's in memory, by the thread's number. */
struct gpu_start {
  /** Lanes that run (struct thread's); 0: there's no such thread, and nothing's done. */
  u32 lanes;
  /** sr0.2 and sr0.3, which only Intel's names for the dispatch mask and the vector mask are asked by. */
  u32 dispatch_mask, vector_mask;
  /** struct thread's `number`. */
  u32 number;
};
_Static_assert(sizeof(struct gpu_start) == 16, "SPIR-V counts on it");

/** The push constants: a Block with these offsets (the numbers are bytes). Addresses are the GPU's own, but where it's said that they're the guest's. */
struct gpu_push {
  /** 0: the table of pages (below), and 8: how many regions it has, less one: that's all ones in binary. */
  u64 table;
  u32 regions;
  /** 12: how many threads the batch has, and 16: this dispatch's first group. */
  u32 threads, first;
  /** 20: what a thread may do before it has to stop: counted down by one for each jump backwards (and each call). */
  u32 budget;
  /** 24: struct gpu_start[threads]. */
  u64 starts;
  /**
   * 32, 40, 48, 56: registers that are given, by gpu_ask's `given` of the same index: 64 bytes each, all of a thread's one after the
   * other. The run's first register is at given[i] + 64 * count * n, where n is the thread's number (GPU_THREAD), its place in its
   * group (GPU_PLACE) or 0 (GPU_ALL).
   */
  u64 given[GPU_GIVEN];
  /** 64: u32[threads]: how each ended (enum gpu_how), all 0 before. */
  u64 hows;
  /** 72: struct gpu_left[threads]; 80: registers of those who stopped: gpu_made says how many bytes for each thread. */
  u64 lefts, registers;
  /** 88: shared local memory of each group, `slm` bytes, if any of its threads stopped. */
  u64 slm;
  /** 96, 104, 112, 120, 128: the guest's addresses: Surface State Base Address, the bindless one, the binding table, General State Base
   *  Address, and the program's first instruction. */
  u64 surfaces, bindless, binding_table, general, instructions;
  /** 136, 144: the guest's, too: Dynamic State Base Address, and the first of the shader's samplers' states. */
  u64 dynamic, samplers;
  /** 152: surfaces' states that the sampler's functions (src/gpu/library.comp) have made ready for them, and 160: their number, less one. */
  u64 slots;
  u32 slots_n, unused;
  /** 168: struct gpu_bound[]: surfaces, for messages to the sampler that are done within the program. */
  u64 bound;
};
_Static_assert(sizeof(struct gpu_push) == 176 && offsetof(struct gpu_push, bound) == 168 && offsetof(struct gpu_push, starts) == 24 && offsetof(struct gpu_push, instructions) == 128, "SPIR-V counts on it");

// --------------------------------------------------------------- memory

/**
 * Where a guest's address leads. Regions of 2 MiB are in a hash table; whoever makes it sees to it that a region that's there is found
 * within GPU_PROBES of its place, with none before it that's empty:
 *
 *   u64 where(u64 va, bool write) {            // the GPU's address, or 0
 *     va &= 0xffffffffffff;
 *     u32 region = u32(va >> 21) + 1;          // never 0; 27 bits are the most
 *     u32 at = region * 0x9e3779b1 >> 12;
 *     for (u32 n = 0; n < GPU_PROBES; n++, at++) {
 *       struct gpu_region r = table[at & push.regions];
 *       if (r.region == 0) return 0;
 *       if (r.region != region) continue;
 *       u32 page = u32(va >> 12) & 511;
 *       u64 e = r.pages == 0 ? r.to : r.pages[page];     // r.pages: the GPU's address of a u64[512]
 *       if (!(e & GPU_THERE) || (write && !(e & GPU_WRITES))) return 0;
 *       if (write) u32(r.marks[page]) = 1;               // the GPU's address of a u32[512]: that somebody wrote to that page
 *       return (e & ~4095) + (r.pages == 0 ? va & 0x1fffff : va & 4095);
 *     }
 *     return 0;
 *   }
 *
 * A thread may keep what it found for as long as it runs: the table doesn't change in a dispatch. What isn't found may be there all
 * the same (the runtime didn't expect it, or it's read-only here because it's a copy): the thread stops, and the CPU finds out.
 *
 * Pages next to each other in the guest's addresses aren't in the GPU's, so nothing is read or written across the end of a page (or of
 * a region without `pages`) in one piece. Accesses are Aligned to their size, 8 at most: what isn't a multiple of its size is done by
 * bytes, or the thread stops there.
 */
enum { GPU_PROBES = 4, GPU_THERE = 1, GPU_WRITES = 2 };
struct gpu_region {
  /** Its number + 1; 0: empty. */
  u32 region, unused;
  u64 pages, to, marks;
};
_Static_assert(sizeof(struct gpu_region) == 32, "SPIR-V counts on it");

// -------------------------------------------------------------- textures

/**
 * What a program is made for, of a message to the sampler: all of its surface that seldom changes from one draw to the next, and the sampler's
 * state. What does (where it is, its size) is in memory, in a struct gpu_bound. Whatever isn't needed for that message is 0, so that programs
 * for surfaces that are the same to it are one.
 */
struct gpu_texture {
  /** Where the message is in the program, and which of the batch's surfaces it's of. */
  u32 ip, place;
  /** enum gpu_texture_type; bytes of a texel, samples; enum gpu_texture_flags, enum spread from bit 12 on. */
  u32 type, bytes, samples, flags;
  /** As struct gpu_surface has them: a channel is enum gpu_channel, from bit 4 on where it is, and from 12 on how many bits it has. */
  u32 channel[4], select, bits, u[4], v[4], w[2];
  /** The sampler's words, but for where the border's color is. */
  u32 how[4];
};
/** These are render.h's. */
enum gpu_texture_type { TEXTURE_2D = 1, TEXTURE_BUFFER = 4, TEXTURE_NONE = 7 };
enum gpu_channel { OF_NOTHING, OF_UNORM, OF_SNORM, OF_FLOAT, OF_SMALL_FLOAT, OF_UINT, OF_SINT, OF_USCALED, OF_SSCALED, OF_FIXED };
enum gpu_texture_flags {
  /** Components are floats; made linear from sRGB; it has layers; more than one level. */
  TEXTURE_FLOATS = 1,
  TEXTURE_SRGB = 2,
  TEXTURE_ARRAY = 4,
  TEXTURE_LEVELS = 8,
  /** No level begins within a tile; widths and heights are all powers of two; which plane a sample's color is in is kept. */
  TEXTURE_STRAIGHT = 16,
  TEXTURE_POWERS = 32,
  TEXTURE_PLANES = 64,
};
/** Surfaces a batch has at most, and messages to the sampler. */
enum { GPU_BOUND = 16, GPU_TEXTURES = 32, GPU_LEVELS = 15 };
/** One of a batch's surfaces, where the GPU reads it. All that's an offset is below 4 GiB. */
struct gpu_bound {
  /**
   * 0: the GPU's address of a u64 for every 2 MiB of the guest's addresses, from `begins` on, as far as the surface goes: where they are here, with
   * GPU_THERE; or, if they aren't in one piece, where their u64[512] are (struct gpu_region's `pages`), with GPU_PAGES; or 0. 8: the guest's address
   * of that list's beginning, a multiple of 2 MiB.
   */
  u64 regions, begins;
  /** 16: how many levels it has, or 0 if it isn't there, or not what the program was made for: whoever asks for it stops. */
  u32 levels;
  /** 20, 24, 28: layers, rows from one to the next; bytes from a row of tiles to the next (or a row of texels: if there are no tiles). */
  u32 layers, layer, pitch;
  /** 32: each level: where its first tile is, from `begins` on; its size; and where in that tile it begins, in texels: x, and y in the upper half. */
  struct {
    u32 from, width, height, within;
  } level[GPU_LEVELS];
};
enum { GPU_PAGES = 2 };
_Static_assert(sizeof(struct gpu_bound) == 272, "SPIR-V counts on it");

// ---------------------------------------------------------- how threads end

/**
 * GPU_LOST is what's there before: nothing came of the thread, and the CPU does all of it from its start. The translator leaves it so
 * only if the thread (and, in a group, any of the group's) wrote nothing yet, neither to memory nor to SLM: then it needs no more.
 */
enum gpu_how {
  GPU_LOST,
  /** Its last message was sent (EOT), or was one that does nothing (to the gateway). `lefts` has nothing of it. */
  GPU_ENDED,
  /** It stopped before the instruction at `ip`, of which nothing was done, for no lane; everything before it is done, for all lanes. */
  GPU_STOPPED,
  /** The same, and it's a sync.bar that it waits at for the others, who haven't all sent their message to the gateway. */
  GPU_WAITS,
  /** As GPU_LOST, for want of a page: `why`, `address` and `more` of `lefts` say of which, and it's done again on the GPU, with that page. (Of a
   *  group either all threads are GPU_LOST or GPU_AGAIN, or none is.) A program that writes nothing before its end can always do this. */
  GPU_AGAIN,
};
/** Why it stopped, for who counts that, and to tell the runtime of pages it should have had. */
enum gpu_why {
  /** The instruction's one that's always the CPU's: a message to the sampler, the render target... */
  GPU_BY_CODE,
  /** An address that `where` didn't find: `address`, and whether to write (bit 0 of `more`). */
  GPU_PAGE,
  /** `budget` is used up. ip is the target of the jump then, which was done. */
  GPU_LONG,
  /** Something the CPU would say a word about, or that's rare: an address beyond SLM's end, one that isn't aligned, more than two pages. */
  GPU_ODD,
  /** A surface's state that isn't among those made ready: where it is, in `address`. */
  GPU_SURFACE,
};
struct gpu_left {
  /** Bytes from the program's first instruction, as struct thread's ip. */
  u32 ip;
  u32 why;
  u64 address;
  u32 more;
  /** Instructions it did, if that's counted; 0 if not. */
  u32 ran;
  /** struct thread's: lanes that left a loop whose end hasn't come (0 if the code's made so that there are none). */
  u32 left;
  /** Of barriers: messages to the gateway it sent that weren't answered yet (0 or 1), in the upper half; answers it hasn't waited for, in the lower. */
  u32 barriers;
  /** Where each lane goes on, in bytes: `ip` for those that run now; for lanes that never ran, anything not below it. */
  u32 at[32];
  /** f0 to f3, and a0. */
  u32 flags[4], address_register[8];
  /** cr0, if the program has changed it, or 0. */
  union {
    u32 cr0, unused[8];
  };
};
_Static_assert(sizeof(struct gpu_left) == 240, "SPIR-V counts on it");
/**
 * Registers come back as gpu_made's `kept` says (a bit for each that can come back anywhere): those that are kept, in order, 64 bytes
 * each, the first at push.registers + n * (64 * how many are kept). Only what the code after `ip` may read has to be right: all others may be
 * anything, and it's worth to say so (OpUndef, before leaving), or each would be kept alive for nothing. Accumulators don't come back: a
 * thread mustn't stop between writing one and reading it; if a program would, it's one that can't be done.
 *
 * In a group with barriers nobody may be waited for who doesn't come, or the GPU hangs. So whatever a thread meets, it comes to every
 * OpControlBarrier the others of its group come to, until all are at the end. One way: each runs until it ends, stops or waits, says so
 * in Workgroup memory, and comes to one OpControlBarrier, the only one there is, in a loop around all; if all threads of the group wait
 * they go on, else (some ended or stopped) those who wait leave as GPU_WAITS, and all leave the loop together. If any thread of the
 * group didn't end, one of them writes all of SLM to push.slm + g * slm then.
 */

// --------------------------------------------------------- the translator

/** What the device can do beyond what's asked of any (Int8, Int16, Int64, Float16, 8- and 16-bit storage, PhysicalStorageBuffer, subgroups). */
struct gpu_can {
  bool float64;
  /** Of floats of 32 bits: denormals flushed, and kept; rounding to zero, and to even; NaNs and infinities as IEEE 754 has them. */
  bool flushes32, keeps32, to_zero32, to_even32, exact32;
  bool flushes16, keeps16, to_zero16, to_even16, exact16;
  bool flushes64, keeps64, to_zero64, to_even64, exact64;
  /** The two kinds of float may have different modes (denormals; rounding). */
  bool apart_denormals, apart_rounding;
  /** OpFmaKHR (SPV_KHR_fma), of 16, 32 and 64 bits. */
  bool fma16, fma32, fma64;
  /** Atomics of 64 bits in buffers, and in shared memory; of floats: add, and min and max, of 32 bits in buffers. */
  bool atomics64, shared_atomics64, float_add, float_min_max;
  /** Shared memory may be a Block with offsets, seen as numbers of several sizes, 8 and 16 bits too (SPV_KHR_workgroup_memory_explicit_layout). */
  bool shared_bytes;
  /** It's no GPU but llvmpipe, which reads memory by an address that's the same for all invocations, as it can tell, even where none runs
   *  (sampler.comp's apart()). */
  bool cpu;
  /** Subgroup sizes that can be asked for. */
  u32 subgroup_least, subgroup_most;
  /** Invocations of a workgroup, and bytes of shared memory, at the most. */
  u32 invocations, shared;
};
struct gpu_ask {
  /** The program: a copy, from its first instruction on. No jump leads out of it, and it's followed by 16 bytes of zeroes. */
  const u8 *code;
  u32 bytes;
  /** Registers it has (128 or 256), lanes that may run (16 or 32), and cr0 when it begins. */
  u32 grfs, lanes, cr0;
  /** Threads of a group (0: they're in none), bytes of shared memory, and whether there may be barriers. */
  u32 group, slm;
  bool barriers;
  struct gpu_given given[GPU_GIVEN];
  /**
   * Where its threads begin, in bytes. 0: at the start, with the registers that are given. Else they go on: those whose `hows` is GPU_STOPPED
   * and whose `lefts` has this for its ip, and no others, with registers, flags, a0 and lanes' places as they were left there. (Lanes whose
   * `at` is ip run.) It may be any instruction that a thread can stop at, and the one after such an instruction: what stops a program for the
   * sampler, a pipeline of the runtime's own does for all threads at once, and then they go on. So a program becomes several modules, each
   * from one such place to the next, which is also quicker to compile than all of the sampler's work within one.
   *
   * A thread that can't even begin leaves everything as it was, but for `why`, `address` and `more`.
   */
  u32 from;
  /** Messages to the sampler that are to be done within the program, as gpu_code_samples() says they can be. */
  const struct gpu_texture *textures;
  u32 textures_n;
  const struct gpu_can *can;
};
struct gpu_made {
  /** Made by malloc(); the runtime frees it. */
  u32 *words;
  u32 count;
  /** What its workgroup is: invocations, and how many make one thread (1, so far). Threads in no group: how many are in a workgroup. */
  u32 invocations, of_thread;
  /** The size of subgroups it wants, or 0. */
  u32 subgroup;
  /** Registers that come back of a thread that stopped: a bit each. The same for all `from` of a program: whatever may be wanted at any place
   *  a thread can stop at or go on from. */
  u64 kept[4];
  /** `textures` are done within it. (If not, threads stop there, too.) */
  bool samples;
  /** What the code needs that `can` may lack is its own to look at; what it can't do at all is said here, for the log. */
  char why[160];
};
/**
 * false: it can't be, and `why` says so ("bfn isn't translated"): the CPU does that shader then, and it isn't asked again. Whatever only some
 * threads come to is better a stop there than this. The runtime calls it on a thread of its own, one at a time: it reads nothing but what
 * it's given, and says nothing. The code isn't to be trusted.
 */
bool gpu_code(const struct gpu_ask *a, struct gpu_made *m);
/**
 * Which registers are still wanted of a thread that's at `ip`, where it stopped, all of its lanes: a bit each, all of them among `kept`. false:
 * that's no such place, or something else is wanted there but flags. Of threads there no more than these come back.
 */
bool gpu_code_wants(const struct gpu_ask *a, u32 ip, u64 regs[4]);
/** Whether a message to the sampler, with this descriptor and for so many lanes from `first` on, can be done within a program with that cr0, of a
 *  surface and by a sampler such as `t` says. (Its `ip` and `place` don't matter.) */
bool gpu_code_samples(const struct gpu_can *can, const struct gpu_texture *t, u32 descriptor, u32 first, u32 lanes, u32 cr0);
/** What the runtime calls: gpu_code(), or what a test has instead. */
extern bool (*gpu_translate)(const struct gpu_ask *a, struct gpu_made *m);

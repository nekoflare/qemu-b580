// Threads of a shader on the host's GPU, for the renderer: gpu.c (programs)
// and gpu_batch.c (many threads at once). By worker 0 alone, while the main
// loop waits, but for what says else.
#pragma once
#include "gpu.h"
#include "gpu_device.h"
#include "gpu_sampler.h"
#include "gpu_surface.h"
#include "gpu_table.h"
#include "render.h"

// -------------------------------------------------------------------- gpu.c

struct gpu {
  struct card *c;
  struct gpu_device *d;
  struct gpu_table *table;
  struct gpu_surfaces *surfaces;
  struct gpu_samplers *samplers;
  /** For tests: nothing's left to the CPU because that may be faster, and programs are waited for, unless it's `hasty` (in a guest, whose driver
   *  doesn't wait so long). */
  bool always, hasty;
  /** $GPU_SAYS is "draws": what each draw that it had a part in took. */
  bool tells;
  struct gpu_programs *programs;
  /** gpu_batch.c's, for each of two batches: what threads begin with; what they leave; and that of it which the CPU wants, where it has it. */
  struct gpu_room {
    struct gpu_buffer near, middle, far, scratch;
    /** Scratch memory of those that stopped somewhere in the middle, one after the other, and whose is where. */
    struct gpu_buffer stopped;
    u32 *whose, whose_n;
  } rooms[2];
  struct gpu_pipeline *pack;
  /** What it did: dispatches, threads that came to their end, that the CPU finished, or began anew; and the time it took, in ns. */
  u64 dispatches, ended, stopped, lost, ns;
  /** Of pixels: what the CPU's workers took to gather threads, all of the GPU's part as worker 0 saw it, and to finish them. */
  u64 gathering, shading, finishing;
};
/** The card's. It's opened by gpu_start(), or else when it's first asked for, which is waited for. NULL: nobody wants one (--gpu), there's none (yet), or
 *  it's lost: that's said once. */
struct gpu *gpu_of(struct card *c);
void gpu_free(struct gpu *g);
/** For whoever finds that it was lost. */
void gpu_is_lost(struct gpu *g);

/** A message to the sampler, for all threads that are at it; and the program's module that goes on behind it, which may lead to the next. */
struct gpu_link {
  struct gpu_sampling sampling;
  struct gpu_pipeline *sampler;
  /** NULL: from there on it's the CPU's. */
  struct gpu_pipeline *goes_on;
  /** The slot of its surface, if that's by the binding table, and whether any thread ever asked for it: then it's made ready beforehand. */
  u32 slot;
  bool wanted;
};
/** A place where the CPU goes on with most threads, and which of the registers that are kept are still wanted there. */
struct gpu_final {
  u32 ip, many;
  u8 places[32], grfs[32];
};
/** A program as the GPU has it. */
struct gpu_program {
  struct gpu_program *more;
  /** Being made; there; or it can't be. Written by whoever makes it. */
  _Atomic enum { GPU_BEING_MADE, GPU_READY, GPU_NEVER } state;
  struct gpu_ask ask;
  u8 *code;
  struct gpu_pipeline *pipeline;
  /** What came of the translator, but for the words. */
  struct gpu_made made;
  u32 kept;
  /** The messages of its `ask.textures`, one for each. */
  const struct gpu_message **asked;
  /** Its messages to the sampler, by where they are in it, and those that are done there. */
  struct gpu_message *messages;
  struct gpu_link *links;
  u32 messages_n, links_n;
  /** How often one after the other all links are gone through in a submission, as there are loops; and batches since that was last less. */
  u32 turns, turned;
  /** Where threads are likely to come back; and the most registers that any of these places wants. */
  struct gpu_final finals[2];
  u32 packed;
  struct gpu_target targets[2];
  /** It changes memory by atomics, which the CPU's and the GPU's don't agree on: only one of the two may be at it at a time. */
  bool atomics;
  /** Backward jumps a thread may do before it has to stop. */
  u32 budget;
  /** Threads of its last dispatch. */
  u32 last;
  /** How long a thread takes, in ns: of the GPU's time alone. 0: not known. */
  float gpu;
  /** And all in all, against one worker of the CPU's, by which it's found out who's faster. */
  float whole;
  _Atomic float cpu;
  /** How many draws (or parts of dispatches) in a row took longer than by the CPU; what was lost against it, in ns of one worker's; and how long the
   *  CPU has still to spend on it, then, before it's tried again. */
  u32 slower;
  double lost, lent;
  /**
   * Scratch memory, of which each thread has a part by its number: a thread of a batch has none of the guest's, which has only as many parts as
   * the card runs threads at a time, but one in memory of the runtime's (struct gpu_room). `scratch` is how large they are (0: it has none),
   * and that's the guest's address of the first; threads' numbers begin at `numbers`, so high that no memory of the guest's is where they
   * lead: that's where the table has the runtime's. (Both as the shader's state has it that asked for the program last.)
   */
  u32 scratch, numbers;
  u64 scratch_at;
  /** Some of its threads are to be looked at closely, so they're the CPU's (--shaders some). Threads it had so far. */
  bool watches;
  u64 begun;
};
/** The program that a shader is, if it's translated: what a.code and a.can are is filled in here. NULL: it's not there (yet, or ever). */
struct gpu_program *gpu_program_of(struct gpu *g, struct worker *w, const struct shader *s, struct gpu_ask *a);
/** What a batch costs whatever's in it, in ns: a round trip, and filling in. */
/** Bytes of scratch memory that a batch may have at the most. */
enum { GPU_SCRATCH_MOST = 128 << 20 };
enum { GPU_TRIP = 150000 };
/** Whether it's worth it to have so many threads done there, beside so many of the CPU's: by how long both took so far. (Of pixels it's not
 *  threads that are counted here, but how large what's drawn is, as the CPU's costs are kept so.) */
bool gpu_program_worth(struct gpu *g, struct gpu_program *p, u64 threads, u32 workers);
/** So many were done there, and took so long, all in all; whether to go on so. */
bool gpu_program_was(struct gpu *g, struct gpu_program *p, u64 threads, u64 ns);

// -------------------------------------------------------------- gpu_batch.c

/** Where a thread is that stopped: gpu_left's first words; which lanes are at `ip`, which have left a loop, and which are elsewhere (0, mostly); flags. */
struct gpu_brief {
  u32 ip, why;
  u64 address;
  u32 more, here, left, elsewhere, flags[4];
};
_Static_assert(sizeof(struct gpu_brief) == 48, "pack.comp counts on it");
/**
 * Threads of one program that begin together. gpu_batch_new() says where to write what each begins with, which is only written, in order
 * (it's the GPU's memory); gpu_batch_begin() and gpu_batch_end() have them done, and say how each ended.
 */
struct gpu_batch {
  struct gpu_program *program;
  const struct shader *shader;
  /** How many: whole groups, if they're in groups. */
  u32 threads;
  /** 0 or 1: there may be two at a time, one that the GPU works on and one that's being filled in, or finished. */
  u32 which;
  /** The rest is gpu_batch.c's to fill in. */
  struct gpu_start *starts;
  u8 *given[GPU_GIVEN];
  const u32 *hows;
  const struct gpu_brief *briefs;
  /** Registers of those at one of the program's `finals`: in that place's order, `packed` for each thread. */
  const u8 *wanted;
  /** All that others left, if there are any. */
  const struct gpu_left *lefts;
  const u8 *registers, *slm;
  struct gpu_push push;
  struct gpu_room *room;
  /** Its submission; 0: there's none. */
  u64 number;
};
/** The pipeline that all batches have in the end. */
struct gpu_pipeline *gpu_pack_new(struct gpu_device *d);
/** How many threads fit into a batch at most. */
u32 gpu_batch_most(const struct gpu *g, const struct gpu_program *p);
bool gpu_batch_new(struct gpu *g, struct gpu_batch *b);
/** The GPU's to do now: what it begins with isn't to be touched until gpu_batch_end(), which has to come. Only one at a time. */
void gpu_batch_begin(struct gpu *g, struct gpu_batch *b, struct worker *w);
/** Waits for it. false: the GPU's lost, or can't do it now. All that isn't GPU_ENDED or stopped is to be done from its start then, as always. */
bool gpu_batch_end(struct gpu *g, struct gpu_batch *b, struct worker *w);
/** The number that the n-th thread begins with. */
static inline u32 gpu_batch_number(const struct gpu_batch *b, u32 n) { return b->program->numbers + n; }
/** Makes a thread, which thread_begin() has made one of the shader's, what the GPU left of the n-th: for GPU_STOPPED and GPU_WAITS. Any worker may
 *  do so. Its lanes are to be set. */
void gpu_batch_thread(const struct gpu_batch *b, u32 n, struct worker *w, struct thread *t);

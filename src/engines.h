// What the engines' files share, and nobody else needs:
//
//   engines.c        contexts come and go, rings and batches are read
//   engines_image.c  a context as it lies in memory
//   engines_regs.c   registers, as commands reach them
//   engines_ports.c  contexts given by a driver itself, without GuC
//   engines_mi.c     the MI commands, and PIPE_CONTROL's writes
//   engines_names.c  what commands are called, and how long they are
//   copy.c           the copy engines' commands
//   copy_fast.c      how they copy and fill much of it
#pragma once
#include "parts.h"

/** Batches a ring starts, those start, and these. */
enum { NESTED = 3 };
/** The longest command there is: 3DSTATE_... and MI_STORE_DATA_IMM have 10 bits at most, media's 12. */
enum { WORDS = 4100 };
/** Commands that are remembered, to be told before the one that went wrong. */
enum { REMEMBERED = 8 };

/** An address, and whose: the GGTT's, or the context's own space's. */
struct place {
  u64 at;
  bool ggtt;
};
/** Memory that's being read: good until a turn of the engine's ends, or something is written to the tables. */
struct view {
  bool good, ggtt;
  u64 from, size;
  const u8 *bytes;
};
struct done {
  u64 at;
  u32 first;
  u32 times;
};
/** Why an engine doesn't go on for now. */
enum pause { GOES_ON, LOOKS_AGAIN, TURNS_ROUND };

struct engine_state {
  enum engine id;
  const struct engine_info *info;
  /** The driver put it there itself, by the engine's ports, and GuC hears nothing of it; what's in the ports after it.
   */
  bool by_ports;
  u64 next[8];

  // The context that's on it. 0: none.
  u64 descriptor;
  /** GuC's that was here last, until its ring was empty: it's saved, and GuC may still ask for more of it, or have it taken off. 0: none. */
  u64 rests;
  u32 lrca;
  bool has_space;
  struct space space;
  /** Its clock when it was put here, and when that was, in ticks. */
  u64 clock, since;

  // What it reads: head and tail are in the ring, without the head's count of wraps.
  u32 ring, ring_size, head, tail, wraps;
  struct place batch[NESTED];
  int depth;
  /** The batch a context begins with (BB_PER_CTX_PTR, INDIRECT_CTX) is run. */
  bool restoring;

  /** Which of the host's queues has the context's state (host.c), as its image says; 0: none, it's here. */
  u32 hosted;
  /** It may be taken off at a point where that's possible; it's to be; it's at such a point. */
  bool arbitrates, leaves, point;
  /** Something it can't go on from was met: it stands until it's reset. */
  bool stuck;
  /** It stands at a page fault, and goes on once that's answered. */
  bool faulted;
  /** Asked to be ready for its reset (RING_RESET_CTL): it does nothing until that's taken back, or done. */
  bool halted;
  /** MI_SET_PREDICATE has commands passed over. */
  bool passes;
  /** What's written to a batch ahead of where it's read may not be seen (MI_ARB_CHECK's bit 0 switches that off). */
  bool reads_ahead;
  u64 stale_from, stale_to;
  /** Why it doesn't go on, until when, and how long it has slept the last time; since when it waits, and has this
   * context, for what's told of a hang. */
  enum pause pause;
  u64 until, pause_ns, waits_since, here_since;
  /** Commands since the ring was last looked at that did nothing but MI. */
  u64 idle_commands;
  /** What a wait is for. */
  u64 wait_at;
  u32 wait_is, wait_for;

  /** How far a command is that takes several turns (a copy); 0: it's new. Any (a draw) is midway once it has said MORE. */
  u64 progress;
  bool midway;

  struct view reads_ring, reads_batch;
  struct done done[REMEMBERED];
  u32 remembered;
  /** The command that's carried out. */
  u64 command_at;
  u32 words[WORDS];

  /** Registers for tiled resources: every engine's context has them by the offsets of its class's first. */
  u32 trtt[6];
  /** What STATE_SYSTEM_MEM_FENCE_ADDRESS said. */
  u32 fence[2];
};
struct engines {
  struct engine_state all[ENGINES];
  /** The main loop is going to come round, and when. */
  bool woken;
  u64 wake_at;
};
static inline struct engine_state *state_of(struct card *c, enum engine e) { return &c->engines->all[e]; }
static inline bool is_copy(const struct engine_state *e) { return e->info->guc_class == 3; }
static inline bool is_render(const struct engine_state *e) { return e->info->guc_class == 0; }
static inline bool is_compute(const struct engine_state *e) { return e->info->guc_class == 4; }
static inline bool is_media(const struct engine_state *e) { return e->info->guc_class == 1 || e->info->guc_class == 2; }
/** Whether what's read now may do what only the kernel may: it's the ring, or a batch by the GGTT. */
static inline bool privileged(const struct engine_state *e) { return e->depth == 0 || e->batch[e->depth - 1].ggtt; }

// --------------------------------------------------------------- engines.c

/** The main loop comes round at once. */
void engines_wake(struct card *c);
/** Something the host's card had is over, perhaps: engines that wait for it look at their next turn. Whether there are any. */
bool engines_host_woke(struct card *c);
/** Wrong, in the words of the engine and the command it's at, and what came before that. */
void engine_say(struct card *c, struct engine_state *e, enum kind kind, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
/** An address that isn't there: it's said, the engine stands, GuC hears of it. Gives FAULTED. */
enum result engine_lost(struct card *c, struct engine_state *e, struct place to, bool write, const char *what);
/** A command it can't carry out, the same way. */
enum result engine_bad(struct card *c, struct engine_state *e, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
/** Of the context's memory or the GGTT; false: engine_lost() was called. */
bool engine_read(struct card *c, struct engine_state *e, struct place from, void *to, u32 n, const char *what);
bool engine_write(struct card *c, struct engine_state *e, struct place to, const void *from, u32 n, const char *what);
/** What was looked at in memory may lead elsewhere now. */
void engine_forget_views(struct engine_state *e);
/** It's to be looked at again in a while: gives MORE. */
enum result engine_wait(struct card *c, struct engine_state *e);
/** The context's own clock. */
u64 engine_clock(struct card *c, const struct engine_state *e);
/** The registers that say how far it is. */
void engine_show(struct card *c, struct engine_state *e);
/** Carries out `n` words at an address, or up to a batch's end (n 0), at once: what comes with a context. */
bool engine_run_now(struct card *c, struct engine_state *e, u32 ggtt, u32 n);

/** What GuC, or the driver by the ports, asks for: this context from now on. */
void engine_give(struct card *c, struct engine_state *e, u64 descriptor, bool by_ports);

// --------------------------------------------------------- engines_ports.c

void engine_ports_new(struct card *c);
/** The one that was there has gone, its image is saved: the next. */
void engine_ports_next(struct card *c, struct engine_state *e, u64 away, bool taken_off);

// --------------------------------------------------------- engines_image.c

/** The registers a context has are defined, those that nobody has yet. */
void image_new(struct card *c);
/** Loads the context the descriptor names; false: it can't be, and was said. */
bool image_load(struct card *c, struct engine_state *e);
void image_save(struct card *c, struct engine_state *e);
/** The tail as the image has it now. */
bool image_tail(struct card *c, struct engine_state *e);
/** Bytes a context takes, its status page apart. */
u32 image_bytes(const struct engine_state *e);

// ---------------------------------------------------------- engines_regs.c

/** By a command: what bits 17 to 19 of it say of the offset. */
u32 engine_offset(const struct engine_state *e, u32 at, bool of_engine);
u32 engine_get(struct card *c, struct engine_state *e, u32 at);
void engine_set(struct card *c, struct engine_state *e, u32 at, u32 v);
/** A register of its own, by its offset from the base, as peek() and poke(). */
static inline u32 own(struct card *c, const struct engine_state *e, u32 off) { return peek(c, e->info->base + off); }
static inline void own_set(struct card *c, const struct engine_state *e, u32 off, u32 v) {
  poke(c, e->info->base + off, v);
}

/** Commands that set the context's registers as they are now, those a program's batch may set; how many words. */
/** Whether a program's batch may write it. */
bool engine_programs(struct card *c, const struct engine_state *e, u32 at);
u32 engine_reg_commands(struct card *c, struct engine_state *e, u32 *to, u32 room);

// ---------------------------------------------------------------- record.c

/** With --record, after each command: a batch may have begun, or ended. */
void record_look(struct card *c, struct engine_state *e);
/** The context leaves the engine, in the middle of a batch perhaps. */
void record_leave(struct card *c, struct engine_state *e);

// ------------------------------------------------------------ engines_mi.c

enum result mi_command(struct card *c, struct engine_state *e, const u32 *w, u32 n);
enum result pipe_control(struct card *c, struct engine_state *e, const u32 *w, u32 n);

// --------------------------------------------------------- engines_names.c

/** "MI_NOOP", by its first word; for what has no name here "command 7a00". Good until the next call but three. */
const char *command_name(u32 first);
/** Its words, by the first of them; 0: that's no command. */
u32 command_length(u32 first);

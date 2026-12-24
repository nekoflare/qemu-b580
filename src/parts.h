// The seams between the card's large parts: who calls whom, and with what.
// Each part's own file begins with what it is after; nobody looks into
// another's struct.
//
//   gt.c       the GT: forcewake, steering, fuses, resets, caches, workarounds
//   irq.c      interrupts, from their reasons to the MSI
//   guc.c      GuC: its boot, messages, and which context runs where
//   engines.c  an engine: loads a context, reads its ring and batches
//   copy.c     the copy engines' commands
//   render.c   3D and compute: state, and what's drawn with it
//   eu.c       an execution unit's thread: the instructions
//   display.c  pipes, planes, pointers, ports, the monitor
//   window.c   what the monitor shows, in a window or a file
#pragma once
#include "b580.h"

// -------------------------------------------------------------------- irq.c

enum engine { RCS0, BCS0, BCS8, CCS0, CCS1, ENGINES };
struct engine_info {
  /** "rcs0" */
  const char *name;
  u32 base;
  /** As interrupts have them, and as GuC does (its logical instance). */
  u8 irq_class, irq_instance, irq_bit, guc_class, logical;
  enum domain domain;
};
extern const struct engine_info ENGINE[ENGINES];

/** Who can interrupt: an engine, GuC, or a pipe of the display's. */
enum source { FROM_ENGINE = 0, FROM_GUC = ENGINES, FROM_DISPLAY };
void irq_new(struct card *c);
void irq_reset(struct card *c);
/** It has these reasons (GT_RENDER_USER_INTERRUPT...); an MSI comes of it if the enables and masks let it. */
void irq_raise(struct card *c, enum source from, u32 reasons);
/** The display's part: whether its interrupt registers have something, asked whenever they change. */
void irq_display(struct card *c, bool pending);

// --------------------------------------------------------------------- gt.c

void gt_new(struct card *c);
/** The TLBs forget: the GGTT's; an address space's (asid; ONES: all of them) from va on. */
void tlb_forget_ggtt(struct card *c);
void tlb_forget(struct card *c, u32 asid, u64 va, u64 size);

// -------------------------------------------------------------------- guc.c

void guc_new(struct card *c);
void guc_reset(struct card *c, bool with_gt);
/** From an engine: its context has nothing left in its ring. */
void guc_idle(struct card *c, enum engine e);
/** It has let go of its context, saved, as engine_take_off() asked. */
void guc_off(struct card *c, enum engine e);
/** It met an address that isn't there, or a command it can't carry out: the context is done for. */
void guc_fault(struct card *c, enum engine e, u64 va, bool write, const char *why);

// ---------------------------------------------------------------- engines.c

void engines_new(struct card *c);
void engines_reset(struct card *c);
/** Loads a context by its descriptor (LRC_DESC, whose bits 31:12 are its GGTT address), and goes on where it was. */
void engine_run(struct card *c, enum engine e, u64 descriptor);
/** The tail in its context's image may have moved. */
void engine_look(struct card *c, enum engine e);
/** Has it save its context and stop, as soon as it can: guc_off() comes then. */
void engine_take_off(struct card *c, enum engine e);
/** Now, whatever it does (a reset of the engine): nothing is saved. */
void engine_kill(struct card *c, enum engine e);
/** Descriptor of what runs there; 0: nothing. */
u64 engine_running(struct card *c, enum engine e);

/** What carries out a command is told: whose it is, and where addresses lead. */
struct job {
  enum engine engine;
  /** "rcs0", for what's said. */
  who_t who;
  struct space space;
  /** The batch the command is in is by the GGTT, and may do what only the kernel may. */
  bool privileged;
};
/** DONE; MORE: it isn't finished, and is to be asked again with the same words; or it can't be (guc_fault() has been called). */
enum result { DONE, MORE, FAULTED };

// ------------------------------------------------------------------- copy.c

/** A command of client 2 (the blitter's). */
enum result copy_command(struct card *c, const struct job *j, const u32 *words, u32 n);

// ----------------------------------------------------------------- render.c

void render_new(struct card *c);
void render_reset(struct card *c);
/** A command of client 3 (3D and compute), PIPE_CONTROL aside, whose cache bits only are told here. A draw is worked on for some ms at a time. */
enum result render_command(struct card *c, const struct job *j, const u32 *words, u32 n);
void render_flush(struct card *c, const struct job *j, u32 flags0, u32 flags1);
/** A context's own state, which is saved with it: so many bytes of its image, in whatever form render.c likes. */
extern const u32 RENDER_STATE_BYTES;
void render_save(struct card *c, enum engine e, void *to);
void render_load(struct card *c, enum engine e, const void *from);

// --------------------------------------------------------------------- eu.c

/** Registers of 512 bits, as Xe2 has them. */
enum { GRF_BYTES = 64, GRFS = 256 };
struct thread {
  u8 grf[GRFS][GRF_BYTES];
  /** Which registers were ever written: reading another is said. */
  u8 written[GRFS];
  /** Where its instructions are, by the GPU's addresses, and the address space. */
  const struct job *job;
  u64 instructions;
  u32 ip;
  /** Lanes that run. */
  u32 dispatched;
  /** For the units a thread's messages go to. */
  void *of;
  /** false: it can't go on (a fault, said already). */
  bool (*urb)(struct card *c, struct thread *t, const u32 *message);
  bool (*pixel)(struct card *c, struct thread *t, const u32 *message);
  bool (*sampler)(struct card *c, struct thread *t, const u32 *message);
};
/** What a send says: what those three are given, as u32s. */
struct message {
  u32 sfid, descriptor, extended, lanes;
  bool ends;
  u8 *to;
  const u8 *from[2];
  u32 to_grfs, from_grfs[2];
};
void eu_new(struct card *c);
/** Runs it until its end; false: it can't (said, with the instruction), or it doesn't end within `most` instructions. */
bool eu_run(struct card *c, struct thread *t, u64 most);

// ------------------------------------------------------ display.c, window.c

void display_new(struct card *c);
void display_reset(struct card *c);
/** The picture a monitor shows now: XRGB, width by height, good until the next call. NULL: it's dark. */
const u32 *display_picture(struct card *c, u32 *width, u32 *height);
/** Why the picture is what it is, in a line: "1920x1080 at 100 Hz on HDMI", "dark: the port's PLL isn't locked". */
const char *display_status(struct card *c);
/** What keeps a page of the GGTT in use (a plane's name), or NULL. */
const char *display_uses(struct card *c, u32 page);
bool window_open(struct card *c);
/** Shows what's new, and takes the window's events: false once it was closed. */
bool window_turn(struct card *c);
bool picture_write(struct card *c, const char *path);

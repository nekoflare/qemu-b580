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
//   input.c    what's typed and clicked there, for the guest
#pragma once
#include "b580.h"

// -------------------------------------------------------------------- irq.c

/** The last four are the media GT's. */
enum engine { RCS0, BCS0, BCS8, CCS0, CCS1, VCS0, VCS2, VECS0, VECS1, ENGINES };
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
enum source { FROM_ENGINE = 0, FROM_GUC = ENGINES, FROM_MEDIA_GUC, FROM_GSC, FROM_DISPLAY };
void irq_new(struct card *c);
void irq_reset(struct card *c);
/** It has these reasons (GT_RENDER_USER_INTERRUPT...); an MSI comes of it if the enables and masks let it. */
void irq_raise(struct card *c, enum source from, u32 reasons);
/** Where a source is among GT_INTR_DW's bits, what its identity says, and which half of which register lets it out. */
struct irq_place {
  u8 bank, bit, irq_class, instance;
  u32 enable;
  bool upper;
};
struct irq_place irq_place(enum source from);
/** Registers as GuC's own code has them: without what a driver has to see to (forcewake), but they do what they do. */
u32 reg_of_guc_read(struct card *c, struct reg *r);
void reg_of_guc_write(struct card *c, struct reg *r, u32 v);
/** The display's part: whether its interrupt registers have something, asked whenever they change. */
void irq_display(struct card *c, bool pending);

// --------------------------------------------------------------------- gt.c

/** It defines the engines' registers too (RING_...: ENGINE[e].base + offset, gt_ring.c), which whoever runs them reads and sets by peek() and poke(). */
void gt_new(struct card *c);
void gt_reset(struct card *c);
/** For whoever has an engine run: whether all is set up for it that has to be; what isn't is said, at its first context since a reset. */
void gt_check_engine(struct card *c, enum engine e);
/** What RING_TIMESTAMP says: 19.2 MHz, 64 bits. */
u64 gt_ticks(struct card *c);
/** The TLBs forget: the GGTT's; an address space's (asid; ONES: all of them) from va on. */
void tlb_forget_ggtt(struct card *c);
void tlb_forget(struct card *c, u32 asid, u64 va, u64 size);

// -------------------------------------------------------------------- guc.c

void guc_new(struct card *c);
void guc_reset(struct card *c, bool with_gt);
/** As guc_reset(), by the media GT's GDRST (MEDIA_GT + 0x941c): its own GuC. */
void guc_reset_media(struct card *c, bool with_gt);
/** From an engine: its context has nothing left in its ring. */
void guc_idle(struct card *c, enum engine e);
/** It has let go of its context, saved, as engine_take_off() asked. */
void guc_off(struct card *c, enum engine e);
/** An engine whose ports GuC's own code loads has gone from a context to another (descriptors; 0: idle), `fresh` by what they were just
 *  loaded with; `detail`: why the one that left did. */
void guc_switched(struct card *c, enum engine e, u64 to, u64 away, bool fresh, u32 detail);
/** An engine's interrupt: GuC's own code (--ucode) gets it besides the host, if it asked for such. */
void guc_engine_interrupt(struct card *c, enum engine e, u32 reasons);
/** What an engine that GuC's own code (--ucode) runs read or wrote isn't mapped: a page fault, for which it waits then. */
void guc_page_fault(struct card *c, enum engine e, u32 asid, u64 va, bool write);
/** A context met a catastrophic error there (its descriptor): GuC's own code (--ucode) tells the host of it. */
void guc_context_error(struct card *c, enum engine e, u64 descriptor);
/** A TLB's invalidation by PVC_GUC_TLB_INV_DESC0 of that GT is done; whether that was GuC's own code's. */
bool guc_tlb_done(struct card *c, int gt);
/** By PVC_GUC_TLB_INV_DESC0 and 1 of that GT, GuC's own code answers one, with the host's words (struct xe_guc_pagefault_reply). */
void guc_page_fault_answered(struct card *c, int gt, u32 w0, u32 w1);
/** It met an address that isn't there, or a command it can't carry out: the context is done for. */
void guc_fault(struct card *c, enum engine e, u64 va, bool write, const char *why);

// ---------------------------------------------------------------- engines.c

void engines_new(struct card *c);
void engines_reset(struct card *c);
/** Only those of the main GT (0), or the media GT (1). */
void engines_reset_of(struct card *c, int gt);
/** Loads a context by its descriptor (LRC_DESC, whose bits 31:12 are its GGTT address), and goes on where it was. */
void engine_run(struct card *c, enum engine e, u64 descriptor);
/** The tail in its context's image may have moved. An engine whose ring is empty has saved its context before it called guc_idle(), and
 *  loads it again for this; engine_run() with another does as well then, and engine_take_off() is answered by guc_off(). */
void engine_look(struct card *c, enum engine e);
/** Has it save its context and stop, as soon as it can: guc_off() comes then. */
void engine_take_off(struct card *c, enum engine e);
/** Now, whatever it does (a reset of the engine): nothing is saved, and its registers (RING_...) are as at first: GuC sets those in its list again. */
void engine_kill(struct card *c, enum engine e);
/** Whoever carries out a command for an engine met an address that isn't there: GuC hears of it, and the command gives FAULTED then. */
void engine_fault(struct card *c, enum engine e, u64 va, bool write, const char *why);
/** Its page fault (guc_page_fault()) was answered: it goes on where it was, or, if there's no such page, has a CAT error. */
void engine_fault_over(struct card *c, enum engine e, bool failed);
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

// ----------------------------------------------------------------- record.c

void record_new(struct card *c);
/** Somebody comes to the page va is in, which is there now: while c->recording is on. may_write: its entry lets it be written. */
void record_page(struct card *c, const struct space *s, u64 va, const u8 *at, bool may_write, bool write);
/** Some of the machine's memory is about to go: what was noted of pages may be of it. */
void record_unmapped(struct card *c);

// ------------------------------------------------------------------- copy.c

/** A command of client 2 (the blitter's). */
enum result copy_command(struct card *c, const struct job *j, const u32 *words, u32 n);

// ----------------------------------------------------------------- render.c

void render_new(struct card *c);
void render_reset(struct card *c);
/** One that restores nothing comes: it hasn't said yet what still holds. */
void render_fresh(struct card *c, enum engine e);
/** The engine is stopped by force (engine_kill()): what it was drawing is given up. */
void render_stop(struct card *c, enum engine e);
/** A command of client 3 (3D and compute), PIPE_CONTROL aside, whose cache bits only are told here. A draw is worked on for some ms at a time. */
enum result render_command(struct card *c, const struct job *j, const u32 *words, u32 n);
void render_flush(struct card *c, const struct job *j, u32 flags0, u32 flags1);
/**
 * A context's own state, which is saved with it: so many bytes of its image (7040 at the most), in whatever form render.c likes. Of registers
 * the context has (engines_image.c lists them: the counts of the pipeline, 3DPRIM_..., SO_...) engines.c sees to. A context that says it
 * restores nothing (a first one) isn't loaded: the engine goes on with what the one before left, as the card does.
 */
extern const u32 RENDER_STATE_BYTES;
void render_save(struct card *c, enum engine e, void *to);
void render_load(struct card *c, enum engine e, const void *from);
/** Commands that say all of an engine's state as it is now, for record.c; how many words. */
u32 render_state_commands(struct card *c, enum engine e, u32 *to, u32 room);
/** What a command of the 3D pipeline's or of compute's says is kept, and nothing is done. */
void render_told(struct card *c, enum engine e, const u32 *words, u32 n);
/** Draws and dispatches so far. */
u64 render_draws(struct card *c, enum engine e);

// --------------------------------------------------------------------- eu.c

/** Registers of 512 bits, as Xe2 has them. */
enum { GRF_BYTES = 64, GRFS = 256, LANES = 32 };

/** What a send says to a unit that isn't memory. Registers are checked: all of from and to is there. */
struct message {
  /** The unit (SFID), and both descriptors as they are in the end, whether they're from the instruction or a0. */
  u32 sfid, descriptor, extended;
  /** The extended descriptor is all of a bindless surface's offset (ExBSO); the instruction's own bits of it are here then. */
  bool bindless;
  u32 extra;
  /** For how many lanes it's made (1 to 32), which of the thread's is the first of them, and which of them run: bit 0 is the first. */
  u32 width, first, lanes;
  /** It's the thread's last. */
  bool ends;
  /** The payload: two runs of registers, the second after the first; and where the answer goes, all of which counts as written then. */
  const u8 *from[2];
  u32 from_grfs[2];
  u8 *to;
  u32 to_grfs;
};
struct thread;
/** false: it can't be, and has been said; the thread is stuck then. */
typedef bool unit_fn(struct card *c, struct thread *t, const struct message *m);

/** Registers that aren't general ones, one after the other in arf: eu.h says where which is. */
enum { ARF_BYTES = 1408 };
/**
 * A thread: eu_begin() it, fill in the rest, put what it begins with into its registers by eu_give(), and eu_run() it. All it has is in
 * here, so that there may be many who wait for each other at a barrier. Registers nobody gave it have what was in them before.
 */
struct thread {
  u8 grf[GRFS][GRF_BYTES];
  u8 arf[ARF_BYTES];
  /** Which bytes were ever written, a bit each: reading others is said. */
  u64 written[GRFS + ARF_BYTES / 64];

  // Who it is. Whoever runs it fills these in, or leaves them 0.
  const struct job *job;
  /** "pixel shader", for what's said. */
  const char *kind;
  /** Instruction Base Address and the kernel's start pointer: where its instruction 0 is. */
  u64 instructions;
  /** Instruction Base Address alone: where calls by address (calla) count from. */
  u64 instruction_base;
  /** Registers it has: 128 or 256. 0: 128. */
  u32 grfs;
  /** Lanes that run from the start: the dispatch mask, or the vector mask where the state says so. */
  u32 lanes;
  /** sr0: where it runs and what it is (0: by its number), its priority, the dispatch mask (0: as lanes), the vector mask (0: as lanes). */
  u32 sr0[4];
  /** cr0.0 at the start: rounding (5:4), which denormals are kept (6: doubles, 7: floats, 10: halves), alternative floats (0). */
  u32 cr0;
  /** Its number among those that share a scratch surface: the one in r0.5. */
  u32 number;
  /** Surface State Base Address, Bindless Surface State Base Address, and where its binding table is (all of the address). */
  u64 surfaces, bindless, binding_table;
  /** General State Base Address: surface 255 is all of memory from there on ("stateless"). */
  u64 general;
  /** Shared local memory of its group, all threads of which are run by the same one of the host's. */
  u8 *slm;
  u32 slm_bytes;
  /** The URB, if its messages are to be carried out here: handles are places in it, in bytes. NULL: urb is asked. */
  u8 *urb_bytes;
  u32 urb_size;
  /** For the units its messages go to. A unit that's NULL isn't there, and what's sent to it is said. */
  void *of;
  unit_fn *urb;
  /** The render cache, and the pixel interpolator. */
  unit_fn *pixel;
  unit_fn *sampler;
  /** The gateway: a barrier (descriptor 2:0 is 4). Once all have come to it each one's `notified` is to be counted up. */
  unit_fn *gateway;
  /** Bindless dispatch (7) and ray tracing (8). */
  unit_fn *rays;
  /** Typed memory (13), atomics too: tiles and formats are render.c's. */
  unit_fn *typed;
  u32 notified;

  // How far it is.
  u32 ip;
  bool begun, ended;
  /** Instructions it has carried out. */
  u64 ran;
  /** If it's stuck as an address isn't there: which one, and whether it was written to. */
  bool faulted, writing;
  u64 fault;
  // The rest is eu.c's: where each lane goes on, those that left a loop whose end hasn't come yet, and whether it's looked at closely.
  u32 at[LANES], left;
  bool close;
  /** It's to be looked at closely (--shaders some), whichever of its shader's it is: whoever runs others elsewhere says that of one in so many. */
  bool watched;
  /** Where it began, or its cr0 changed last. */
  u32 root;
};
enum ran {
  /** Its last message was sent. */
  ENDED,
  /** It isn't through yet: it's to be run again. */
  RUNS,
  /** It waits at a barrier (sync.bar): to be run again once `notified` was counted up. */
  WAITS,
  /** It can't go on: that was said, with the instruction. */
  STUCK,
};
void eu_new(struct card *c);
/** It's at its start, and nobody wrote to its registers. What's filled in, before that or after, stays. */
void eu_begin(struct thread *t);
/** It was run elsewhere up to t->ip: what's filled in, registers and `at` too, is as it was left there; f0 to f3 and a0
 *  are told here. It isn't looked at closely. */
void eu_resume(struct thread *t, const u32 flags[4], const u32 address[8]);
/** One in so many of a shader's threads that are looked at closely; and how many at first are. */
enum { EU_WATCHED_EACH = 256, EU_WATCHED_FIRST = 64 };
/** Puts n bytes where register `grf` begins, `at` bytes on. */
void eu_give(struct thread *t, u32 grf, u32 at, const void *from, u32 n);
/**
 * Goes on with it, for at most so many instructions. Several of the host's threads may be in here at once (the pixels of a draw), each
 * with a thread of its own: whatever else is written to needs a lock. (say() has one.) eu_look() is only called by the main one.
 */
enum ran eu_run(struct card *c, struct thread *t, u64 most);
/** To be called before each draw and each dispatch: instructions in memory may be others than the last time. */
void eu_look(struct card *c);
/** For the thread of the host's that calls it: the card did something else since its last eu_run(), so that memory may be elsewhere. */
void eu_memory_forget(void);
/** A command invalidated the instruction cache. What was changed without that is said. */
void eu_invalidate(struct card *c);

// -------------------------------------------------------------------- gpu.c

/** Has the host's GPU be opened, in the background, if it's wanted. */
void gpu_start(struct card *c);
/** Memory may have changed for shaders to see it (a flush, a new batch, something that was waited for): the host's GPU has copies of some. */
void gpu_look(struct card *c);
/** Says what it did, if there's one. */
void gpu_summary(struct card *c);
/** The last of all: if there's one, the process ends here. */
void gpu_end(struct card *c);

// ------------------------------------------------------ display.c, window.c

void display_new(struct card *c);
void display_reset(struct card *c);
/** The picture a monitor shows now: XRGB, width by height, good until the next call. NULL: it's dark. */
const u32 *display_picture(struct card *c, u32 *width, u32 *height);
/** The same for who shows it all the time: changed: a byte for each row, 1 if it isn't as it was at the last call; NULL: nothing has changed. */
const u32 *display_look(struct card *c, u32 *width, u32 *height, const u8 **changed, bool *later);
/** When the first picture after `from` begins, both by now_ns(): planes have changed by then. `from` itself, if it's dark. */
u64 display_next(struct card *c, u64 from);
/** Why the picture is what it is, in a line: "1920x1080 at 100 Hz on HDMI", "dark: the port's PLL isn't locked". */
const char *display_status(struct card *c);
/** The monitor's cable is put in, or pulled; whether it's in. */
void display_plug(struct card *c, bool in);
bool display_plugged(struct card *c);
/** The guest has the display draw a pointer of its own there. (One that it draws itself isn't known here.) */
bool display_pointer(struct card *c);
/** What keeps a page of the GGTT in use (a plane's name), or NULL. */
const char *display_uses(struct card *c, u32 page);
bool window_open(struct card *c);
/** Shows what's new, and takes the window's events: false once it was closed. */
bool window_turn(struct card *c);
/** Nothing is new, and it was asked for events just now: that takes longer than an access of the guest's, at each of which the main loop comes round. */
bool window_waits(struct card *c);
bool picture_write(struct card *c, const char *path);

// ----------------------------------------------------------------- input.c

enum button { BUTTON_LEFT, BUTTON_MIDDLE, BUTTON_RIGHT, BUTTON_SIDE, BUTTON_EXTRA, WHEEL_UP, WHEEL_DOWN, WHEEL_LEFT, WHEEL_RIGHT, BUTTON_KINDS };
/** The pointer's places go from 0 to this, over all of the picture. */
enum { INPUT_MOST = 0x7fff };
/** What's typed and clicked goes to the guest by QEMU's QMP socket, whoever is there and whenever; false: that's too long a path. */
bool input_open(struct card *c, const char *path);
/** All of these do nothing without that. A key is numbered as USB numbers it. */
void input_key(struct card *c, u32 usage, bool down);
void input_button(struct card *c, enum button b, bool down);
/** One tick. */
void input_wheel(struct card *c, enum button b);
void input_move(struct card *c, u32 x, u32 y);
/** Lets go of all that's down. */
void input_release(struct card *c);
/** Presses the machine's power button, after what was typed before. false: it was pressed already, or there's no QEMU. */
bool input_power(struct card *c);
/** Sends and hears what there is, and waits for nothing. To be called some times a second at least, and after what happened. */
void input_turn(struct card *c);
/** Why nothing gets to the guest; NULL: it does, or nobody wants that. */
const char *input_status(struct card *c);

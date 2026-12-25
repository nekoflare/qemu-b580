// What GuC's files share (guc.c, guc_*.c). There are two of them on the
// card: the main GT's and the media GT's, alike but for their registers, their
// engines and HuC, which only the media GT has. Each is a `struct uc`.
//
//   guc.c        its registers, its boot ROM and the firmware's checks, resets
//   guc_start.c  its kernel's start: the parameters, the ADS, the hardware's table
//   guc_talk.c   messages: by registers, and by the two rings
//   guc_ask.c    what it's asked, but contexts
//   guc_run.c    contexts: registered, scheduled, taken off, reset
//   guc_slpc.c   SLPC, which sets the GT's clock
//   guc_log.c    its log and what it captures
//   guc_sha.c    SHA-256, for the firmware that's known, and SHA-384
//   guc_rsa.c    whether a signature is right, as the boot ROM checks HuC's for GuC
//   guc_irq.c    with --ucode: the interrupts it gets
//   guc_ucode.c  with --ucode: its own code, run by xtensa.c, instead of all but guc.c
//
// Linux's xe says how all of it is used (abi/guc_*.h, xe_guc*.c, xe_uc_fw.c,
// xe_wopcm.c, xe_huc.c); what a B580's GuC 70.72.1 really did is from
// card-facts (results.md, facts/xe, boots-1..3). How long it takes inside is
// a guess where nobody measured it.
#pragma once
#include "parts.h"

enum { GUCS = 2, MEDIA_GT = 0x380000 };
/** The boot ROM's keys are of 3072 bits (xe_guc.c guc_xfer_rsa: larger than UOS_RSA_SCRATCH's 256 bytes, so by the GGTT). */
enum { KEY_WORDS = 96, KEY_BYTES = KEY_WORDS * 4 };
/** Context IDs it has: GUC_ID_MAX (xe_guc_submit.c), 65535 of them. */
enum { CONTEXTS = 65535 };
/** Engines a GuC may have; those of this card are in `slot`. */
enum { CLASSES = 16, INSTANCES = 32 };
/** GuC's classes (xe_guc_fwif.h GUC_*_CLASS). */
enum { RENDER_CLASS = 0, VIDEO_CLASS = 1, VIDEOENHANCE_CLASS = 2, COPY_CLASS = 3, COMPUTE_CLASS = 4 };

/** HXG's types (abi/guc_messages_abi.h). */
enum { REQUEST = 0, EVENT = 1, FAST_REQUEST = 2, BUSY = 3, RETRY = 5, FAILURE = 6, SUCCESS = 7 };
/** What a failure says (abi/guc_errors_abi.h). */
enum {
  E_PROTOCOL = 0x04, E_INVALID_STATE = 0x0a, E_VERSION = 0x0b, E_UNSUPPORTED = 0x20, E_UNKNOWN_ACTION = 0x30,
  E_PARAMETER = 0x60, E_CONTEXT_INDEX = 0x61, E_CONTEXT_REGISTRATION = 0x62, E_ENGINE = 0x64, E_GGTT = 0x80,
  E_NOT_REGISTERED = 0x100, E_REGISTERED = 0x101, E_SIZE = 0x102, E_MALFORMED_KLV = 0x103, E_INVALID_CONTEXT = 0x104,
  E_UNKNOWN_KEY = 0x105,
};

/** What its boot ROM and its kernel say in GUC_STATUS (xe_guc.c, abi/guc_errors_abi.h). */
enum {
  ROM_NO_KEY = 0x13, ROM_PROD_KEY = 0x1a, ROM_RSA_FAILED = 0x50, ROM_WOPCM_FAILED = 0x74, ROM_LOADLOC_FAILED = 0x75,
  ROM_JUMP_PASSED = 0x76,
};
enum {
  KERNEL_START = 0x01, KERNEL_DEVID_MISMATCH = 0x02, KERNEL_HWCONFIG_START = 0x05, KERNEL_HWCONFIG_DONE = 0x06,
  KERNEL_HWCONFIG_ERROR = 0x07, KERNEL_INIT_DATA_INVALID = 0x71, KERNEL_MMIO_INVALID = 0x74, KERNEL_WA_KLV = 0x75,
  KERNEL_FEATURE_FLAG = 0x76, KERNEL_READY = 0xf0,
};

/** A context as it's registered (REGISTER_CONTEXT, _MULTI_LRC). */
struct ctx {
  u32 id;
  /** All that are registered, in a list (there may be 65535 of them, and few are). */
  struct ctx *prev, *next;
  u8 class;
  /** Logical instances it may run on; a parallel one's first LRC is on the lowest. */
  u32 mask;
  /** LRCs: 1, or a parallel one's. */
  u32 width;
  u64 lrc[8];
  /** A parallel one's work queue, by the GGTT: its descriptor and its items. */
  u32 wq_desc, wq_base, wq_size;
  u32 wq_head;
  bool kernel;
  /** Its policies (0x100B): µs, µs, 0 (KMD high) to 3 (normal). */
  u32 quantum, preemption, priority;
  bool told_policies;
  /** Scheduling is on (MODE_SET 1); a MODE_SET is under way, which MODE_DONE will end. */
  bool on, changing;
  /** It's been given work (SCHED_CONTEXT, a work item) that it may not have done. */
  bool ready;
  /** Reset or faulted: it never runs again. */
  bool banned;
  /** The engines it's on, by slot; its LRCs' are those after the first. -1: none. */
  int slot;
  /** Since when it's been ready, and since when it's run. */
  u64 waited, since;
  /** What happens once it's off its engines: MODE_DONE 0; DEREGISTER_DONE. */
  bool done_when_off, dereg_when_off;
};

/** An engine as a GuC has it. */
struct slot {
  enum engine e;
  u8 class, instance, logical;
  /** The ADS said it's there. */
  bool there;
  /** Who's on it; whether it's been asked to let go, and since when. */
  struct ctx *on;
  bool leaving;
  u64 leaving_since;
  /** Since when it's busy, by GuC's clock (engine activity's ticks); 0: it isn't. */
  u32 since;
  /** A page fault it waits at, told to the host (6002) and not yet answered (6003): where, its ASID, since when. */
  bool faulted;
  u64 fault_va, fault_since;
  u32 fault_asid;
  bool fault_write;
  /** What GuC keeps of it (the ADS's list), and their values as they were when it started. */
  u32 kept, kept_at[64], kept_value[64];
  u8 kept_flags[64];
};

/** A message that's to go to the host, when it's due. */
struct out {
  u64 due;
  u16 fence;
  u8 n;
  u32 w[16];
};
enum { OUTS = 512 };

struct uc {
  struct card *c;
  /** 0: the main GT's; 1: the media GT's. Where its registers are, below 0x40000; and its host interrupt's and VF_SW_FLAG's. */
  int gt;
  u32 base, host_interrupt, sw_flag;
  /** "GuC", "the media GuC" */
  const char *who;
  enum source source;

  // The boot ROM.
  /** It counts what's loaded: a load or a reset makes what's still to come of another of no account. */
  u32 generation;
  bool in_reset, dma_busy, running;
  u32 status;
  /** WOPCM's split, once it's locked: GuC's offset and size, and HuC's agent. */
  u32 wopcm_offset, wopcm_size;
  /** The header of what was loaded (its 32 words), and where in GGTT it came from. */
  u32 header[32];
  u32 loaded_from, loaded_bytes;
  /** HuC: moved by its DMA, and authenticated. */
  bool huc_moved, huc_good;
  u32 huc_header[32], huc_from, huc_bytes;
  u8 huc_hash[32];

  // Its kernel's start.
  u32 params[14];
  u32 features, workarounds;
  u32 ads;
  u32 log_at, log_bytes, log_flags;
  /** The ADS's capture lists, the PF's: global, by class, by instance (of guc_capture_list_class_type). */
  u32 capture_global, capture_class[6], capture_instance[6];
  struct slot slots[8];
  int slots_there;
  u32 golden[CLASSES], golden_size[CLASSES];
  u32 policies_flags;
  /** Workarounds' keys it was given (0x9xxx), and features' (0x5xxx). */
  u32 wa_keys[32];
  int wa_count;
  bool multi_queue_off;

  // Messages.
  /** Self-configuration's KLVs: 0x900 to 0x907, and which of them were told. */
  u64 config[8];
  u32 configured;
  bool ct_on;
  struct ring {
    u32 at, desc, words;
    u32 head, tail;
  } h2g, g2h;
  bool ct_broken;
  /** The answer by registers is due; the request. */
  u32 mmio[4];
  struct out out[OUTS];
  u32 outs;
  /** Opt-ins (0x550E) as keys' bits: 0x4001 bit 1, 0x4003 bit 3, 0x4004 bit 4. */
  u32 opt_in;
  /** Render and compute's yield (0x509 key 0x1001): ms and %. */
  u32 yield_ms, yield_ratio;
  /** Engine activity's buffers (0x550C, 0x550D), by the GGTT; 0: none. */
  u32 activity_meta, activity_at, function_activity_at, function_activity_n;
  /** 0x506's global flags (bit 0: no engine resets). */
  u32 global_flags;
  /** How long a page fault waits for the host's answer (the ADS's guc_um_init_params), µs; ONES: for ever. */
  u32 fault_patience;

  // Contexts.
  struct ctx **ctx;
  struct ctx *registered;
  u32 contexts;
  /** When it looks again whose turn it is (a time slice's end); 0: it doesn't. */
  u64 recheck_due;

  // SLPC.
  struct slpc {
    bool started;
    u32 at;
    /** In units of 50/3 MHz: what it may use, and what's efficient. */
    u32 most, least, efficient;
    bool ignore_efficient;
    u32 params[32];
    u32 set;
  } slpc;
  /** GuC's own RC6 (0x3004): 0 the host's, 1 GuC's. */
  u32 gucrc;
  /** With --ucode; else NULL. */
  struct ucode *ucode;
  /** What's loaded is run by it. */
  bool own;
};

struct guc {
  struct uc uc[GUCS];
};

/** Its registers: what's at base + at, for those of the GT. */
u32 uc_get(struct uc *u, u32 at);
void uc_set(struct uc *u, u32 at, u32 v);
struct uc *uc_of(struct card *c, int gt);
/** How long something that takes ns at 400 MHz takes at the GT's clock now. */
u64 uc_scaled(struct uc *u, u64 ns);
/** Has f called later, unless it's reset or loaded again by then. */
void uc_later(struct uc *u, u64 ns, void (*f)(struct uc *u, u32 arg), u32 arg);
/** Its status (GUC_STATUS): the boot ROM's, its kernel's, and the rest. */
void uc_status(struct uc *u, u32 rom, u32 kernel, u32 more);
/** It stops where it is, as after an exception: nothing more is answered. */
void uc_dies(struct uc *u, const char *why);
/** "GuC" or "the media GuC", capitalised for the beginning of a line. */
const char *uc_name(struct uc *u);
/** AUTHENTICATE_HUC: HUC_KERNEL_LOAD_INFO says whether it's signed. 0, or what's answered. */
u32 huc_authenticate(struct uc *u, u32 rsa);

// guc_start.c
/** The kernel's start: 0 if all is well, else the status it ends with. */
u32 start_kernel(struct uc *u);
void hwconfig_table(struct uc *u, u32 *to, u32 *n);

// guc_talk.c
void talk_reset(struct uc *u);
/** The host has rung (GUC_HOST_INTERRUPT). */
void talk_look(struct uc *u);
/** An answer to an H2G with that fence, or an event (fence 0), into the ring to the host after ns. */
void talk_send(struct uc *u, u64 ns, u16 fence, const u32 *w, u32 n);
void talk_event(struct uc *u, u64 ns, u32 action, const u32 *data, u32 n);
/** By registers: an answer to what's in VF_SW_FLAG. */
void talk_mmio_answer(struct uc *u, u32 type, u32 data0);
/** CONTROL_CTB: its rings on or off. 0, or the error it's refused with. */
u32 talk_enable(struct uc *u, bool on);

// guc_ask.c
/** A request by registers: answers by talk_mmio_answer. */
void ask_mmio(struct uc *u, const u32 *w, u32 n);
/** A message from the ring: its fence, its words (the HXG's). */
struct asked {
  struct uc *u;
  u16 fence;
  u32 type, action;
  const u32 *w;
  u32 n;
};
void ask(struct uc *u, u16 fence, const u32 *w, u32 n);
/** Answers to what's asked: success with data0; failure, with what's said of it. */
void asked_ok(const struct asked *a, u32 data0);
void asked_no(const struct asked *a, u32 error, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
/** It isn't answered: as GuC does when it doesn't know a request it was given. */
bool asked_words(const struct asked *a, u32 least, u32 most);
const char *asked_words_hex(const struct asked *a);

// guc_run.c
void run_reset(struct uc *u);
bool run_message(const struct asked *a);
void run_schedule(struct uc *u);
/** TLB invalidation by context (type 2): the context's address space. */
bool run_context_space(struct uc *u, u32 id, struct space *s);
/** PAGE_FAULT_RES_DESC (6003): the host's answer to a page fault. */
void run_fault_answer(const struct asked *a);

// guc_slpc.c
void slpc_reset(struct uc *u);
void slpc_message(const struct asked *a);
/** Engines started or stopped: its clock follows. */
void slpc_busy(struct uc *u, bool busy);

// guc_log.c
void log_start(struct uc *u);
void log_event(struct uc *u, const char *what);
/** What GuC captures of an engine it resets for hanging, before it says so (1008). */
void log_capture(struct uc *u, const struct slot *s, const struct ctx *x);

// guc_ucode.c
void ucode_new(struct uc *u);
/** What was moved to WOPCM: the header and the code, of a file that's known. */
void ucode_loaded(struct uc *u, const u8 *image, u32 n);
/** The boot ROM jumps to it. */
void ucode_start(struct uc *u);
void ucode_reset(struct uc *u);
/** The host has rung. */
void ucode_rung(struct uc *u);
/** Doorbells, which are in BAR 0 from 4 MiB on, 64 bytes each: whether there's one here. Whoever reads or writes it rings. */
bool ucode_doorbell(struct card *c, u32 at);

// guc_irq.c
/** Who interrupts it: an engine (enum engine), or the GT's power management, whose timer is GuC's. */
enum { GUC_FROM_GTPM = ENGINES, GUC_SOURCES };
struct guc_irq {
  /** Reasons it hasn't asked for yet. */
  u16 reasons[GUC_SOURCES];
  u32 set[2], identity[2], wanted[7];
};
void guc_irq_reset(struct guc_irq *q);
/** Whether that register is one of these (as an offset in its GT). */
bool guc_irq_has(u32 at);
u32 guc_irq_read(const struct guc_irq *q, u32 at);
/** (`set` may be others then: its lines are to follow.) */
void guc_irq_write(struct guc_irq *q, u32 at, u32 v);
void guc_irq_raise(struct guc_irq *q, u32 from, u32 reasons);

// guc_sha.c
void sha256(const void *data, u64 n, u8 out[32]);
void sha384(const void *data, u64 n, u8 out[48]);

// guc_rsa.c
/** What a signature is, opened with a public key; false (and zeroes): it can't be one of that key's. All little-endian. */
bool rsa_open(const u8 modulus[KEY_BYTES], u32 exponent, const u8 signature[KEY_BYTES], u8 opened[KEY_BYTES]);
/** Whether that's the signature of something with that SHA-384. */
bool pss_right(const u8 opened[KEY_BYTES], const u8 hash[48]);

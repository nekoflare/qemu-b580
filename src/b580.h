// An Intel Arc B580 for QEMU: what all parts of it share.
//
// The card is a process of its own, which QEMU's vfio-user-pci speaks to by a
// socket (vfu.c). Everything happens in one thread, in main.c's loop: a
// message of QEMU's, a timer that's due, a slice of an engine's work. So
// nothing here needs a lock, and nothing may block or compute for long: a
// guest's CPU stands still while its access to a register is answered.
//
// Its parts are files, each with a struct of its own behind a pointer in
// struct card, which only that file looks into:
//
//   vfu.c      the socket: regions, interrupts, the guest's memory
//   pci.c      configuration space
//   flash.c    the flash, as registers read it: the option ROM
//   regs.c     the table of registers, forcewake, steering
//   mem.c      video memory, the guest's memory
//   gt_tables.c  the GGTT, address spaces, their TLBs
//   say.c      what's said of a driver's mistakes
//   explain.c  more of what's said, with --explain
//   trace.c    what's written of each access, with --trace
//   timer.c    what happens later
//   card.c     all of it together
#pragma once
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int32_t i32;
typedef int64_t i64;

#define KIB 1024ull
#define MIB (1024 * KIB)
#define GIB (1024 * MIB)
#define PAGE 4096u
#define ONES 0xffffffffu
#define BIT(n) (1u << (n))
#define BIT64(n) (1ull << (n))
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
/** Bits high to low of v. */
#define FIELD(v, high, low) \
  ((u32)(((u64)(v) >> (low)) & ((2ull << ((high) - (low))) - 1)))

struct card;
struct reg;

// ------------------------------------------------------------------- say.c

enum kind {
  /** The real card does something else than the driver wants: it hangs, faults, or takes no notice. */
  WRONG,
  /** The real card, its flash, voltages or picture could suffer. Nobody should do that by mistake. */
  DANGER,
  /** Nothing is known of it here: the driver may well be right. */
  UNKNOWN,
  /** Only told with --verbose. */
  NOTE,
};
/** Said once for the same words, and counted. With --fatal=KIND the card then stops, as it is. */
void say(struct card *c, enum kind kind, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));
/** This thread looks at something that no driver has asked for yet: what there would be to say of it is only counted, from here to say_quiet(false). */
void say_quiet(bool on);
u32 say_unsaid(void);
/** What was said how often. If nothing was, that's said only if `always`. */
void say_summary(struct card *c, bool always);
/** With --explain, below a message, the first time: more of it (explain.c). fmt: the message's, as it's in the source. */
void explain(struct card *c, const char *fmt);
/** All of them, as docs/messages.md has them. */
void explain_all(void);
bool explains(const char *fmt);
/** The i-th entry's words, "" for a heading; NULL: there are no more. */
const char *explained(u32 i);
/** Everything will be said again: another guest is there. */
void say_forget(struct card *c);
/** Our own mistake: ends the process. */
_Noreturn void bug(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// ----------------------------------------------------------------- timer.c

#define US 1000ull
#define MS (1000 * US)
typedef void timer_fn(struct card *c, void *arg);
/** Nanoseconds since the card was switched on. */
u64 now_ns(struct card *c);
/** Has f called in ns, from the main loop. What's for the same time comes in the order it was asked for. A reset of the card doesn't forget them. */
void later(struct card *c, u64 ns, timer_fn *f, void *arg);
/** Forgets all that were asked for with f and arg. */
void never(struct card *c, timer_fn *f, void *arg);
/** Calls what's due; how long until the next, in ns: -1 if there's none. */
i64 timers_run(struct card *c);

// ------------------------------------------------------------------ regs.c

/** Forcewake's domains: a register of one that sleeps reads 0, and isn't written. From MEDIA on they're the media GT's. */
enum domain { ALWAYS, GT, RENDER, MEDIA, VDBOX0, VDBOX2, VEBOX0, VEBOX1, GSC, DOMAINS };
/** Which copies of a register there are, of which the steering chooses one. */
enum steering { UNSTEERED, BY_BANK, BY_NODE, BY_CORE, BY_ONE };

struct reg {
  u32 at;
  const char *name;
  u32 value;
  /** What it is after a reset of the GT. */
  u32 reset;
  /** The bits a write changes. 0: it's only read. */
  u32 bits;
  enum domain domain;
  enum steering steering;
  /** The upper 16 bits of a write say which of the lower 16 it changes. */
  bool masked;
  /** GDRST leaves it as it is. */
  bool keeps;
  /** Writing it is known to do harm: why. */
  const char *danger;
  /** What it reads as; NULL: its value. Reading may do something. */
  u32 (*read)(struct card *c, struct reg *r);
  /** It's written: `now` has only the bits that a write changes, the others as they were. Gives what it is then. NULL: now. */
  u32 (*write)(struct card *c, struct reg *r, u32 now, u32 old);
  /** For read and write. */
  void *arg;
  /** Of a steered one, each copy's value: [group * 16 + instance]. NULL until they differ. */
  u32 *copies;
};

/** Defines a register; its domain and steering are by its offset. What else it has is set in what's given back. */
struct reg *reg(struct card *c, u32 at, const char *name, u32 value, u32 bits);
/** NULL if there's none. */
struct reg *reg_find(struct card *c, u32 at);
/** What it holds, and to change that, for the card's own parts: nothing happens by it, and nobody has to be awake. */
u32 peek(struct card *c, u32 at);
void poke(struct card *c, u32 at, u32 v);
bool awake(struct card *c, enum domain d);
void regs_new(struct card *c);
/** What GDRST's bit 0 does to all of the GT's. */
void regs_reset_gt(struct card *c);
/** All registers as they were when the card was made. */
void regs_reset(struct card *c);
u32 mmio_read(struct card *c, u32 at);
void mmio_write(struct card *c, u32 at, u32 v);

// ------------------------------------------------------------------- mem.c

/** Whose access it is, for what's said: "bcs0", "GuC", "the display". */
typedef const char *who_t;

/** Video memory: 12 GiB, or what --vram says. All of BAR 2, which is larger, is in the same file, and QEMU maps that: the CPU's accesses never come here. */
extern u64 VRAM;
/** Its uppermost parts: compression's state (a byte for 512, which drivers know without asking), then the GGTT's table, then stolen memory. */
#define VRAM_CCS (VRAM_GSM - VRAM / 512)
#define VRAM_GSM (VRAM - 48 * MIB)
#define VRAM_DSM (VRAM - 40 * MIB)

void mem_new(struct card *c);
/** n bytes of video memory; NULL, and said, if they aren't all there. */
u8 *vram(struct card *c, u64 at, u64 n, who_t who);
/** n bytes of the guest's memory, physical (or what its IOMMU makes of them); NULL, and said, if QEMU has mapped nothing there, not all of it in one piece, or the card isn't a bus master. */
u8 *guest(struct card *c, u64 at, u64 n, bool write, who_t who);
/** QEMU's DMA_MAP and DMA_UNMAP. fd is taken over. */
int guest_map(struct card *c, u64 iova, u64 size, u64 offset, int fd, bool writable);
int guest_unmap(struct card *c, u64 iova, u64 size, bool all);
/** A file the guest's memory is in has become shorter: what's missing reads as 0 since. */
bool guest_gone(struct card *c);
/** For whoever gives the card's or the guest's memory on, as it's mapped here: the mapping that `at` is in, which can be read and written;
 *  NULL: none such. Those of the guest's are gone once guest_age() is another number. */
u8 *mem_mapping(struct card *c, const u8 *at, u64 *bytes);
u32 guest_age(struct card *c);
/** As guest(), but it's only a question: nothing's said, and NULL is an answer. */
u8 *guest_look(struct card *c, u64 at, u64 n, bool *writable);
/** The GGTT's table: where it is in video memory, or, if that's the host's card's, in memory that's quick to read. */
u8 *mem_table(struct card *c);
/** Out of video memory, or any other. The host's card's isn't cached, and memcpy would take several times as long. */
void mem_out(struct card *c, void *to, const u8 *from, u64 n);

/** The GGTT: 4 GiB of addresses, a u64 for each page, at BAR 0 + 8 MiB. */
u64 ggtt_entry_read(struct card *c, u32 page);
void ggtt_entry_write(struct card *c, u32 page, u64 entry);
/** An entry as it is, for the card's own parts: nothing's pushed by that, as a guest's read does. */
u64 ggtt_peek(struct card *c, u32 page);
/** The same as the card's own firmware does it, or a test: the entry is there at once, and nobody has an old one. */
void ggtt_set(struct card *c, u32 page, u64 entry);
/** By the GGTT; false, and said, if some page isn't there. Never more than 4 GiB. */
bool ggtt_read(struct card *c, u32 at, void *to, u64 n, who_t who);
bool ggtt_write(struct card *c, u32 at, const void *from, u64 n, who_t who);
/** The same for whoever looks on, not the card: what's there now, whatever the TLB has, and that a page isn't there is no mistake. */
bool ggtt_look(struct card *c, u32 at, void *to, u64 n);
/** The page at `at` begins there (not `at` itself): NULL as above. Good until something is written to the GGTT, or forgotten by its TLB. */
u8 *ggtt_page(struct card *c, u32 at, bool write, who_t who);
/** The same for the display, which has no TLB of the GT's, and sees what's in memory itself: what's still in the L2 is said. */
const u8 *ggtt_shown(struct card *c, u32 at, who_t who);
/** The same by an entry of a table of its own, one like the GGTT's. */
const u8 *entry_shown(struct card *c, u32 at, u64 entry, who_t who);

/** An address space of a context's: its root as the context has it (PDP0), in video memory or the guest's. */
struct space {
  u64 root;
  u32 asid;
};
/** By an address space's tables (48 or 57 bits). fault: where it wasn't there, if false. */
bool space_read(struct card *c, const struct space *s, u64 va, void *to, u64 n, who_t who, u64 *fault);
bool space_write(struct card *c, const struct space *s, u64 va, const void *from, u64 n, who_t who, u64 *fault);
enum { NULL_PAGE = 0x100 };
/**
 * What's at va, and how much from there on is in one piece; NULL if there's nothing. pat: its entry's index, and NULL_PAGE if it's one that
 * reads as 0 and loses what's written (whoever writes there must not read it). Several threads may call these.
 */
u8 *space_at(struct card *c, const struct space *s, u64 va, u64 *left, u32 *pat, bool write, who_t who);

/** What the tables have of 2 MiB, for whoever looks without using it: nothing's said, and no TLB has to do with it. */
struct region_look {
  /** The entries above, from the root's on, and what they are now: if they and those at `pages` stay, so does all this. */
  const u64 *above[4];
  u64 was[4];
  u32 above_n;
  /** The 512 entries of its pages; NULL: `large` is one for all of it. Neither: nothing's there. */
  const u64 *pages;
  u64 large;
};
void space_look(struct card *c, const struct space *s, u64 va, struct region_look *l);
/** Where va's page is by such an entry. NULL: nowhere, or there's something about it that's to be said when it's used. `plain`: its PAT entry
 *  doesn't say that it may be compressed, so that it's wrong to use it once it is. */
/** The value of the PAT's entry that one of a page table goes by. */
u32 gt_pat(struct card *c, u64 entry, int level);
u8 *entry_look(struct card *c, u64 entry, u64 va, bool large, bool *writable, bool *plain);

/** What engines wrote is out of the L2, where the display doesn't look: all of it, or only what's cached as transient (PAT's L3 policy 1). By a flush at the end of a batch, or GuC's of the TLBs with its cache bit. */
void l2_flushed(struct card *c, bool all);
/** Whether pages of video memory have what compression made of them. Writing by a PAT entry that says "compressed" makes them so, a whole page by another undoes it; a resolve is the renderer's to say. */
void vram_compressed(struct card *c, u64 at, u64 n, bool is);
bool vram_is_compressed(struct card *c, u64 at);
/** Whether anything of those whole pages is. */
bool vram_any_compressed(struct card *c, u64 at, u64 n);

// ------------------------------------------------------------------- pci.c

void pci_new(struct card *c);
void pci_reset(struct card *c);
void config_read(struct card *c, u32 at, void *to, u32 n);
void config_write(struct card *c, u32 at, const void *from, u32 n);
bool bus_master(struct card *c);
/** Whether BARs are there: not in D3hot, and hardly right after a function level reset, which is said. */
bool pci_decodes(struct card *c, const char *what);
/** Whether an MSI may go out now. One that's masked is kept until it isn't. */
bool msi_goes(struct card *c);

// ----------------------------------------------------------------- flash.c

void flash_new(struct card *c);

// ------------------------------------------------------------------- vfu.c

struct options {
  const char *socket;
  /** The file with the option ROM; NULL: none. */
  const char *rom;
  /** The one of our own, whose UEFI driver comes after --rom's images if they have none; NULL: it wasn't made. */
  const char *own_rom;
  bool verbose;
  /** Kinds after which the card stops: bits of enum kind. */
  u32 fatal;
  /** A window for the monitor. */
  bool window;
  /** QEMU's QMP socket, for what's typed and clicked in the window; NULL: that goes nowhere. */
  const char *input;
  /** Closing the window presses the machine's power button first. */
  bool power_button;
  /** What's plugged in: a monitor on HDMI, one on DisplayPort, or none. */
  enum { MONITOR_HDMI, MONITOR_DP, MONITOR_NONE } monitor;
  /** The most it shows is 1920x1080, not 2560x1440. */
  bool monitor_1080;
  /** Where a picture of the monitor is written at the end, and at SIGUSR1; NULL: nowhere. */
  const char *picture;
  /** Which of a shader's threads are looked at closely (registers nobody wrote, waits that lack): the first ones, all, or none. */
  enum { SHADERS_SOME, SHADERS_ALL, SHADERS_NONE } shaders;
  /** Every access is said, in words. */
  bool trace;
  /** The messages to GuC and its own, and what it writes to its log, are said. */
  bool guc_log;
  /** Where what GuC's own code reads and writes is written down; NULL: nowhere. */
  const char *guc_accesses;
  /** What's behind a message is said, too. */
  bool explain;
  /** Each write of an entry of the GGTT is looked at, instead of QEMU mapping the table. */
  bool watch_ggtt;
  /** GuC's own code is run, instead of what's done here in its place. */
  bool ucode, ucode_any;
  /** Shaders may run on the host's GPU: the first real one, or the one whose name has that in it. */
  bool gpu;
  const char *gpu_name;
  /** A folder: as long as it's there, batches are written into it (record.c). NULL: they aren't. */
  const char *record;
  /** A card of the host's, of this architecture, that carries batches out (host.c). NULL: they are here. */
  const char *native;
  /** How large BAR 2 is: 16 GiB, or a smaller power of two, as in computers whose firmware leaves it small. */
  u64 bar2;
};

int vfu_listen(struct card *c, const char *path);
/** Waits for QEMU's messages, at most `ns` (-1: until there's one), and answers those there are. */
void vfu_serve(struct card *c, i64 ns);
/** What's in --rom's file, and how much; NULL: there's none. */
const u8 *rom_bytes(struct card *c, u64 *n);
/** The card ends: answers what QEMU has asked, and leaves it so that it can go on. */
void vfu_end(struct card *c);
/** The card's one MSI. */
void msi_send(struct card *c);

// ----------------------------------------------------------------- trace.c

// What --trace writes; whoever calls looks at o.trace first (at o.guc_log for what's GuC's: --trace has that set, too).
void trace_register(struct card *c, bool write, u32 at, u32 v);
void trace_entry(struct card *c, bool write, u32 page, u64 entry);
void trace_config(struct card *c, bool write, u32 at, const u8 *bytes, u32 n);
/** A message to that GuC, or one of its own to the host: n words, the first one its header. */
void trace_message(struct card *c, who_t guc, bool to_guc, const u32 *words, u32 n);
/** What GuC's own code has written to its log: when, by its clock; what, a number of its own; two values. */
void trace_guc_log(struct card *c, who_t guc, u64 when, u32 what, const u32 values[2]);
/** Anything else that's worth a line: "bcs0 begins with context 3". */
void trace(struct card *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

// --------------------------------------------------------------- the parts

/** Each defines its registers, and what else it needs, when the card is made. */
void whole_new(struct card *c);
void whole_reset(struct card *c);

struct card {
  /** What it has drawn and calculated since it was switched on: said in the end (say_summary). */
  _Atomic u64 draws, threads, instructions;
  struct options o;
  struct vfu *vfu;
  struct pci *pci;
  struct regs *regs;
  struct memory *mem;
  struct tables *tables;
  struct timers *timers;
  struct said *said;
  /** Entries of the PAT of which it's been said that they aren't coherent, a bit each: gt_tables.c. */
  u32 incoherent;
  struct gt *gt;
  struct irq *irq;
  struct csc *csc;
  struct guc *guc;
  struct engines *engines;
  /** The host's card (host.c); NULL: batches are carried out here. */
  struct host *host;
  struct render *render;
  /** The host's GPU (gpu.c), once it was wanted; or it's known that there's none. */
  struct gpu *gpu;
  bool gpu_none;
  struct display *display;
  struct window *window;
  struct input *input;
  struct recorder *recorder;
  /** A batch is being recorded: every page that's come to is told. */
  bool recording;
  /** Work that goes on whenever there's nothing else: each gives whether it has more. */
  bool (*work[8])(struct card *c);
  int works;
  /** By --fatal: what it last did stays to be looked at, and every register reads as all ones. */
  bool stopped;
};
void work_add(struct card *c, bool (*f)(struct card *c));
/** All its parts; its options (o) are set before. */
void card_new(struct card *c);
/** One turn: a slice of the work, and what's due. How long until there's more, in ns: 0 at once, -1 not before something comes from outside. */
i64 card_turn(struct card *c);
/** As PCI's function level reset, QEMU's reset, or a new guest: all as when it was switched on, video memory's contents apart. */
void card_reset(struct card *c);
/** The same without PCI's own registers. */
void card_reset_inside(struct card *c);

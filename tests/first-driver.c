// A first driver for the Arc B580: from finding the card to a rectangle it
// draws on the screen, in the order things have to happen, and nothing that
// isn't needed for it. It's for somebody who has never written a driver for
// a GPU, to read from the top to the bottom, and to take into an operating
// system of their own.
//
//   ./b580 /tmp/b580.sock &            (or --trace, to see each access)
//   obj/tests/first-driver [--no-guc] [/tmp/b580.sock]
//
// Without a socket it starts a card of its own: so it's a test, too. Without
// GuC (step 6) it gives work to the engine itself, which is shorter.
//
// What a driver needs of its operating system is five things, which are
// client.h's here, where QEMU and a kernel would be otherwise:
//
//   cfg32, cfg_write     PCI's configuration space of the card
//   rd32, wr32, rd64     its registers: BAR 0, 16 MiB, mapped uncached
//   k->vram              its memory: BAR 2, mapped write-combining
//   client_msi           its interrupt
//   published()          what was written to its memory has arrived there
//
// Registers have the names Linux's driver xe gives them, so that they can be
// looked up there (drivers/gpu/drm/xe/regs/). The same goes for "why": where
// a comment names a function, it's Linux's.
#include "client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct client *k;
/** Whether work goes through GuC. */
static bool by_guc = true;

/** Something's not as it should be: a driver says what, and leaves the card alone. */
static _Noreturn void stop(const char *why) {
  fprintf(stderr, "first-driver: %s\n", why);
  checks_failed++;
  exit(client_end(k));
}
/** What it has done. */
__attribute__((format(printf, 1, 2))) static void say_so(const char *fmt, ...) {
  va_list args;
  va_start(args, fmt);
  vprintf(fmt, args);
  va_end(args);
  putchar('\n');
  fflush(stdout);
}

// =========================================================================
// 1. The card on the bus
//
// PCI has it by its IDs, vendor 8086 and device e20b. BAR 0 is registers and,
// from 8 MiB on, a table (step 4). BAR 2 is a window to video memory: 16 GiB
// if the computer's firmware has "resizable BAR" on, else 256 MiB, and then
// only the first 256 MiB can be reached by the CPU.
//
// The command register says whether the card listens at its BARs (bit 1), and
// whether it may reach the computer's memory itself (bit 2, "bus master"). A
// card that isn't a bus master sends no interrupts either, as an MSI is a
// write to memory. Here everything stays in video memory, so a mistake in
// this driver can't overwrite the computer's; it's only for the interrupt.
// =========================================================================

static void find_card(void) {
  if (cfg32(k, 0x00) != 0xe20b8086) stop("that isn't an Arc B580");
  cfg_write(k, 0x04, 0x0006, 2);
  say_so(" 1. an Arc B580, %04x:%04x, BAR 2 has %llu MiB", cfg32(k, 0x2c) & 0xffff, cfg32(k, 0x2c) >> 16,
      (unsigned long long)(k->bar2 / MIB));
}

// =========================================================================
// 2. Is it alive, and how much memory does it have?
//
// A card that isn't there, has fallen off the bus, or sleeps too deeply reads
// as all ones, wherever one looks. So does a mapping that's wrong. That's why
// the first register is one whose value is known.
//
// Not all of video memory is the driver's: its upper end is the hardware's.
// SG_TILE_ADDR_RANGE has the size; what the driver may have ends where
// "stolen" memory (DSMBASE), the global table's own memory (GSMBASE) or
// compression's state begins, whichever comes first. The last needs the GT
// awake (step 3), so here it's taken from the size: 1 byte for 512.
//
// The lowest 64 MiB may have the picture the firmware shows: they're left
// alone. This driver takes its memory from there on, one piece after another,
// which is where the CPU reaches it even if BAR 2 is small.
// =========================================================================

enum { GMD_ID = 0xd8c, GU_CNTL = 0x101010, SG_TILE_ADDR_RANGE = 0x1083a0, DSMBASE = 0x1080c0, GSMBASE = 0x108100 };

static u64 next_memory = 64 * MIB, end_of_memory;

static void look_at_it(void) {
  const u32 id = rd32(k, GMD_ID);
  if (id == 0xffffffff) stop("registers read as all ones: BAR 0 isn't mapped, or the card is gone");
  // Bits 31:22 the architecture, 21:14 the release: 20.01 is this card's graphics, "Xe2".
  if (id >> 22 != 20 || (id >> 14 & 0xff) != 1) stop("its graphics aren't Xe2's 20.01");
  // The card's own firmware sets its memory up, in a second or so after the power is on.
  if (!wait32(k, GU_CNTL, 1 << 7, 1 << 7, 2000)) stop("video memory isn't ready");

  const u64 size = (u64)(rd32(k, SG_TILE_ADDR_RANGE) >> 8 & 0x3ff) * GIB;
  const u64 stolen = (u64)rd32(k, DSMBASE + 4) << 32 | (rd32(k, DSMBASE) & 0xfff00000);
  const u64 table = (u64)rd32(k, GSMBASE + 4) << 32 | (rd32(k, GSMBASE) & 0xfff00000);
  end_of_memory = stolen < table ? stolen : table;
  end_of_memory -= size / 512;
  say_so(" 2. graphics %u.%02u, %llu GiB of memory, of which the driver may have up to %llx", id >> 22, id >> 14 & 0xff,
      (unsigned long long)(size / GIB), (unsigned long long)end_of_memory);
}

/** What the CPU wrote to video memory may still be on its way (in the CPU's write-combining buffers, or on the bus).
 * Whoever tells the card to look at it calls this before: a store fence, which the client doesn't need, and a write to
 * a register nobody minds (xe_device_wmb). */
static void published(void) {
  __sync_synchronize();
  wr32(k, 0x1901f8, 0); // VF_CAP_REG
}

// =========================================================================
// 3. Awake
//
// The GT (graphics technology: engines, caches, shaders) switches itself off
// when it has nothing to do. A register of it reads as 0 then, and a write
// is lost, without a word. So a driver says that it wants a domain awake, and
// waits until it is. There are two to know: the GT, and render inside it.
//
// FORCEWAKE's registers are "masked", as many are: the upper 16 bits say which
// of the lower 16 are written. 0x00010001 sets bit 0, 0x00010000 clears it,
// and 0x00000001 does nothing at all, which is a mistake everybody makes once.
//
// Some registers of the GT are there several times, once for each core or
// piece of cache. MTL_MCR_SELECTOR says which copy is meant; bit 31: all of
// them, for writes. The card's own firmware uses the same register, so there's
// a semaphore, which is taken by reading it (xe_gt_mcr.c).
// =========================================================================

enum { FORCEWAKE_GT = 0xa188, ACK_GT = 0xdfc, FORCEWAKE_RENDER = 0xa278, ACK_RENDER = 0xd84 };
enum { STEER_SEMAPHORE = 0xfd0, MCR_SELECTOR = 0xfd4 };

static void wake(void) {
  wr32(k, FORCEWAKE_GT, 0x00010001);
  if (!wait32(k, ACK_GT, 1, 1, 50)) stop("the GT doesn't wake up");
  wr32(k, FORCEWAKE_RENDER, 0x00010001);
  if (!wait32(k, ACK_RENDER, 1, 1, 50)) stop("render doesn't wake up");
  say_so(" 3. the GT is awake");
}
static void steer(void) {
  if (!wait32(k, STEER_SEMAPHORE, 1, 1, 100)) stop("somebody keeps the steering semaphore");
  wr32(k, MCR_SELECTOR, BIT(31));
}
static void steered(void) { wr32(k, STEER_SEMAPHORE, 1); }

// =========================================================================
// 4. Memory by the card's own addresses
//
// The CPU sees video memory in BAR 2. The card's units don't: they have
// addresses that go through tables. The first table is the global one, the
// GGTT, for 4 GiB of addresses. It's flat, an entry of 64 bits for each page of
// 4 KiB, and it's in BAR 0 from 8 MiB on:
//
//   bit 0        something is there
//   bit 1        video memory (else the computer's)
//   51:12        the page
//   53:52        the PAT index: how it's cached
//
// PAT is a table, too: 32 entries, each a kind of caching, which every other
// table's entries mean by index. The driver fills it in, before anything
// uses it. These are Linux's for Xe2 (xe_pat.c, xe2_pat_table); index 2 is
// "cached, and the CPU sees it", 3 is "not cached". MOCS is the same for
// commands: 3 is "not cached" there, too, 0 "as PAT says".
//
// The card remembers entries it has used, in a TLB. Changing one has to be
// followed by telling the TLB to forget: PVC_GUC_TLB_INV_DESC does it by hand.
// (Later GuC does it, with an answer when it's done. This has none.)
//
// The lowest 8 MiB of these addresses, and those from fee00000 on, GuC can't
// reach: nothing that's for GuC may be there.
// =========================================================================

/** A piece of video memory that both sides see. */
struct piece {
  /** Where it is in video memory, for page tables. */
  u64 at;
  /** Where the card's units find it, by the GGTT. */
  u32 ggtt;
  /** Where the CPU does. */
  u32 *words;
  u32 bytes;
};
static u32 next_page = 0x02000000 / PAGE;

static struct piece take(u32 bytes) {
  bytes = (bytes + PAGE - 1) / PAGE * PAGE;
  // (64 KiB apart, which is what some of the card's units want; most don't care.)
  const u64 at = (next_memory + 0xffff) & ~0xffffull;
  // (What's past BAR 2's end is there, too, but only for the card.)
  if (at + bytes > end_of_memory || at + bytes > k->bar2) stop("no more video memory");
  next_memory = at + bytes;
  next_page = (next_page + 15) & ~15u;
  const struct piece p = {at, next_page * PAGE, (u32 *)(k->vram + at), bytes};
  // Video memory has whatever was in it before.
  memset(p.words, 0, bytes);
  for (u32 i = 0; i < bytes / PAGE; i++) {
    wr64(k, 0x800000 + (next_page + i) * 8, (at + i * PAGE) | 3ull | 2ull << 52);
    // The card loses some if more than 1100 come without a pause (Wa_22019338487: ggtt_update_access_counter). Writing
    // GMD_ID, which can't be written, has it finish those that are under way.
    static u32 written;
    if (++written % 1024 == 0) wr32(k, GMD_ID, 0);
  }
  next_page += bytes / PAGE;
  return p;
}
/** The GGTT's entries were written: they're to be used from now on. */
static void ggtt_changed(void) {
  // Reading a register has what was written before it arrive.
  rd32(k, 0x1901f8);
  wr32(k, GMD_ID, 0);
  wr32(k, 0xcf80, 1 << 6); // PVC_GUC_TLB_INV_DESC1: all of it
  wr32(k, 0xcf7c, 1);      // PVC_GUC_TLB_INV_DESC0: now
}

static void caches(void) {
  static const u16 pat[28] = {0x00c, 0x00e, 0x00f, 0x03c, 0x032, 0x03e, 0x41c, 0x033, 0x030, 0x20c,
                              0x230, 0x61c, 0x23c, 0x000, 0x200, 0x614, 0x000, 0x000, 0x000, 0x000,
                              0x04c, 0x24c, 0x04e, 0x04f, 0x08c, 0x28c, 0x08e, 0x08f};
  static const u16 mocs[16] = {0x00c, 0x10c, 0x130, 0x13c, 0x100, 0x100, 0x100, 0x100,
                               0x100, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100, 0x100};
  steer();
  // (Its first eight are apart from the others.)
  for (u32 i = 0; i < 28; i++) wr32(k, i < 8 ? 0x4800 + i * 4 : 0x4848 + (i - 8) * 4, pat[i]);
  wr32(k, 0x47fc, 0x00f); // PAT_ATS: for addresses the computer's IOMMU translates
  wr32(k, 0x4820, 0x00c); // PAT_PTA: for page tables themselves
  for (u32 i = 0; i < 16; i++) wr32(k, 0x4000 + i * 4, mocs[i]);
  // That writes arrive at all is worth a look, as nothing would say otherwise. Reading is of one copy: here the first
  // is as good as any.
  wr32(k, MCR_SELECTOR, 0);
  const u32 is = rd32(k, 0x4000 + 3 * 4);
  wr32(k, MCR_SELECTOR, BIT(31));
  steered();
  if (is != 0x13c) stop("what's written to the GT doesn't stay");
  say_so(" 4. caches are set up, and the GGTT's entries can be written");
}

// =========================================================================
// 5. The engines
//
// Work is done by engines. rcs0 draws, ccs0 and ccs1 compute, bcs0 and bcs8
// copy. Each has the same registers, at a base of its own. They need little:
// a page for their status, and the old way of being given work switched off.
//
// This driver only uses bcs0; but GuC is told of all of them (step 6), as it's
// GuC that will look after them. Linux also sets some twenty bits that work
// around mistakes of the hardware here (xe_wa.c, engine_was for 20.01). Here
// are the two that all engines need; whoever draws or computes needs the
// others.
// =========================================================================

struct engine_table {
  const char *name;
  u32 base;
  /** GuC's number for its kind (0 render, 3 copy, 4 compute), the hardware's of it among those, and GuC's. */
  u32 kind, instance, logical;
  /** Bytes of registers in a context of it. */
  u32 state;
};
static const struct engine_table engines[] = {
    {"rcs0", 0x2000, 0, 0, 0, 3 * PAGE}, {"bcs0", 0x22000, 3, 0, 0, 1 * PAGE},   {"bcs8", 0x3ee000, 3, 8, 1, 1 * PAGE},
    {"ccs0", 0x1a000, 4, 0, 0, 2 * PAGE}, {"ccs1", 0x1c000, 4, 1, 1, 2 * PAGE},
};

static void set_up_engines(void) {
  const struct piece status = take(COUNT(engines) * PAGE);
  ggtt_changed();
  wr32(k, 0x14800, 0x00010001); // RCU_MODE: there are compute engines
  for (u32 i = 0; i < COUNT(engines); i++) {
    const u32 base = engines[i].base;
    // What copy engines need of Linux's list: 16021639441, no reports of contexts in the status page; and 16023105232,
    // a wait for a semaphore doesn't count as idle.
    wr32(k, base + 0xd4, 0xc080c080); // CSFE_CHICKEN1
    wr32(k, base + 0x50, 0x10001000); // RING_PSMI_CTL
    wr32(k, base + 0x98, ONES);                   // RING_HWSTAM: nothing's written to the status page unasked
    wr32(k, base + 0x29c, 0x00080008);            // GFX_MODE: work comes by contexts only
    wr32(k, base + 0x80, status.ggtt + i * PAGE); // RING_HWS_PGA: the status page
  }
  say_so(" 5. five engines");
}

// =========================================================================
// 6. GuC
//
// On this card the driver doesn't give work to the engines itself. A small
// processor does, GuC, which runs Intel's firmware: bmg_guc_70.bin, of the
// linux-firmware collection. The driver puts the file into video memory and
// has the hardware move it to GuC's own memory (WOPCM), where a boot ROM checks
// its signature and starts it. The file:
//
//   128 bytes   the header, in words: [1] its size with the key's, [6] that
//               and the code's, [7] the key's; and, in bytes, [30] how much
//               memory GuC wants for itself
//   ...         the code
//   384 bytes   the key
//
// Before that it needs its parameters (in SOFT_SCRATCH 1 to 14) and the ADS,
// the "additional data struct": a large structure that says which engines
// there are, which registers it has to set again when it resets one, and
// where it finds memory for itself. The offsets below are of Linux's C
// structures (xe_guc_fwif.h: struct __guc_ads_blob).
//
// (The engines still have the older way, "execlists", by which a driver hands
// contexts to them without GuC: see give_directly() in step 9. Linux keeps it
// for debugging only, with force_execlist=1. It's a good first step: seeing an
// engine do something needs no firmware then. But GuC can stop a context
// that hangs, share an engine out, and look after the clock.)
//
// GUC_STATUS says how far it is. Bits 15:8 are the firmware's own word: f0 is
// "running". 7:1 are the boot ROM's: 50 is "the signature is wrong", 76
// "started it".
// =========================================================================

enum { GUC_STATUS = 0xc000, WOPCM_SIZE = 0xc050, WOPCM_OFFSET = 0xc340, GDRST = 0x941c, SCRATCH = 0xc180 };
enum { DMA_FROM = 0xc300, DMA_TO = 0xc308, DMA_SIZE = 0xc310, DMA_CTRL = 0xc314 };

/** The firmware, from its file, unpacked if it's packed; NULL if there's none. */
static u32 *read_firmware(u32 *bytes) {
  const char *path = getenv("GUC");
  static const char *const places[] = {"/usr/lib/firmware/xe/bmg_guc_70.bin", "/usr/lib/firmware/xe/bmg_guc_70.bin.zst",
                                       "/lib/firmware/xe/bmg_guc_70.bin", "/lib/firmware/xe/bmg_guc_70.bin.zst"};
  for (u32 i = 0; path == NULL && i < COUNT(places); i++)
    if (access(places[i], R_OK) == 0) path = places[i];
  if (path == NULL || strchr(path, '\'') != NULL) return NULL;
  char command[600];
  const size_t length = strlen(path);
  const bool packed = length > 4 && strcmp(path + length - 4, ".zst") == 0;
  snprintf(command, sizeof command, "%s '%s' 2>/dev/null", packed ? "zstd -dcq" : "cat", path);
  FILE *f = popen(command, "r");
  u32 *file = calloc(1, 4 * MIB);
  *bytes = f != NULL ? (u32)fread(file, 1, 4 * MIB, f) : 0;
  if (f != NULL) pclose(f);
  // Is it one? Its header has 32 words, besides the key, and two more numbers that aren't in the file.
  if (*bytes < 4096 || file[1] - file[7] - file[8] - file[9] != 32) return NULL;
  if (file[7] != 96 || 128 + (u64)(file[6] - file[1]) * 4 + file[7] * 4 > *bytes) return NULL;
  return file;
}

static void put(const struct piece *p, u32 at, u32 v) { p->words[at / 4] = v; }

/** What GuC reads as it starts. */
static struct piece make_ads(u32 private_bytes) {
  // Where things are in it. The first three are structures' places, the rest is this driver's choice.
  enum {
    POLICIES = 4572,
    SYSTEM = 4668,
    FAULTS = 21692,
    LISTS = 21820,
    FIRST_CONTEXTS = 0xc000,
    KEYS = 0x18000,
    CAPTURE = 0x19000,
    PRIVATE = 0x1a000
  };
  const struct piece ads = take(PRIVATE + private_bytes);

  // How it shares engines out: Linux's numbers.
  put(&ads, 4100, ads.ggtt + POLICIES);
  put(&ads, POLICIES + 64, 500000);
  put(&ads, POLICIES + 72, 15);
  put(&ads, POLICIES + 68, 1);

  // Which engines there are: a mask for each kind, and a table from GuC's number to the hardware's. 32 is "none".
  put(&ads, 4104, ads.ggtt + SYSTEM);
  u8 *map = (u8 *)ads.words + SYSTEM;
  memset(map, 32, 16 * 32);
  u32 enabled[16] = {0};
  for (u32 i = 0; i < COUNT(engines); i++) {
    map[engines[i].kind * 32 + engines[i].logical] = (u8)engines[i].instance;
    enabled[engines[i].kind] |= BIT(engines[i].instance);
  }
  for (u32 i = 0; i < 16; i++) put(&ads, SYSTEM + 512 + i * 4, enabled[i]);

  // Registers it sets again after it has reset an engine: whatever step 5 set. {offset, 0, flags (1: masked), 0} each.
  u32 at = LISTS;
  for (u32 i = 0; i < COUNT(engines); i++) {
    const struct {
      u32 offset, flags;
    } kept[] = {{0xd4, 1}, {0x50, 1}, {0x98, 0}, {0x29c, 1}, {0x80, 0}, {0xa8, 0}};
    const u32 header = (engines[i].kind * 32 + engines[i].instance) * 8;
    put(&ads, header, ads.ggtt + at);
    put(&ads, header + 4, COUNT(kept));
    for (u32 j = 0; j < COUNT(kept); j++, at += 16) {
      put(&ads, at, engines[i].base + kept[j].offset);
      put(&ads, at + 8, kept[j].flags);
    }
  }

  // A context of each kind as it is at first, which it uses to clean an engine up. Zeroes are a context that sets
  // nothing.
  u32 first = FIRST_CONTEXTS;
  for (u32 i = 0; i < COUNT(engines); i++) {
    if (engines[i].logical != 0) continue;
    put(&ads, 4116 + engines[i].kind * 4, ads.ggtt + first);
    put(&ads, 4180 + engines[i].kind * 4, engines[i].state - 384);
    first += PAGE + engines[i].state;
  }

  // Mistakes of the hardware's it's told to work around (guc_waklv_init), each a key without a value.
  static const u32 keys[] = {0x9005, 0x9007, 0x9009, 0x900b};
  for (u32 i = 0; i < COUNT(keys); i++) put(&ads, KEYS + i * 4, keys[i] << 16);
  put(&ads, 4516, ads.ggtt + KEYS);
  put(&ads, 4524, sizeof keys);

  // What it writes down of an engine that hangs: nothing, which is a list that's empty, for each owner and kind.
  for (u32 owner = 0; owner < 2; owner++) {
    for (u32 kind = 0; kind < 6; kind++) {
      put(&ads, 4252 + (owner * 16 + kind) * 4, ads.ggtt + CAPTURE);
      put(&ads, 4380 + (owner * 16 + kind) * 4, ads.ggtt + CAPTURE);
    }
    put(&ads, 4508 + owner * 4, ads.ggtt + CAPTURE);
  }

  // Three queues for page faults, which need to be there: {address in video memory, in the GGTT, bytes}.
  const struct piece queues = take(3 * 65536);
  put(&ads, 4248, ads.ggtt + FAULTS);
  put(&ads, FAULTS, ONES);
  put(&ads, FAULTS + 4, ONES);
  for (u32 i = 0; i < 3; i++) {
    put(&ads, FAULTS + 32 + i * 32, (u32)(queues.at + i * 65536));
    put(&ads, FAULTS + 36 + i * 32, (u32)((queues.at + i * 65536) >> 32));
    put(&ads, FAULTS + 40 + i * 32, queues.ggtt + i * 65536);
    put(&ads, FAULTS + 44 + i * 32, 65536);
  }
  put(&ads, 4244, ads.ggtt + PRIVATE);
  return ads;
}

static bool load_guc(void) {
  u32 bytes = 0;
  u32 *file = read_firmware(&bytes);
  if (file == NULL) return false;
  const u32 code = (file[6] - file[1]) * 4, wants = file[30];
  const struct piece firmware = take(bytes), log = take(0x115000), ads = make_ads(wants);
  memcpy(firmware.words, file, bytes);
  free(file);

  // Its part of WOPCM. Both registers can be written once, and are locked (bit 0) until the power is off: somebody may
  // have been here before, a driver before a reboot for example, and then what's there has to do.
  if (!(rd32(k, WOPCM_SIZE) & 1)) wr32(k, WOPCM_SIZE, 0x007f3000);
  if (!(rd32(k, WOPCM_OFFSET) & 1)) wr32(k, WOPCM_OFFSET, 0x00004000);
  if ((rd32(k, WOPCM_SIZE) & 0xfffff000) < 128 + code + 0x6000) stop("GuC's part of WOPCM is too small");

  // A reset, whatever it did before. Bit 0 of its status says that it's in one.
  wr32(k, GDRST, 1 << 3);
  if (!wait32(k, GDRST, 1 << 3, 0, 5)) stop("GuC's reset doesn't end");
  if (!(rd32(k, GUC_STATUS) & 1)) stop("GuC isn't in reset after its reset");

  // Its parameters: 0 is its own, then 14.
  const u32 parameters[14] = {
      log.ggtt | 0x3f7,          // the log, and how large its parts are, less 1
      0x800,                     // render and compute of different address spaces don't run at once (Wa_14019882105)
      0x10,                      // a context may be given more work while it runs
      0x40,                      // no events in the log
      ads.ggtt / PAGE * 2,       // the ADS
      0xe20b0000,                // which card it is, and its revision
  };
  wr32(k, SCRATCH, 0);
  for (u32 i = 0; i < 14; i++) wr32(k, SCRATCH + 4 + i * 4, parameters[i]);
  wr32(k, 0xc064, 0x03008602);                    // GUC_SHIM_CONTROL: its caches on, and MOCS index 3
  wr32(k, 0x13816c, 1);                           // GT_PM_CONFIG: doorbells
  wr32(k, 0xa168, rd32(k, 0xa168) & ~(1u << 9));  // PMINTRMSK: its timer may wake it
  wr32(k, 0xc200, firmware.ggtt + 128 + code);    // UOS_RSA_SCRATCH: where the key is

  // Header and code go from the GGTT (space 8) to WOPCM (space 7), 8 KiB from its beginning, where its stack is.
  published();
  ggtt_changed();
  wr32(k, DMA_FROM, firmware.ggtt);
  wr32(k, DMA_FROM + 4, 8 << 16);
  wr32(k, DMA_TO, 0x2000);
  wr32(k, DMA_TO + 4, 7 << 16);
  wr32(k, DMA_SIZE, 128 + code);
  wr32(k, DMA_CTRL, 0x00110011);
  if (!wait32(k, DMA_CTRL, 1, 0, 100)) stop("GuC's firmware isn't moved");
  wr32(k, DMA_CTRL, 0x00100000);

  if (!wait32(k, GUC_STATUS, 0xff00, 0xf000, 3000)) {
    fprintf(stderr, "GUC_STATUS is %08x\n", rd32(k, GUC_STATUS));
    stop("GuC doesn't start");
  }
  say_so(" 6. GuC runs: %u.%u.%u", firmware.words[16] >> 16 & 0xff, firmware.words[16] >> 8 & 0xff,
         firmware.words[16] & 0xff);
  return true;
}

// =========================================================================
// 7. Talking with GuC
//
// At first by registers: up to four words in VF_SW_FLAG, a write of anything
// to GUC_HOST_INTERRUPT, and the answer is in the same registers, with bit 31
// set. By these it's told where two rings are, for messages to it and from
// it. Each has a descriptor (head, tail, status: in words) and a buffer.
//
// A message in a ring is one word for the ring, (number << 16 | length), and
// then what's said, whose first word is: bit 31 who says it (0: the host),
// 30:28 its kind (0 a request, 1 an event, 2 a request that's only answered if
// it's refused, 6 an error, 7 a success), 15:0 what's to be done, a number of
// Linux's guc_actions_abi.h.
// =========================================================================

enum { VF_SW_FLAG = 0x190240, GUC_HOST_INTERRUPT = 0x1901f0 };
enum { TO_WORDS = 1024, FROM_WORDS = 32768 };
static struct piece rings;
/** The buffer to GuC begins at 4 KiB of `rings`, the one from it at 8 KiB. */
static u32 *to_guc(void) { return rings.words + 0x1000 / 4; }
static u32 *from_guc(void) { return rings.words + 0x2000 / 4; }

static u32 ask_by_registers(u32 action, u32 a, u32 b, u32 c) {
  const u32 words[4] = {action, a, b, c};
  for (u32 i = 0; i < 4; i++) wr32(k, VF_SW_FLAG + i * 4, words[i]);
  wr32(k, GUC_HOST_INTERRUPT, 0);
  if (!wait32(k, VF_SW_FLAG, BIT(31), BIT(31), 50)) stop("GuC doesn't answer");
  const u32 answer = rd32(k, VF_SW_FLAG);
  if ((answer >> 28 & 7) != 7) {
    fprintf(stderr, "asked %x %x %x, it says %08x\n", action, a, b, answer);
    stop("GuC refuses");
  }
  return answer & 0x0fffffff;
}

static void open_rings(void) {
  rings = take(0x22000);
  ggtt_changed();
  published();
  // HOST2GUC_SELF_CFG: a key and how many words its value has (guc_klvs_abi.h). It answers 1: that's how many keys it
  // took.
  const struct {
    u32 key, words, value;
  } config[] = {
      {0x0903, 2, rings.ggtt},          // the descriptor of the ring to it,
      {0x0902, 2, rings.ggtt + 0x1000}, // its buffer,
      {0x0904, 1, TO_WORDS * 4},        // and its size;
      {0x0906, 2, rings.ggtt + 0x800},  // the same of the ring from it
      {0x0905, 2, rings.ggtt + 0x2000}, {0x0907, 1, FROM_WORDS * 4},
  };
  for (u32 i = 0; i < COUNT(config); i++)
    if (ask_by_registers(0x0508, config[i].key << 16 | config[i].words, config[i].value, 0) != 1)
      stop("GuC doesn't take a key");
  ask_by_registers(0x4509, 1, 0, 0); // HOST2GUC_CONTROL_CTB: on
  say_so(" 7. GuC's rings are on");
}

/** Puts a message into the ring, and has GuC look. */
static void tell(const u32 *words, u32 n) {
  static u32 number;
  const u32 tail = rings.words[1];
  // (This driver says less than fits in once; one that goes on fills the ring's end with zeroes, and begins again.)
  if (tail + n + 1 > TO_WORDS) stop("the ring to GuC is full");
  u32 *to = to_guc() + tail;
  to[0] = (0x8000 | number++) << 16 | n;
  to[1] = 2u << 28 | words[0];
  for (u32 i = 1; i < n; i++) to[1 + i] = words[i];
  // First the message, then the tail that says so, then GuC.
  published();
  rings.words[1] = tail + n + 1;
  published();
  wr32(k, GUC_HOST_INTERRUPT, 0);
}
#define TELL(...) tell((const u32[]){__VA_ARGS__}, sizeof((const u32[]){__VA_ARGS__}) / 4)

/** Waits until GuC says that; what else it says meanwhile is shown. Its words are put in `to`. */
static void hear(u32 action, u32 *to, u32 most) {
  volatile u32 *state = rings.words + 0x800 / 4;
  for (int ms = 0; ms < 2000; ms++) {
    while (state[0] != state[1]) {
      const u32 head = state[0];
      const u32 n = from_guc()[head] & 0xff;
      u32 words[256] = {0};
      for (u32 i = 0; i < n; i++) words[i] = from_guc()[(head + 1 + i) % FROM_WORDS];
      state[0] = (head + 1 + n) % FROM_WORDS;
      if ((words[0] & 0xffff) == action && (words[0] >> 28 & 7) == 1) {
        for (u32 i = 0; i < most; i++) to[i] = words[1 + i];
        return;
      }
      printf("    GuC says");
      for (u32 i = 0; i < n; i++) printf(" %x", words[i]);
      printf("\n");
    }
    usleep(1000);
  }
  fprintf(stderr, "waited for %x\n", action);
  stop("GuC doesn't say it");
}

// =========================================================================
// 8. An address space
//
// Programs' addresses go through page tables of their own, as a process's do
// on the CPU: five levels (the root is level 4), 512 entries of 64 bits each.
//
//   bit 0        something is there
//   bit 1        it may be written
//   4:3          PAT index's bits 1:0
//   7            in a table of level 1 or 2: it's a page of 2 MiB or 1 GiB
//   11           video memory
//   51:12        the page, or the next table
//
// A context (step 9) says which tables it uses. The simplest address space
// is one where addresses are places in video memory: three tables, and
// pages of 1 GiB. The driver has it for itself; a program would get one with
// nothing in it but what's its own.
// =========================================================================

static struct piece tables;

static void make_space(void) {
  tables = take(3 * PAGE);
  u64 *root = (u64 *)tables.words, *level3 = root + 512, *level2 = root + 1024;
  // An entry for a table: present, may be written, PAT index 3 (uncached).
  root[0] = (tables.at + PAGE) | 0x1b;
  level3[0] = (tables.at + 2 * PAGE) | 0x1b;
  // The last GiB isn't mapped like that: the hardware's own memory is in it, which no page may share
  // (xe_migrate_program_identity).
  for (u64 i = 0; (i + 1) * GIB <= end_of_memory && i < 11; i++) level2[i] = i * GIB | 0x893 | 1 << 4;
  published();
  say_so(" 8. an address space with all of video memory");
}

// =========================================================================
// 9. A context, and work for it
//
// A context is what an engine needs to know of a job, in memory: its
// registers. When GuC puts it on an engine the engine loads them, and when it's
// taken off they're saved there again. It has
//
//   the ring     commands, which the driver adds to at its tail
//   a page       for status
//   the state    a list of commands that load registers (MI_LOAD_REGISTER_IMM:
//                offset, value, offset, value...); the hardware wants them in
//                exactly this order
//
// The ring's commands mostly call others, in a "batch", which lies wherever
// the address space has it, and ends with MI_BATCH_BUFFER_END. After the batch
// the ring writes a number to memory: that's how the driver knows that it's
// done.
//
// The engine reads ahead: the 1024 bytes after a batch's end have to be memory,
// though what's there isn't carried out.
// =========================================================================

enum {
  RING_BYTES = 0x4000,
  STATUS_AT = 0x4000,
  STATE_AT = 0x5000,
  NUMBER_AT = 0x6000,
  BATCH_AT = 0x7000,
  RESULT_AT = 0x8000
};
enum { CONTEXT = 1 };
static struct piece context;
static u32 ring_tail;

/** What the context is called: the GGTT address of its status page, and of what kind it is: valid, with an address
 * space of its own, of 48 bits. */
static u32 descriptor(void) { return (context.ggtt + STATUS_AT) | 0x119; }

static void make_context(void) {
  const u32 base = 0x22000; // bcs0
  context = take(9 * PAGE);
  // Registers by their offsets from the engine's base: control, the ring, batches, the address space.
  static const u16 first[] = {0x244, 0x34,  0x30,  0x38,  0x3c,  0x168, 0x140, 0x110,
                              0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4, 0x120, 0x124};
  static const u16 second[] = {0x3a8, 0x3ac, 0x108, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270};
  static const u16 third[] = {0x200, 0x204};
  const struct {
    u32 at;
    const u16 *offsets;
    u32 n;
  } lists[] = {{0x01, first, COUNT(first)}, {0x21, second, COUNT(second)}, {0x41, third, COUNT(third)}};
  u32 *state = context.words + STATE_AT / 4;
  for (u32 l = 0; l < COUNT(lists); l++) {
    state[lists[l].at] = 0x11081000 | (2 * lists[l].n - 1); // MI_LOAD_REGISTER_IMM
    for (u32 i = 0; i < lists[l].n; i++) state[lists[l].at + 1 + 2 * i] = base + lists[l].offsets[i];
  }
  state[0x46] = 0x05000001; // MI_BATCH_BUFFER_END: no more registers

  // Their values follow each offset.
  state[0x03] = 0x00090009;             // CTX_CONTROL: nothing's there yet that could be restored
  state[0x05] = 0;                      // RING_HEAD
  state[0x07] = 0;                      // RING_TAIL
  state[0x09] = context.ggtt;           // RING_START
  state[0x0b] = (RING_BYTES - PAGE) | 1; // RING_CTL: its size, less a page, and that it's there
  state[0x2f] = 1;                      // the address space's number, for the TLB
  const u64 root = tables.at | 0x1b;
  state[0x31] = (u32)(root >> 32);      // PDP0: the root table, with the bits an entry for a table has
  state[0x33] = (u32)root;
  published();
  ggtt_changed();

  if (by_guc) {
    // HOST2GUC_REGISTER_CONTEXT: ours (bit 0), its number, a copy engine's (3), any of the first; then the descriptor.
    TELL(0x4502, 1, CONTEXT, 3, 1, 0, 0, 0, 0, 0, descriptor(), 0);
    // HOST2GUC_UPDATE_CONTEXT_POLICIES: priority 2 (normal), 1 ms at a time, 640 ms to let go of the engine.
    TELL(0x100b, CONTEXT, 0x2003 << 16 | 1, 2, 0x2001 << 16 | 1, 1000, 0x2002 << 16 | 1, 640000);
  }
  say_so(" 9. a context for bcs0");
}

/** By GuC: that there's something new in the context's ring. */
static void give_to_guc(bool first) {
  if (!first) {
    TELL(0x1000, CONTEXT); // HOST2GUC_SCHED_CONTEXT
    return;
  }
  // The first time it's switched on, which GuC says when it has done it: HOST2GUC_SCHED_CONTEXT_MODE_SET.
  TELL(0x1001, CONTEXT, 1);
  u32 which[2];
  hear(0x1002, which, 2);
  if (which[0] != CONTEXT || which[1] != 1) stop("GuC switches something else on");
}
/** To the engine itself (__start_lrc in xe_execlist.c): the descriptor, with a number of the context's in bits 54:39,
 * and "take it". */
static void give_directly(void) {
  const u32 base = 0x22000; // bcs0
  wr32(k, base + 0x510, descriptor());
  wr32(k, base + 0x514, CONTEXT << 7);
  wr32(k, base + 0x550, 1);
}

/** Has the batch run, and waits until it's done. */
static void run(const u32 *batch, u32 words) {
  static u32 number;
  volatile u32 *done = context.words + NUMBER_AT / 4;
  number++;
  memcpy(context.words + BATCH_AT / 4, batch, words * 4);
  const u64 at = context.at + BATCH_AT;
  const u32 commands[] = {
      // MI_BATCH_BUFFER_START, in the context's address space
      0x18800101, (u32)at, (u32)(at >> 32),
      // MI_FLUSH_DW: what was written has arrived; then the number, by the GGTT
      0x13004002, (context.ggtt + NUMBER_AT) | 4, 0, number,
      // MI_USER_INTERRUPT
      0x01000000,
  };
  // (An even number of words: the tail is in units of 8 bytes.)
  _Static_assert(COUNT(commands) % 2 == 0, "the ring's tail");
  for (u32 i = 0; i < COUNT(commands); i++) context.words[(ring_tail + i * 4) % RING_BYTES / 4] = commands[i];
  published();
  ring_tail = (ring_tail + sizeof commands) % RING_BYTES;
  context.words[STATE_AT / 4 + 0x07] = ring_tail;
  published();
  if (by_guc) give_to_guc(number == 1);
  else give_directly();
  for (int ms = 0; *done != number; ms++) {
    if (ms == 1000) stop("the engine doesn't do it");
    usleep(1000);
  }
}

static void store_a_number(void) {
  const u64 to = context.at + RESULT_AT;
  const u32 batch[] = {
      0x10000002, (u32)to, (u32)(to >> 32), 0x600df00d, // MI_STORE_DATA_IMM
      0x05000000,                                       // MI_BATCH_BUFFER_END
  };
  run(batch, COUNT(batch));
  const u32 is = context.words[RESULT_AT / 4];
  if (is != 0x600df00d) stop("the number isn't there");
  say_so("10. the card has stored a number: %08x", is);
}

// =========================================================================
// 11. A rectangle on the screen
//
// The computer's firmware has switched a monitor on, and shows a picture: its
// boot screen. How that's done is long (docs/). But where the picture is
// can be read: a pipe has planes, and PLANE_SURF is the GGTT address of what
// one shows. The entry there says where that is in video memory.
//
// MEM_SET fills rows of bytes: how many bytes, how many rows, how far apart. It
// can only repeat one byte, so the rectangle is gray. (XY_FAST_COLOR_BLT has
// colors.) The display reads memory, not caches: so the command has MOCS index
// 3, "not cached".
// =========================================================================

static void fill_a_rectangle(void) {
  for (u32 pipe = 0; pipe < 4; pipe++) {
    const u32 plane = 0x70180 + pipe * 0x1000;
    if (!(rd32(k, plane) & BIT(31))) continue;
    const u32 surface = rd32(k, plane + 0x1c) & 0xfffff000, size = rd32(k, plane + 0x10);
    const u32 stride = (rd32(k, plane + 0x08) & 0xfff) * 64, width = (size & 0xffff) + 1, height = (size >> 16) + 1;
    // Bits 12:10: rows one after another, or tiles.
    if ((rd32(k, plane) >> 10 & 7) != 0) return say_so("11. the picture is in tiles: nothing's drawn");
    const u64 entry = rd64(k, 0x800000 + surface / PAGE * 8);
    if (!(entry & 1) || !(entry & 2)) return say_so("11. the picture isn't in video memory: nothing's drawn");
    const u64 picture = entry & 0xffffffffff000ull;

    const u32 w = width / 4, h = height / 4, x = (width - w) / 2, y = (height - h) / 2;
    const u64 to = picture + (u64)y * stride + x * 4;
    const u32 batch[] = {
        0x56c20005, w * 4 - 1, h - 1, stride - 1, (u32)to, (u32)(to >> 32), 0xc0u << 24 | 3 << 3, // MEM_SET
        0x05000000,                                                                               // MI_BATCH_BUFFER_END
    };
    run(batch, COUNT(batch));
    const u32 *row = (const u32 *)(k->vram + to);
    if (row[0] != 0xc0c0c0c0 || row[w - 1] != 0xc0c0c0c0 || row[-1] == 0xc0c0c0c0 || row[w] == 0xc0c0c0c0)
      stop("the rectangle isn't there");
    return say_so("11. a gray rectangle, %ux%u, in the middle of a picture of %ux%u on pipe %c", w, h, width, height,
                  'A' + pipe);
  }
  say_so("11. no pipe shows anything: nothing's drawn");
}

// =========================================================================
// 12. The interrupt
//
// So far the driver has looked again and again whether a number was there. An
// engine can say it instead: MI_USER_INTERRUPT is in the ring already. Three
// things let it through: the engine's bit is enabled, it isn't masked, and
// DG1_MSTR_TILE_INTR is on. PCI's MSI has to be, too.
//
// In the handler the order matters (dg1_irq_handler): everything off; what came
// is read, and written back, which clears it; for each engine that has one,
// it's asked what it was; and everything on again last, so that what came
// meanwhile makes the next interrupt.
// =========================================================================

enum { MSTR_TILE = 0x190008, MSTR_IRQ = 0x190010, INTR_DW = 0x190018, SELECTOR = 0x190070, IDENTITY = 0x190060 };

static void take_an_interrupt(void) {
  // (The address and data are the operating system's: they say which processor gets which vector.)
  cfg_write(k, 0xb0, 0xfee00000, 4);
  cfg_write(k, 0xb8, 0x0041, 2);
  cfg_write(k, 0xae, cfg32(k, 0xac) >> 16 | 1, 2);

  wr32(k, MSTR_TILE, 0);
  // What's from before is cleared; the display's stay off.
  wr32(k, 0x44200, 0);
  wr32(k, INTR_DW, rd32(k, INTR_DW));
  // Errors the card had before the driver came stay until they're cleared at their source, and would keep the line up,
  // so that nothing new is ever heard (process_hw_errors in xe_hw_error.c). A real card had one, after each boot.
  static const char *const kinds[] = {"correctable", "nonfatal", "fatal"};
  for (u32 i = 0; i < 3; i++) {
    const u32 at = 0x10017c - i * 4; // DEV_ERR_STAT_CORRECTABLE, _NONFATAL, _FATAL
    const u32 errors = rd32(k, MSTR_IRQ) & BIT(26 + i) ? rd32(k, at) : 0;
    if (errors != 0) say_so("    from before, and cleared: a %s hardware error, %08x", kinds[i], errors);
    if (errors != 0) wr32(k, at, errors);
  }
  wr32(k, MSTR_IRQ, ONES);
  // RENDER_COPY_INTR_ENABLE: bit 0 is the user interrupt; the lower half is the copy engines'.
  wr32(k, 0x190030, 0x00010001);
  // BCS_RSVD_INTR_MASK: bcs0's is the upper half here.
  wr32(k, 0x1900a0, 0xfffeffff);
  wr32(k, MSTR_TILE, BIT(31));

  while (client_msi(k, 0)) {}
  const u32 batch[] = {0x05000000, 0};
  run(batch, COUNT(batch));
  if (!client_msi(k, 1000)) stop("there's no interrupt");

  wr32(k, MSTR_TILE, 0);
  wr32(k, MSTR_TILE, rd32(k, MSTR_TILE));
  const u32 master = rd32(k, MSTR_IRQ);
  wr32(k, MSTR_IRQ, master);
  const u32 which = rd32(k, INTR_DW);
  if (!(master & 1) || !(which & BIT(15))) stop("the interrupt isn't bcs0's");
  wr32(k, SELECTOR, BIT(15));
  if (!wait32(k, IDENTITY, BIT(31), BIT(31), 1)) stop("nobody says whose interrupt it is");
  const u32 whose = rd32(k, IDENTITY);
  wr32(k, IDENTITY, whose);
  wr32(k, INTR_DW, which);
  wr32(k, MSTR_TILE, BIT(31));
  // 18:16 the kind (3: copy), 25:20 which, 15:0 what for.
  say_so("12. an interrupt: kind %u, instance %u, reasons %x", whose >> 16 & 7, whose >> 20 & 0x3f, whose & 0xffff);
}

// =========================================================================
// 13. The end
//
// Whoever leaves sees to it that the card doesn't write to memory that will be
// somebody else's: the context is switched off, and GuC forgets it. After that
// nothing of this driver's runs. A reset of the GT would do as well, and
// is what's left if something hangs.
// =========================================================================

static void leave(void) {
  if (by_guc) {
    u32 which[2];
    TELL(0x1001, CONTEXT, 0);
    hear(0x1002, which, 2);
    TELL(0x4503, CONTEXT); // HOST2GUC_DEREGISTER_CONTEXT
    hear(0x4600, which, 1);
  }
  wr32(k, MSTR_TILE, 0);
  wr32(k, GDRST, 1);
  if (!wait32(k, GDRST, 1, 0, 100)) stop("the GT's reset doesn't end");
  wr32(k, FORCEWAKE_RENDER, 0x00010000);
  wr32(k, FORCEWAKE_GT, 0x00010000);
  cfg_write(k, 0x04, 0x0002, 2);
  say_so("13. it's left as it was");
}

int main(int n, char **args) {
  if (n > 1 && strcmp(args[1], "--no-guc") == 0) by_guc = false, n--, args++;
  k = n > 1 ? client_connect(args[1]) : client_start(NULL);
  find_card();
  look_at_it();
  wake();
  caches();
  set_up_engines();
  if (by_guc && !load_guc()) {
    say_so(
        " 6. there's no bmg_guc_70.bin (or no zstd to unpack it): GUC=FILE says where one is. It goes on without GuC");
    by_guc = false;
  }
  if (by_guc) open_rings();
  make_space();
  make_context();
  store_a_number();
  fill_a_rectangle();
  take_an_interrupt();
  leave();
  return client_end(k);
}

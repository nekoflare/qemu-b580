// With --ucode, GuC's own code is run instead of what guc_*.c do in its place:
// the file the driver loads, on the Xtensa of xtensa.c. This file is what's
// around that processor: memory, registers, interrupts. What of it is known
// was found by running GuC 70.72.1 and looking at what it does:
//
//   below 8000       the boot ROM's: here it's only what it leaves (below)
//   8000 and on      GuC's part of WOPCM: its offset 2000, the CSS header, is at a000
//   from WOPCM's end the GGTT, at its own addresses
//   ff800000 and on  registers, by their offsets
//
// c3f4 says why it starts (bit 0: after a reset; bit 1: it woke up; the upper
// 16 bits of a write are a mask), c008 for which GPU (61), 120014 and 12001c
// which device and revision. The hardware's table it has from the boot ROM, by
// calling it (its way there is at 7ff8): so it says there's none, and
// GET_HWCONFIG is answered by guc_ask.c. The host's
// interrupt is line 12, its cause c590's bit 0; it interrupts the host by
// 190000: the reasons, its class from bit 16 on, its instance from bit 20 on.
//
// Only that file is run (guc.c knows it by its hash). It's a beginning. Registers the card knows are the card's; any other holds
// what was written. No engine's interrupt gets to it, nor a timer's.
#include "guc.h"
#include "xtensa.h"
#include <stdlib.h>
#include <string.h>

enum { WOPCM_AT = 0x8000, KERNEL_AT = 0x2000, ENTRY = 0xa544, REGISTERS = 0xff800000, REGISTER_BYTES = 8 << 20 };
enum { GET_HWCONFIG = 0x4100 };
enum { HOST_LINE = 12, CAUSE = 0xc590, WHY = 0xc3f4, INTERRUPTS = 0x190000 };
/** Instructions in a turn of the card's: less than a millisecond, even if it only talks to registers. */
enum { SLICE = 20000 };

struct ucode {
  struct uc *u;
  struct xt *x;
  u8 *wopcm;
  u32 wopcm_bytes;
  /** What it wrote to registers the card doesn't know. */
  u32 *others;
  bool runs;
  /** Its log's address (0: it has none), and how far that was read. */
  u32 log, told;
};

/** As the card has it: its own registers and its GT's are at the GT's place. */
static u32 bar(const struct uc *u, u32 at) { return at < 0x40000 ? u->base + at : at; }

static u32 register_read(struct ucode *k, u32 at) {
  struct card *c = k->u->c;
  struct reg *r = reg_find(c, bar(k->u, at));
  if (r == NULL || at == WHY) return k->others[at / 4];
  return r->read != NULL ? r->read(c, r) : r->value;
}
static void register_write(struct ucode *k, u32 at, u32 v) {
  struct uc *u = k->u;
  struct card *c = u->c;
  if (at == CAUSE) {
    // What's written as 1 is taken back.
    k->others[at / 4] &= ~v;
    xt_interrupt(k->x, HOST_LINE, k->others[at / 4] != 0);
    return;
  }
  if (at == WHY) {
    k->others[at / 4] = (k->others[at / 4] & ~(v >> 16)) | (v & v >> 16);
    return;
  }
  if (at == 0xc000) {
    // (Its upper half's bit 31 is what a real one has once the boot ROM is done.)
    // That there's no table of the hardware isn't an error to tell the host: it gets one (ucode_rung), and Linux takes
    // the word for a failure if it looks right then.
    if ((v >> 8 & 0xff) == KERNEL_HWCONFIG_ERROR) v ^= (KERNEL_HWCONFIG_ERROR ^ KERNEL_HWCONFIG_DONE) << 8;
    const bool ran = u->running;
    uc_status(u, ROM_PROD_KEY, v >> 8 & 0xff, (v & 0xffff0000) | BIT(31));
    u->running = (v >> 8 & 0xff) == KERNEL_READY;
    if (u->running && !ran) say(c, NOTE, "%s's own code runs, after %llu instructions", uc_name(u), (unsigned long long)k->x->done);
    return;
  }
  if (at == INTERRUPTS) {
    irq_raise(c, u->source, v & 0xffff);
    return;
  }
  if (reg_find(c, bar(u, at)) != NULL) poke(c, bar(u, at), v);
  else k->others[at / 4] = v;
}

static bool load(void *arg, u32 at, u32 n, u32 *v) {
  struct ucode *k = arg;
  if (at >= REGISTERS) {
    *v = register_read(k, (at - REGISTERS) & ~3u) >> at % 4 * 8 & (n == 4 ? ONES : BIT(n * 8) - 1);
    return true;
  }
  if (at < WOPCM_AT) return true; // (0)
  return ggtt_read(k->u->c, at, v, n, uc_name(k->u));
}
static bool store(void *arg, u32 at, u32 n, u32 v) {
  struct ucode *k = arg;
  if (at >= REGISTERS) {
    const u32 r = (at - REGISTERS) & ~3u, shift = at % 4 * 8, mask = n == 4 ? ONES : (BIT(n * 8) - 1) << shift;
    register_write(k, r, n == 4 ? v : (register_read(k, r) & ~mask) | (v << shift & mask));
    return true;
  }
  if (at < WOPCM_AT) return false;
  return ggtt_write(k->u->c, at, &v, n, uc_name(k->u));
}

/**
 * --guc-log: what it has written to its log since the last time. Its first page has the events' state (guc_log.c): at 3
 * how far it has written, at 6 where the end is that it goes on from the start at. An event is five words.
 */
static void log_told(struct ucode *k) {
  enum { WRITTEN = 3, SIZE = 4, WRAP = 6, EVENT_BYTES = 20 };
  struct uc *u = k->u;
  u32 state[9], w[EVENT_BYTES / 4];
  if (k->log == 0 || !ggtt_look(u->c, k->log, state, sizeof state)) return;
  // (All of it is in the guest's memory, who may have written anything there.)
  const u32 written = state[WRITTEN], wrap = state[WRAP];
  if (wrap == 0 || wrap > state[SIZE] || state[SIZE] > 16 * MIB || wrap % EVENT_BYTES != 0 || written % EVENT_BYTES != 0 || written > wrap) return;
  if (k->told > wrap) k->told = 0;
  while (k->told != written) {
    if (k->told == wrap) {
      k->told = 0;
      continue;
    }
    if (!ggtt_look(u->c, k->log + PAGE + k->told, w, sizeof w)) return;
    trace_guc_log(u->c, uc_name(u), w[0] | (u64)w[1] << 32, w[2], &w[3]);
    k->told += EVENT_BYTES;
  }
}

/** A slice of both. */
static bool turn(struct card *c) {
  bool more = false;
  for (int gt = 0; gt < GUCS; gt++) {
    struct ucode *k = uc_of(c, gt)->ucode;
    if (k == NULL || !k->runs) continue;
    const u64 did = xt_run(k->x, SLICE);
    if (c->o.guc_log) log_told(k);
    if (k->x->stopped != NULL) {
      say(c, UNKNOWN, "%s's own code stops: %s", uc_name(k->u), k->x->stopped);
      k->runs = false;
      uc_dies(k->u, "its code can't go on");
    }
    more |= did == SLICE;
  }
  return more;
}

void ucode_new(struct uc *u) {
  if (u->gt == 0) work_add(u->c, turn);
  struct ucode *k = u->ucode = calloc(1, sizeof *k);
  k->u = u;
  k->x = xt_new(&XT_GUC, (struct xt_bus){load, store, k}, true);
}
void ucode_loaded(struct uc *u, const u8 *image, u32 n) {
  struct ucode *k = u->ucode;
  const u32 bytes = u->wopcm_size & 0xfffff000;
  // (The boot ROM's check leaves 24 KiB for what's not the file's; here it begins 40 KiB in.)
  if (bytes < WOPCM_AT + KERNEL_AT + n) {
    say(u->c, UNKNOWN, "%s's part of WOPCM is %u bytes, too few for --ucode, which needs %u: what it does is done here in its place",
        uc_name(u), bytes, WOPCM_AT + KERNEL_AT + n);
    u->own = false;
    return;
  }
  if (k->wopcm != NULL) {
    xt_map(k->x, WOPCM_AT, k->wopcm_bytes, NULL, false);
    free(k->wopcm);
    free(k->others);
  }
  // Up to WOPCM's size as GuC counts it, from 0 on: what's above is the GGTT's.
  k->wopcm_bytes = bytes - WOPCM_AT;
  k->wopcm = aligned_alloc(PAGE, k->wopcm_bytes);
  memset(k->wopcm, 0, k->wopcm_bytes);
  memcpy(k->wopcm + KERNEL_AT, image, n);
  k->others = calloc(REGISTER_BYTES / 4, 4);
  k->runs = false;
}
void ucode_start(struct uc *u) {
  struct ucode *k = u->ucode;
  xt_map(k->x, WOPCM_AT, k->wopcm_bytes, k->wopcm, true);
  xt_reset(k->x, ENTRY);
  k->x->done = 0;
  k->others[WHY / 4] = 1;
  const u32 log = uc_get(u, 0xc184); // GUC_CTL_LOG_PARAMS
  k->log = log & 1 ? log & 0xfffff000 : 0, k->told = 0;
  k->others[0xc008 / 4] = u->header[31] >> 16;
  u32 id, revision;
  config_read(u->c, 0, &id, 4);
  config_read(u->c, 8, &revision, 4);
  k->others[0x120014 / 4] = id & 0xffff0000;
  k->others[0x12001c / 4] = revision & 0xff;
  k->runs = true;
}
void ucode_reset(struct uc *u) { u->ucode->runs = false; }
void ucode_rung(struct uc *u) {
  struct ucode *k = u->ucode;
  if (!k->runs) return;
  // The hardware's table: it has it from the boot ROM, which isn't here. The one that's known is given in its place.
  if ((peek(u->c, u->sw_flag) & 0xf000ffff) == GET_HWCONFIG) {
    talk_look(u);
    return;
  }
  k->others[CAUSE / 4] |= 1;
  xt_interrupt(k->x, HOST_LINE, true);
}

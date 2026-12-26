// What's of the card as a whole: which one it is, its memory, its errors, its
// temperatures and clocks. What it all is at first is a real card's.
#include "host.h"
#include "gt.h"
#include <stdio.h>
#include <string.h>

/** What's written goes; GFX_MSTR_IRQ has the kind's bit for as long as one is there. */
static u32 error_write(struct card *c, struct reg *r, u32 now, u32 old) {
  r->value = old & ~now;
  irq_errors(c);
  return r->value;
}
static u32 cleared_write(struct card *c, struct reg *r, u32 now, u32 old) { return old & ~now; }
/** Not kept: a guess that grows as long as the GT sleeps. */
static u32 slept_read(struct card *c, struct reg *r) {
  return awake(c, r->at == 0x138048 ? MEDIA : GT) ? r->value : (r->value = (u32)(now_ns(c) / 1280));
}

static void driver_reset_ends(struct card *c, void *arg) {
  if (!host_ended(c)) return later(c, MS, driver_reset_ends, NULL);
  vram_wipe(c);
  poke(c, 0x101018, BIT(31));
}
/** GU_CNTL's bit 31, a reset by the driver (xe_device.c, __xe_driver_flr()): all but PCI's own. GU_DEBUG's bit 31 says when it's done. */
static void driver_reset(struct card *c, void *arg) {
  card_reset_inside(c);
  driver_reset_ends(c, NULL);
}
static u32 gu_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if ((now & ~old) & BIT(31)) {
    say(c, NOTE, "GU_CNTL's bit 31 resets the card but for PCI, and makes video memory all zeroes");
    never(c, driver_reset, NULL);
    never(c, driver_reset_ends, NULL);
    later(c, 5 * MS, driver_reset, NULL);
  }
  return now | old;
}
/** What the CPU wrote to video memory before this is there (xe_device.c, xe_device_wmb()), GGTT entries too. */
static u32 posted_read(struct card *c, struct reg *r) {
  ggtt_drained(c, false);
  return 0;
}
static u32 posted_write(struct card *c, struct reg *r, u32 now, u32 old) {
  ggtt_drained(c, false);
  return 0;
}

// ------------------------------------------- the power controller's mailbox

/** What a command gives back: data 0 and 1, and 0 or an error (xe_pcode_api.h). */
static u32 pcode_command(struct card *c, u32 command, u32 sub, u32 what, u32 *data) {
  switch (command) {
  case 0x7e: // Whether initialization is done.
    if (sub != 0) return 4;
    data[0] = 1;
    data[1] = 0;
    return 0;
  default: {
    u32 error;
    if (soc_command(c, command, sub, what, data, &error)) return error;
    say(c, UNKNOWN, "the power controller is given command %x, %x, %x, which isn't known here: it says that it's illegal", command, sub,
        what);
    return 1;
  }
  }
}
static void pcode_done(struct card *c, void *arg) {
  const u32 v = peek(c, 0x138124);
  u32 data[2] = {peek(c, 0x138128), peek(c, 0x13812c)};
  const u32 e = pcode_command(c, v & 0xff, FIELD(v, 15, 8), FIELD(v, 23, 16), data);
  poke(c, 0x138128, data[0]);
  poke(c, 0x13812c, data[1]);
  poke(c, 0x138124, (v & 0x7fffff00) | e);
}
static u32 pcode_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (old & BIT(31)) {
    say(c, WRONG, "PCODE_MAILBOX (138124) is written while the power controller is busy with %x: wait until its bit 31 is 0", old);
    return old;
  }
  if (now & BIT(31)) later(c, 10 * US, pcode_done, NULL);
  return now;
}
static u32 pcode_data_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (peek(c, 0x138124) & BIT(31))
    say(c, WRONG, "%s (%x) is written while the power controller is busy: wait until PCODE_MAILBOX's bit 31 is 0", r->name, r->at);
  return now;
}

void whole_reset(struct card *c) {
  csc_reset(c);
  never(c, pcode_done, NULL);
  never(c, driver_reset, NULL);
}
void whole_new(struct card *c) {
  struct reg *r;
  // Display 14.01 B0. (GMD_ID and the media GT's are gt.c's.)
  reg(c, 0x510a0, "GMD_ID (display)", 14u << 22 | 1 << 14 | 4, 0);
  r = reg(c, 0x1901f8, "VF_CAP_REG", 0, ONES);
  r->read = posted_read;
  r->write = posted_write;
  // Bit 7: video memory is there.
  r = reg(c, 0x101010, "GU_CNTL", 0x180, BIT(31));
  r->write = gu_write;
  reg(c, 0x10100c, "GU_CNTL_PROTECTED", 0x00020721, 0)->danger =
      "it says who may write to the flash, and is only for who updates that (xe_nvm.c reads it)";
  reg(c, 0x101018, "GU_DEBUG", 0, ONES)->write = cleared_write;
  // How the card's boot went: 3:1 are 4 or 7 if it failed.
  reg(c, 0x138320, "PCODE_SCRATCH(0)", 0x2001ae06, 0);
  // What Intel's driver for Windows reads as it starts, and Linux doesn't. Values are a real card's, but for the two words that look
  // like a number of its own: these say "B580" and "QEMU".
  reg(c, 0x101800, "XEHP_MTCFG_ADDR", 0, 0);
  reg(c, 0x102008, "the card's own number", 0x42353830, 0);
  reg(c, 0x10200c, "the card's own number (upper)", 0x51454d55, 0);
  reg(c, 0x10201c, "a state of the SoC's (10201c)", 0, 0);
  reg(c, 0x116108, "a state of the SoC's (116108)", 0, 0);
  reg(c, 0x11ca28, "GSCI_TIMER_STATUS", 0, 0);
  reg(c, 0x120010, "a state of the SoC's (120010)", 0, 0);
  reg(c, 0x138144, "a state of the SoC's (138144)", 0, 0);
  reg(c, 0x16fe00, "a version of the SoC's (16fe00)", 0x00010000, 0);
  // (The firmware leaves one, of the SoC's, each time: bit 16.)
  reg(c, 0x100174, "DEV_ERR_STAT_FATAL", 0, ONES)->write = error_write;
  reg(c, 0x100178, "DEV_ERR_STAT_NONFATAL", 0x00010000, ONES)->write = error_write;
  reg(c, 0x10017c, "DEV_ERR_STAT_CORRECTABLE", 0, ONES)->write = error_write;

  reg(c, 0x1083a0, "SG_TILE_ADDR_RANGE", BIT(31) | (u32)(VRAM / GIB) << 8 | 1, 0);
  reg(c, 0x1080c0, "DSMBASE", (u32)VRAM_DSM, 0);
  reg(c, 0x1080c4, "DSMBASE (upper)", (u32)(VRAM_DSM >> 32), 0);
  // The GGTT's entries take 8 MiB (7:6), and stolen memory 40 (15:8, by steps of 4 from f0 on).
  reg(c, 0x108040, "GGC", 0xf9c0, 0);
  reg(c, 0x108100, "GSMBASE", (u32)VRAM_GSM, 0);
  reg(c, 0x108104, "GSMBASE (upper)", (u32)(VRAM_GSM >> 32), 0);
  // (9:7 = 3: 8 MiB of WOPCM.)
  reg(c, 0x1082c0, "STOLEN_RESERVED", (u32)(VRAM - 8 * MIB) | 0x21c7, 0);
  reg(c, 0x1082c4, "STOLEN_RESERVED (upper)", (u32)((VRAM - 8 * MIB) >> 32), 0);

  reg(c, 0x138434, "BMG_PACKAGE_TEMPERATURE", 37, 0);
  reg(c, 0x1382c0, "BMG_VRAM_TEMPERATURE", 40, 0);
  // Twelve channels; more would be there on a bigger one.
  for (u32 i = 0; i < 16; i++) {
    static char names[16][32];
    sprintf(names[i], "BMG_VRAM_TEMPERATURE_N(%u)", i);
    reg(c, 0x138260 + i * 4, names[i], i >= 12 ? 0 : (i % 2 != 0 ? 38 : 40) << 8, 0);
  }
  // In units of 50/3 MHz: 400 to 2850 MHz.
  reg(c, 0x138000, "MTL_RP_STATE_CAP", 24 << 16 | 171, 0);
  reg(c, 0x138008, "MTL_GT_RPA_FREQUENCY", 171, 0);
  reg(c, 0x13800c, "MTL_GT_RPE_FREQUENCY", 24, 0);
  reg(c, 0x1381a8, "GT0_PERF_LIMIT_REASONS", 0, 0);
  reg(c, 0x138030, "MTL_MEDIA_PERF_LIMIT_REASONS", 0, 0);
  // The media GT's: 400 to 2000 MHz. (A guess.)
  reg(c, 0x138020, "MTL_MEDIAP_STATE_CAP", 24 << 16 | 90, 0);
  reg(c, 0x138028, "MTL_MPA_FREQUENCY", 120, 0);
  reg(c, 0x13802c, "MTL_MPE_FREQUENCY", 24, 0);
  // How long the GTs have slept, in 1.28 us.
  reg(c, 0x138108, "GT_GFX_RC6", 0, 0)->read = slept_read;
  reg(c, 0x138048, "MTL_MEDIA_MC6", 0, 0)->read = slept_read;

  reg(c, 0x138124, "PCODE_MAILBOX", 0, ONES)->write = pcode_write;
  reg(c, 0x138128, "PCODE_DATA0", 1, ONES)->write = pcode_data_write;
  reg(c, 0x13812c, "PCODE_DATA1", 0, ONES)->write = pcode_data_write;
  soc_new(c);
  csc_new(c);
}

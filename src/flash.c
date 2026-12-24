// The card's flash, as its controller's registers give it: an address, and a
// read or a write of what's there. Display drivers look for the VBT that way,
// in the option ROM (Linux's i915/display/intel_rom.c), and Linux has it as a
// device to be updated (xe/xe_nvm.c, drivers/mtd/devices/mtd_intel_dg.c).
//
// Only the option ROM is here, and as much of the descriptor, region 0, as
// says so. All writing is told as what it is on a real card, and not done.
#include "b580.h"
#include <string.h>

enum { TRIGGER = 0x102040, UPPER = 0x102044, ADDRESS = 0x102080, REGION = 0x102084, ERASE = 0x102088 };
enum { STATIC_REGIONS = 0x102090, ERRORS = 0x1020b0, OROM_OFFSET = 0x1020c0 };
/** Of the 16 regions (xe_nvm.c). */
enum { DESCRIPTOR = 0, OPTION_ROM = 11 };

/** The descriptor's words. Where things are in the flash is made up: the option ROM's 2 MiB begin at 4 MiB. */
static u32 descriptor(u32 at) {
  switch (at) {
  case 0x10: return 0x0ff0a55a;
  // 7:0 where the masters' rights are, in sixteenths. The CPU's are the fourth: 19:8 which regions it reads, 31:20 which it writes.
  case 0x18: return 0x08;
  case 0x8c: return BIT(8 + DESCRIPTOR) | BIT(8 + OPTION_ROM);
  // A region's first page, and its last (30:16).
  case 0x40 + 4 * DESCRIPTOR: return 0;
  case 0x40 + 4 * OPTION_ROM: return 0x5ffu << 16 | 0x400;
  default: return at >= 0x40 && at < 0x80 ? 0x7fff : ONES;
  }
}
/**
 * 4 bytes of the region that was chosen, from the address that was. Without --rom there's only a "$VBT" with nothing behind it: who
 * looks for the VBT needn't go through 2 MiB of nothing, a word at a time, to learn that there's none.
 */
static u32 fetch(struct card *c, struct reg *r) {
  const u32 region = peek(c, REGION), at = peek(c, ADDRESS) + (r->at - TRIGGER);
  if (region == DESCRIPTOR) return descriptor(at);
  if (region != OPTION_ROM) {
    say(c, NOTE, "region %u of the flash is read: this card has only its option ROM (%u), and the rest is as if erased", region, OPTION_ROM);
    return ONES;
  }
  static const u8 none[8] = "$VBT";
  u64 n;
  const u8 *rom = rom_bytes(c, &n);
  if (rom == NULL) {
    rom = none;
    n = sizeof none;
  }
  u32 v = ONES;
  if (at < n) memcpy(&v, rom + at, n - at < 4 ? n - at : 4);
  return v;
}
/** Nothing goes wrong here: there are no errors, before they're forgotten and after. */
static u32 forget(struct card *c, struct reg *r, u32 now, u32 old) { return 0; }

void flash_new(struct card *c) {
  static const char writes[] = "that writes to the card's flash, where its firmware is, and a real one may never start again";
  struct reg *r = reg(c, TRIGGER, "PRIMARY_SPI_TRIGGER", 0, 0);
  r->read = fetch;
  r->danger = writes;
  r = reg(c, UPPER, "PRIMARY_SPI_TRIGGER (upper)", 0, 0);
  r->read = fetch;
  r->danger = writes;
  reg(c, ERASE, "NVM_ERASE", 0, 0)->danger = "that erases a part of the card's flash, where its firmware is, and a real one may never start again";
  reg(c, ADDRESS, "PRIMARY_SPI_ADDRESS", 0, ONES);
  reg(c, REGION, "PRIMARY_SPI_REGIONID", 0, 0xff);
  // 7:0: the option ROM's. (Which it is on a real card isn't known: xe_nvm.c's number.)
  reg(c, STATIC_REGIONS, "SPI_STATIC_REGIONS", OPTION_ROM, 0);
  reg(c, OROM_OFFSET, "OROM_OFFSET", 0, 0);
  reg(c, ERRORS, "NVM_ACCESS_ERROR", 0, 7)->write = forget;
}

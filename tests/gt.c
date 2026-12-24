// The GT's registers as a driver meets them: forcewake, steering, a reset.
#include "client.h"

static void mcr_write(struct client *k, u32 selector, u32 at, u32 v) {
  check(rd32(k, 0xfd0) == 1, "the steering semaphore isn't to be had");
  wr32(k, 0xfd4, selector);
  wr32(k, at, v);
  wr32(k, 0xfd4, BIT(31));
  wr32(k, 0xfd0, 1);
}
static u32 mcr_read(struct client *k, u32 selector, u32 at) {
  check(rd32(k, 0xfd0) == 1, "the steering semaphore isn't to be had");
  wr32(k, 0xfd4, BIT(31) | selector);
  const u32 v = rd32(k, at);
  wr32(k, 0xfd0, 1);
  return v;
}

int main(void) {
  struct client *k = client_start(NULL);
  client_enable(k);

  // Performance counters are switched off without forcewake, as xe does it when it starts (__xe_oa_init_oa_units): no mistake. On, it's one.
  static const u32 units[4] = {0xdaf4, 0x393194, 0x394194, 0x394994};
  for (u32 i = 0; i < COUNT(units); i++) {
    wr32(k, units[i], 0);
    wr32(k, units[i] + 4, 0x40004000);
  }
  check(!client_said(k, "WRONG"), "xe's way of switching the counters off is called wrong");
  check(client_said(k, "OAG_OACONTROL (daf4) is written without its forcewake domain (GT)"), "there isn't even a note of it");
  // (The first WRONG there is, so it's this one's.)
  wr32(k, 0xdaf4, 1);
  check(client_said(k, "WRONG"), "counters are switched on without forcewake, and nobody minds");
  wr32(k, 0xdb00, 0x40);
  check(client_said(k, "OAG_OAHEADPTR (db00) is written without its forcewake domain (GT)"), "what's only written in use needs it");

  // Asleep it may be, and is said; then it's woken, each domain by itself.
  rd32(k, 0x9120);
  check(client_said(k, "FUSE2 (9120) is read without its forcewake domain (GT)"), "nothing's said of a GT that may sleep");
  wr32(k, 0xa188, 0x00010001);
  check(wait32(k, 0xdfc, 1, 1, 50), "the GT doesn't wake up");
  wr32(k, 0xa278, 0x00010001);
  check(wait32(k, 0xd84, 1, 1, 50), "the render domain doesn't wake up");
  wr32(k, 0x380000 + 0xa188, 0x00010001);
  check(wait32(k, 0x380000 + 0xdfc, 1, 1, 50), "the media GT doesn't wake up");
  check(rd32(k, 0x9120) == 4 && rd32(k, 0x913c) == 0xfffff && rd32(k, 0x9118) == 0x003f00f0, "the fuses");
  check((rd32(k, 0xc60) & 0x1ff) == 24, "its clock is %x", rd32(k, 0xc60));
  const u32 before = rd32(k, 0x2358);
  while (rd32(k, 0x2358) - before < 1000) {}

  // One copy of a register, and all of them.
  check(mcr_read(k, 0, 0xe48c) == 0xffff0020, "ROW_CHICKEN4 is %x", mcr_read(k, 0, 0xe48c));
  mcr_write(k, 2 << 8 | 3, 0xe48c, 0x02000200);
  check(mcr_read(k, 2 << 8 | 3, 0xe48c) == 0xffff0220, "the copy that's written");
  check(mcr_read(k, 2 << 8 | 2, 0xe48c) == 0xffff0020, "the one beside it");
  mcr_write(k, BIT(31), 0xe48c, 0x00800080);
  check(mcr_read(k, 2 << 8 | 3, 0xe48c) == 0xffff02a0 && mcr_read(k, 0, 0xe48c) == 0xffff00a0, "all of them");
  check(!client_said(k, "hasn't"), "a copy isn't there");
  check(mcr_read(k, 5 << 8, 0xe48c) == 0 && client_said(k, "group 5, instance 0, which this card hasn't"), "a sixth group of cores");
  wr32(k, 0xfd0, 1);
  check(client_said(k, "nobody had it"), "the semaphore is given back twice");
  wr32(k, 0xe48c, 0x0200);
  check(client_said(k, "so none does"), "a masked register without a mask");

  // A reset of the GT: what was written is gone, forcewake isn't.
  mcr_write(k, BIT(31), 0x4800, 0xc);
  check(mcr_read(k, 0, 0x4800) == 0xc, "PAT_INDEX(0)");
  wr32(k, 0x941c, 1);
  check(wait32(k, 0x941c, 1, 0, 50), "the reset doesn't end");
  check(mcr_read(k, 0, 0x4800) == 0 && mcr_read(k, 2 << 8 | 3, 0xe48c) == 0xffff0020, "it's as before the reset");
  check(rd32(k, 0xdfc) == 1, "the GT sleeps after its reset");

  // Where an older card's driver would look, and what nobody should touch.
  check(rd32(k, 0x130044) == 0 && client_said(k, "here the GT says that it's awake at dfc"), "nothing's said of an older card's register");
  wr32(k, 0x10100c, 0);
  check(client_said(k, "DANGER") && rd32(k, 0x10100c) == 0x20721, "the flash's protection can be written");

  // What the firmware left of errors, and an interrupt of it.
  check(rd32(k, 0x190010) == BIT(27), "GFX_MSTR_IRQ is %x", rd32(k, 0x190010));
  wr32(k, 0x190008, BIT(31));
  check(client_msi(k, 100), "no interrupt comes");
  wr32(k, 0x190008, 0);
  check(rd32(k, 0x190008) == 1, "DG1_MSTR_TILE_INTR is %x", rd32(k, 0x190008));
  wr32(k, 0x100178, rd32(k, 0x100178));
  check(rd32(k, 0x190010) == 0 && rd32(k, 0x190008) == 0, "the error is still there");
  wr32(k, 0x190008, BIT(31));
  check(!client_msi(k, 10), "an interrupt for nothing");

  // The reset a driver may do: video memory is wiped.
  k->vram[0x5000] = 1;
  wr32(k, 0x101010, rd32(k, 0x101010) | BIT(31));
  check(wait32(k, 0x101010, BIT(31), 0, 100) && wait32(k, 0x101018, BIT(31), BIT(31), 100), "it never ends");
  check(k->vram[0x5000] == 0 && rd32(k, 0xdfc) == 0, "it's as before");
  check((cfg32(k, 4) & 6) == 6, "PCI's command register is lost");
  return client_end(k);
}

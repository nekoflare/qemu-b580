// DMC, the display's microcontrollers: one that puts all of it to sleep and
// wakes it, and one for each pipe. Their programs are taken, and read back as
// they were written (Linux looks: assert_dmc_loaded), but they aren't run: the
// display never sleeps here.
#include "display.h"

bool dmc_loaded(struct card *c) {
  // (Its stack's address, which every program for it sets, and the first word of its memory.)
  return peek(c, 0x8f074) != 0 && peek(c, 0x80000) != 0;
}
void dmc_new(struct card *c) {
  // The main one's memory and registers; then those of pipes A and B; C, D, and all four pipes' registers (0x5f000 + pipe * 0x400).
  dregs(c, 0x80000, 0x10000 / 4, "DMC", 0, 0);
  dregs(c, 0x90000, 0x10000 / 4, "PIPEDMC_AB", 0, 0);
  dregs(c, 0x52000, 0xd000 / 4, "PIPEDMC_CD", 0, 0);
  dregs(c, 0x5f000, 0x1000 / 4, "PIPEDMC", 0, 0);
  dreg(c, 0x45250, "MTL_PIPEDMC_CONTROL", 0, ONES, 0);
}

// DMC, the display's microcontroller, which puts it to sleep and wakes it.
// Its program is taken and isn't run: so the display never sleeps here.
#include "display.h"

enum { MAIN = 0x80000, PIPE_A = 0x5f000 };
bool dmc_loaded(struct card *c) { return peek(c, MAIN) != 0 || peek(c, 0x8f074) != 0; }

void dmc_new(struct card *c) {
  // The main one's program and data, and its other registers (0x80000 to 0x8ffff); then one for each pipe.
  dregs(c, MAIN, 0x4000, "DMC", 0, 0);
}

// Interrupts, from their reasons to the MSI. (To be written: all of this is a stand-in.)
#include "parts.h"

const struct engine_info ENGINE[ENGINES] = {
    [RCS0] = {"rcs0", 0x2000, 0, 0, 0, 0, 0, RENDER},  [BCS0] = {"bcs0", 0x22000, 3, 0, 15, 3, 0, GT},
    [BCS8] = {"bcs8", 0x3ee000, 3, 8, 23, 3, 1, GT},   [CCS0] = {"ccs0", 0x1a000, 5, 0, 4, 4, 0, RENDER},
    [CCS1] = {"ccs1", 0x1c000, 5, 1, 5, 4, 1, RENDER},
};
void irq_new(struct card *c) {}
void irq_reset(struct card *c) {}
void irq_raise(struct card *c, enum source from, u32 reasons) {}
void irq_display(struct card *c, bool pending) {}

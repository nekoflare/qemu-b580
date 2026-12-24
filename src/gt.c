// The GT. (To be written: all of this is a stand-in.)
#include "parts.h"

void gt_new(struct card *c) {}
bool awake(struct card *c, enum domain d) { return true; }
void tlb_forget_ggtt(struct card *c) {}
void tlb_forget(struct card *c, u32 asid, u64 va, u64 size) {}

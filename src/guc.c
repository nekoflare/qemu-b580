// GuC. (To be written: all of this is a stand-in.)
#include "parts.h"

void guc_new(struct card *c) {}
void guc_reset(struct card *c, bool with_gt) {}
void guc_reset_media(struct card *c, bool with_gt) {}
void guc_idle(struct card *c, enum engine e) {}
void guc_off(struct card *c, enum engine e) {}
void guc_fault(struct card *c, enum engine e, u64 va, bool write, const char *why) {}

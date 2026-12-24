// An execution unit's thread. (To be written: all of this is a stand-in.)
#include "parts.h"
#include <string.h>

void eu_new(struct card *c) {}
void eu_begin(struct thread *t) {}
void eu_give(struct thread *t, u32 grf, u32 at, const void *from, u32 n) { memcpy(&t->grf[grf][at], from, n); }
enum ran eu_run(struct card *c, struct thread *t, u64 most) { return STUCK; }
void eu_look(struct card *c) {}
void eu_invalidate(struct card *c) {}

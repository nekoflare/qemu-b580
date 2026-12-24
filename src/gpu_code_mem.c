// Messages to memory, as SPIR-V: what eu_mem.c does.
#include "gpu_code.h"

const char *gc_send_cannot(const struct gc *g, const struct inst *i) {
  if (i->ends && i->function == TO_GATEWAY && i->no_mask && i->predicate == P_NONE) return NULL;
  return "that message isn't translated";
}
void gc_send(struct gc *g, const struct gc_step *s, const struct gc_block *b, u32 k) {}

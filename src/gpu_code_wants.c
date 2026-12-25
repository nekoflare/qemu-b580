// Which registers of a thread are still wanted where it is, by what
// gpu_code_read.c finds out of a program. The runtime asks for the places most
// threads stop at, so that no more than that has to come back of them.
#include "gpu_code.h"
#include <stdlib.h>
#include <string.h>

bool gpu_code_wants(const struct gpu_ask *a, u32 ip, u64 regs[4]) {
  struct gc *const g = calloc(1, sizeof *g);
  struct gpu_made m = {0};
  if (g == NULL || (g->who = calloc(1, sizeof *g->who)) == NULL) bug("no memory for a shader");
  g->a = a;
  g->m = &m;
  g->who->grfs = a->grfs;
  spv_new(&g->s);
  memset(regs, 0, 4 * sizeof *regs);
  bool found = false;
  if (gc_read(g))
    for (u32 n = 0; n < g->blocks_n && !found; n++) {
      const struct gc_block *const b = &g->blocks[n];
      for (u32 k = 0; k < b->count && !found; k++) {
        if (!b->seen || g->steps[b->first + k].ip != ip) continue;
        static _Thread_local u8 live[GC_BYTES];
        gc_wanted_there(g, b, k, live);
        for (u32 i = 0; i < GRFS * GRF_BYTES; i++)
          if (live[i] != 0) regs[i / GRF_BYTES / 64] |= BIT64(i / GRF_BYTES % 64);
        // (Of what isn't a register only flags come back.)
        found = true;
        for (u32 i = ARF0; i < GC_BYTES; i++) found &= live[i] == 0 || (i >= ARF0 + FLAGS && i < ARF0 + FLAGS + 16);
        if (!found) n = g->blocks_n - 1;
      }
    }
  gc_forget(g);
  free(g->who);
  spv_free(&g->s);
  free(g);
  return found;
}

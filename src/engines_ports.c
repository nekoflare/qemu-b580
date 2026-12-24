// An engine's own ports: a driver that hasn't got GuC to do it (Linux's
// xe_execlist.c, force_execlist=1) writes descriptors of contexts to
// RING_EXECLIST_SQ_CONTENTS, the first the one to run now, and has them
// taken by RING_EXECLIST_CONTROL's bit 0. What ran before is taken off, and
// an interrupt says that a context came or went. The status page's reports
// of that aren't written: Linux has them switched off (16021639441).
#include "engines.h"
#include <string.h>

/** GT_CONTEXT_SWITCH_INTERRUPT. */
enum { SWITCHED = BIT(8) };
/** Why a context left: that it was taken off before it was through is bit 1 (GuC 70.72.1 gives it another turn by that one, and by none of
 *  the other nine; i915's gen12 has a number there, 5, and doesn't go by it). */
enum { COMPLETE = 0, PREEMPTED = 2 };
enum { CONTENTS = 0x510, CONTROL = 0x550, GFX_MODE = 0x29c };

static void start(struct card *c, struct engine_state *e) {
  while (e->descriptor == 0 && e->next[0] != 0) {
    const u64 descriptor = e->next[0];
    for (u32 i = 0; i + 1 < COUNT(e->next); i++) e->next[i] = e->next[i + 1];
    e->next[COUNT(e->next) - 1] = 0;
    engine_give(c, e, descriptor, true);
    // Nothing of its space is in the TLBs then: while no engine has a context GuC's own code says at once that an invalidation is done.
    tlb_forget(c, e->space.asid, 0, ~0ull);
  }
}
/** What says so to GuC's own code. `fresh`: by what the ports were just loaded with. */
static void switched(struct card *c, struct engine_state *e, u64 away, bool fresh, bool taken_off) {
  guc_switched(c, e->id, e->descriptor, away, fresh, taken_off ? PREEMPTED : COMPLETE);
}
void engine_ports_next(struct card *c, struct engine_state *e, u64 away, bool taken_off) {
  start(c, e);
  switched(c, e, away, taken_off, taken_off);
  irq_raise(c, (enum source)e->id, SWITCHED);
}

static u32 load(struct card *c, struct reg *r, u32 now, u32 old) {
  struct engine_state *e = r->arg;
  // Bit 1: what's on it is taken off, and nothing comes after it. (GuC's own code has a context switched off by it.)
  if ((now & 2) && !(now & 1)) {
    memset(e->next, 0, sizeof e->next);
    if (e->descriptor != 0) engine_take_off(c, e->id);
    return 0;
  }
  if (!(now & 1)) return 0;
  if (!(own(c, e, GFX_MODE) & BIT(3)))
    say(c, WRONG,
        "%s is given contexts by its ports, and GFX_MODE (%x) has its bit 3 off, which leaves the old way by a ring of "
        "its own on",
        e->info->name, e->info->base + GFX_MODE);
  if (e->descriptor != 0 && !e->by_ports) {
    say(c, WRONG, "%s is given contexts by its ports while GuC has one on it: it's for one of both to do that",
        e->info->name);
    return 0;
  }
  u32 n = 0;
  for (u32 i = 0; i < COUNT(e->next); i++) {
    const u64 d = own(c, e, CONTENTS + i * 8) | (u64)own(c, e, CONTENTS + 4 + i * 8) << 32;
    own_set(c, e, CONTENTS + i * 8, 0);
    own_set(c, e, CONTENTS + 4 + i * 8, 0);
    if (d & 1) e->next[n++] = d;
  }
  for (u32 i = n; i < COUNT(e->next); i++) e->next[i] = 0;
  if (n == 0)
    say(c, WRONG, "%s's ports are loaded, and there's no context in them that's valid (a descriptor's bit 0)",
        e->info->name);
  if (e->descriptor == 0) {
    start(c, e);
    if (e->descriptor != 0) switched(c, e, 0, true, false);
  }
  else if (n > 0 && (u32)e->next[0] >> 12 == (u32)e->descriptor >> 12) {
    // The one that's there: only its tail is new.
    for (u32 i = 0; i + 1 < COUNT(e->next); i++) e->next[i] = e->next[i + 1];
    engine_look(c, e->id);
    switched(c, e, e->descriptor, true, true);
  } else engine_take_off(c, e->id);
  return 0;
}

void engine_ports_new(struct card *c) {
  for (enum engine id = 0; id < ENGINES; id++) {
    struct engine_state *e = state_of(c, id);
    for (u32 i = 0; i < COUNT(e->next); i++) {
      reg(c, e->info->base + CONTENTS + i * 8, "RING_EXECLIST_SQ_CONTENTS_LO", 0, ONES)->domain = e->info->domain;
      reg(c, e->info->base + CONTENTS + 4 + i * 8, "RING_EXECLIST_SQ_CONTENTS_HI", 0, ONES)->domain = e->info->domain;
    }
    struct reg *r = reg(c, e->info->base + CONTROL, "RING_EXECLIST_CONTROL", 0, ONES);
    r->domain = e->info->domain;
    r->write = load;
    r->arg = e;
  }
}

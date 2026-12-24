// SLPC, GuC's own management of the GT's clock (abi/guc_actions_slpc_abi.h,
// xe_guc_pc.c). It's asked by HOST2GUC_PC_SLPC_REQUEST (3003): {event 15:8,
// its arguments' number 7:0}, then those; and says what it does in a shared
// page the host gave it with RESET (event 0). By itself a B580's would run
// at 400 to 4250 MHz; Linux and TypeScriptOS's driver bring that down to the
// fuses' 2850 at most, and up to 1200 at least (card-facts boots-2). The
// clock goes to the most while engines are busy, and to the least (or the
// efficient one) when they aren't, as MTL_MIRROR_TARGET_WP1 shows.
#include "guc.h"
#include <string.h>

enum { SHARED_BYTES = 8192, GLOBAL_STATE = 4, TASK_STATUS = 128, TASK_FREQ = 132 };
enum { RUNNING = 3 };
/** Its own bounds, in units of 50/3 MHz: 4250 MHz (8 bits' most) and RPn. */
enum { SLPC_MOST = 255 };
enum { PARAM_MIN = 6, PARAM_MAX = 7, PARAM_IGNORE_EFFICIENT = 28, PARAMS = 32 };

void slpc_reset(struct uc *u) { memset(&u->slpc, 0, sizeof u->slpc); }

/** The fuses (MTL_RP_STATE_CAP, the media GT's MTL_MEDIAP_STATE_CAP: RP0 8:0, RPn 24:16) and the efficient one (MTL_GT_RPE_FREQUENCY, MTL_MPE_FREQUENCY). */
static u32 fused(struct uc *u, int which) {
  const struct reg *cap = reg_find(u->c, u->gt ? 0x138020 : 0x138000), *rpe = reg_find(u->c, u->gt ? 0x13802c : 0x13800c);
  if (which == 0) return cap != NULL ? FIELD(cap->value, 8, 0) : 171;
  if (which == 1) return cap != NULL ? FIELD(cap->value, 24, 16) : 24;
  return rpe != NULL ? rpe->value & 0x1ff : 24;
}

static void clock(struct uc *u, bool busy) {
  struct slpc *s = &u->slpc;
  u32 raw = busy ? s->most : s->ignore_efficient ? s->least : (s->least > s->efficient ? s->least : s->efficient);
  // (Above RP0 is overclocking: without a higher limit from the card's own firmware it stays at RP0.)
  if (raw > fused(u, 0)) raw = fused(u, 0);
  struct reg *r = reg_find(u->c, u->base + 0xc60);
  if (r != NULL) r->value = (r->value & ~0x1ffu) | raw;
  // (And what's asked for, as SLPC asks it: RPNSWREQ 31:23, which Linux reads as the current one.)
  r = reg_find(u->c, u->base + 0xa008);
  if (r != NULL) r->value = (r->value & 0x7fffff) | raw << 23;
}
void slpc_busy(struct uc *u, bool busy) {
  if (u->slpc.started) clock(u, busy);
}

static void running(struct uc *u, u32 at) {
  const u32 state = RUNNING;
  if (u->slpc.started && u->slpc.at == at) ggtt_write(u->c, at + GLOBAL_STATE, &state, 4, uc_name(u));
}

static u32 mhz(u32 raw) { return raw * 50 / 3; }

void slpc_message(const struct asked *a) {
  struct uc *u = a->u;
  struct card *c = u->c;
  struct slpc *s = &u->slpc;
  if (a->n < 2) return asked_no(a, E_PARAMETER, "it's %u words: the event (word 1), then its arguments", a->n);
  const u32 event = FIELD(a->w[1], 15, 8), argc = a->w[1] & 0xff;
  if (FIELD(a->w[0], 27, 16) != 0) return asked_no(a, E_PARAMETER, "word 0's bits 27:16 are to be 0");
  if (a->n != 2 + argc)
    return asked_no(a, E_PARAMETER, "word 1 says %u arguments, and %u words follow it", argc, a->n - 2);
  if (!(u->features & BIT(2)))
    return asked_no(a, E_UNSUPPORTED, "it was started without SLPC (GUC_CTL_FEATURE bit 2)");
  if (event == 0) {
    if (argc != 2 || a->w[3] != 0)
      return asked_no(a, E_PARAMETER, "RESET is 2 arguments: the shared data's GGTT address, and 0 (xe_guc_pc.c "
                      "pc_action_reset)");
    u32 size;
    if (!ggtt_read(c, a->w[2], &size, 4, "GuC (SLPC's shared data)") ||
        (a->w[2] + SHARED_BYTES - 1) / PAGE != a->w[2] / PAGE + 1 || !(ggtt_entry_read(c, (a->w[2] + SHARED_BYTES - 1) / PAGE) & 1))
      return asked_no(a, E_GGTT, "its shared data (%08x) isn't 8 KiB in the GGTT", a->w[2]);
    if (size != SHARED_BYTES)
      return asked_no(a, E_SIZE, "its shared data's header says %u bytes: Linux writes 8192 there first (xe_guc_pc.c "
                      "xe_guc_pc_start)", size);
    *s = (struct slpc){.started = true, .at = a->w[2], .most = SLPC_MOST, .least = fused(u, 1), .efficient = fused(u, 2)};
    asked_ok(a, 0);
    // RUNNING within some ms (Linux waits 5: SLPC_RESET_TIMEOUT_MS).
    uc_later(u, uc_scaled(u, 2 * MS), running, a->w[2]);
    clock(u, false);
    return;
  }
  if (!s->started) return asked_no(a, E_INVALID_STATE, "SLPC wasn't reset (event 0) with its shared data");
  switch (event) {
  case 1:
    s->started = false;
    return asked_ok(a, 0);
  case 2:
  case 3:
  case 4: return asked_ok(a, 0);
  case 5: {
    if (argc != 2 || a->w[2] != s->at)
      return asked_no(a, E_PARAMETER, "QUERY_TASK_STATE is 2 arguments: the shared data's address (%08x), and 0", s->at);
    // The status (GTPERF and DCC's tasks on) and its bounds: max 7:0, min 15:8, and the slice's the same.
    const u32 w[2] = {BIT(0) | BIT(11), s->most | s->least << 8 | s->most << 16 | s->least << 24};
    ggtt_write(c, s->at + TASK_STATUS, w, sizeof w, uc_name(u));
    return asked_ok(a, 0);
  }
  case 6:
  case 7: {
    if (argc != (event == 6 ? 2u : 1u))
      return asked_no(a, E_PARAMETER, "%s is %u arguments", event == 6 ? "PARAMETER_SET" : "PARAMETER_UNSET",
                      event == 6 ? 2 : 1);
    const u32 id = a->w[2], v = event == 6 ? a->w[3] : 0;
    if (id >= PARAMS) return asked_no(a, E_PARAMETER, "word 2 is parameter %u: SLPC has 0 to 28 (abi/guc_actions_slpc_abi.h)", id);
    if (event == 7) {
      s->set &= ~BIT(id);
      if (id == PARAM_MAX) s->most = SLPC_MOST;
      if (id == PARAM_MIN) s->least = fused(u, 1);
      if (id == PARAM_IGNORE_EFFICIENT) s->ignore_efficient = false;
      return asked_ok(a, 0);
    }
    const u32 raw = (v * 3 + 25) / 50;
    if (id == PARAM_MAX) {
      if (raw > SLPC_MOST || raw < fused(u, 1))
        return asked_no(a, E_PARAMETER, "word 3 is %u MHz as the most: it's %u to %u", v, mhz(fused(u, 1)), mhz(SLPC_MOST));
      if (raw > fused(u, 0))
        say(c, NOTE, "%s's SLPC is to run at %u MHz at most, above the fuses' %u: it doesn't get there", uc_name(u), v,
            mhz(fused(u, 0)));
      s->most = raw;
      if (s->least > s->most) s->least = s->most;
    } else if (id == PARAM_MIN) {
      if (raw < fused(u, 1) || raw > s->most)
        return asked_no(a, E_PARAMETER, "word 3 is %u MHz as the least: it's %u to the most, %u", v, mhz(fused(u, 1)),
                        mhz(s->most));
      s->least = raw;
    } else if (id == PARAM_IGNORE_EFFICIENT)
      s->ignore_efficient = v != 0;
    s->params[id] = v;
    s->set |= BIT(id);
    asked_ok(a, 0);
    return clock(u, false);
  }
  default: return asked_no(a, E_PARAMETER, "word 1's event is %u: SLPC's are 0 to 7", event);
  }
}

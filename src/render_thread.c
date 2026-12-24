// A shader's threads, whatever stage they're of: where its code, its surfaces
// and constants are, by the state, and how one is run (eu.c does that).
#include "render.h"
#include <stdio.h>
#include <stdlib.h>

/** Of the packets that say the same of each stage (3DSTATE_VS, HS, DS, GS, PS), where. The fragment shader's kernels are render_pixel.c's. */
static const struct {
  const char *kind;
  u32 op, kernel, slots, scratch, vector_mask, start, alternate;
  /** 3DSTATE_BINDING_TABLE_POINTERS_ and 3DSTATE_SAMPLER_STATE_POINTERS_, from the vertex shader's on. */
  u32 table;
} STAGE[STAGES] = {
    [VERTEX] = {"vertex shader", OP_VS, VS_KernelStartPointer, VS_BindingTableEntryCount, VS_ScratchSpaceBuffer, VS_VectorMaskEnable,
                VS_DispatchGRFStartRegisterForURBData, VS_FloatingPointMode, 0},
    [HULL] = {"hull shader", OP_HS, HS_KernelStartPointer, HS_BindingTableEntryCount, HS_ScratchSpaceBuffer, HS_VectorMaskEnable,
              HS_DispatchGRFStartRegisterForURBData, HS_FloatingPointMode, 1},
    [DOMAIN_] = {"domain shader", OP_DS, DS_KernelStartPointer, DS_BindingTableEntryCount, DS_ScratchSpaceBuffer, DS_VectorMaskEnable,
                 DS_DispatchGRFStartRegisterForURBData, DS_FloatingPointMode, 2},
    [GEOMETRY] = {"geometry shader", OP_GS, GS_KernelStartPointer, GS_BindingTableEntryCount, GS_ScratchSpaceBuffer, GS_VectorMaskEnable,
                  GS_DispatchGRFStartRegisterForURBData, GS_FloatingPointMode, 3},
    [PIXEL] = {"pixel shader", OP_PS, PS_KernelStartPointer0, PS_BindingTableEntryCount, PS_ScratchSpaceBuffer, PS_VectorMaskEnable,
               PS_DispatchGRFStartRegisterForConstantSetupData0, PS_FloatingPointMode, 4},
};

bool shader_of(struct worker *w, struct shader *s, enum engine engine, u32 stage) {
  const struct state *st = &w->x->state;
  const u32 *base = packet(st, OP_SBA), *pool = packet(st, OP_POOL), *p = packet(st, STAGE[stage].op);
  u8 *const push = s->push;
  memset(s, 0, sizeof *s);
  s->push = push;
  s->kind = STAGE[stage].kind;
  s->surfaces = get(base, SBA_SurfaceStateBaseAddress);
  s->bindless = get(base, SBA_BindlessSurfaceStateBaseAddress);
  s->dynamic = get(base, SBA_DynamicStateBaseAddress);
  s->instructions = get(base, SBA_InstructionBaseAddress) + get(p, STAGE[stage].kernel);
  s->binding_table = get(pool, POOL_BindingTablePoolBaseAddress) + get(packet(st, OP_BTP + STAGE[stage].table), BTP_PointerToVSBindingTable);
  s->r0_3 = (u32)get(packet(st, OP_SSP + STAGE[stage].table), SSP_PointerToVSSamplerState);
  s->samplers = s->dynamic + s->r0_3;
  s->slots = (u32)get(p, STAGE[stage].slots);
  s->r0_5 = (u32)get(p, STAGE[stage].scratch) << 10;
  s->vector_mask = on(p, STAGE[stage].vector_mask);
  s->start = (u32)get(p, STAGE[stage].start);
  // (Rounding is to the nearest unless the state says else, denormals are the shader's to say: cr0's bits 5:4.)
  s->cr0 = on(p, STAGE[stage].alternate) ? 1 : 0;
  if (stage == PIXEL) s->cr0 |= (u32)get(p, PS_RoundingMode) << 4 | (on(p, PS_SinglePrecisionDenormalMode) ? 0x80 : 0);
  // Constants: the buffers there are, one after the other.
  u32 at = 0;
  for (u32 b = 0; b < 4; b++) {
    const u32 bytes = st->push[stage].units[b] * 32;
    if (bytes == 0) continue;
    if (at + bytes > PUSH_MOST) {
      say(w->x->c, WRONG, "%s: more than %u bytes of constants are pushed into the %s", w->x->job.who, PUSH_MOST, s->kind);
      break;
    }
    if (!reach_read(&w->reach, st->push[stage].at[b], s->push + at, bytes)) return false;
    at += bytes;
  }
  s->push_grfs = (at + GRF_BYTES - 1) / GRF_BYTES;
  if (at % GRF_BYTES != 0) memset(s->push + at, 0, GRF_BYTES - at % GRF_BYTES);
  return true;
}

void grf_given(struct thread *t, u32 n, u32 count) {
  for (u32 i = n; i < n + count && i < GRFS; i++) t->written[i] = ~0ull;
}

static bool unit_missing(struct card *c, struct thread *t, const struct message *m) {
  say(c, UNKNOWN, "%s: a %s sends a message to unit %u (descriptor %08x), which isn't there for it", t->job->who, t->kind, m->sfid,
      m->descriptor);
  return false;
}
struct thread *thread_begin(struct worker *w, struct thread *t, const struct shader *s, u32 number, u32 lanes) {
  t->job = &w->x->job;
  t->kind = s->kind;
  t->instructions = s->instructions;
  t->grfs = GRFS;
  t->lanes = lanes;
  memset(t->sr0, 0, sizeof t->sr0);
  t->cr0 = s->cr0;
  t->number = number;
  t->surfaces = s->surfaces;
  t->bindless = s->bindless;
  t->binding_table = s->binding_table;
  t->slm = NULL;
  t->slm_bytes = 0;
  t->urb_bytes = NULL;
  t->urb_size = 0;
  t->urb = t->pixel = t->gateway = t->rays = unit_missing;
  t->sampler = sampler_message;
  t->typed = typed_message;
  t->notified = 0;
  eu_begin(t);
  memset(t->written, 0, sizeof t->written);
  u32 *r0 = grf_words(t, 0);
  memset(r0, 0, GRF_BYTES);
  r0[3] = s->r0_3;
  r0[5] = s->r0_5 | (number & 0x3ff);
  grf_given(t, 0, 1);
  // Constants, from its first register on that's for them.
  if (s->push_grfs > 0 && s->start + s->push_grfs <= GRFS) {
    memcpy(t->grf[s->start], s->push, s->push_grfs * GRF_BYTES);
    grf_given(t, s->start, s->push_grfs);
  }
  return t;
}

/** How many instructions are done before it's asked whether to go on, and how many a thread may have in all. */
enum { TURN = 4096, THREAD_MOST = 400 * 1000 * 1000 };
bool thread_run(struct worker *w, struct thread *t, bool *waits) {
  if (waits != NULL) *waits = false;
  for (;;) {
    if (!pool_goes_on(w)) return false;
    switch (eu_run(w->x->c, t, TURN)) {
    case ENDED:
      w->x->c->threads++;
      w->x->c->instructions += t->ran;
      return !w->reach.faulted || pool_goes_on(w);
    case WAITS:
      if (waits != NULL) {
        *waits = true;
        return true;
      }
      say(w->x->c, WRONG, "%s: a %s waits at a barrier, and it's not in a group", w->x->job.who, t->kind);
      pool_fault(w, 0, false, "a thread waits for ever");
      return false;
    case RUNS:
      if (t->ran < THREAD_MOST) break;
      say(w->x->c, WRONG, "%s: a %s's thread has run %llu instructions and doesn't end: the card hangs, and GuC resets the engine",
          w->x->job.who, t->kind, (unsigned long long)t->ran);
      pool_fault(w, 0, false, "a shader doesn't end");
      return false;
    default:
      // (Why was said, with the instruction.)
      if (t->faulted) pool_fault(w, t->fault, t->writing, "a shader's message met an address that isn't there");
      else pool_fault(w, 0, false, "a shader's thread is stuck");
      return false;
    }
  }
}

// ---------------------------------------------------------------- surfaces

void surfaces_forget(struct worker *w) {
  for (u32 i = 0; i < COUNT(w->surfaces->seen); i++) w->surfaces->seen[i].at = 0;
}
bool read_once(struct worker *w, const struct surface *s, u32 z, u32 level) {
  // (Which of `seen` it's in.)
  const u32 i = (u32)(((const u8 *)s - (const u8 *)&w->surfaces->seen[0].s) / (ptrdiff_t)sizeof w->surfaces->seen[0]);
  const u64 now = (u64)z << 8 | (level + 1);
  if (i < COUNT(w->surfaces->seen) && w->surfaces->seen[i].noted == now) return false;
  if (i < COUNT(w->surfaces->seen)) w->surfaces->seen[i].noted = now;
  return true;
}
void written_to_once(struct worker *w, const struct surface *s, u32 z, u32 level) {
  if (read_once(w, s, z, level)) written_to(w->x, s, z, level);
}
enum { BINDLESS = 252 };
const struct surface *surface_by(struct worker *w, const struct shader *s, const struct message *m, u32 slot, const char *what) {
  struct card *c = w->x->c;
  u64 at;
  if (slot == BINDLESS || m->bindless) {
    // The offset is the extended descriptor's, whole, or its upper 20 bits, in states (ExBSO: brw_lower_logical_sends.cpp).
    const u32 offset = m->bindless ? m->extended & ~63u : m->extended >> 12 << 6;
    at = s->bindless + offset;
  } else {
    u32 offset;
    if (slot >= 240) {
      say(c, WRONG, "%s: a %s's %s names slot %u of the binding table, which is none (240 is the most)", w->x->job.who, s->kind, what, slot);
      return NULL;
    }
    if (!reach_read(&w->reach, s->binding_table + slot * 4, &offset, 4)) return NULL;
    if (offset % 64 != 0) {
      say(c, WRONG, "%s: slot %u of the %s's binding table has %08x: surface states are at multiples of 64", w->x->job.who, slot, s->kind,
          offset);
      offset &= ~63u;
    }
    at = s->surfaces + offset;
  }
  return surface_in(w, s, at, what);
}
const struct surface *surface_in(struct worker *w, const struct shader *s, u64 at, const char *what) {
  struct card *c = w->x->c;
  const u32 i = (u32)(at / 64 ^ at / 4096) % COUNT(w->surfaces->seen);
  if (w->surfaces->seen[i].at == at + 1) return w->surfaces->seen[i].good ? &w->surfaces->seen[i].s : NULL;
  u32 state[16];
  if (!reach_read(&w->reach, at, state, sizeof state)) return NULL;
  if (w->surfaces->seen[i].last == at + 1 && w->surfaces->seen[i].good && !w->surfaces->seen[i].s.odd &&
      memcmp(w->surfaces->seen[i].state, state, sizeof state) == 0) {
    // (As an earlier draw had it.)
    w->surfaces->seen[i].at = at + 1;
    w->surfaces->seen[i].noted = 0;
    return &w->surfaces->seen[i].s;
  }
  char who[96];
  snprintf(who, sizeof who, "%s: a %s's %s", w->x->job.who, s->kind, what);
  bool nothing = true;
  for (int k = 0; k < 16; k++) nothing &= state[k] == 0;
  w->surfaces->seen[i].at = w->surfaces->seen[i].last = at + 1;
  w->surfaces->seen[i].noted = 0;
  w->surfaces->seen[i].good = false;
  memcpy(w->surfaces->seen[i].state, state, sizeof state);
  if (nothing) {
    say(c, WRONG, "%s: its surface's state (at %llx) is all 0: nothing's bound there", who, (unsigned long long)at);
    return NULL;
  }
  static _Thread_local u64 stamps;
  w->surfaces->seen[i].good = surface_of(c, &w->surfaces->seen[i].s, state, who);
  w->surfaces->seen[i].s.stamp = ++stamps;
  return w->surfaces->seen[i].good ? &w->surfaces->seen[i].s : NULL;
}

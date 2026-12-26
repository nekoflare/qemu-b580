// Registers, as commands reach them. A ring, and a batch by the GGTT, may
// write any; a program's batch (by its own address space) those that its
// context has for it, and those the kernel put into the engine's
// RING_FORCE_TO_NONPRIV (Linux's xe_reg_whitelist.c). What it writes to
// others is lost without a word on the card. Which are a context's own is
// from what Mesa writes in its batches; the hardware's list isn't public.
#include "engines.h"
#include "gt.h"

/** Bits 17 and 19 of a command, or its like: offsets are the engine's own. */
u32 engine_offset(const struct engine_state *e, u32 at, bool of_engine) {
  at &= 0x7ffffc;
  if (!of_engine) return at;
  // Images have whole addresses with bit 19, one engine's for all of its class: so it's no sum. xe_lrc.c,
  // set_offsets().
  if (is_media(e)) return e->info->base + (at & (at >= 0x1c0000 ? 0x3fff : 0xffff));
  return e->info->base + (at & 0x1fff);
}

enum may { YES, NO, NOBODY_KNOWS };
struct range {
  u16 from, to;
  bool written;
};
/** Offsets from the engine's base that a program's batch reads, and may write. */
static const struct range PROGRAMS[] = {
    {0x0c0, 0x0c0, true},  // INSTPM
    {0x0d8, 0x0d8, true},  // CS_DEBUG_MODE2
    {0x200, 0x204, true},  // BCS_SWCTRL, BLIT_CCTL
    {0x21c, 0x21c, true},  // (nobody's name for it: Windows' driver sets it to 1, and a real card takes that)
    {0x290, 0x294, true},  // CS_INVOCATION_COUNT
    {0x300, 0x354, true},  // the pipeline's counts
    {0x358, 0x35c, false}, // RING_TIMESTAMP
    {0x3a8, 0x3ac, false}, // RING_CTX_TIMESTAMP
    {0x3bc, 0x3bc, true},  // MI_PREDICATE_RESULT_2
    {0x400, 0x454, true},  // MI_PREDICATE_..., 3DPRIM_...
    {0x500, 0x508, true},  // GPGPU_DISPATCHDIM...
    {0x580, 0x580, true},  // CS_CHICKEN1
    {0x600, 0x67c, true},  // the general registers
    {0x690, 0x698, true},  // 3DPRIM_XP...
    {0x6d8, 0x6f4, true},  // the mesh pipeline's counts, 3DMESH_TG_COUNT
};
/** The same of render's that aren't at its base. */
static const struct range RENDERS[] = {
    {0x4400, 0x4414, true}, {0x5200, 0x528c, true}, {0x6204, 0x6208, true}, {0x6604, 0x6604, true},
    {0x7000, 0x7018, true}, {0x7300, 0x7304, true}, {0x731c, 0x731c, true},
};
static enum may program_may(struct card *c, const struct engine_state *e, u32 at, bool write) {
  const u32 off = at - e->info->base;
  for (u32 i = 0; i < 12; i++) {
    const u32 v = own(c, e, 0x4d0 + i * 4), size = 4u << (2 * (v & 3)), access = FIELD(v, 29, 28);
    if ((v & 0x3fffffc) == 0 || (at & ~(size - 1)) != (v & 0x3fffffc & ~(size - 1))) continue;
    if (access != 0 && access != (write ? 2u : 1u)) continue;
    return v & BIT(30) ? NO : YES;
  }
  for (u32 i = 0; i < COUNT(PROGRAMS); i++)
    if (off >= PROGRAMS[i].from && off <= PROGRAMS[i].to) return !write || PROGRAMS[i].written ? YES : NO;
  // (Any engine's: another's as little as its own.)
  for (enum engine i = 0; i < ENGINES; i++)
    if (at >= ENGINE[i].base && at < ENGINE[i].base + 0x1000) return NO;
  if ((at >= 0x4400 && at < 0x4600)) return YES;
  if (is_render(e))
    for (u32 i = 0; i < COUNT(RENDERS); i++)
      if (at >= RENDERS[i].from && at <= RENDERS[i].to) return YES;
  // (FF_MODE, VFLSKPD: Linux lets programs at these for a workaround, 14024997852, so they can't by themselves.)
  if (at == 0x6210 || at == 0x62a8) return NO;
  return NOBODY_KNOWS;
}

static enum may may(struct card *c, const struct engine_state *e, u32 at, bool write) { return privileged(e) ? YES : program_may(c, e, at, write); }

/** The tiled resources' of engines that share the offsets of another: 4400, 4480 and 4580 are a class's. */
static u32 *tiled(struct engine_state *e, u32 at) {
  const u32 from = is_copy(e) ? 0x4480 : is_compute(e) ? 0x4580 : 0x4400;
  return !is_media(e) && at >= from && at < from + 0x18 ? &e->trtt[(at - from) / 4] : NULL;
}
static const char *name_of(const struct reg *r) { return r != NULL ? r->name : "a register nobody knows here"; }

u32 engine_get(struct card *c, struct engine_state *e, u32 at) {
  const struct reg *found = reg_find(c, at);
  struct reg *r = reg_find(c, at);
  const u32 off = at - e->info->base;
  if (may(c, e, at, false) == NO) {
    engine_say(
        c, e, WRONG,
        "reads %s (%x), which a program's batch may not: it gets 0 (the kernel lets it by RING_FORCE_TO_NONPRIV)",
        name_of(found), at);
    return 0;
  }
  const u32 *t = tiled(e, at);
  if (t != NULL) return *t;
  if (off == 0x3a8 || off == 0x3ac) return (u32)(engine_clock(c, e) >> (off == 0x3ac ? 32 : 0));
  if (r == NULL) {
    engine_say(c, e, UNKNOWN, "reads a register at %x, which this card doesn't know: it's 0", at);
    return 0;
  }
  if (off < 0x1000) engine_show(c, e);
  if (r->steering != UNSTEERED) {
    // CS_MMIO_GROUP_INSTANCE_SELECT: a selector of the engine's own, for its reads.
    const u32 s = own(c, e, 0xcc);
    if (s & BIT(30) && !gt_copy_there(r->steering, FIELD(s, 29, 23), FIELD(s, 22, 16))) {
      engine_say(c, e, WRONG,
                 "reads %s (%x) of group %u, instance %u (CS_MMIO_GROUP_INSTANCE_SELECT is %08x), which this card "
                 "hasn't: it's 0",
                 r->name, at, FIELD(s, 29, 23), FIELD(s, 22, 16), s);
      return 0;
    }
  }
  return r->read != NULL ? r->read(c, r) : peek(c, at);
}

void engine_set(struct card *c, struct engine_state *e, u32 at, u32 v) {
  struct reg *r = reg_find(c, at);
  const u32 off = at - e->info->base;
  switch (may(c, e, at, true)) {
  case NO:
    return engine_say(c, e, WRONG,
                      "writes %08x to %s (%x), which a program's batch may not: nothing happens (the kernel lets it by "
                      "RING_FORCE_TO_NONPRIV)",
                      v, name_of(r), at);
  case NOBODY_KNOWS:
    if (r != NULL)
      engine_say(c, e, NOTE, "writes %08x to %s (%x) from a program's batch: whether it may isn't known here", v,
                 r->name, at);
    break;
  case YES: break;
  }
  u32 *t = tiled(e, at);
  if (t != NULL) {
    if (at % 0x80 == 0 && (v & 1))
      engine_say(c, e, UNKNOWN, "switches tiled resources' own tables on (TRTT_CR): they aren't looked at here");
    *t = v;
  }
  if (r == NULL)
    return engine_say(c, e, UNKNOWN, "writes %08x to a register at %x, which this card doesn't know", v, at);
  if (r->danger != NULL) return engine_say(c, e, DANGER, "writes %08x to %s (%x): %s", v, r->name, at, r->danger);
  switch (off) {
  case 0x30:
  case 0x34:
  case 0x38:
  case 0x3c:
  case 0x244:
    return engine_say(c, e, WRONG, "writes %08x to %s (%x) of the ring it's read from: that's no way to change it", v,
                      r->name, at);
  case 0x3a8:
  case 0x3ac: {
    const u64 now = engine_clock(c, e);
    e->clock = off == 0x3a8 ? (now & ~0xffffffffull) | v : (now & 0xffffffffull) | (u64)v << 32;
    e->since = gt_ticks(c);
    return;
  }
  }
  if (r->bits == 0) return engine_say(c, e, NOTE, "writes %08x to %s (%x), which can only be read", v, r->name, at);
  // (A 0 asks for nothing: Mesa's anv begins its contexts with one to CS_CHICKEN1.)
  if (r->masked && v == 0)
    return engine_say(c, e, NOTE, "writes 0 to %s (%x), which changes none of its bits: the upper 16 say which", r->name, at);
  if (r->masked && v >> 16 == 0)
    return engine_say(c, e, WRONG,
                      "writes %08x to %s (%x): its upper 16 bits say which of the lower ones change, so none does", v,
                      r->name, at);
  const u32 changed = r->masked ? r->bits & v >> 16 : r->bits, old = peek(c, at),
            now = (old & ~changed) | (v & changed);
  // (All copies of one that has some: a command has no other way.)
  poke(c, at, now);
  if (r->write != NULL) poke(c, at, r->write(c, r, now, old));
}

bool engine_programs(struct card *c, const struct engine_state *e, u32 at) { return program_may(c, e, at, true) == YES; }
u32 engine_reg_commands(struct card *c, struct engine_state *e, u32 *to, u32 room) {
  u32 n = 0;
  // Tiled resources' own tables: what switches them on (the first) comes last.
  const u32 tiled = 0x4400 + (is_copy(e) ? 0x80 : is_compute(e) ? 0x180 : 0);
  for (u32 i = 1; i <= 6 && !is_media(e); i++) {
    const u32 k = i % 6;
    if (e->trtt[k] == 0) continue;
    if (n + 3 > room) bug("a context's registers are %u words of commands", n);
    to[n++] = 0x11000001, to[n++] = tiled + k * 4, to[n++] = e->trtt[k];
  }
  if (e->fence[0] | e->fence[1]) to[n++] = 0x61090001, to[n++] = e->fence[0], to[n++] = e->fence[1];
  for (u32 k = 0; k < COUNT(PROGRAMS) + COUNT(RENDERS); k++) {
    const bool own_one = k < COUNT(PROGRAMS);
    const struct range *range = own_one ? &PROGRAMS[k] : &RENDERS[k - COUNT(PROGRAMS)];
    if (!range->written || (!own_one && (!is_render(e) || range->from == 0x4400))) continue;
    for (u32 at = range->from; at <= range->to; at += 4) {
      const u32 reg = own_one ? e->info->base + at : at;
      const struct reg *r = reg_find(c, reg);
      if (r == NULL || r->bits == 0 || peek(c, reg) == r->reset) continue;
      if (n + 3 > room) bug("a context's registers are %u words of commands", n);
      to[n++] = 0x11000001;
      to[n++] = reg;
      to[n++] = r->masked ? 0xffff0000 | peek(c, reg) : peek(c, reg);
    }
  }
  return n;
}

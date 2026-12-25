// The table of registers: BAR 0's first 8 MiB. Whoever has a register
// defines it (reg()), and says what happens when it's read or written. Here
// is what goes for all of them: forcewake, steering, masked writes, and what's
// said when nobody has one.
#include "guc.h"
#include "gt.h"
#include <stdlib.h>
#include <string.h>

enum { SPACE = 8 << 20 };
struct regs {
  struct reg *at[SPACE / 4];
  /** All there are, for resets. */
  struct reg **all;
  u32 n;
};

/** xe/xe_gt_mcr.c: which registers have copies, and by what they're chosen. */
static const struct {
  enum steering by;
  u32 from, to;
} STEERED[] = {
    {BY_BANK, 0xb100, 0xb3ff}, {BY_NODE, 0xb000, 0xb0ff},   {BY_NODE, 0xd880, 0xd8ff},
    {BY_CORE, 0x5200, 0x52ff}, {BY_CORE, 0x5500, 0x7fff},   {BY_CORE, 0x8140, 0x815f},
    {BY_CORE, 0x94d0, 0x955f}, {BY_CORE, 0x9680, 0x96ff},   {BY_CORE, 0xd800, 0xd87f},
    {BY_CORE, 0xdc00, 0xdcff}, {BY_CORE, 0xde00, 0xe8ff},   {BY_CORE, 0xe980, 0xe9ff},
    {BY_CORE, 0x13000, 0x133ff}, {BY_NODE, 0xb00, 0xbff},   {BY_NODE, 0x1000, 0x1fff},
    {BY_ONE, 0x4000, 0x4aff},  {BY_ONE, 0x8700, 0x887f},    {BY_ONE, 0xc800, 0xcfff},
    {BY_ONE, 0xdd00, 0xddff},  {BY_ONE, 0xe900, 0xe97f},    {BY_ONE, 0xf000, 0xffff},
    {BY_ONE, 0x13400, 0x135ff},
    // The media GT's.
    {BY_ONE, 0x388160, 0x38817f}, {BY_ONE, 0x389480, 0x3894cf}, {BY_ONE, 0x384000, 0x3847df},
    {BY_ONE, 0x384900, 0x384aff}, {BY_ONE, 0x389560, 0x3895ff}, {BY_ONE, 0x38b600, 0x38b8ff},
    {BY_ONE, 0x38c800, 0x38d07f}, {BY_ONE, 0x38f000, 0x38f0ff}, {BY_ONE, 0x393c00, 0x393c7f},
};
static enum steering steering_of(u32 at) {
  for (u32 i = 0; i < COUNT(STEERED); i++)
    if (at >= STEERED[i].from && at <= STEERED[i].to) return STEERED[i].by;
  return UNSTEERED;
}

/** Which domain a register is in. (Linux's xe doesn't say; its files know a few. The ranges are i915's for Meteor Lake's GTs: a guess for this one.) */
static enum domain domain_of(u32 at) {
  static const u32 always[][2] = {
      {0x0, 0xb00}, {0xc00, 0x1000}, {0x8180, 0x8200}, {0x9560, 0x9680}, {0xd000, 0xd800}, {0x10000, 0x13000},
  };
  static const u32 render[][2] = {
      {0x2000, 0x2700}, {0x3000, 0x4000}, {0x5200, 0x8000},   {0x8140, 0x8180}, {0x94d0, 0x9560},
      {0xd800, 0xd880}, {0xdc00, 0xdd00}, {0xde80, 0xe900},   {0x14800, 0x1e000},
  };
  const int gt = gt_of(at);
  if (gt < 0) return ALWAYS;
  if (at >= 0x1c0000 && at < 0x1e0000)
    return at < 0x1c8000 ? VDBOX0 : at < 0x1d0000 ? VEBOX0 : at < 0x1d8000 ? VDBOX2 : VEBOX1;
  if (gt == 1) at -= MEDIA_GT;
  for (u32 i = 0; i < COUNT(always); i++)
    if (at >= always[i][0] && at < always[i][1]) return ALWAYS;
  if (gt == 1) return MEDIA;
  for (u32 i = 0; i < COUNT(render); i++)
    if (at >= render[i][0] && at < render[i][1]) return RENDER;
  return GT;
}

void regs_new(struct card *c) { c->regs = calloc(1, sizeof *c->regs); }

struct reg *reg(struct card *c, u32 at, const char *name, u32 value, u32 bits) {
  if (at >= SPACE || at % 4 != 0) bug("a register at %x", at);
  if (c->regs->at[at / 4] != NULL) bug("%x is there twice: %s and %s", at, c->regs->at[at / 4]->name, name);
  struct reg *r = calloc(1, sizeof *r);
  *r = (struct reg){.at = at, .name = name, .value = value, .reset = value, .bits = bits,
                    .domain = domain_of(at), .steering = steering_of(at)};
  if (c->regs->n % 1024 == 0) c->regs->all = realloc(c->regs->all, (c->regs->n + 1024) * sizeof *c->regs->all);
  if (c->regs->all == NULL) bug("no memory");
  c->regs->all[c->regs->n++] = r;
  return c->regs->at[at / 4] = r;
}
struct reg *reg_find(struct card *c, u32 at) {
  return at < SPACE ? c->regs->at[at / 4] : NULL;
}
static struct reg *there(struct card *c, u32 at) {
  struct reg *r = reg_find(c, at);
  if (r == NULL) bug("no register at %x", at);
  return r;
}
// (Where a steered one's copies differ, the first is meant: it's always there.)
u32 peek(struct card *c, u32 at) {
  struct reg *r = there(c, at);
  return r->copies != NULL ? r->copies[0] : r->value;
}
void poke(struct card *c, u32 at, u32 v) {
  struct reg *r = there(c, at);
  r->value = v;
  free(r->copies);
  r->copies = NULL;
}
void regs_reset_of(struct card *c, int gt) {
  for (u32 i = 0; i < c->regs->n; i++) {
    struct reg *r = c->regs->all[i];
    if (gt_of(r->at) == gt && r->bits != 0 && !r->keeps) poke(c, r->at, r->reset);
  }
}
void regs_reset_gt(struct card *c) { regs_reset_of(c, 0); }

void regs_reset(struct card *c) {
  for (u32 i = 0; i < c->regs->n; i++) poke(c, c->regs->all[i]->at, c->regs->all[i]->reset);
}

bool reg_reached(struct card *c, const struct reg *r, enum domain d, enum kind kind, const char *how) {
  if (gt_held(c, d)) return true;
  const bool there_ = awake(c, d);
  say(c, kind, "%s (%x) is %s without its forcewake domain (%s): it may sleep, and then reads as 0 and takes no writes%s", r->name, r->at,
      how, domain_name(d), there_ ? "" : ", as now");
  return there_;
}
static bool reachable(struct card *c, const struct reg *r, const char *how) { return reg_reached(c, r, r->domain, WRONG, how); }

/** Copies of a steered register, for once they differ. */
enum { COPIES = 32 * 16 };
static u32 steered_read(struct card *c, struct reg *r) {
  const struct steered to = gt_steered(c, r, "read");
  if (!gt_copy_there(r->steering, to.group, to.instance)) {
    say(c, WRONG, "%s (%x) is read of group %u, instance %u, which this card hasn't (its fuses say which there are): it's 0", r->name,
        r->at, to.group, to.instance);
    return 0;
  }
  return r->copies != NULL ? r->copies[to.group * 16 + to.instance] : r->value;
}
/** What a write makes of `old`. */
static u32 merged(const struct reg *r, u32 old, u32 v) {
  const u32 changed = r->masked ? r->bits & (v >> 16) : r->bits;
  return (old & ~changed) | (v & changed);
}
static void steered_write(struct card *c, struct reg *r, u32 v) {
  const struct steered to = gt_steered(c, r, "written");
  if (!to.all && !gt_copy_there(r->steering, to.group, to.instance))
    return say(c, WRONG, "%s (%x) is written of group %u, instance %u, which this card hasn't: nothing changes", r->name, r->at, to.group,
               to.instance);
  if (to.all && r->copies == NULL) {
    const u32 old = r->value, now = merged(r, old, v);
    r->value = r->write != NULL ? r->write(c, r, now, old) : now;
    return;
  }
  if (r->copies == NULL) {
    if (r->steering == BY_ONE) {
      const u32 old = r->value, now = merged(r, old, v);
      r->value = r->write != NULL ? r->write(c, r, now, old) : now;
      return;
    }
    r->copies = malloc(COPIES * sizeof *r->copies);
    if (r->copies == NULL) bug("no memory");
    for (u32 i = 0; i < COPIES; i++) r->copies[i] = r->value;
  }
  const u32 at = to.group * 16 + to.instance;
  bool same = true;
  for (u32 i = 0; i < COPIES; i++) {
    if (to.all || i == at) {
      const u32 old = r->copies[i], now = merged(r, old, v);
      r->copies[i] = r->write != NULL && i == (to.all ? 0 : at) ? r->write(c, r, now, old) : now;
      // (write() may have reset the lot.)
      if (r->copies == NULL) return;
    }
    if (r->copies[i] != r->copies[0]) same = false;
  }
  if (same) poke(c, r->at, r->copies[0]);
}

u32 mmio_read(struct card *c, u32 at) {
  if (c->stopped) return ONES;
  // (A read pushes the writes before it, as on any bus of PCI's: the GGTT's entries among them.)
  ggtt_drained(c, false);
  struct reg *r = reg_find(c, at);
  if (r == NULL && at >= 4 * MIB && at < 8 * MIB && ucode_doorbell(c, at)) return 1;
  if (r == NULL) {
    say(c, UNKNOWN, "a register at %x is read, which this card doesn't know: it's 0", at);
    return 0;
  }
  if (!reachable(c, r, "read")) return 0;
  if (r->steering != UNSTEERED) {
    const u32 v = steered_read(c, r);
    return r->read != NULL ? r->read(c, r) : v;
  }
  return r->read != NULL ? r->read(c, r) : r->value;
}
void mmio_write(struct card *c, u32 at, u32 v) {
  if (c->stopped) return;
  struct reg *r = reg_find(c, at);
  if (r == NULL && at >= 4 * MIB && at < 8 * MIB && ucode_doorbell(c, at)) return;
  if (r == NULL)
    return say(c, UNKNOWN, "%x is written to a register at %x, which this card doesn't know", v, at);
  if (r->danger != NULL)
    return say(c, DANGER, "%x is written to %s (%x): %s", v, r->name, at, r->danger);
  if (!reachable(c, r, "written")) return;
  if (r->bits == 0)
    return say(c, NOTE, "%x is written to %s (%x), which can only be read", v, r->name, at);
  if (r->masked && v >> 16 == 0)
    say(c, WRONG, "%x is written to %s (%x): its upper 16 bits say which of the lower ones change, so none does", v, r->name, at);
  if (r->steering != UNSTEERED) return steered_write(c, r, v);
  const u32 old = r->value, now = merged(r, old, v);
  r->value = r->write != NULL ? r->write(c, r, now, old) : now;
}

u32 reg_of_guc_read(struct card *c, struct reg *r) { return r->read != NULL ? r->read(c, r) : peek(c, r->at); }
void reg_of_guc_write(struct card *c, struct reg *r, u32 v) {
  if (r->danger != NULL || r->bits == 0) return poke(c, r->at, v);
  const u32 old = r->copies != NULL ? r->copies[0] : r->value, now = merged(r, old, v);
  if (r->write == NULL) return poke(c, r->at, now);
  r->value = r->write(c, r, now, old);
}

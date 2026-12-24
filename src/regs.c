// The table of registers: BAR 0's first 8 MiB. Whoever has a register
// defines it (reg()), and says what happens when it's read or written. Here
// is what goes for all of them: forcewake, steering, masked writes, and what's
// said when nobody has one.
#include "b580.h"
#include <stdlib.h>
#include <string.h>

enum { SPACE = 8 << 20 };
struct regs {
  struct reg *at[SPACE / 4];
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
};
static enum steering steering_of(u32 at) {
  for (u32 i = 0; i < COUNT(STEERED); i++)
    if (at >= STEERED[i].from && at <= STEERED[i].to) return STEERED[i].by;
  return UNSTEERED;
}

/** (Which offsets are render's is as far as Linux's xe says it; the rest of the ranges are i915's for Meteor Lake: a guess.) */
static enum domain domain_of(u32 at) {
  static const u32 render[][2] = {
      {0x2000, 0x2700}, {0x3000, 0x4000}, {0x5200, 0x8000},   {0x8140, 0x8180}, {0x94d0, 0x9560},
      {0xd800, 0xd880}, {0xdc00, 0xdd00}, {0xde80, 0xe900},   {0x14800, 0x1e000},
  };
  if (at >= 0x3e0000 && at < 0x3f0000) return GT;
  if (at >= 0x380000 && at < 0x3e0000) return ALWAYS;
  if (at >= 0x40000) return ALWAYS;
  for (u32 i = 0; i < COUNT(render); i++)
    if (at >= render[i][0] && at < render[i][1]) return RENDER;
  return GT;
}
static bool of_gt(u32 at) { return at < 0x40000 || (at >= 0x3e0000 && at < 0x3f0000); }

void regs_new(struct card *c) { c->regs = calloc(1, sizeof *c->regs); }

struct reg *reg(struct card *c, u32 at, const char *name, u32 value, u32 bits) {
  if (at >= SPACE || at % 4 != 0) bug("a register at %x", at);
  if (c->regs->at[at / 4] != NULL) bug("%x is there twice: %s and %s", at, c->regs->at[at / 4]->name, name);
  struct reg *r = calloc(1, sizeof *r);
  *r = (struct reg){.at = at, .name = name, .value = value, .reset = value, .bits = bits,
                    .domain = domain_of(at), .steering = of_gt(at) ? steering_of(at) : UNSTEERED};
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
u32 peek(struct card *c, u32 at) { return there(c, at)->value; }
void poke(struct card *c, u32 at, u32 v) {
  struct reg *r = there(c, at);
  r->value = v;
  free(r->copies);
  r->copies = NULL;
}
void regs_reset_gt(struct card *c) {
  for (u32 i = 0; i < SPACE / 4; i++) {
    struct reg *r = c->regs->at[i];
    if (r != NULL && of_gt(r->at) && r->bits != 0) poke(c, r->at, r->reset);
  }
}

void regs_reset(struct card *c) {
  for (u32 i = 0; i < SPACE / 4; i++)
    if (c->regs->at[i] != NULL) poke(c, i * 4, c->regs->at[i]->reset);
}

static bool reachable(struct card *c, struct reg *r, const char *how) {
  if (r->domain == ALWAYS || awake(c, r->domain)) return true;
  say(c, WRONG, "%s (%x) is %s while its forcewake domain (%s) may sleep", r->name, r->at, how,
      r->domain == RENDER ? "render" : r->domain == GT ? "GT" : "media");
  return false;
}

u32 mmio_read(struct card *c, u32 at) {
  if (c->stopped) return ONES;
  struct reg *r = reg_find(c, at);
  if (r == NULL) {
    say(c, UNKNOWN, "a register at %x is read, which this card doesn't know: it's 0", at);
    return 0;
  }
  if (!reachable(c, r, "read")) return 0;
  return r->read != NULL ? r->read(c, r) : r->value;
}
void mmio_write(struct card *c, u32 at, u32 v) {
  if (c->stopped) return;
  struct reg *r = reg_find(c, at);
  if (r == NULL)
    return say(c, UNKNOWN, "%x is written to a register at %x, which this card doesn't know", v, at);
  if (r->danger != NULL)
    return say(c, DANGER, "%x is written to %s (%x): %s", v, r->name, at, r->danger);
  if (!reachable(c, r, "written")) return;
  if (r->bits == 0)
    return say(c, NOTE, "%x is written to %s (%x), which can only be read", v, r->name, at);
  u32 changed = r->bits;
  if (r->masked) {
    if (v >> 16 == 0)
      say(c, WRONG, "%x is written to %s (%x): its upper 16 bits say which of the lower ones change, so none does",
          v, r->name, at);
    changed &= v >> 16;
  }
  const u32 old = r->value;
  const u32 now = (old & ~changed) | (v & changed);
  r->value = r->write != NULL ? r->write(c, r, now, old) : now;
}

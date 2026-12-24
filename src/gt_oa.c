// The performance counters' units (OA): OAG, the main GT's, and the media
// GT's three. Their registers are there and keep what's written, as xe sets
// them to nothing when it starts; what they'd count, and the reports they'd
// write, aren't made, which is said to whoever switches one on. After Linux's
// regs/xe_oa_regs.h.
//
// Forcewake: xe holds every domain for as long as counters are used
// (xe_oa.c, xe_oa_stream_init()), but switches the units off without any when
// it starts (__xe_oa_init_oa_units()), and a real card bears that: if the GT
// sleeps, what's lost had nothing to change. So that is a note here, and
// switching one on is a mistake. (No source has the ranges of this card's
// domains; these registers are where domain_of() guesses they are.)
#include "gt.h"

/** Control and debug of a unit, whose domain is in arg. */
static bool reached(struct card *c, struct reg *r, enum kind kind, const char *how) {
  return reg_reached(c, r, (enum domain)(uintptr_t)r->arg, kind, how);
}
static u32 switch_read(struct card *c, struct reg *r) { return reached(c, r, WRONG, "read") ? r->value : 0; }
static u32 debug_write(struct card *c, struct reg *r, u32 now, u32 old) { return reached(c, r, NOTE, "written") ? now : old; }
static u32 control_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (!reached(c, r, now & 1 ? WRONG : NOTE, "written")) return old;
  if (now & ~old & 1) say(c, UNKNOWN, "%s (%x) switches performance counters on: this card has none, and writes no reports", r->name, r->at);
  return now;
}
/** The table's own rule for forcewake isn't for these two: they have it here. */
static void switches(struct reg *control, struct reg *debug) {
  struct reg *const both[2] = {control, debug};
  for (u32 i = 0; i < 2; i++) {
    both[i]->arg = (void *)(uintptr_t)both[i]->domain;
    both[i]->domain = ALWAYS;
    both[i]->read = switch_read;
    both[i]->write = i == 0 ? control_write : debug_write;
  }
  debug->masked = true;
}
/** A status's bits go when they're written. */
static u32 status_write(struct card *c, struct reg *r, u32 now, u32 old) { return old & ~now; }
static u32 done_write(struct card *c, struct reg *r, u32 now, u32 old) { return 0; }

void gt_oa_new(struct card *c) {
  static const struct {
    u32 at;
    const char *name;
    bool masked;
  } OAG[] = {
      {0xdaf4, "OAG_OACONTROL", false}, {0xdaf8, "OAG_OA_DEBUG", true},   {0xdafc, "OAG_OASTATUS", false},
      {0xdb00, "OAG_OAHEADPTR", false}, {0xdb04, "OAG_OATAILPTR", false}, {0xdb08, "OAG_OABUFFER", false},
      {0xdb1c, "OAG_MMIOTRIGGER", false}, {0x2b28, "OAG_OAGLBCTXCTRL", false}, {0x2960, "OAR_OACONTROL", false},
      {0x2968, "OAR_OASTATUS", false},  {0x15114, "OAC_OACONTROL", false}, {0xd04, "RPM_CONFIG1", false},
      {0x145194, "SYS_MEM_LAT_MEASURE", false},
  };
  for (u32 i = 0; i < COUNT(OAG); i++) reg(c, OAG[i].at, OAG[i].name, 0, OAG[i].masked ? 0xffff : ONES);
  switches(reg_find(c, 0xdaf4), reg_find(c, 0xdaf8));
  reg_find(c, 0xdafc)->write = status_write;
  reg(c, 0xceec, "OA_TLB_INV_CR", 0, ONES)->write = done_write;
  static const struct {
    u32 off;
    const char *name;
  } OAM[] = {
      {0x194, "OAM_CONTROL"}, {0x198, "OAM_DEBUG"},    {0x19c, "OAM_STATUS"},          {0x1a0, "OAM_HEAD_POINTER"},
      {0x1a4, "OAM_TAIL_POINTER"}, {0x1a8, "OAM_BUFFER"}, {0x1bc, "OAM_CONTEXT_CONTROL"}, {0x1d0, "OAM_MMIO_TRG"},
  };
  static const u32 units[3] = {MEDIA_GT + 0x13000, MEDIA_GT + 0x14000, MEDIA_GT + 0x14800};
  for (u32 u = 0; u < 3; u++) {
    for (u32 i = 0; i < COUNT(OAM); i++) reg(c, units[u] + OAM[i].off, OAM[i].name, 0, i == 1 ? 0xffff : ONES);
    switches(reg_find(c, units[u] + 0x194), reg_find(c, units[u] + 0x198));
    reg_find(c, units[u] + 0x19c)->write = status_write;
  }
}

// The performance counters' units (OA): OAG, the main GT's, and the media
// GT's three. Their registers are there and keep what's written, as xe sets
// them to nothing when it starts; what they'd count, and the reports they'd
// write, aren't made, which is said to whoever switches one on. After Linux's
// regs/xe_oa_regs.h.
#include "gt.h"

static u32 control_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (now & ~old & 1) say(c, UNKNOWN, "%s (%x) switches performance counters on: this card has none, and writes no reports", r->name, r->at);
  return now;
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
  // (Whichever domain they're in: xe_oa.c writes them without any of them, __xe_oa_init_oa_units().)
  for (u32 i = 0; i < COUNT(OAG); i++) {
    struct reg *r = reg(c, OAG[i].at, OAG[i].name, 0, OAG[i].masked ? 0xffff : ONES);
    r->masked = OAG[i].masked;
    r->domain = ALWAYS;
  }
  reg_find(c, 0xdaf4)->write = control_write;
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
  for (u32 u = 0; u < 3; u++)
    for (u32 i = 0; i < COUNT(OAM); i++) {
      struct reg *r = reg(c, units[u] + OAM[i].off, OAM[i].name, 0, ONES);
      r->domain = ALWAYS;
      if (i == 0) r->write = control_write;
      if (i == 1) r->masked = true;
      if (i == 2) r->write = status_write;
    }
}

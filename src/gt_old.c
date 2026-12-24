// Registers of older Intel cards that this one has elsewhere, or not at all.
// Whoever writes a driver after an older one's, or after its documents, reads
// 0 there and wonders; so it's said where to go. By what Linux's xe asks
// before it takes one or the other (GRAPHICS_VER of 20 and more, its media
// version, the platform).
#include "gt.h"

struct old {
  u32 at, count;
  const char *name, *now;
};
static const struct old OLD[] = {
    {0x130044, 1, "FORCEWAKE_ACK_GT", "the GT says that it's awake at dfc (FORCEWAKE_ACK_GT_MTL)"},
    {0x0fd8, 1, "SF_MCR_SELECTOR", "copies of registers are chosen by MTL_MCR_SELECTOR (fd4)"},
    {0x0fdc, 1, "MCR_SELECTOR", "copies of registers are chosen by MTL_MCR_SELECTOR (fd4), whose bits are others"},
    {0x0fe0, 1, "GAM_MCR_SELECTOR", "copies of registers are chosen by MTL_MCR_SELECTOR (fd4)"},
    {0x4910, 1, "XEHP_FLAT_CCS_BASE_ADDR", "where compression's state is say XE2_FLAT_CCS_BASE_RANGE_LOWER and UPPER (8800, 8804)"},
    {0xb020, 32, "LNCFCMOCS", "all of MOCS is in GLOBAL_MOCS (4000 to 403c), L3's part, too"},
    {0xcee8, 1, "GUC_TLB_INV_CR", "the GGTT's TLB forgets by PVC_GUC_TLB_INV_DESC1 and DESC0 (cf80 = 40, then cf7c = 1)"},
    {0x145978, 1, "PCU_CR_PACKAGE_TEMPERATURE", "the temperature is in BMG_PACKAGE_TEMPERATURE (138434)"},
    {0x14593c, 1, "PCU_CR_PACKAGE_ENERGY_STATUS", "energy is in the power controller's telemetry (360230)"},
    {0x1459a0, 1, "PCU_CR_PACKAGE_RAPL_LIMIT", "limits of power are the power controller's to tell, by its mailbox (138124, command 7c)"},
};
static void tell(struct card *c, const struct reg *r, const char *how) {
  const struct old *o = r->arg;
  say(c, WRONG, "%s (%x) is %s, which older cards have and this one doesn't: here %s", o->name, r->at, how, o->now);
}
static u32 old_read(struct card *c, struct reg *r) {
  tell(c, r, "read");
  return 0;
}
static u32 old_write(struct card *c, struct reg *r, u32 now, u32 old) {
  tell(c, r, "written");
  return 0;
}
void gt_old_new(struct card *c) {
  for (u32 i = 0; i < COUNT(OLD); i++)
    for (u32 j = 0; j < OLD[i].count; j++) {
      if (reg_find(c, OLD[i].at + j * 4) != NULL) continue;
      struct reg *r = reg(c, OLD[i].at + j * 4, OLD[i].name, 0, ONES);
      r->domain = ALWAYS;
      r->steering = UNSTEERED;
      r->arg = (void *)&OLD[i];
      r->read = old_read;
      r->write = old_write;
    }
}

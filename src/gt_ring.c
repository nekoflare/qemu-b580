// The registers each engine has, at its base: RING_... of Linux's
// regs/xe_engine_regs.h, and what's to be set up in them (xe_hw_engine.c).
// What runs there is engines.c's, which sets those that say how it's going
// by poke(); on the media GT nothing does, but its engines' registers are
// there, as drivers look at them.
#include "gt.h"

static u32 ticks_read(struct card *c, struct reg *r) { return (u32)gt_ticks(c); }
static u32 ticks_upper_read(struct card *c, struct reg *r) { return (u32)(gt_ticks(c) >> 32); }
static u32 page_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (now % PAGE != 0)
    say(c, WRONG, "%s (%x) is %08x: that's no page of the GGTT, and the lower 12 bits are lost", r->name, r->at, now);
  return now & ~(PAGE - 1);
}
static u32 idle_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (now & BIT(31))
    say(c, WRONG, "%s (%x) has bit 31 set (Wa_16023105232 clears it): the engine doesn't switch contexts until it's preempted", r->name,
        r->at);
  return now;
}

static const struct {
  u32 off;
  const char *name;
  u32 value, bits;
  bool masked;
} RING[] = {
    {0x30, "RING_TAIL", 0, ONES, false},
    {0x34, "RING_HEAD", 0, ONES, false},
    {0x38, "RING_START", 0, ONES, false},
    {0x3c, "RING_CTL", 0, ONES, false},
    {0x48, "RING_START_UDW", 0, ONES, false},
    {0x50, "RING_PSMI_CTL", 0x10, 0xffff, true},
    {0x54, "RING_PWRCTX_MAXCNT", 0xa, ONES, false},
    {0x5c, "RING_ACTHD_UDW", 0, 0, false},
    {0x60, "RING_DMA_FADD_UDW", 0, 0, false},
    {0x68, "RING_IPEHR", 0, 0, false},
    {0x6c, "RING_INSTDONE", ONES, 0, false},
    {0x74, "RING_ACTHD", 0, 0, false},
    {0x78, "RING_DMA_FADD", 0, 0, false},
    {0x80, "RING_HWS_PGA", 0, ONES, false},
    {0x8c, "ENGINE_ID", 0, 0, false},
    {0x94, "RING_NOPID", 0, 0, false},
    {0x98, "RING_HWSTAM", 0, ONES, false},
    {0x9c, "RING_MI_MODE", 0, 0xffff, true},
    {0xa0, "FF_THREAD_MODE", 0, ONES, false},
    {0xa4, "RING_INT_SRC_RPT_PTR", 0, ONES, false},
    {0xa8, "RING_IMR", ONES, ONES, false},
    {0xac, "RING_INT_STATUS_RPT_PTR", 0, ONES, false},
    {0xb0, "RING_EIR", 0, ONES, false},
    {0xb4, "RING_EMR", ONES, ONES, false},
    {0xb8, "RING_ESR", 0, 0, false},
    {0xc0, "INSTPM", 0, 0xffff, true},
    {0xc4, "RING_CMD_CCTL", 0, 0xffff, true},
    {0xcc, "CS_MMIO_GROUP_INSTANCE_SELECT", 0, ONES, false},
    {0xd4, "CSFE_CHICKEN1", 0, 0xffff, true},
    {0xd8, "CS_DEBUG_MODE2", 0, 0xffff, true},
    {0xe0, "FF_SLICE_CS_CHICKEN1", 0, 0xffff, true},
    {0xec, "CS_DEBUG_MODE1", 0, 0xffff, true},
    {0x108, "INDIRECT_RING_STATE", 0, ONES, false},
    {0x140, "RING_BBADDR", 0, 0, false},
    {0x168, "RING_BBADDR_UDW", 0, 0, false},
    {0x178, "PR_CTR_CTRL", 0, ONES, false},
    {0x17c, "PR_CTR_THRSH", 0, ONES, false},
    {0x1b8, "CS_INT_VEC", 0, ONES, false},
    {0x200, "BCS_SWCTRL", 0, 0xffff, true},
    {0x204, "BLIT_CCTL", 0, ONES, false},
    {0x234, "RING_EXECLIST_STATUS_LO", 0, 0, false},
    {0x238, "RING_EXECLIST_STATUS_HI", 0, 0, false},
    {0x23c, "RING_IDLEDLY", 0, ONES, false},
    {0x240, "RING_CURRENT_LRCA", 0, 0, false},
    {0x244, "RING_CONTEXT_CONTROL", 0, 0xffff, true},
    {0x29c, "GFX_MODE", 0, 0xffff, true},
    {0x2b0, "RING_CSMQDEBUG", 0, 0, false},
    {0x3a8, "RING_CTX_TIMESTAMP", 0, ONES, false},
    {0x3ac, "RING_CTX_TIMESTAMP_UDW", 0, ONES, false},
    {0x3fc, "CSBE_DEBUG_STATUS", 0, 0, false},
    {0x4c0, "RING_QUEUE_TIMESTAMP", 0, 0, false},
    {0x4c4, "RING_QUEUE_TIMESTAMP_UDW", 0, 0, false},
    {0x580, "CS_CHICKEN1", 0, 0xffff, true},
};

static void ring(struct card *c, u32 base, enum domain d, u32 id) {
  for (u32 i = 0; i < COUNT(RING); i++) {
    struct reg *r = reg(c, base + RING[i].off, RING[i].name, RING[i].value, RING[i].bits);
    r->masked = RING[i].masked;
    r->domain = d;
    switch (RING[i].off) {
    case 0x80: r->write = page_write; break;
    case 0x8c: r->value = r->reset = id; break;
    case 0x23c: r->write = idle_write; break;
    }
  }
  struct reg *r = reg(c, base + 0x358, "RING_TIMESTAMP", 0, 0);
  r->read = ticks_read;
  r->domain = d;
  r = reg(c, base + 0x35c, "RING_TIMESTAMP_UDW", 0, 0);
  r->read = ticks_upper_read;
  r->domain = d;
  for (u32 i = 0; i < 12; i++) reg(c, base + 0x4d0 + i * 4, "RING_FORCE_TO_NONPRIV", 0xe000, ONES)->domain = d;
  for (u32 i = 0; i < 32; i++) reg(c, base + 0x600 + i * 4, "CS_GPR_DATA", 0, ONES)->domain = d;
}
void gt_ring_new(struct card *c) {
  for (enum engine e = 0; e < ENGINES; e++)
    ring(c, ENGINE[e].base, ENGINE[e].domain, (u32)ENGINE[e].irq_instance << 4 | ENGINE[e].irq_class);
  // vcs0, vcs2, vecs0, vecs1.
  ring(c, 0x1c0000, VDBOX0, 0 << 4 | 1);
  ring(c, 0x1d0000, VDBOX2, 2 << 4 | 1);
  ring(c, 0x1c8000, VEBOX0, 0 << 4 | 2);
  ring(c, 0x1d8000, VEBOX1, 1 << 4 | 2);
}

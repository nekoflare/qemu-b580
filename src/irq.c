// Interrupts, from their reasons to the MSI. An engine's reasons go through
// its class's enable and its own mask; what's left is kept for it, and its
// bit in GT_INTR_DW is set. Whose that is, and which reasons, a driver learns
// by writing the bit to the bank's selector and waiting for the identity.
// Above that are GFX_MSTR_IRQ, which has the display's and errors' lines
// besides, and DG1_MSTR_TILE_INTR, whose bit 31 lets it all out: the MSI is
// sent when that has something it hadn't before. After Linux's xe_irq.c and
// regs/xe_irq_regs.h.
#include "gt.h"
#include <stdlib.h>
#include <string.h>

const struct engine_info ENGINE[ENGINES] = {
    [RCS0] = {"rcs0", 0x2000, 0, 0, 0, 0, 0, RENDER},  [BCS0] = {"bcs0", 0x22000, 3, 0, 15, 3, 0, GT},
    [BCS8] = {"bcs8", 0x3ee000, 3, 8, 23, 3, 1, GT},   [CCS0] = {"ccs0", 0x1a000, 5, 0, 4, 4, 0, RENDER},
    [CCS1] = {"ccs1", 0x1c000, 5, 1, 5, 4, 1, RENDER},
    [VCS0] = {"vcs0", 0x1c0000, 1, 0, 0, 1, 0, VDBOX0},  [VCS2] = {"vcs2", 0x1d0000, 1, 2, 2, 1, 1, VDBOX2},
    [VECS0] = {"vecs0", 0x1c8000, 2, 0, 31, 2, 0, VEBOX0}, [VECS1] = {"vecs1", 0x1d8000, 2, 1, 30, 2, 1, VEBOX1},
};

/** One half of a register: 31:16 or 15:0. */
struct half {
  u32 at;
  bool upper;
};
/** Who can interrupt, and through what. */
static const struct line {
  const char *name;
  u8 bank, bit, irq_class, instance;
  struct half enable, mask;
} LINES[] = {
    [RCS0] = {"rcs0", 0, 0, 0, 0, {0x190030, true}, {0x190090, true}},
    [BCS0] = {"bcs0", 0, 15, 3, 0, {0x190030, false}, {0x1900a0, true}},
    [BCS8] = {"bcs8", 0, 23, 3, 8, {0x190030, false}, {0x19011c, false}},
    [CCS0] = {"ccs0", 0, 4, 5, 0, {0x190048, true}, {0x190100, true}},
    [CCS1] = {"ccs1", 0, 5, 5, 1, {0x190048, true}, {0x190100, false}},
    [VCS0] = {"vcs0", 1, 0, 1, 0, {0x190034, true}, {0x1900a8, true}},
    [VCS2] = {"vcs2", 1, 2, 1, 2, {0x190034, true}, {0x1900ac, true}},
    [VECS0] = {"vecs0", 1, 31, 2, 0, {0x190034, false}, {0x1900d0, true}},
    [VECS1] = {"vecs1", 1, 30, 2, 1, {0x190034, false}, {0x1900d0, false}},
    [FROM_GUC] = {"GuC", 0, 25, 4, 0, {0x190038, true}, {0x1900e8, true}},
    [FROM_MEDIA_GUC] = {"the media GT's GuC", 0, 24, 4, 16, {0x190038, true}, {0x1900e8, false}},
    [FROM_GSC] = {"the GSC", 0, 31, 4, 6, {0x190044, false}, {0x1900f4, false}},
};
struct irq_place irq_place(enum source from) {
  const struct line *l = &LINES[from];
  return (struct irq_place){l->bank, l->bit, l->irq_class, l->instance, l->enable.at, l->enable.upper};
}
struct irq {
  /** Reasons nobody has asked for yet. */
  u16 reasons[COUNT(LINES)];
  /** GT_INTR_DW's bits; and which of them somebody has got the identity of. */
  u32 set[2], told[2];
  /** What INTR_IDENTITY_REG says, and what was asked for. */
  u32 identity[2];
  int asked[2];
  bool display;
  /** The security controller's line, and its bit in GFX_MSTR_IRQ: set when the line goes up, and gone when it's written back. If the line held it
   * up, a driver that leaves the controller to another one (Windows', by a DPC) would be interrupted for ever, and that one never have its turn. */
  bool csc_line, csc;
  /** Whether the master had something and was on, when last looked at. */
  bool high;
};

static u32 half(struct card *c, struct half h) {
  const u32 v = peek(c, h.at);
  return h.upper ? v >> 16 : v & 0xffff;
}
/** GFX_MSTR_IRQ. */
static u32 master(struct card *c) {
  const struct irq *q = c->irq;
  u32 v = (q->set[0] != 0) | (q->set[1] != 0) << 1;
  if (q->csc) v |= BIT(10);
  if (q->display) v |= BIT(16);
  if (peek(c, 0x10017c) != 0) v |= BIT(26);
  if (peek(c, 0x100178) != 0) v |= BIT(27);
  if (peek(c, 0x100174) != 0) v |= BIT(28);
  if (peek(c, 0x444f8) != 0) v |= BIT(29);
  return v;
}
static void signal_now(struct card *c) {
  struct irq *q = c->irq;
  const bool high = (peek(c, 0x190008) & BIT(31)) != 0 && master(c) != 0;
  if (high && !q->high) msi_send(c);
  q->high = high;
}
void irq_raise(struct card *c, enum source from, u32 reasons) {
  if ((u32)from >= COUNT(LINES)) return;
  if ((u32)from < ENGINES) guc_engine_interrupt(c, (enum engine)from, reasons);
  const struct line *l = &LINES[from];
  const u32 let = reasons & half(c, l->enable) & ~half(c, l->mask);
  if (let == 0) return;
  c->irq->reasons[from] |= (u16)let;
  c->irq->set[l->bank] |= BIT(l->bit);
  signal_now(c);
}
void irq_display(struct card *c, bool pending) {
  c->irq->display = pending;
  signal_now(c);
}
void irq_csc(struct card *c, bool high) {
  struct irq *q = c->irq;
  q->csc = high && (q->csc || !q->csc_line);
  q->csc_line = high;
  signal_now(c);
}
void irq_errors(struct card *c) { signal_now(c); }

// --------------------------------------------------------------- registers

static u32 tile_read(struct card *c, struct reg *r) { return (r->value & BIT(31)) | (master(c) != 0); }
static u32 tile_write(struct card *c, struct reg *r, u32 now, u32 old) {
  r->value = now & BIT(31);
  signal_now(c);
  return r->value;
}
static u32 master_read(struct card *c, struct reg *r) { return master(c); }
static u32 nothing_kept(struct card *c, struct reg *r, u32 now, u32 old) { return 0; }
static u32 master_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (now & BIT(10)) c->irq->csc = false;
  signal_now(c);
  return 0;
}

static u32 bank_read(struct card *c, struct reg *r) { return c->irq->set[(uintptr_t)r->arg]; }
static u32 bank_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct irq *q = c->irq;
  const u32 bank = (u32)(uintptr_t)r->arg;
  if (now & q->set[bank] & ~q->told[bank])
    say(c, WRONG, "GT_INTR_DW(%u)'s bits %x are cleared, and nobody asked IIR_REG_SELECTOR(%u) whose they were: they stay set", bank,
        now & q->set[bank] & ~q->told[bank], bank);
  q->set[bank] &= ~(now & q->told[bank]);
  q->told[bank] &= ~now;
  // What came since the identity was given.
  for (u32 i = 0; i < COUNT(LINES); i++)
    if (LINES[i].name != NULL && LINES[i].bank == bank && q->reasons[i] != 0) q->set[bank] |= BIT(LINES[i].bit);
  signal_now(c);
  return 0;
}
static void identify(struct card *c, void *arg) {
  struct irq *q = c->irq;
  const u32 bank = (u32)(uintptr_t)arg;
  for (u32 i = 0; i < COUNT(LINES); i++) {
    const struct line *l = &LINES[i];
    if (l->name == NULL || l->bank != bank || l->bit != q->asked[bank]) continue;
    q->identity[bank] = BIT(31) | (u32)l->instance << 20 | (u32)l->irq_class << 16 | q->reasons[i];
    q->reasons[i] = 0;
    q->told[bank] |= BIT(l->bit);
  }
}
static u32 selector_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct irq *q = c->irq;
  const u32 bank = (u32)(uintptr_t)r->arg;
  if (__builtin_popcount(now) != 1) {
    if (now != 0) say(c, WRONG, "IIR_REG_SELECTOR(%u) is written %x: it takes one bit of GT_INTR_DW(%u) at a time", bank, now, bank);
    return now;
  }
  if (!(q->set[bank] & now)) {
    say(c, WRONG, "IIR_REG_SELECTOR(%u) is written %x, which GT_INTR_DW(%u) hasn't set: no identity will come", bank, now, bank);
    return now;
  }
  if (q->identity[bank] & BIT(31))
    say(c, WRONG, "IIR_REG_SELECTOR(%u) is written before the last identity was given back (write INTR_IDENTITY_REG(%u) as it was read)",
        bank, bank);
  q->asked[bank] = __builtin_ctz(now);
  never(c, identify, r->arg);
  later(c, 2 * US, identify, r->arg);
  return now;
}
static u32 identity_read(struct card *c, struct reg *r) { return c->irq->identity[(uintptr_t)r->arg]; }
static u32 identity_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (now & BIT(31)) c->irq->identity[(uintptr_t)r->arg] = 0;
  return 0;
}

void irq_new(struct card *c) {
  c->irq = calloc(1, sizeof *c->irq);
  struct reg *r = reg(c, 0x190008, "DG1_MSTR_TILE_INTR", 0, ONES);
  r->read = tile_read;
  r->write = tile_write;
  r = reg(c, 0x190010, "GFX_MSTR_IRQ", 0, ONES);
  r->read = master_read;
  r->write = master_write;
  static const char *const names[2][3] = {{"GT_INTR_DW(0)", "IIR_REG_SELECTOR(0)", "INTR_IDENTITY_REG(0)"},
                                          {"GT_INTR_DW(1)", "IIR_REG_SELECTOR(1)", "INTR_IDENTITY_REG(1)"}};
  for (uintptr_t bank = 0; bank < 2; bank++) {
    r = reg(c, 0x190018 + (u32)bank * 4, names[bank][0], 0, ONES);
    r->read = bank_read;
    r->write = bank_write;
    r->arg = (void *)bank;
    r = reg(c, 0x190070 + (u32)bank * 4, names[bank][1], 0, ONES);
    r->write = selector_write;
    r->arg = (void *)bank;
    r = reg(c, 0x190060 + (u32)bank * 4, names[bank][2], 0, ONES);
    r->read = identity_read;
    r->write = identity_write;
    r->arg = (void *)bank;
  }
  static const struct {
    u32 at;
    const char *name;
    u32 value;
  } PLAIN[] = {
      {0x190030, "RENDER_COPY_INTR_ENABLE", 0},      {0x190034, "VCS_VECS_INTR_ENABLE", 0},
      {0x190038, "GUC_SG_INTR_ENABLE", 0},           {0x19003c, "GPM_WGBOXPERF_INTR_ENABLE", 0},
      {0x190040, "CRYPTO_RSVD_INTR_ENABLE", 0},      {0x190044, "GUNIT_GSC_INTR_ENABLE", 0},
      {0x190048, "CCS_RSVD_INTR_ENABLE", 0},         {0x190090, "RCS0_RSVD_INTR_MASK", 0},
      {0x1900a0, "BCS_RSVD_INTR_MASK", 0},        {0x1900a8, "VCS0_VCS1_INTR_MASK", 0},
      {0x1900ac, "VCS2_VCS3_INTR_MASK", 0},       {0x1900b0, "VCS4_VCS5_INTR_MASK", 0},
      {0x1900b4, "VCS6_VCS7_INTR_MASK", 0},       {0x1900d0, "VECS0_VECS1_INTR_MASK", 0},
      {0x1900d4, "VECS2_VECS3_INTR_MASK", 0},     {0x1900e4, "HECI2_RSVD_INTR_MASK", 0},
      {0x1900e8, "GUC_SG_INTR_MASK", 0},          {0x1900ec, "GPM_WGBOXPERF_INTR_MASK", 0},
      {0x1900f0, "CRYPTO_RSVD_INTR_MASK", 0},     {0x1900f4, "GUNIT_GSC_INTR_MASK", 0},
      {0x190100, "CCS0_CCS1_INTR_MASK", 0},       {0x190104, "CCS2_CCS3_INTR_MASK", 0},
      {0x190110, "XEHPC_BCS1_BCS2_INTR_MASK", 0}, {0x190114, "XEHPC_BCS3_BCS4_INTR_MASK", 0},
      {0x190118, "XEHPC_BCS5_BCS6_INTR_MASK", 0}, {0x19011c, "XEHPC_BCS7_BCS8_INTR_MASK", 0},
  };
  for (u32 i = 0; i < COUNT(PLAIN); i++) reg(c, PLAIN[i].at, PLAIN[i].name, PLAIN[i].value, ONES);
  // The power controller's and the G unit's own: ISR, IMR, IIR, IER.
  static const char *const units[2][4] = {{"PCU_ISR", "PCU_IMR", "PCU_IIR", "PCU_IER"},
                                          {"GU_MISC_ISR", "GU_MISC_IMR", "GU_MISC_IIR", "GU_MISC_IER"}};
  for (u32 i = 0; i < 2; i++) {
    const u32 at = 0x444e0 + i * 16;
    reg(c, at, units[i][0], 0, 0);
    reg(c, at + 4, units[i][1], ONES, ONES);
    reg(c, at + 8, units[i][2], 0, ONES)->write = nothing_kept;
    reg(c, at + 12, units[i][3], 0, ONES);
  }
}
void irq_reset(struct card *c) {
  for (uintptr_t bank = 0; bank < 2; bank++) never(c, identify, (void *)bank);
  memset(c->irq, 0, sizeof *c->irq);
}

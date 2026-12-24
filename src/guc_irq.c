// Interrupts as GuC's own code gets them (--ucode): the tree the host has
// (irq.c), once more, at registers of GuC's:
//
//   c620, c624            whose reasons there are: as GT_INTR_DW(0) and (1), bit for bit; written 1s take them back
//   c670, c674            one of these bits, as IIR_REG_SELECTOR: whose identity it wants
//   c660, c664            the identity, as INTR_IDENTITY_REG: valid (31), instance (25:20), class (18:16), reasons (15:0)
//   c630 to c648          what it wants to hear, 16 bits for each, in the order of 190030 to 190048
//
// The first two cause its lines 22 and 23. That these registers are the same as the host's was found by giving GuC 70.72.1 the host's
// identities and seeing it do what they say: its timer's (GTPM's bit 9, ARAT) has it end a time slice. What it wrote to c628 and c62c
// (all bits, at its start) isn't known. An engine's bit 8, that it has gone to another context, isn't told here though c630 asks for it: its
// reports by line 17 (guc_ucode.c) say so already.
#include "guc.h"
#include <string.h>

enum { BITS = 0x20, WANTED = 0x30, IDENTITY = 0x60, SELECTOR = 0x70 };
/** GTPM: the GT's power management, class 4 (OTHER), instance 1, as i915 has it (GEN11_GTPM, OTHER_GTPM_INSTANCE). GuC goes by the latter two. */
static const struct irq_place GTPM = {0, 16, 4, 1, 0x19003c, true};

static struct irq_place place(u32 from) { return from == GUC_FROM_GTPM ? GTPM : irq_place((enum source)from); }

void guc_irq_reset(struct guc_irq *q) { memset(q, 0, sizeof *q); }
bool guc_irq_has(u32 at) {
  return (at >= 0xc620 && at < 0xc628) || (at >= 0xc630 && at < 0xc64c) || (at >= 0xc660 && at < 0xc668) ||
         (at >= 0xc670 && at < 0xc678);
}
u32 guc_irq_read(const struct guc_irq *q, u32 at) {
  const u32 off = at - 0xc600, bank = off >> 2 & 1;
  if (off < WANTED) return q->set[bank];
  if (off < IDENTITY) return q->wanted[(off - WANTED) / 4];
  return off < SELECTOR ? q->identity[bank] : 0;
}
void guc_irq_write(struct guc_irq *q, u32 at, u32 v) {
  const u32 off = at - 0xc600, bank = off >> 2 & 1;
  if (off < WANTED) {
    q->set[bank] &= ~v;
    // What came since its identity was given.
    for (u32 i = 0; i < COUNT(q->reasons); i++)
      if (q->reasons[i] != 0 && place(i).bank == bank) q->set[bank] |= BIT(place(i).bit);
  } else if (off < IDENTITY) {
    q->wanted[(off - WANTED) / 4] = v;
  } else if (off < SELECTOR) {
    if (v & BIT(31)) q->identity[bank] = 0;
  } else {
    for (u32 i = 0; i < COUNT(q->reasons); i++) {
      const struct irq_place p = place(i);
      if (q->reasons[i] == 0 || p.bank != bank || !(v >> p.bit & 1)) continue;
      q->identity[bank] = BIT(31) | (u32)p.instance << 20 | (u32)p.irq_class << 16 | q->reasons[i];
      q->reasons[i] = 0;
      break;
    }
  }
}
void guc_irq_raise(struct guc_irq *q, u32 from, u32 reasons) {
  const struct irq_place p = place(from);
  const u32 wanted = q->wanted[(p.enable - 0x190030) / 4];
  const u32 let = reasons & (p.upper ? wanted >> 16 : wanted & 0xffff);
  if (let == 0) return;
  q->reasons[from] |= (u16)let;
  q->set[p.bank] |= BIT(p.bit);
}

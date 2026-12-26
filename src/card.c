// The card as a whole: its parts made in their order, reset together, and
// what they have to do. main.c runs it for QEMU; a test may have one in its
// own process.
#include "host.h"
#include "parts.h"

void work_add(struct card *c, bool (*f)(struct card *c)) {
  if (c->works == (int)COUNT(c->work)) bug("too much to do");
  c->work[c->works++] = f;
}
void card_new(struct card *c) {
  if (c->o.bar2 == 0) c->o.bar2 = 16 * GIB;
  now_ns(c);
  mem_new(c);
  regs_new(c);
  pci_new(c);
  flash_new(c);
  whole_new(c);
  gt_new(c);
  irq_new(c);
  guc_new(c);
  engines_new(c);
  render_new(c);
  eu_new(c);
  display_new(c);
  record_new(c);
}
i64 card_turn(struct card *c) {
  bool more = false;
  for (int i = 0; i < c->works; i++) more |= c->work[i](c);
  const i64 next = timers_run(c);
  return more ? 0 : next;
}
void card_reset_inside(struct card *c) {
  whole_reset(c);
  engines_reset(c);
  host_reset(c);
  render_reset(c);
  regs_reset(c);
  gt_reset(c);
  irq_reset(c);
  guc_reset(c, true);
  guc_reset_media(c, true);
  display_reset(c);
  tlb_forget_ggtt(c);
  tlb_forget(c, ONES, 0, ~0ull);
}
void card_reset(struct card *c) {
  card_reset_inside(c);
  pci_reset(c);
}

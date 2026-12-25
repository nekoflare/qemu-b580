// Interrupts from their reasons to the MSI, as Linux's xe_irq.c takes them.
// (The card is in this process; whoever raises them isn't there.)
#include "../src/parts.h"
#include "client.h"
#include <stdio.h>
#include <string.h>

static struct card *c;
static u32 rd(u32 at) { return mmio_read(c, at); }
static void wr(u32 at, u32 v) { mmio_write(c, at, v); }
/** As dg1_irq_handler does it: what came, in the order of the bits. */
static u32 take(u32 bank, u32 *identities) {
  u32 n = 0;
  wr(0x190008, 0);
  const u32 tile = rd(0x190008);
  if (tile != 0) wr(0x190008, tile);
  const u32 master = rd(0x190010);
  wr(0x190010, master);
  if (master & BIT(bank)) {
    const u32 set = rd(0x190018 + bank * 4);
    for (u32 b = 0; b < 32; b++) {
      if (!(set & BIT(b))) continue;
      wr(0x190070 + bank * 4, BIT(b));
      u32 id = 0;
      while (!(id & BIT(31))) {
        timers_run(c);
        id = rd(0x190060 + bank * 4);
      }
      wr(0x190060 + bank * 4, id);
      identities[n++] = id;
    }
    wr(0x190018 + bank * 4, set);
  }
  wr(0x190008, BIT(31));
  return n;
}
int main(void) {
  static struct card card;
  c = &card;
  if (freopen("tmp/irq-card.txt", "w", stderr) == NULL) return 1;
  VRAM = 1 * GIB;
  card_new(c);
  wr(0x100178, ONES);
  wr(0x190008, BIT(31));
  u32 id[32];

  irq_raise(c, (enum source)RCS0, 1);
  check(rd(0x190010) == 0, "what's not enabled comes");
  // (A real card begins with nothing masked, which Intel's driver for Windows counts on: it never writes most of these.)
  for (u32 at = 0x190090; at <= 0x19011c; at += 4)
    if (reg_find(c, at) != NULL) check(rd(at) == 0, "something's masked from the beginning");
  wr(0x190030, 0x00110011);
  wr(0x190090, ONES);
  irq_raise(c, (enum source)RCS0, 1);
  check(rd(0x190010) == 0, "what's masked comes");
  wr(0x190090, ~0x00110000u);
  wr(0x1900a0, ~0x00110000u);
  wr(0x190038, 0x80000000);
  wr(0x1900e8, 0x7fffffff);
  wr(0x190034, 0x00010001);
  wr(0x1900ac, 0xfffeffff);
  irq_raise(c, (enum source)RCS0, 1);
  irq_raise(c, (enum source)RCS0, 0x118);
  irq_raise(c, FROM_GUC, 0x8000);
  check(rd(0x190008) == (BIT(31) | 1) && rd(0x190010) == 1 && rd(0x190018) == (BIT(0) | BIT(25)), "GT_INTR_DW(0) is %x", rd(0x190018));
  u32 n = take(0, id);
  check(n == 2 && id[0] == 0x80000011 && id[1] == 0x80048000, "%u came: %x, %x", n, id[0], id[1]);
  check(rd(0x190010) == 0, "it's still there: %x", rd(0x190010));

  irq_raise(c, (enum source)VCS2, 1);
  n = take(1, id);
  check(n == 1 && id[0] == 0x80210001, "%u came of the media GT: %x", n, id[0]);

  // One that comes while the last one is looked at isn't lost.
  irq_raise(c, (enum source)BCS0, 1);
  wr(0x190070, BIT(15));
  while (!(rd(0x190060) & BIT(31))) timers_run(c);
  irq_raise(c, (enum source)BCS0, 0x10);
  wr(0x190060, rd(0x190060));
  wr(0x190018, BIT(15));
  check(rd(0x190018) == BIT(15), "one is lost");
  n = take(0, id);
  check(n == 1 && id[0] == 0x80030010, "it's %x", id[0]);
  // And what nobody asked for doesn't go away.
  irq_raise(c, (enum source)BCS0, 1);
  wr(0x190018, BIT(15));
  check(rd(0x190018) == BIT(15), "it went without its identity");
  irq_display(c, true);
  check(rd(0x190010) == (BIT(16) | 1), "the display's isn't there: %x", rd(0x190010));
  irq_display(c, false);
  if (checks_failed == 0) return 0;
  printf("see tmp/irq-card.txt\n");
  return 1;
}

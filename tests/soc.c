// The power controller's mailbox, as Linux's xe_pcode.c uses it, with the
// commands xe_hwmon.c gives; and energy, which goes on.
#include "client.h"
#include <unistd.h>

static u32 pcode(struct client *k, u32 command, u32 *data) {
  check(!(rd32(k, 0x138124) & BIT(31)), "the mailbox is busy");
  wr32(k, 0x138128, data[0]);
  wr32(k, 0x13812c, data[1]);
  wr32(k, 0x138124, BIT(31) | command);
  check(wait32(k, 0x138124, BIT(31), 0, 100), "command %x never ends", command);
  data[0] = rd32(k, 0x138128);
  data[1] = rd32(k, 0x13812c);
  return rd32(k, 0x138124) & 0xff;
}

int main(void) {
  struct client *k = client_start(NULL);
  client_enable(k);
  u32 d[2] = {0, 0};
  check(pcode(k, 0x7e, d) == 0 && (d[0] & 1), "initialization isn't done: %x", d[0]);
  d[0] = d[1] = 0;
  check(pcode(k, 0x7c | 6 << 8, d) == 0 && !(d[0] & 0x8000) && (d[1] & 0x8000), "the board's limits are %x, %x", d[0], d[1]);
  check(pcode(k, 0x7c | 7 << 8, d) == 0 && !client_said(k, "DANGER"), "the limits it has aren't let be written back");
  d[1] = 0x8000 | 300 * 8;
  pcode(k, 0x7c | 7 << 8, d);
  check(client_said(k, "DANGER"), "300 W are nothing to it");
  check(pcode(k, 0x25 | 1 << 8, d) == 0 && d[0] == 12, "there are %u sensors", d[0]);
  check(pcode(k, 0x25 | 2 << 8 | 7 << 16, d) == 3, "a seventh group of sensors is there");
  check(pcode(k, 0x7f, d) == 1, "a command nobody knows is carried out");

  const u32 before = rd32(k, 0x360234);
  usleep(20000);
  const u32 joules = (rd32(k, 0x360234) - before) >> 4;
  check(joules > 300 && joules < 100000, "in 20 ms the board took %u / 1024 J", joules);
  return client_end(k);
}

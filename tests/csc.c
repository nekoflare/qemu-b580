// The security controller's mailbox, as Linux's mei-gsc driver goes about it:
// a reset, a greeting, who's there, and its version.
#include "client.h"
#include <string.h>

enum { WRITE = 0x374000, HOST = 0x374004, READ = 0x374008, ITS = 0x37400c };

/** Waits for the interrupt's cause, and takes it back. */
static bool caused(struct client *k) {
  if (!wait32(k, HOST, 2, 2, 200)) return false;
  wr32(k, HOST, rd32(k, HOST));
  return true;
}
static void tell(struct client *k, u8 client, u8 host, const void *data, u32 n) {
  u32 w[64] = {0};
  memcpy(w, data, n);
  wr32(k, WRITE, client | (u32)host << 8 | n << 16 | BIT(31));
  for (u32 i = 0; i < (n + 3) / 4; i++) wr32(k, WRITE, w[i]);
  wr32(k, HOST, (rd32(k, HOST) & ~2u) | 4);
}
/** The next message; gives its header, 0: there's none. */
static u32 hear(struct client *k, u32 *w) {
  for (int i = 0; i < 100 && FIELD(rd32(k, ITS), 23, 16) == FIELD(rd32(k, ITS), 15, 8); i++) caused(k);
  if (FIELD(rd32(k, ITS), 23, 16) == FIELD(rd32(k, ITS), 15, 8)) return 0;
  const u32 h = rd32(k, READ);
  for (u32 i = 0; i < (FIELD(h, 24, 16) + 3) / 4 && i < 64; i++) w[i] = rd32(k, READ);
  return h;
}

int main(void) {
  struct client *k = client_start(NULL);
  client_enable(k);
  u32 w[64];
  // (The error from before the driver would hold the interrupt up.)
  wr32(k, 0x100178, rd32(k, 0x100178));
  wr32(k, 0x190008, BIT(31));
  wr32(k, HOST, 0x10 | 4 | 2 | 1);
  check((rd32(k, HOST) & 0x18) == 0x10 && !(rd32(k, ITS) & 8), "in reset the CSRs are %08x, %08x", rd32(k, HOST), rd32(k, ITS));
  check(wait32(k, 0x190010, BIT(10), BIT(10), 200), "GFX_MSTR_IRQ is %08x", rd32(k, 0x190010));
  check(client_msi(k, 200), "there's no interrupt when it's ready");
  // Acknowledged, it's quiet, though its cause is still there: Windows has another driver look after that, later.
  wr32(k, 0x190008, 0);
  wr32(k, 0x190010, rd32(k, 0x190010));
  check(rd32(k, 0x190010) == 0 && (rd32(k, HOST) & 2), "it's acknowledged, and GFX_MSTR_IRQ is %08x, the CSR %08x", rd32(k, 0x190010), rd32(k, HOST));
  wr32(k, 0x190008, BIT(31));
  check(!client_msi(k, 20), "it interrupts again for the same");
  check(caused(k) && (rd32(k, ITS) & 8), "it isn't ready after a reset");
  wr32(k, HOST, 4 | 8 | 1);

  tell(k, 0, 0, (const u8[4]){1, 0, 2, 2}, 4);
  check(client_msi(k, 200) && rd32(k, 0x190010) == BIT(10), "its answer doesn't interrupt");
  check(hear(k, w) == (4 << 16 | BIT(31)) && w[0] == 0x02000081, "the greeting's answer is %08x", w[0]);
  tell(k, 0, 0, (const u8[4]){4, 3}, 4);
  check(FIELD(hear(k, w), 24, 16) == 36 && w[1] == 0x100 && w[2] == 0, "who's there: %08x %08x %08x", w[1], w[2], w[3]);
  tell(k, 0, 0, (const u8[4]){5, 8}, 4);
  check(FIELD(hear(k, w), 24, 16) == 28 && w[1] == 0xe2c2afa2, "its client is %08x...", w[1]);
  tell(k, 0, 0, (const u8[4]){6, 8, 1}, 4);
  check(hear(k, w) != 0 && w[0] == 0x00010886, "it's connected with %08x", w[0]);
  check(hear(k, w) != 0 && w[0] == 0x00010808, "it lets a message come with %08x", w[0]);
  tell(k, 8, 1, (const u8[4]){0xff, 2}, 4);
  wait32(k, HOST, 0xff00, 0, 1); // (a while)
  check(FIELD(rd32(k, ITS), 23, 16) == FIELD(rd32(k, ITS), 15, 8), "it answers before it's let");
  tell(k, 0, 0, (const u8[8]){8, 8, 1}, 8);
  check((hear(k, w) & 0xffff) == 0x0108 && w[0] == 0x000082ff && w[1] >> 16 == 20, "its version is %08x %08x", w[0], w[1]);
  check(hear(k, w) != 0 && w[0] == 0x00010808, "it lets another come with %08x", w[0]);

  // Nonsense: more than the ring holds.
  wr32(k, WRITE, 0x81ff0000);
  wr32(k, HOST, 4 | 8 | 1);
  check(wait32(k, ITS, 8, 0, 200) && client_said(k, "more than its ring holds"), "it takes 511 bytes for a message");
  for (int i = 0; i < 300; i++) wr32(k, WRITE, 0);
  check(client_said(k, "the ring is full"), "the ring takes 300 words");
  return client_end(k);
}

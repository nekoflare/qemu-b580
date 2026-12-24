// --trace: accesses in words, and a register that's polled once, with how
// often.
#include "client.h"

int main(void) {
  struct client *k = client_start((const char *[]){"--trace", NULL});
  client_enable(k);
  check(client_said(k, "writes configuration space 4 (command): 0006  memory, bus master"), "PCI's command register");
  rd32(k, 0xd8c);
  check(client_said(k, "reads  GMD_ID (d8c): 05004000  architecture 20, release 1, revision 0"), "GMD_ID");
  wr32(k, 0xa188, 0x00010001);
  check(client_said(k, "(a188): 00010001  the GT is wanted, mask 1"), "forcewake");
  wr32(k, 0x2229c, 0x00080008);
  check(client_said(k, "writes bcs0's GFX_MODE (2229c): 00080008  no legacy mode, mask 8"), "an engine's register");
  wr32(k, 0xd8c, 0);
  check(client_said(k, "has the GGTT's entries that were written arrive"), "GMD_ID when it's written");
  for (int i = 0; i < 100; i++) rd32(k, 0xd8c);
  rd32(k, 0x1901f8);
  check(client_said(k, "(99 times more)"), "what's polled is counted");
  wr64(k, 0x800000 + 8 * 0xfe, 3ull << 52 | 0x12345003);
  check(client_said(k, "writes the GGTT's entry of 000fe000: 0030000012345003  video memory at 12345000, PAT 3"), "the GGTT's");
  return client_end(k);
}

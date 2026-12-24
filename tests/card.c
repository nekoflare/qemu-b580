// What any driver meets first: configuration space, the BARs, which card it
// is, video memory, the GGTT's table, and a reset.
#include "client.h"
#include <string.h>

int main(void) {
  struct client *k = client_start(NULL);

  check(cfg32(k, 0) == 0xe20b8086, "the IDs are %08x", cfg32(k, 0));
  check(cfg32(k, 0x2c) == 0x60201849, "the subsystem's are %08x", cfg32(k, 0x2c));
  // The capabilities, as they're linked.
  u32 seen = 0, at = cfg32(k, 0x34) & 0xff;
  for (int i = 0; i < 16 && at != 0; i++) {
    const u32 cap = cfg32(k, at);
    seen |= BIT(cap & 31);
    at = cap >> 8 & 0xff;
  }
  check(at == 0 && (seen & (BIT(1) | BIT(5) | BIT(16))) == (BIT(1) | BIT(5) | BIT(16)), "the capabilities are %x", seen);

  client_enable(k);
  check((cfg32(k, 4) & 6) == 6, "the command register is %08x", cfg32(k, 4));
  check(rd32(k, 0xd8c) == 0x05004000, "GMD_ID is %08x", rd32(k, 0xd8c));

  // Video memory: what a CPU writes straight is what's read by messages.
  k->vram[0x1234] = 0x5a;
  struct {
    u64 offset;
    u32 region, count;
    u8 data[4];
  } a = {0x1234, 2, 4, {0}};
  check(client_ask(k, 9, &a, 16, &a, sizeof a) == 20 && a.data[0] == 0x5a, "BAR 2 isn't video memory");

  // The GGTT's table keeps what's written.
  wr64(k, 0x800000 + 8 * 0x1234, 0x0000000012345003ull);
  check(rd64(k, 0x800000 + 8 * 0x1234) == 0x0000000012345003ull, "an entry of the GGTT's is %llx",
        (unsigned long long)rd64(k, 0x800000 + 8 * 0x1234));

  client_reset(k);
  check((cfg32(k, 4) & 6) == 0, "after a reset it's still a bus master");
  check(k->vram[0x1234] == 0x5a, "a reset clears video memory");
  return client_end(k);
}

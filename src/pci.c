// Configuration space, as `lspci -vvv` has it of a real one: the header, and
// the capabilities in the same places. QEMU itself keeps the BARs' addresses
// and the MSI's, but passes on all that's written; what it asks here is what's
// there. The BARs' and the MSI's addresses are of no use here, whether
// there's a bus master, a power state and a mask of the MSI is.
#include "b580.h"
#include <stdlib.h>
#include <string.h>

enum { SIZE = 4096 };
struct pci {
  u8 bytes[SIZE];
  /** Which bits a write changes. */
  u8 bits[SIZE];
  /** Until then, by now_ns(), the card may still be busy with a function level reset. */
  u64 rests;
};
enum { COMMAND = 0x04, DEVICE_CONTROL = 0x78, MSI = 0xac, POWER = 0xd4 };
enum { MSI_MASK = MSI + 0x10, MSI_PENDING = MSI + 0x14 };

static void put(struct pci *p, u32 at, u32 v, u32 bits) {
  memcpy(p->bytes + at, &v, 4);
  memcpy(p->bits + at, &bits, 4);
}
void pci_reset(struct card *c) {
  struct pci *p = c->pci;
  memset(p, 0, sizeof *p);
  // BAR 2's size: a power of two from 256 MiB to 16 GiB.
  const u64 bar2 = c->o.bar2;
  const u32 size = (u32)__builtin_ctzll(bar2 / MIB);
  put(p, 0x00, 0xe20b8086, 0);
  // Capabilities are there; memory and bus mastering, INTx off.
  put(p, 0x04, 0x00100000, 0x0546);
  // A display controller, VGA.
  put(p, 0x08, 0x03000000, 0);
  put(p, 0x0c, 0, 0xff);
  // BAR 0: 16 MiB, 64 bits; BAR 2: 16 GiB or less, 64 bits, prefetchable; the option ROM: 2 MiB.
  put(p, 0x10, 0x00000004, 0xff000000);
  put(p, 0x14, 0, ONES);
  put(p, 0x18, 0x0000000c, (u32)~(bar2 - 1) & 0xfffffff0);
  put(p, 0x1c, 0, (u32)(~(bar2 - 1) >> 32));
  put(p, 0x2c, 0x60201849, 0);
  put(p, 0x30, 0, c->o.rom != NULL ? 0xffe00001 : 0);
  put(p, 0x34, 0x40, 0);
  // Intel's own.
  put(p, 0x40, 0x010c7009, 0);
  // PCI Express 2, an endpoint: 256 bytes, extended tags, function level reset. Its link is one to a switch on the
  // card: 2.5 GT/s x1.
  put(p, 0x70, 0x0002ac10, 0);
  put(p, 0x74, 0x10008fe1, 0);
  put(p, 0x78, 0x00002910, 0x0000ffff);
  put(p, 0x7c, 0x00400c11, 0);
  put(p, 0x80, 0x00110000, 0x000007fb);
  put(p, 0x94, 0x00700812, 0);
  put(p, 0x98, 0x00000400, 0x0000ffff);
  put(p, 0x9c, 0x00000002, 0);
  put(p, 0xa0, 0x00000001, 0);
  // MSI: one, 64 bits, maskable. (There's no INTx: the pin at 0x3d is 0, on the real one, too.)
  put(p, 0xac, 0x0180d005, 0x00010000);
  put(p, 0xb0, 0, 0xfffffffc);
  put(p, 0xb4, 0, ONES);
  put(p, 0xb8, 0, 0xffff);
  put(p, 0xbc, 0, 1);
  // Power management: D0 and D3hot.
  put(p, 0xd0, 0x48030001, 0);
  put(p, 0xd4, 0x00000008, 0x00000103);
  // Alternative routing IDs; address translation; a resizable BAR 2, 256 MiB to 16 GiB; latency tolerance. (QEMU shows
  // a guest the one size it has, and nothing else to choose: resizing it takes the host's side, too. So its size is an
  // option here.)
  put(p, 0x100, 0x2001000e, 0);
  put(p, 0x200, 0x4201000f, 0);
  put(p, 0x204, 0, 0x801f0000);
  put(p, 0x400, 0x00010018, 0);
  put(p, 0x404, 0x10011001, ONES);
  put(p, 0x420, 0x40010015, 0);
  put(p, 0x424, 0x0007f000, 0);
  put(p, 0x428, 0x00000022 | size << 8, 0);
}
void pci_new(struct card *c) {
  c->pci = calloc(1, sizeof *c->pci);
  pci_reset(c);
}
bool bus_master(struct card *c) { return (c->pci->bytes[COMMAND] & 4) != 0; }

bool pci_decodes(struct card *c, const char *what) {
  const struct pci *p = c->pci;
  if ((p->bytes[POWER] & 3) != 0) {
    say(c, WRONG,
        "%s is used while the card is in D3hot (PCI's power management, %x bits 1:0): it only answers to configuration "
        "space there, and reads are all ones",
        what, POWER);
    return false;
  }
  if (now_ns(c) < p->rests)
    say(c, WRONG,
        "%s is used within 100 ms of a function level reset: PCI Express gives the card that long, and until then it "
        "needn't answer",
        what);
  return true;
}

bool msi_goes(struct card *c) {
  struct pci *p = c->pci;
  if (!(p->bytes[MSI + 2] & 1)) {
    say(c, NOTE, "there's an interrupt, and MSIs are off (PCI's MSI capability, %x bit 16): it has no other kind", MSI);
    return false;
  }
  if (!bus_master(c)) {
    say(c, WRONG,
        "there's an interrupt, and the card isn't a bus master (PCI's command register, bit 2): an MSI is a write to "
        "memory, and isn't sent");
    return false;
  }
  if (p->bytes[MSI_MASK] & 1) {
    p->bytes[MSI_PENDING] |= 1;
    return false;
  }
  return true;
}

void config_read(struct card *c, u32 at, void *to, u32 n) {
  memset(to, 0, n);
  if (at < SIZE) memcpy(to, c->pci->bytes + at, n <= SIZE - at ? n : SIZE - at);
}
void config_write(struct card *c, u32 at, const void *from, u32 n) {
  struct pci *p = c->pci;
  const u8 *v = from;
  for (u32 i = 0; i < n && at + i < SIZE; i++) {
    const u8 bits = p->bits[at + i];
    p->bytes[at + i] = (u8)((p->bytes[at + i] & ~bits) | (v[i] & bits));
  }
  // Function level reset: DevCtl's bit 15.
  if (p->bytes[DEVICE_CONTROL + 1] & 0x80) {
    card_reset(c);
    p->rests = now_ns(c) + 100 * MS;
    return;
  }
  // The MSI that came while it was masked.
  if ((p->bytes[MSI_PENDING] & 1) && !(p->bytes[MSI_MASK] & 1)) {
    p->bytes[MSI_PENDING] &= 0xfe;
    msi_send(c);
  }
}

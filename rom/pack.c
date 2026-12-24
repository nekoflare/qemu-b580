// pack DRIVER.efi OUT.rom: puts the driver into a PCI expansion ROM, as the
// PCI Firmware Specification 3.3 (5) and the UEFI specification (14.4.2) have
// it, and after it a VBT of our own making, which tells display drivers how
// the card's outputs are wired.
//
// A ROM is a chain of images. Each begins with 55 aa, has a structure "PCIR"
// that says whose it is, how long, and of which kind, and is a multiple of
// 512 bytes. The first image here is the UEFI driver, as it was linked, with a
// header before it; the second is of no kind that anybody runs, and has the
// VBT.
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;

/** The card's ROM BAR is that big (lspci). */
enum { MOST = 2 << 20, BLOCK = 512 };
static u8 rom[MOST];
static u32 size;

static void put(u32 at, u32 bytes, u32 v) {
  for (u32 i = 0; i < bytes; i++) rom[at + i] = (u8)(v >> (8 * i));
}
static void add(u32 bytes, u32 v) {
  put(size, bytes, v);
  size += bytes;
}

// -------------------------------------------------------------- the images

enum { EFI = 3, NOBODYS = 0xf0 };
/** Where an image's PCIR is, and how much is before its contents. */
enum { PCIR = 0x1c, HEADER = 0x40 };

/** The header of an image, at `size`, whose contents come next. */
static u32 image(void) {
  const u32 at = size;
  put(at, 2, 0xaa55);
  put(at + 0x18, 2, PCIR);
  size += HEADER;
  return at;
}
/** Its contents are there: fills it up, and says so. */
static void image_ends(u32 at, u32 kind, bool last) {
  size = (size + BLOCK - 1) / BLOCK * BLOCK;
  const u32 p = at + PCIR, blocks = (size - at) / BLOCK;
  if (blocks > 0xffff) fputs("pack: the image is too long\n", stderr), exit(1);
  memcpy(rom + p, "PCIR", 4);
  put(p + 4, 2, 0x8086);
  put(p + 6, 2, 0xe20b);
  // PCI 3.0's: 28 bytes. A display controller, VGA.
  put(p + 0x0a, 2, 0x1c);
  put(p + 0x0c, 1, 3);
  put(p + 0x0d, 3, 0x030000);
  put(p + 0x10, 2, blocks);
  put(p + 0x14, 1, kind);
  put(p + 0x15, 1, last ? 0x80 : 0);
  // (How long it is while it's in use: the same.)
  put(p + 0x16, 2, blocks);
  if (kind == EFI) put(at + 2, 2, blocks);
}
static void efi_image(const char *path) {
  const u32 at = image();
  FILE *f = fopen(path, "rb");
  if (f == NULL) perror(path), exit(1);
  // (Half of the ROM at the most, so that the VBT's room is never a question.)
  const u32 n = (u32)fread(rom + size, 1, MOST / 2, f);
  const bool whole = n > 0 && fgetc(f) == EOF && !ferror(f);
  fclose(f);
  if (!whole || memcmp(rom + size, "MZ", 2) != 0) fprintf(stderr, "pack: %s isn't a driver, or it's too big\n", path), exit(1);
  size += n;
  // UEFI's: its signature, a boot service driver, for x86-64, not compressed, and where it begins.
  put(at + 4, 4, 0x0ef1);
  put(at + 8, 2, 11);
  put(at + 0x0a, 2, 0x8664);
  put(at + 0x0c, 2, 0);
  put(at + 0x16, 2, HEADER);
  image_ends(at, EFI, false);
}

// ----------------------------------------------------------------- the VBT

// What drivers read of it, by Linux's intel_vbt_defs.h, and what for, by its
// intel_bios.c: which ports there are, what each can be, and by which pins
// its monitor is asked for its EDID. It has the two blocks a card without a
// panel of its own needs. Nothing is a copy of a real card's.

/** Of its kind of blocks: the newest version whose devices have a size all kernels since 6.11 know, which is where the B580 begins. */
enum { VBT_VERSION = 256, DEVICE_BYTES = 40 };
/** A device: what it can be (DEVICE_TYPE_*). */
enum {
  CLASS_EXTENSION = 1 << 15,
  POWER_MANAGEMENT = 1 << 14,
  HOTPLUG = 1 << 13,
  NOT_HDMI = 1 << 11,
  HIGH_SPEED = 1 << 6,
  TMDS = 1 << 4,
  DISPLAYPORT = 1 << 2,
  DIGITAL = 1 << 1,
};
/** A real one's connectors: three are DisplayPort, and take an adapter to HDMI; the third port's is HDMI alone. */
static const struct output {
  u16 handle;
  /** DVO_PORT_*: PORT_TC1 to TC4 of this display, F to I, as HDMI's or DisplayPort's. */
  u8 port;
  /** DP_AUX_F to I. */
  u8 aux;
  /** ADLP_DDC_BUS_PORT_TC1 to TC4, which Linux takes to GMBUS's pins 9 to 12. */
  u8 ddc;
  bool displayport;
  /** Its lanes are the other way round: so a real one's firmware sets TC3 up (DDI_BUF_CTL's bit 16). The others' aren't known. */
  bool reversed;
} OUTPUTS[] = {
    {0x0004, 13, 0x60, 3, true, false},
    {0x0040, 15, 0x70, 4, true, false},
    {0x0020, 18, 0, 5, false, true},
    {0x0010, 19, 0x90, 6, true, false},
};

static void block(u32 id, u32 bytes) {
  add(1, id);
  add(2, bytes);
}
static void device(const struct output *o) {
  const u32 at = size;
  add(2, o->handle);
  add(2, CLASS_EXTENSION | POWER_MANAGEMENT | HOTPLUG | HIGH_SPEED | TMDS | DIGITAL | (o->displayport ? DISPLAYPORT : 0));
  // HDMI's highest clock: 594 MHz (3, in the upper three bits). (Its levels aren't here: this display has Linux's.)
  put(at + 7, 1, 3 << 5);
  put(at + 16, 1, o->port);
  put(at + 19, 1, o->ddc);
  // Four lanes (less 1); HDMI, DisplayPort, TMDS.
  put(at + 23, 1, 3 << 6 | (o->reversed ? 1 << 1 : 0));
  put(at + 24, 1, 1 | (o->displayport ? 1 << 1 : 0) | 1 << 2);
  put(at + 25, 1, o->aux);
  // DisplayPort's highest rate: the display's own (0).
  size = at + DEVICE_BYTES;
}
static void vbt(void) {
  const u32 at = size;
  // Its header: 48 bytes.
  memcpy(rom + at, "$VBT ARC B580 EMU   ", 20);
  size += 20;
  add(2, 100);
  add(2, 48);
  size += 4; // the size and the sum, when all is there
  add(4, 48);
  size += 16;
  const u32 bdb = size;
  memcpy(rom + bdb, "BIOS_DATA_BLOCK ", 16);
  size += 16;
  add(2, VBT_VERSION);
  add(2, 22);
  size += 2;
  // General features: digital outputs, and no others.
  block(1, 7);
  size += 4;
  add(1, 1 << 2);
  size += 2;
  // General definitions: 5 bytes, whose last is a device's size, and the devices.
  const u32 count = sizeof OUTPUTS / sizeof OUTPUTS[0];
  block(2, 5 + count * DEVICE_BYTES);
  size += 4;
  add(1, DEVICE_BYTES);
  for (u32 i = 0; i < count; i++) device(&OUTPUTS[i]);
  put(bdb + 20, 2, size - bdb);
  put(at + 24, 2, size - at);
  u8 sum = 0;
  for (u32 i = at; i < size; i++) sum += rom[i];
  put(at + 26, 1, (u8)-sum);
}

int main(int n, char **args) {
  if (n != 3) fputs("usage: pack DRIVER.efi OUT.rom\n", stderr), exit(2);
  efi_image(args[1]);
  const u32 at = image();
  vbt();
  image_ends(at, NOBODYS, true);
  FILE *f = fopen(args[2], "wb");
  if (f == NULL || fwrite(rom, 1, size, f) != size || fclose(f) != 0) perror(args[2]), exit(1);
  fprintf(stderr, "%s: %u bytes\n", args[2], size);
}

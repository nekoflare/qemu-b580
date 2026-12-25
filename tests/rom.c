// The option ROM (rom/): its images as firmwares and Linux look at them, the
// VBT as Linux's intel_bios.c reads it, and the driver itself, for which
// this is the firmware: it's compiled for this computer, and its card is the
// one the client has.
#include "client.h"
#include "../rom/efi.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static u32 u16_at(const u8 *b, u32 at) { return b[at] | (u32)b[at + 1] << 8; }
static u32 u32_at(const u8 *b, u32 at) { return u16_at(b, at) | u16_at(b, at + 2) << 16; }

// -------------------------------------------------------------- the images

enum { ROM_SIZE = 2 << 20 };
static u8 rom[ROM_SIZE];

/** Linux's pci_get_rom_size (drivers/pci/rom.c), and what UEFI's PCI bus driver looks for. Gives how long all images are. */
static u32 images(void) {
  u32 at = 0, efi = 0;
  for (bool last = false; !last;) {
    check(at + 0x40 < ROM_SIZE && u16_at(rom, at) == 0xaa55, "there's no image at %x", at);
    const u32 pcir = at + u16_at(rom, at + 0x18);
    if (pcir % 4 != 0 || pcir + 24 > ROM_SIZE || memcmp(rom + pcir, "PCIR", 4) != 0) {
      check(false, "the image at %x has no PCIR", at);
      return at;
    }
    check(u32_at(rom, pcir + 4) == 0xe20b8086, "the image at %x is for %08x", at, u32_at(rom, pcir + 4));
    const u32 size = u16_at(rom, pcir + 0x10) * 512;
    if (rom[pcir + 0x14] == 3) {
      efi++;
      check(u32_at(rom, at + 4) == 0x0ef1 && u16_at(rom, at + 8) == 11 && u16_at(rom, at + 0x0a) == 0x8664 && u16_at(rom, at + 0x0c) == 0,
            "the header of the UEFI image is wrong");
      check(u16_at(rom, at + 2) * 512u <= size, "the UEFI image is longer than the image");
      const u32 mz = at + u16_at(rom, at + 0x16), pe = mz + u32_at(rom, mz + 0x3c);
      check(u16_at(rom, mz) == 0x5a4d && pe + 0x60 < at + size && u32_at(rom, pe) == 0x4550 && u16_at(rom, pe + 4) == 0x8664 &&
                u16_at(rom, pe + 0x5c) == 11,
            "the UEFI image isn't a boot service driver for x86-64");
    }
    last = (rom[pcir + 0x15] & 0x80) != 0;
    check(size > 0, "the image at %x has no size", at);
    if (size == 0) break;
    at += size;
  }
  check(efi == 1, "there are %u UEFI images", efi);
  return at;
}

/** oprom_get_vbt, intel_bios_is_valid_vbt, find_raw_section, parse_general_definitions (i915/display/intel_bios.c). */
static void vbt(u32 end) {
  u32 at = 0;
  while (at < end && memcmp(rom + at, "$VBT", 4) != 0) at += 4;
  check(at < end, "there's no VBT");
  if (at >= end) return;
  const u8 *v = rom + at;
  const u32 size = u16_at(v, 24), bdb = u32_at(v, 28);
  check(at + size <= end && bdb + 22 < size && memcmp(v + bdb, "BIOS_DATA_BLOCK ", 16) == 0 && bdb + u16_at(v, bdb + 20) == size,
        "the VBT's sizes don't fit");
  u8 sum = 0;
  for (u32 i = 0; i < size; i++) sum += v[i];
  check(sum == 0, "the VBT doesn't add up");
  check(u16_at(v, bdb + 16) == 256, "the VBT's version is %u", u16_at(v, bdb + 16));
  u32 ports = 0;
  for (u32 b = bdb + u16_at(v, bdb + 18); b + 3 < size; b += 3 + u16_at(v, b + 1)) {
    check(b + 3 + u16_at(v, b + 1) <= size, "block %u goes past the VBT's end", v[b]);
    if (v[b] != 2) continue;
    const u8 *d = v + b + 3;
    check(d[4] == 40 && (u16_at(v, b + 1) - 5) % 40 == 0, "a device has %u bytes", d[4]);
    for (u32 i = 5; i + 40 <= u16_at(v, b + 1); i += 40) {
      // xelpd_port_mapping: TC1 to TC4 are F to I, by HDMI's or DisplayPort's numbers.
      static const u8 of_port[4][2] = {{14, 13}, {16, 15}, {18, 17}, {20, 19}};
      const u32 type = u16_at(d, i + 2);
      int port = -1;
      for (int p = 0; p < 4; p++)
        if (d[i + 16] == of_port[p][0] || d[i + 16] == of_port[p][1]) port = p;
      check(port >= 0, "a device is on port %u", d[i + 16]);
      if (port < 0) continue;
      ports |= BIT(port);
      check((type & 0x10) != 0 && (type & 0x800) == 0, "TC%d can't be HDMI: %x", port + 1, type);
      // As the real one's connectors are: HDMI alone on TC3.
      check(((type & 4) != 0) == (port != 2), "TC%d is of type %x", port + 1, type);
      check(d[i + 19] == port + 3, "TC%d's DDC is on pin %u", port + 1, d[i + 19]);
      check((type & 4) == 0 || d[i + 25] == 0x60 + port * 0x10, "TC%d's AUX is %x", port + 1, d[i + 25]);
      // Four lanes, TC3's the other way round; and no levels of its own, which Linux warns about.
      check((d[i + 23] & 0xe2) == (port == 2 ? 0xc2 : 0xc0), "TC%d's lanes: %x", port + 1, d[i + 23]);
    }
  }
  check(ports == 15, "the VBT has ports %x", ports);
}

// ------------------------------------------------------------ the firmware

static struct client *k;
/** How often it waited, and how long in all, µs. */
static u64 waited;

static struct {
  efi_handle on;
  struct guid what;
  void *is;
} protocols[32];
static int nprotocols;
/** Who has the card's PCI protocol open: the driver, and its children. */
static int opened;

static void *find(efi_handle on, const struct guid *what) {
  for (int i = 0; i < nprotocols; i++)
    if (protocols[i].on == on && memcmp(&protocols[i].what, what, sizeof *what) == 0) return protocols[i].is;
  return NULL;
}
static efi_status EFIAPI allocate_pool(u32 type, size_t size, void **to) {
  *to = malloc(size);
  // (Memory that nobody cleared.)
  memset(*to, 0xa5, size);
  return EFI_SUCCESS;
}
static efi_status EFIAPI free_pool(void *at) {
  free(at);
  return EFI_SUCCESS;
}
static efi_status EFIAPI stall(size_t us) {
  waited += us;
  usleep((useconds_t)us);
  return EFI_SUCCESS;
}
static efi_status EFIAPI open_protocol(efi_handle of, const struct guid *what, void **to, efi_handle agent, efi_handle controller, u32 how) {
  *to = find(of, what);
  if (*to == NULL) return EFI_UNSUPPORTED;
  if (how == BY_DRIVER || how == BY_CHILD_CONTROLLER) opened++;
  return EFI_SUCCESS;
}
static efi_status EFIAPI close_protocol(efi_handle of, const struct guid *what, efi_handle agent, efi_handle controller) {
  if (find(of, what) == NULL) return EFI_UNSUPPORTED;
  opened--;
  return EFI_SUCCESS;
}
static efi_status EFIAPI install_protocols(efi_handle *on, ...) {
  static char handles[16];
  static int n;
  if (*on == NULL) *on = &handles[n++];
  __builtin_ms_va_list args;
  __builtin_ms_va_start(args, on);
  for (const struct guid *g; (g = __builtin_va_arg(args, const struct guid *)) != NULL;) {
    protocols[nprotocols].on = *on;
    protocols[nprotocols].what = *g;
    protocols[nprotocols++].is = __builtin_va_arg(args, void *);
  }
  __builtin_ms_va_end(args);
  return EFI_SUCCESS;
}
static efi_status EFIAPI uninstall_protocols(efi_handle on, ...) {
  __builtin_ms_va_list args;
  __builtin_ms_va_start(args, on);
  for (const struct guid *g; (g = __builtin_va_arg(args, const struct guid *)) != NULL;) {
    const void *is = __builtin_va_arg(args, void *);
    check(is != NULL && find(on, g) == is, "a protocol that isn't there is uninstalled");
    for (int i = 0; i < nprotocols; i++)
      if (protocols[i].on == on && protocols[i].is == is) protocols[i].on = NULL;
  }
  __builtin_ms_va_end(args);
  return EFI_SUCCESS;
}

/** TC3's PLL doesn't lock until it's been switched off so often. */
static int broken;
static efi_status EFIAPI mem_read(struct pci_io *p, u32 width, u8 bar, u64 at, size_t n, void *to) {
  check(width == WIDTH_U32 && bar == 0 && n == 1, "a read of BAR %u, %zu of kind %u", bar, n, width);
  *(u32 *)to = rd32(k, (u32)at);
  if (at == 0x16f660 && broken > 0) *(u32 *)to &= ~(BIT(30) | BIT(26));
  return EFI_SUCCESS;
}
static efi_status EFIAPI mem_write(struct pci_io *p, u32 width, u8 bar, u64 at, size_t n, const void *from) {
  check(width == WIDTH_U32 && bar == 0 && n == 1, "a write of BAR %u, %zu of kind %u", bar, n, width);
  wr32(k, (u32)at, *(const u32 *)from);
  if (at == 0x64530 && *(const u32 *)from == 0 && broken > 0) broken--;
  return EFI_SUCCESS;
}
/** BAR 2 is where the client has mapped it. */
static efi_status EFIAPI pci_config_read(struct pci_io *p, u32 width, u32 at, size_t n, void *to) {
  for (u32 i = 0; i < n; i++) {
    const u32 a = at + i * 4;
    ((u32 *)to)[i] = a == 0x18 ? (u32)(uintptr_t)k->vram | 0xc : a == 0x1c ? (u32)((uintptr_t)k->vram >> 32) : cfg32(k, a);
  }
  return EFI_SUCCESS;
}
static efi_status EFIAPI attributes(struct pci_io *p, u32 what, u64 bits, u64 *was) {
  check(what == ATTRIBUTES_ENABLE && bits == ATTRIBUTE_MEMORY, "attributes %u %llx", what, (unsigned long long)bits);
  cfg_write(k, 4, cfg32(k, 4) | 2, 2);
  return EFI_SUCCESS;
}

// -------------------------------------------------------------- the driver

extern efi_status EFIAPI driver_entry(efi_handle image, struct system_table *table);

/** The monitor's picture, as --picture writes it: a pixel, or -1 where there's none. */
static const char PICTURE[] = "tmp/rom-monitor.ppm";
static u8 *seen;
static u32 seen_width, seen_height;
static bool look_at_monitor(void) {
  unlink(PICTURE);
  kill(k->card, SIGUSR1);
  for (int i = 0; i < 200; i++) {
    usleep(10000);
    FILE *f = fopen(PICTURE, "rb");
    if (f == NULL) continue;
    seen = realloc(seen, 1920 * 1200 * 3);
    seen_width = seen_height = 0;
    const bool whole = fscanf(f, "P6 %u %u 255", &seen_width, &seen_height) == 2 && fgetc(f) == '\n' && seen_width <= 1920 &&
                       seen_height <= 1200 && fread(seen, 3, seen_width * seen_height, f) == seen_width * seen_height;
    fclose(f);
    if (whole) return true;
  }
  return false;
}
static u32 pixel(u32 x, u32 y) {
  if (x >= seen_width || y >= seen_height) return ~0u;
  const u8 *p = seen + (y * seen_width + x) * 3;
  return (u32)p[0] << 16 | (u32)p[1] << 8 | p[2];
}

/** Lines, a moved and an overlapping block, and what may not be. */
static void draw(struct gop *g) {
  const u32 w = g->mode->info->width, h = g->mode->info->height;
  static u32 block[64 * 32], back[80 * 40];
  for (u32 i = 0; i < 64 * 32; i++) block[i] = (i % 64) * 4 << 16 | (i / 64) * 8 << 8 | 0x40;
  u32 color = 0x204060;
  check(g->blt(g, &color, BLT_FILL, 0, 0, 0, 0, w, h, 0) == EFI_SUCCESS, "it doesn't fill");
  check(g->blt(g, block, BLT_TO_SCREEN, 0, 0, 101, 50, 64, 32, 0) == EFI_SUCCESS, "it doesn't draw a block");
  // To the right and down over itself, by less than its size; and a part of the buffer.
  check(g->blt(g, NULL, BLT_ON_SCREEN, 101, 50, 104, 50, 64, 32, 0) == EFI_SUCCESS, "it doesn't move to the right");
  check(g->blt(g, NULL, BLT_ON_SCREEN, 104, 50, 104, 53, 64, 32, 0) == EFI_SUCCESS, "it doesn't move down");
  check(g->blt(g, block, BLT_TO_SCREEN, 8, 4, w - 16, h - 8, 16, 8, 64 * 4) == EFI_SUCCESS, "it doesn't draw a part");
  check(g->blt(g, back, BLT_FROM_SCREEN, 103, 52, 5, 3, 66, 34, 80 * 4) == EFI_SUCCESS, "it doesn't read");
  check(back[3 * 80 + 5] != color && back[4 * 80 + 5] != block[0], "what's read is off");
  int wrong = 0;
  for (u32 y = 0; y < 32; y++)
    for (u32 x = 0; x < 64; x++) wrong += (back[(y + 4) * 80 + x + 6] & 0xffffff) != block[y * 64 + x];
  check(wrong == 0, "%d pixels aren't what was moved", wrong);
  check(g->blt(g, block, BLT_TO_SCREEN, 0, 0, w - 63, 0, 64, 32, 0) == EFI_INVALID_PARAMETER, "it draws beyond the right edge");
  check(g->blt(g, block, BLT_TO_SCREEN, 0, 0, 0, h, 64, 1, 0) == EFI_INVALID_PARAMETER, "it draws below the last line");
  check(g->blt(g, block, BLT_TO_SCREEN, 0, 0, ~(size_t)0, 0, 2, 1, 0) == EFI_INVALID_PARAMETER, "it draws before the first pixel");
  check(g->blt(g, block, BLTS, 0, 0, 0, 0, 1, 1, 0) == EFI_INVALID_PARAMETER, "it knows a fifth operation");
}

static void driver(void) {
  struct boot_services boot = {
      .allocate_pool = allocate_pool, .free_pool = free_pool, .stall = stall, .open_protocol = open_protocol,
      .close_protocol = close_protocol, .install_protocols = install_protocols, .uninstall_protocols = uninstall_protocols,
  };
  struct system_table table = {.boot = &boot};
  struct pci_io pci = {.mem_read = mem_read, .mem_write = mem_write, .config_read = pci_config_read, .attributes = attributes};
  static const u8 card_path[] = {1, 1, 6, 0, 0, 3, 0x7f, 0xff, 4, 0};
  static char image, controller;
  efi_handle on = &controller;
  install_protocols(&on, &PCI_IO_GUID, &pci, &DEVICE_PATH_GUID, card_path, NULL);

  check(driver_entry(&image, &table) == EFI_SUCCESS, "the driver doesn't start");
  struct driver_binding *b = find(&image, &DRIVER_BINDING_GUID);
  if (b == NULL) return check(false, "the driver says nothing of what it drives");
  check(b->supported(b, on, NULL) == EFI_SUCCESS && opened == 0, "the card isn't the driver's");
  check(b->supported(b, &image, NULL) != EFI_SUCCESS, "anything is the driver's");
  const efi_status s = b->start(b, on, NULL);
  if (s != EFI_SUCCESS) return check(false, "it doesn't start on the card: %zx", s);
  check(opened == 2, "the card is opened %d times", opened);

  efi_handle child = NULL;
  for (int i = 0; i < nprotocols; i++)
    if (memcmp(&protocols[i].what, &GOP_GUID, sizeof(struct guid)) == 0) child = protocols[i].on;
  if (child == NULL) return check(false, "there's no graphics output");
  static const u8 path[] = {1, 1, 6, 0, 0, 3, 2, 3, 8, 0, 0, 3, 1, 0x80, 0x7f, 0xff, 4, 0};
  check(memcmp(find(child, &DEVICE_PATH_GUID), path, sizeof path) == 0, "the monitor's path is another");
  const struct edid *edid = find(child, &EDID_ACTIVE_GUID);
  check(edid->size >= 128 && memcmp(edid->bytes, "\0\xff\xff\xff\xff\xff\xff\0", 8) == 0, "there's no EDID: %u bytes", edid->size);

  struct gop *g = find(child, &GOP_GUID);
  check(g->mode->mode == 0 && g->mode->modes > 1, "it's in mode %u of %u", g->mode->mode, g->mode->modes);
  check(g->mode->framebuffer == (uintptr_t)k->vram, "the framebuffer isn't where video memory begins");
  check(g->mode->info->width == 1920 && g->mode->info->height == 1080, "the first mode is %ux%u", g->mode->info->width, g->mode->info->height);
  check(g->set(g, g->mode->modes) != EFI_SUCCESS, "it sets a mode that isn't there");
  // All of them, and the first one last.
  for (u32 i = 1; i <= g->mode->modes; i++) {
    const u32 n = i % g->mode->modes;
    struct gop_info *info;
    size_t size;
    check(g->query(g, n, &size, &info) == EFI_SUCCESS && size == sizeof *info, "it says nothing of mode %u", n);
    const u64 before = waited;
    check(g->set(g, n) == EFI_SUCCESS, "it doesn't set mode %u, %ux%u", n, info->width, info->height);
    check(memcmp(info, g->mode->info, size) == 0 && g->mode->mode == n, "mode %u isn't what was said of it", n);
    printf("mode %u: %ux%u, after %llu ms\n", n, info->width, info->height, (unsigned long long)(waited - before) / 1000);
    draw(g);
    if (!look_at_monitor()) check(false, "there's no picture of the monitor");
    else {
      check(seen_width == info->width && seen_height == info->height, "the monitor shows %ux%u, not %ux%u", seen_width, seen_height,
            info->width, info->height);
      const u32 *fb = (const u32 *)(uintptr_t)g->mode->framebuffer;
      int wrong = 0;
      for (u32 y = 0; y < info->height; y++)
        for (u32 x = 0; x < info->width; x++) wrong += pixel(x, y) != (fb[y * info->pixels_per_line + x] & 0xffffff);
      check(wrong == 0, "%d pixels of %ux%u aren't what was drawn", wrong, info->width, info->height);
    }
    free(info);
  }
  // One that can't be set leaves the one before, and its picture.
  broken = 2;
  check(g->set(g, 1) == EFI_DEVICE_ERROR && broken == 0 && g->mode->mode == 0 && g->mode->info->width == 1920, "a mode that fails is set");
  check(look_at_monitor() && seen_width == 1920 && pixel(500, 500) == 0x204060, "the monitor is dark after a mode that failed");
  check(b->stop(b, on, 1, &child) == EFI_SUCCESS && b->stop(b, on, 0, NULL) == EFI_SUCCESS && opened == 0, "it doesn't stop: %d", opened);
}

/** All of it, as QEMU reads it. */
static void read_rom(void) {
  static struct {
    u64 offset;
    u32 region, count;
    u8 data[ROM_SIZE];
  } a;
  a.offset = 0, a.region = 6, a.count = ROM_SIZE;
  check(client_ask(k, 9, &a, 16, &a, sizeof a) == (int)sizeof a, "the ROM can't be read by one message");
  memcpy(rom, a.data, ROM_SIZE);
}
/** A file with the card's data and no driver, as Intel's package for Windows has them (two images of 64 KiB together), gets ours. */
static void only_data(void) {
  enum { DATA = 0x10000 };
  static u8 data[DATA];
  const u32 at[] = {0, 0x800, DATA};
  for (u32 i = 0; i < DATA; i++) data[i] = (u8)(i * 7 + (i >> 8));
  for (u32 i = 0; i < 2; i++) {
    u8 *const b = data + at[i];
    memcpy(b, (const u8[]){0x55, 0xaa}, 2);
    memcpy(b + 0x18, (const u8[]){0x40, 0}, 2);
    memcpy(b + 0x40, "PCIR\x86\x80\x0b\xe2\0\0\x18\0\0\0\x80\3", 16);
    const u32 size = (at[i + 1] - at[i]) / 512;
    memcpy(b + 0x50, (const u8[]){(u8)size, (u8)(size >> 8), 0, 0, i == 0 ? 0xf0 : 0xff, 0, 0, 0}, 8);
  }
  FILE *f = fopen("tmp/data.rom", "w");
  if (f == NULL || fwrite(data, 1, DATA, f) != DATA || fclose(f) != 0) bug("tmp/data.rom can't be written");
  k = client_start((const char *const[]){"--rom", "tmp/data.rom", NULL});
  read_rom();
  check(memcmp(rom, data, DATA) == 0, "the file isn't the ROM's beginning");
  const u32 end = images();
  check(end > DATA && rom[end] == 0xff, "after the file there's no driver, or something after that");
}

int main(void) {
  k = client_start((const char *const[]){"--rom", "rom/b580.rom", "--picture", PICTURE, NULL});
  // Its size, as firmwares find it; and all of it, as QEMU reads it.
  cfg_write(k, 0x30, ~0x7ffu, 4);
  check(cfg32(k, 0x30) == 0xffe00000, "the ROM's BAR is %08x", cfg32(k, 0x30));
  cfg_write(k, 0x30, 0, 4);
  read_rom();
  const u32 end = images();
  check(end < ROM_SIZE && rom[end] == 0xff, "after the images there's %02x", rom[end]);
  vbt(end);

  // And by the flash's registers, as intel_rom_spi does: some words of it.
  client_enable(k);
  wr32(k, 0x102084, rd32(k, 0x102090) & 0xff);
  const u32 from = rd32(k, 0x1020c0) & 0x1f0000;
  const u32 places[] = {0, 4, 0x18, 0x1c, end / 2 & ~3u, end - 4, end, ROM_SIZE - 4};
  for (u32 i = 0; i < COUNT(places); i++) {
    const u32 at = places[i];
    wr32(k, 0x102080, from + at);
    const u32 v = rd32(k, 0x102040);
    check(v == u32_at(rom, at), "the flash has %08x at %x, not %08x", v, at, u32_at(rom, at));
  }

  // The descriptor says that there's an option ROM, which may be read and not written (mtd_intel_dg.c).
  const struct {
    u32 at, is;
  } words[] = {{0x10, 0x0ff0a55a}, {0x18, 0x08}, {0x8c, 0x00080100}, {0x6c, 0x05ff0400}, {0x48, 0x7fff}};
  wr32(k, 0x102084, 0);
  for (u32 i = 0; i < COUNT(words); i++) {
    wr32(k, 0x102080, words[i].at);
    const u32 v = rd32(k, 0x102040);
    check(v == words[i].is, "the flash's descriptor has %08x at %x, not %08x", v, words[i].at, words[i].is);
  }

  driver();
  check(!client_said(k, "WRONG") && !client_said(k, "DANGER"), "the card complains");
  wr32(k, 0x102040, 0);
  rd32(k, 0xd8c);
  check(client_said(k, "DANGER"), "the flash is written, and nothing is said");
  const int first = client_end(k);
  only_data();
  return client_end(k) | first;
}

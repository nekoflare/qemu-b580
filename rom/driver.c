// The option ROM's driver: for the card it gives the firmware a Graphics
// Output Protocol, so that its screen, the boot menu and the boot loader are
// on the card's monitor, and what's booted is handed a framebuffer: the
// card's video memory, in BAR 2. After that nothing of it is left.
//
// It's a driver of UEFI's model: the firmware asks it for each device
// whether that's its (supported()), and has it start on one. It has a handle
// of its own then, below the card's, for the monitor's port: that has the
// protocols.
#include "arc.h"
#include "efi.h"
#include <stdbool.h>

static struct system_table *sys;

/** Compilers call these for what they'd rather not write out, and there's no library. */
#ifdef _WIN32
void *memcpy(void *to, const void *from, size_t n) {
  void *t = to;
  __asm__ volatile("rep movsb" : "+D"(t), "+S"(from), "+c"(n)::"memory");
  return to;
}
void *memset(void *to, int v, size_t n) {
  void *t = to;
  __asm__ volatile("rep stosb" : "+D"(t), "+c"(n) : "a"(v) : "memory");
  return to;
}
#endif

static bool same(const char *a, const char *b, size_t n) {
  for (size_t i = 0; i < n; i++)
    if (a[i] != b[i]) return false;
  return true;
}

// ---------------------------------------------------------------- one card

enum { MODES = 8, EDID_BYTES = 256 };
struct card {
  struct gop gop;
  struct gop_mode mode;
  struct gop_info info;
  struct arc arc;
  struct pci_io *pci;
  efi_handle child;
  struct device_path *path;
  /** The first is the one that was lit. */
  struct timing modes[MODES];
  struct edid discovered, active;
  u8 edid[EDID_BYTES];
};

static u32 reg_read(void *of, u32 at) {
  struct card *c = of;
  u32 v = ~0u;
  c->pci->mem_read(c->pci, WIDTH_U32, 0, at, 1, &v);
  return v;
}
static void reg_write(void *of, u32 at, u32 v) {
  struct card *c = of;
  c->pci->mem_write(c->pci, WIDTH_U32, 0, at, 1, &v);
}
static void wait_us(void *of, u32 us) { sys->boot->stall(us); }

// ------------------------------------------- the Graphics Output Protocol

static struct gop_info info_of(const struct card *c, u32 n) {
  const struct timing *t = &c->modes[n];
  // (The first one's lines may be longer than what's seen of them.)
  const u32 stride = n == 0 && c->arc.now.width == t->width ? c->arc.stride / 4 : t->width;
  return (struct gop_info){.width = t->width, .height = t->height, .format = PIXEL_BGRX, .pixels_per_line = stride};
}
static void now_in(struct card *c, u32 n) {
  c->info = info_of(c, n);
  c->mode.mode = n;
  c->mode.framebuffer_size = (size_t)c->info.pixels_per_line * 4 * c->info.height;
}
static efi_status EFIAPI query(struct gop *g, u32 n, size_t *size, struct gop_info **info) {
  struct card *c = (struct card *)g;
  if (g == NULL || size == NULL || info == NULL || n >= c->mode.modes) return EFI_INVALID_PARAMETER;
  if (sys->boot->allocate_pool(BOOT_SERVICES_DATA, sizeof **info, (void **)info) != EFI_SUCCESS) return EFI_OUT_OF_RESOURCES;
  **info = info_of(c, n);
  *size = sizeof **info;
  return EFI_SUCCESS;
}

/** The screen's pixels. (They're the card's memory: writing them is fast, and reading them from a real card slow.) */
static volatile u32 *line_of(const struct card *c, size_t y) {
  return (volatile u32 *)(uintptr_t)c->mode.framebuffer + y * c->info.pixels_per_line;
}
/** From left to right two by two; or the other way round, for what's moved to the right over itself. */
static void copy(volatile u32 *to, const volatile u32 *from, size_t n, bool backwards) {
  if (backwards) {
    while (n-- > 0) to[n] = from[n];
    return;
  }
  size_t i = 0;
  if (((uintptr_t)to & 7) != 0 && n > 0) to[0] = from[0], i = 1;
  for (; i + 2 <= n; i += 2) *(volatile u64 *)(to + i) = from[i] | (u64)from[i + 1] << 32;
  if (i < n) to[i] = from[i];
}
static bool inside(size_t at, size_t n, size_t all) { return at <= all && n <= all - at; }
static efi_status EFIAPI blt(struct gop *g, u32 *pixels, enum blt what, size_t from_x, size_t from_y, size_t to_x, size_t to_y,
                             size_t width, size_t height, size_t stride) {
  const struct card *c = (const struct card *)g;
  if (g == NULL || (u32)what >= BLTS || width == 0 || height == 0 || (pixels == NULL && what != BLT_ON_SCREEN)) return EFI_INVALID_PARAMETER;
  const size_t w = c->info.width, h = c->info.height;
  if (what != BLT_FROM_SCREEN && !(inside(to_x, width, w) && inside(to_y, height, h))) return EFI_INVALID_PARAMETER;
  if ((what == BLT_FROM_SCREEN || what == BLT_ON_SCREEN) && !(inside(from_x, width, w) && inside(from_y, height, h)))
    return EFI_INVALID_PARAMETER;
  // Bytes a line of theirs has; 0: as many as are copied.
  if (stride == 0) stride = width * 4;
  switch (what) {
  case BLT_FILL:
    for (size_t y = 0; y < height; y++) {
      volatile u32 *to = line_of(c, to_y + y) + to_x;
      for (size_t x = 0; x < width; x++) to[x] = pixels[0];
    }
    break;
  case BLT_FROM_SCREEN:
    for (size_t y = 0; y < height; y++)
      copy((u32 *)((u8 *)pixels + (to_y + y) * stride) + to_x, line_of(c, from_y + y) + from_x, width, false);
    break;
  case BLT_TO_SCREEN:
    for (size_t y = 0; y < height; y++)
      copy(line_of(c, to_y + y) + to_x, (u32 *)((u8 *)pixels + (from_y + y) * stride) + from_x, width, false);
    break;
  default:
    // Upwards from the first line on, downwards from the last one.
    for (size_t i = 0; i < height; i++) {
      const size_t y = to_y > from_y ? height - 1 - i : i;
      copy(line_of(c, to_y + y) + to_x, line_of(c, from_y + y) + from_x, width, to_y == from_y && to_x > from_x);
    }
  }
  return EFI_SUCCESS;
}
static efi_status EFIAPI set(struct gop *g, u32 n) {
  struct card *c = (struct card *)g;
  if (g == NULL || n >= c->mode.modes) return EFI_UNSUPPORTED;
  if (n != c->mode.mode) {
    if (arc_set(&c->arc, &c->modes[n]) != NULL) return EFI_DEVICE_ERROR;
    now_in(c, n);
  }
  // A mode begins black, also the one it was in before.
  u32 black = 0;
  return blt(g, &black, BLT_FILL, 0, 0, 0, 0, c->info.width, c->info.height, 0);
}

// -------------------------------------------------------------- the driver

static struct driver_binding binding;

static efi_status open_pci(efi_handle controller, struct pci_io **to, u32 how) {
  return sys->boot->open_protocol(controller, &PCI_IO_GUID, (void **)to, binding.image, controller, how);
}
static void close_pci(efi_handle controller) {
  sys->boot->close_protocol(controller, &PCI_IO_GUID, binding.image, controller);
}
static efi_status EFIAPI supported(struct driver_binding *b, efi_handle controller, const struct device_path *rest) {
  struct pci_io *pci;
  const efi_status s = open_pci(controller, &pci, BY_DRIVER);
  if (s != EFI_SUCCESS) return s;
  u32 id = 0;
  pci->config_read(pci, WIDTH_U32, 0, 1, &id);
  close_pci(controller);
  return id == 0xe20b8086 ? EFI_SUCCESS : EFI_UNSUPPORTED;
}

static u32 path_length(const struct device_path *p) { return p->length[0] | (u32)p->length[1] << 8; }
/** The card's path, and one node more: a display's _ADR, as ACPI counts them [10.3.3.5]. */
static struct device_path *path_below(const struct device_path *of) {
  static const u8 node[] = {
      2, 3, 8, 0, 0x00, 0x03, 0x01, 0x80, // an external digital display, which the firmware can detect
      0x7f, 0xff, 4, 0,                   // the end
  };
  u32 n = 0;
  for (const struct device_path *p = of; p->type != 0x7f && path_length(p) >= 4; p = (const void *)((const u8 *)of + n))
    n += path_length(p);
  u8 *to;
  if (sys->boot->allocate_pool(BOOT_SERVICES_DATA, n + sizeof node, (void **)&to) != EFI_SUCCESS) return NULL;
  for (u32 i = 0; i < n; i++) to[i] = ((const u8 *)of)[i];
  for (u32 i = 0; i < sizeof node; i++) to[n + i] = node[i];
  return (struct device_path *)to;
}

/** What the monitor says of itself, and the modes that are to be had. */
static void ask_monitor(struct card *c) {
  u32 blocks = 0;
  if (arc_edid(&c->arc, 0, c->edid)) blocks = c->edid[126] > 0 && arc_edid(&c->arc, 1, c->edid + 128) ? 2 : 1;
  if (blocks > 0) c->discovered = c->active = (struct edid){blocks * 128, c->edid};
  c->modes[c->mode.modes++] = c->arc.first;
  for (u32 i = 0; i < ARC_MODE_COUNT && c->mode.modes < MODES; i++)
    if (arc_offers(&c->arc, &ARC_MODES[i], c->edid, blocks)) c->modes[c->mode.modes++] = ARC_MODES[i];
}

static efi_status EFIAPI start(struct driver_binding *b, efi_handle controller, const struct device_path *rest) {
  // Nothing below the card is wanted if what's left of the path is its end.
  if (rest != NULL && rest->type == 0x7f) return EFI_SUCCESS;
  struct boot_services *boot = sys->boot;
  struct pci_io *pci;
  efi_status s = open_pci(controller, &pci, BY_DRIVER);
  if (s != EFI_SUCCESS) return s;
  struct card *c = NULL;
  s = boot->allocate_pool(BOOT_SERVICES_DATA, sizeof *c, (void **)&c);
  if (s != EFI_SUCCESS) goto closed;
  *c = (struct card){
      .gop = {query, set, blt, NULL},
      .arc = {.read = reg_read, .write = reg_write, .wait = wait_us, .of = c},
      .pci = pci,
  };
  c->gop.mode = &c->mode;
  s = pci->attributes(pci, ATTRIBUTES_ENABLE, ATTRIBUTE_MEMORY, NULL);
  if (s != EFI_SUCCESS) goto freed;
  if (arc_look(&c->arc) != NULL) {
    s = EFI_DEVICE_ERROR;
    goto freed;
  }
  // BAR 2 is 64 bits wide. (By configuration space, as firmwares count such BARs in two ways.)
  u32 bar2[2] = {0, 0};
  pci->config_read(pci, WIDTH_U32, 0x18, 2, bar2);
  c->mode.framebuffer = ((u64)bar2[1] << 32 | (bar2[0] & ~15u)) + c->arc.vram;
  c->mode.info = &c->info;
  c->mode.info_size = sizeof c->info;
  ask_monitor(c);
  now_in(c, 0);

  struct device_path *path;
  s = boot->open_protocol(controller, &DEVICE_PATH_GUID, (void **)&path, binding.image, controller, GET_PROTOCOL);
  if (s != EFI_SUCCESS) goto freed;
  c->path = path_below(path);
  s = EFI_OUT_OF_RESOURCES;
  if (c->path == NULL) goto freed;
  s = boot->install_protocols(&c->child, &DEVICE_PATH_GUID, c->path, &GOP_GUID, &c->gop, &EDID_DISCOVERED_GUID, &c->discovered,
                              &EDID_ACTIVE_GUID, &c->active, NULL);
  if (s != EFI_SUCCESS) goto unnamed;
  // So that the firmware knows whose child it is.
  s = boot->open_protocol(controller, &PCI_IO_GUID, (void **)&pci, binding.image, c->child, BY_CHILD_CONTROLLER);
  if (s == EFI_SUCCESS) return s;
  boot->uninstall_protocols(c->child, &DEVICE_PATH_GUID, c->path, &GOP_GUID, &c->gop, &EDID_DISCOVERED_GUID, &c->discovered,
                            &EDID_ACTIVE_GUID, &c->active, NULL);
unnamed:
  boot->free_pool(c->path);
freed:
  boot->free_pool(c);
closed:
  close_pci(controller);
  return s;
}

/** First for the children, then for the card itself. The monitor goes on showing what it shows. */
static efi_status EFIAPI stop(struct driver_binding *b, efi_handle controller, size_t n, efi_handle *children) {
  struct boot_services *boot = sys->boot;
  if (n == 0) {
    close_pci(controller);
    return EFI_SUCCESS;
  }
  efi_status all = EFI_SUCCESS;
  for (size_t i = 0; i < n; i++) {
    struct card *c;
    if (boot->open_protocol(children[i], &GOP_GUID, (void **)&c, binding.image, controller, GET_PROTOCOL) != EFI_SUCCESS) continue;
    boot->close_protocol(controller, &PCI_IO_GUID, binding.image, children[i]);
    const efi_status s = boot->uninstall_protocols(children[i], &DEVICE_PATH_GUID, c->path, &GOP_GUID, &c->gop, &EDID_DISCOVERED_GUID,
                                                   &c->discovered, &EDID_ACTIVE_GUID, &c->active, NULL);
    if (s != EFI_SUCCESS) {
      // Somebody still draws: it stays as it was.
      struct pci_io *pci;
      boot->open_protocol(controller, &PCI_IO_GUID, (void **)&pci, binding.image, children[i], BY_CHILD_CONTROLLER);
      all = EFI_DEVICE_ERROR;
      continue;
    }
    boot->free_pool(c->path);
    boot->free_pool(c);
  }
  return all;
}

// ---------------------------------------------------- its name, and its start

static bool english(const char *language) { return language != NULL && same(language, "en", 2); }
static efi_status EFIAPI driver_name(struct component_name *me, const char *language, const u16 **name) {
  if (language == NULL || name == NULL) return EFI_INVALID_PARAMETER;
  *name = u"Display driver of an emulated Arc B580";
  return english(language) ? EFI_SUCCESS : EFI_UNSUPPORTED;
}
static efi_status EFIAPI controller_name(struct component_name *me, efi_handle controller, efi_handle child, const char *language,
                                         const u16 **name) {
  if (language == NULL || name == NULL) return EFI_INVALID_PARAMETER;
  struct pci_io *pci;
  if (open_pci(controller, &pci, GET_PROTOCOL) != EFI_SUCCESS) return EFI_UNSUPPORTED;
  u32 id = 0;
  pci->config_read(pci, WIDTH_U32, 0, 1, &id);
  *name = child == NULL ? u"Arc B580 (emulated)" : u"Its monitor";
  return english(language) && id == 0xe20b8086 ? EFI_SUCCESS : EFI_UNSUPPORTED;
}
static struct component_name name = {driver_name, controller_name, "en"};

efi_status EFIAPI driver_entry(efi_handle image, struct system_table *table) {
  sys = table;
  // (Another driver for the card with a higher version would be asked first: 0x10 is the lowest of those for a vendor's own.)
  binding = (struct driver_binding){supported, start, stop, 0x10, image, image};
  return table->boot->install_protocols(&binding.handle, &DRIVER_BINDING_GUID, &binding, &COMPONENT_NAME2_GUID, &name, NULL);
}

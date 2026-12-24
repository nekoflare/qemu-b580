// What of UEFI the driver needs, by the UEFI specification 2.10: the numbers
// in brackets are its chapters. There's no header of anybody's in here, so
// nothing has to be installed.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;

/** All of its functions are called as Microsoft's compilers do (2.3.4.2), also where the driver's compiled for something else, as the tests do. */
#define EFIAPI __attribute__((ms_abi))
typedef size_t efi_status;
typedef void *efi_handle;
#define EFI_ERROR(n) ((size_t)1 << (sizeof(size_t) * 8 - 1) | (n))
enum { EFI_SUCCESS = 0 };
#define EFI_INVALID_PARAMETER EFI_ERROR(2)
#define EFI_UNSUPPORTED EFI_ERROR(3)
#define EFI_DEVICE_ERROR EFI_ERROR(7)
#define EFI_OUT_OF_RESOURCES EFI_ERROR(9)

struct guid {
  u32 a;
  u16 b, c;
  u8 d[8];
};
struct efi_header {
  u64 signature;
  u32 revision, size, crc, reserved;
};

// [7] What a driver calls. Those it doesn't are only places.
enum { BY_HANDLE_PROTOCOL = 1, GET_PROTOCOL = 2, BY_CHILD_CONTROLLER = 8, BY_DRIVER = 16 };
enum { BOOT_SERVICES_DATA = 4 };
struct boot_services {
  struct efi_header header;
  void *raise_tpl, *restore_tpl;
  void *allocate_pages, *free_pages, *get_memory_map;
  efi_status(EFIAPI *allocate_pool)(u32 type, size_t size, void **to);
  efi_status(EFIAPI *free_pool)(void *at);
  void *create_event, *set_timer, *wait_for_event, *signal_event, *close_event, *check_event;
  void *install_protocol, *reinstall_protocol, *uninstall_protocol, *handle_protocol, *reserved;
  void *register_protocol_notify, *locate_handle, *locate_device_path, *install_configuration_table;
  void *load_image, *start_image, *exit, *unload_image, *exit_boot_services;
  void *get_next_monotonic_count;
  efi_status(EFIAPI *stall)(size_t us);
  void *set_watchdog_timer, *connect_controller, *disconnect_controller;
  efi_status(EFIAPI *open_protocol)(efi_handle of, const struct guid *what, void **to, efi_handle agent, efi_handle controller, u32 how);
  efi_status(EFIAPI *close_protocol)(efi_handle of, const struct guid *what, efi_handle agent, efi_handle controller);
  void *open_protocol_information, *protocols_per_handle, *locate_handle_buffer, *locate_protocol;
  efi_status(EFIAPI *install_protocols)(efi_handle *on, ...);
  efi_status(EFIAPI *uninstall_protocols)(efi_handle on, ...);
  void *calculate_crc32, *copy_mem, *set_mem, *create_event_ex;
};
/** [4.3] */
struct system_table {
  struct efi_header header;
  u16 *vendor;
  u32 vendor_revision;
  void *console_in_handle, *console_in, *console_out_handle, *console_out, *error_handle, *error, *runtime;
  struct boot_services *boot;
};

/** [10.2] */
#define DEVICE_PATH_GUID ((struct guid){0x09576e91, 0x6d3f, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}})
struct device_path {
  u8 type, subtype, length[2];
};

/** [11.1] */
#define DRIVER_BINDING_GUID ((struct guid){0x18a031ab, 0xb443, 0x4d1a, {0xa5, 0xc0, 0x0c, 0x09, 0x26, 0x1e, 0x9f, 0x71}})
struct driver_binding {
  efi_status(EFIAPI *supported)(struct driver_binding *, efi_handle controller, const struct device_path *rest);
  efi_status(EFIAPI *start)(struct driver_binding *, efi_handle controller, const struct device_path *rest);
  efi_status(EFIAPI *stop)(struct driver_binding *, efi_handle controller, size_t n, efi_handle *children);
  u32 version;
  efi_handle image, handle;
};
/** [11.5] */
#define COMPONENT_NAME2_GUID ((struct guid){0x6a7a5cff, 0xe8d9, 0x4f70, {0xba, 0xda, 0x75, 0xab, 0x30, 0x25, 0xce, 0x14}})
struct component_name {
  efi_status(EFIAPI *driver)(struct component_name *, const char *language, const u16 **name);
  efi_status(EFIAPI *controller)(struct component_name *, efi_handle controller, efi_handle child, const char *language, const u16 **name);
  const char *languages;
};

/** [14.4] */
#define PCI_IO_GUID ((struct guid){0x4cf5b200, 0x68b8, 0x4ca5, {0x9e, 0xec, 0xb2, 0x3e, 0x3f, 0x50, 0x02, 0x9a}})
enum { WIDTH_U32 = 2 };
enum { ATTRIBUTES_GET, ATTRIBUTES_SET, ATTRIBUTES_ENABLE, ATTRIBUTES_DISABLE };
enum { ATTRIBUTE_MEMORY = 0x200 };
struct pci_io {
  void *poll_mem, *poll_io;
  efi_status(EFIAPI *mem_read)(struct pci_io *, u32 width, u8 bar, u64 at, size_t n, void *to);
  efi_status(EFIAPI *mem_write)(struct pci_io *, u32 width, u8 bar, u64 at, size_t n, const void *from);
  void *io_read, *io_write;
  efi_status(EFIAPI *config_read)(struct pci_io *, u32 width, u32 at, size_t n, void *to);
  void *config_write;
  void *copy_mem, *map, *unmap, *allocate_buffer, *free_buffer, *flush, *get_location;
  efi_status(EFIAPI *attributes)(struct pci_io *, u32 what, u64 attributes, u64 *was);
  void *get_bar_attributes, *set_bar_attributes;
  u64 rom_size;
  void *rom;
};

/** [12.9] */
#define GOP_GUID ((struct guid){0x9042a9de, 0x23dc, 0x4a38, {0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a}})
/** A byte of blue first, then green, red, and one that's nothing: as the card's XRGB8888 lies in memory. */
enum { PIXEL_BGRX = 1 };
struct gop_info {
  u32 version, width, height, format, masks[4], pixels_per_line;
};
struct gop_mode {
  u32 modes, mode;
  struct gop_info *info;
  size_t info_size;
  u64 framebuffer;
  size_t framebuffer_size;
};
enum blt { BLT_FILL, BLT_FROM_SCREEN, BLT_TO_SCREEN, BLT_ON_SCREEN, BLTS };
struct gop {
  efi_status(EFIAPI *query)(struct gop *, u32 mode, size_t *size, struct gop_info **info);
  efi_status(EFIAPI *set)(struct gop *, u32 mode);
  efi_status(EFIAPI *blt)(struct gop *, u32 *pixels, enum blt what, size_t from_x, size_t from_y, size_t to_x, size_t to_y,
                          size_t width, size_t height, size_t stride);
  struct gop_mode *mode;
};
/** [12.9.2]: both are the same but for their name. */
#define EDID_DISCOVERED_GUID ((struct guid){0x1c0c34f6, 0xd380, 0x41fa, {0xa0, 0x49, 0x8a, 0xd0, 0x6c, 0x1a, 0x66, 0xaa}})
#define EDID_ACTIVE_GUID ((struct guid){0xbd8c1056, 0x9f36, 0x44ec, {0x92, 0xa8, 0xa6, 0x33, 0x7f, 0x81, 0x79, 0x86}})
struct edid {
  u32 size;
  u8 *bytes;
};

// A UEFI program for ../stick.sh: it's on a USB stick, and reads a file of
// that again and again, each time after it has written a UEFI variable, which
// goes to the machine's flash. How it went it says on the serial port; then
// it switches the machine off.
#include "../../rom/efi.h"

enum { ROUNDS = 60, MOST = 1 << 20 };

static void outb(u16 port, u8 v) { __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port)); }
static u8 inb(u16 port) {
  u8 v;
  __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
  return v;
}
static u64 ticks(void) {
  u32 low, high;
  __asm__ volatile("lfence; rdtsc" : "=a"(low), "=d"(high));
  return (u64)high << 32 | low;
}
static void say(const char *s) {
  for (; *s != 0; s++) {
    while (!(inb(0x3fd) & 0x20)) {}
    outb(0x3f8, (u8)*s);
  }
}
static void say_number(u64 n) {
  char digits[24], *at = digits + sizeof digits;
  *--at = 0;
  do *--at = (char)('0' + n % 10);
  while ((n /= 10) != 0);
  say(at);
}

/** [9.1] */
#define LOADED_IMAGE_GUID ((struct guid){0x5b1b31a1, 0x9562, 0x11d2, {0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}})
struct loaded_image {
  u32 revision;
  efi_handle parent;
  void *system;
  efi_handle device;
};
/** [13.4], [13.5] */
#define FILE_SYSTEM_GUID ((struct guid){0x964e5b22, 0x6459, 0x11d2, {0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b}})
struct file {
  u64 revision;
  efi_status(EFIAPI *open)(struct file *, struct file **, const u16 *name, u64 mode, u64 attributes);
  efi_status(EFIAPI *close)(struct file *);
  void *remove;
  efi_status(EFIAPI *read)(struct file *, size_t *n, void *to);
};
struct file_system {
  u64 revision;
  efi_status(EFIAPI *open_volume)(struct file_system *, struct file **);
};
/** [8] */
struct runtime {
  struct efi_header header;
  void *time[4], *address[2], *get_variable, *next_variable;
  efi_status(EFIAPI *set_variable)(const u16 *name, const struct guid *vendor, u32 attributes, size_t size, const void *);
};
enum { NON_VOLATILE = 1, BOOT_SERVICE = 2 };

static efi_status read_it(struct file *root, void *to) {
  struct file *f;
  size_t n = MOST;
  efi_status s = root->open(root, &f, u"\\DATA.BIN", 1, 0);
  if (s != EFI_SUCCESS) return s;
  s = f->read(f, &n, to);
  f->close(f);
  return s;
}

efi_status EFIAPI entry(efi_handle image, struct system_table *sys) {
  static const struct guid mine = {0x8c1f3c52, 0x5d0e, 0x4a7b, {0x9a, 0x11, 0x26, 0x70, 0x3e, 0x5b, 0x84, 0x1d}};
  struct boot_services *boot = sys->boot;
  struct runtime *runtime = sys->runtime;
  u32 failed = 0, slow = 0;
  u64 longest = 0;

  say("\r\nstick: started\r\n");
  u64 begin = ticks();
  boot->stall(100000);
  const u64 per_ms = (ticks() - begin) / 100;

  struct loaded_image *me;
  struct file_system *fs;
  struct file *root;
  void *to;
  if (boot->open_protocol(image, &LOADED_IMAGE_GUID, (void **)&me, image, NULL, GET_PROTOCOL) != EFI_SUCCESS ||
      boot->open_protocol(me->device, &FILE_SYSTEM_GUID, (void **)&fs, image, NULL, GET_PROTOCOL) != EFI_SUCCESS ||
      fs->open_volume(fs, &root) != EFI_SUCCESS || boot->allocate_pool(BOOT_SERVICES_DATA, MOST, &to) != EFI_SUCCESS)
    failed = ROUNDS;
  else
    for (u32 i = 0; i < ROUNDS; i++) {
      runtime->set_variable(u"Stick", &mine, NON_VOLATILE | BOOT_SERVICE, sizeof i, &i);
      begin = ticks();
      if (read_it(root, to) != EFI_SUCCESS) failed++;
      const u64 ms = (ticks() - begin) / per_ms;
      if (ms > 1000) slow++;
      if (ms > longest) longest = ms;
    }
  say("stick: failed ");
  say_number(failed);
  say(", slow ");
  say_number(slow);
  say(", the longest ms ");
  say_number(longest);
  say("\r\n");
  // (Off: ACPI's S5, as QEMU's q35 has it with OVMF.)
  __asm__ volatile("outw %w0, %w1" : : "a"(0x2000), "Nd"(0x604));
  for (;;) boot->stall(1000000);
}

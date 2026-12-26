// The socket to QEMU: vfio-user, as QEMU's docs/interop/vfio-user.rst has it
// and its hw/vfio-user/ speaks it (11.1). QEMU is the client. It asks what
// regions and interrupts there are, tells where the guest's memory is, and
// then sends each access of the guest's to BAR 0. BAR 2, video memory, it maps
// itself, by a file descriptor.
//
// What comes in is checked: a client that isn't QEMU, or is broken, is sent
// away, and the card goes on listening. Nothing waits for it: a message may
// stop in the middle, and an answer may not be taken.
#define _GNU_SOURCE
#include "engines.h"
#include "host.h"
#include "b580.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>

enum command {
  VERSION = 1,
  DMA_MAP,
  DMA_UNMAP,
  GET_INFO,
  GET_REGION_INFO,
  GET_REGION_IO_FDS,
  GET_IRQ_INFO,
  SET_IRQS,
  REGION_READ,
  REGION_WRITE,
  DMA_READ,
  DMA_WRITE,
  DEVICE_RESET,
  DIRTY_PAGES,
  REGION_WRITE_MULTI,
  DEVICE_FEATURE,
};
enum { REPLY = 1, NO_REPLY = 0x10, FAILED = 0x20 };
/** VFIO's regions and interrupts of a PCI device. */
enum { BAR0 = 0, BAR2 = 2, ROM = 6, CONFIG = 7, REGIONS = 9 };
/** (The fourth is for errors that take the card off the bus. It never has any, but QEMU warns if they couldn't be
 * told.) */
enum { MSI = 1, ERRORS = 3, INTERRUPTS = 5 };
enum { READABLE = 1, WRITABLE = 2, MAPPABLE = 4, CAPABILITIES = 8 };

struct header {
  u16 id, command;
  u32 size, flags, error;
};
/** MOST: the data of a message. QEMU reads the option ROM, all 2 MiB of it, by one. */
enum { MOST = 2 << 20, FDS = 8, ROOM = sizeof(struct header) + 64 + MOST };
struct vfu {
  int listening, client;
  /** The MSI's eventfd: -1 if the guest has none. */
  int msi;
  u8 *rom;
  u64 rom_size;
  /** Messages, each with its header first: the one it's at begins at `at`, and what has come ends at `end`. */
  u8 in[ROOM];
  u32 at, end;
  /** Files that came, all with one message: that which the last byte before fds_end is of. */
  int fds[FDS];
  int nfds;
  u32 fds_end;
  /** When the last answer went, how long it's worth to look for another message without going to sleep; and when the socket for
   * others was last asked. */
  u64 answered, patience, asked;
  /** How often in a row it was looked for one in vain, and how many came quickly since. */
  u32 vain, quick;
  /** The answer to it, and how much of that is still to be sent, from where. Until it's all gone nothing else is read. */
  u8 out[ROOM];
  u32 left, from;
  /** A file descriptor that goes with it, or -1. */
  int with;
  /** Why whoever is there can't be talked with any longer. */
  const char *why;
};

int mem_fd(struct card *c);

static u8 *file_of(const char *path, u64 *size) {
  const int f = open(path, O_RDONLY | O_CLOEXEC);
  struct stat s;
  if (f < 0) return NULL;
  void *at = MAP_FAILED;
  if (fstat(f, &s) == 0) at = mmap(NULL, *size = (u64)s.st_size, PROT_READ, MAP_PRIVATE, f, 0);
  close(f);
  return at != MAP_FAILED ? at : NULL;
}
/** The image of an option ROM at that place: how long it is, and its PCI data structure; 0: there's none. */
static u32 image_at(const u8 *rom, u64 size, u64 at, u64 *pcir) {
  if (size < 0x1a || at > size - 0x1a || rom[at] != 0x55 || rom[at + 1] != 0xaa) return 0;
  *pcir = at + (rom[at + 0x18] | (u32)rom[at + 0x19] << 8);
  if (*pcir + 0x18 > size || memcmp(rom + *pcir, "PCIR", 4) != 0) return 0;
  const u32 n = (rom[*pcir + 0x10] | (u32)rom[*pcir + 0x11] << 8) * 512u;
  return n <= size - at ? n : 0;
}
/**
 * Intel keeps the card's data (its OpRegion with the VBT, and a manifest) in 64 KiB of their own, and the drivers for a PC's firmware after
 * that. The driver for Windows takes only data that Intel has sealed, and its package has them as a file, so that's what may be given: our driver
 * for UEFI goes after it, as the last image.
 */
static void with_driver(struct card *c, struct vfu *v) {
  enum { FOR_UEFI = 3, LAST_ONE = 0x80, BAR_BYTES = 2 << 20 };
  u64 end = 0, pcir;
  for (u32 n; (n = image_at(v->rom, v->rom_size, end, &pcir)) != 0; end += n)
    if (v->rom[pcir + 0x14] == FOR_UEFI || v->rom[pcir + 0x15] & LAST_ONE) return;
  if (end == 0 || end != v->rom_size || c->o.own_rom == NULL) return;
  u64 own_size, at = 0;
  u8 *const ours = file_of(c->o.own_rom, &own_size);
  if (ours == NULL) return;
  for (u32 n; (n = image_at(ours, own_size, at, &pcir)) != 0; at += n) {
    if (ours[pcir + 0x14] != FOR_UEFI || end + n > BAR_BYTES) continue;
    u8 *const both = malloc(end + n);
    if (both == NULL) break;
    memcpy(both, v->rom, end);
    memcpy(both + end, ours + at, n);
    both[end + (pcir - at) + 0x15] |= LAST_ONE;
    munmap(v->rom, v->rom_size);
    v->rom = both, v->rom_size = end + n;
    break;
  }
  munmap(ours, own_size);
}
int vfu_listen(struct card *c, const char *path) {
  struct vfu *v = c->vfu = calloc(1, sizeof *v);
  v->client = v->msi = v->with = -1;
  struct sockaddr_un to = {.sun_family = AF_UNIX};
  if (strlen(path) >= sizeof to.sun_path) return ENAMETOOLONG;
  strcpy(to.sun_path, path);
  // (Only a socket that nobody's behind any more is taken away.)
  struct stat was;
  if (lstat(path, &was) == 0) {
    if (!S_ISSOCK(was.st_mode)) return EEXIST;
    const int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    const bool alive = connect(probe, (struct sockaddr *)&to, sizeof to) == 0;
    close(probe);
    if (alive) return EADDRINUSE;
    unlink(path);
  }
  v->listening = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  const mode_t mask = umask(0077);
  const int bound = bind(v->listening, (struct sockaddr *)&to, sizeof to);
  umask(mask);
  if (bound != 0 || listen(v->listening, 4) != 0) return errno;
  if (c->o.rom != NULL) {
    v->rom = file_of(c->o.rom, &v->rom_size);
    if (v->rom == NULL) return errno;
    with_driver(c, v);
  }
  return 0;
}

const u8 *rom_bytes(struct card *c, u64 *n) {
  *n = c->vfu != NULL ? c->vfu->rom_size : 0;
  return *n != 0 ? c->vfu->rom : NULL;
}

void msi_send(struct card *c) {
  const struct vfu *v = c->vfu;
  // (Without a socket, in a test that has the card in its own process, there's nobody to interrupt.)
  if (v == NULL || !msi_goes(c)) return;
  if (c->o.trace) trace(c, "an MSI is sent");
  const u64 one = 1;
  // (It never blocks: a counter that's full has the interrupt pending as it is.)
  if (v->msi < 0 || (write(v->msi, &one, sizeof one) < 0 && errno != EAGAIN))
    say(c, NOTE, "an MSI is lost: QEMU has no use for it");
}

static void drop_fds(struct vfu *v) {
  for (int i = 0; i < v->nfds; i++)
    if (v->fds[i] >= 0) close(v->fds[i]);
  v->nfds = 0;
}
/** As a machine that's switched on, or reset, finds the card; what was said is said again, if it's done again. */
static void anew(struct card *c, bool always) {
  say_summary(c, always);
  say_forget(c);
  c->stopped = false;
  card_reset(c);
}
/**
 * Closes the socket with nothing left in it that wasn't read: else whoever is there gets an error at the next read
 * instead of its end, and QEMU 11.1 doesn't survive that (vfio_user_recv_hdr sets an error that's set already).
 */
static void shut(struct vfu *v) {
  shutdown(v->client, SHUT_RD);
  while (recv(v->client, v->in, sizeof v->in, MSG_DONTWAIT) > 0) {}
  close(v->client);
  v->client = -1;
}
static void hang_up(struct card *c) {
  struct vfu *v = c->vfu;
  drop_fds(v);
  shut(v);
  if (v->msi >= 0) close(v->msi);
  v->msi = v->with = -1;
  v->at = v->end = v->left = 0;
  guest_unmap(c, 0, 0, true);
  fprintf(stderr, "QEMU is gone: %s\n", v->why);
  anew(c, true);
}

// (Nothing here waits: a message may come in pieces, with anything between them, and whoever is there may take no
// answer.)

enum how { ALL, SOME, GONE };
/**
 * Reads until n bytes of the message are there. Where one begins all that has come is read at once: a guest's writes come in numbers, and
 * a system call takes longer than most of them do. Of one that has begun only the rest is, so that its files aren't mixed with
 * the next one's. (The kernel ends a read after what files came with.)
 */
static enum how receive(struct vfu *v, u32 n) {
  enum { SOME_MESSAGES = 64 * KIB };
  if (v->at == v->end) v->at = v->end = 0;
  if (v->at + n > sizeof v->in) {
    memmove(v->in, v->in + v->at, v->end - v->at);
    v->fds_end -= v->at;
    v->end -= v->at;
    v->at = 0;
  }
  while (v->end - v->at < n) {
    union {
      char bytes[CMSG_SPACE(253 * sizeof(int))];
      struct cmsghdr align;
    } control;
    struct iovec io = {v->in + v->end, v->at == v->end && n < SOME_MESSAGES ? SOME_MESSAGES : n - (v->end - v->at)};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof control};
    const ssize_t got = recvmsg(v->client, &m, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
    if (got < 0 && errno == EINTR) continue;
    if (got < 0 && errno == EAGAIN) return SOME;
    if (got <= 0) {
      v->why = v->end > v->at ? "it closed the socket, in the middle of a message" : "it closed the socket";
      return GONE;
    }
    for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h != NULL; h = CMSG_NXTHDR(&m, h)) {
      if (h->cmsg_level != SOL_SOCKET || h->cmsg_type != SCM_RIGHTS) continue;
      const size_t count = (h->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      for (size_t i = 0; i < count; i++) {
        int fd;
        memcpy(&fd, CMSG_DATA(h) + i * sizeof fd, sizeof fd);
        if (v->nfds < FDS)
          v->fds[v->nfds++] = fd;
        else
          close(fd);
      }
      v->fds_end = v->end + (u32)got;
    }
    v->end += (u32)got;
  }
  return ALL;
}
/** Sends what's left of the answer. */
static enum how send_rest(struct vfu *v) {
  while (v->left > 0) {
    union {
      char bytes[CMSG_SPACE(sizeof(int))];
      struct cmsghdr align;
    } control = {0};
    struct iovec io = {v->out + v->from, v->left};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1};
    if (v->with >= 0) {
      m.msg_control = &control;
      m.msg_controllen = sizeof control;
      struct cmsghdr *one = CMSG_FIRSTHDR(&m);
      one->cmsg_level = SOL_SOCKET;
      one->cmsg_type = SCM_RIGHTS;
      one->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(one), &v->with, sizeof(int));
    }
    // (An answer nearly always goes as a whole.)
    const ssize_t sent = sendmsg(v->client, &m, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent < 0 && errno == EINTR) continue;
    if (sent < 0 && errno == EAGAIN) return SOME;
    if (sent <= 0) {
      v->why = "it doesn't take an answer";
      return GONE;
    }
    v->from += (u32)sent;
    v->left -= (u32)sent;
    v->with = -1;
  }
  return ALL;
}
/** The answer: n bytes, which are in out already, after the header. */
static void answer(struct vfu *v, const struct header *q, u32 n, int fd) {
  if (q->flags & NO_REPLY) return;
  const struct header h = {q->id, q->command, (u32)sizeof h + n, REPLY, 0};
  memcpy(v->out, &h, sizeof h);
  v->from = 0;
  v->left = h.size;
  v->with = fd;
}
static void refuse(struct vfu *v, const struct header *q, int error) {
  if (q->flags & NO_REPLY) return;
  const struct header h = {q->id, q->command, sizeof h, REPLY | FAILED, (u32)error};
  memcpy(v->out, &h, sizeof h);
  v->from = 0;
  v->left = h.size;
  v->with = -1;
}

// ----------------------------------------------------------------- regions

/** BAR 0: registers of 32 bits, and from 8 MiB on the GGTT's entries of 64. */
static void bar0_read(struct card *c, u64 at, u8 *to, u32 n) {
  memset(to, 0xff, n);
  if (at >= 8 * MIB) {
    for (u32 i = 0; i < n;) {
      const u32 page = (u32)((at + i - 8 * MIB) / 8), skip = (u32)((at + i) % 8);
      const u32 part = n - i < 8 - skip ? n - i : 8 - skip;
      const u64 e = ggtt_entry_read(c, page);
      memcpy(to + i, (const u8 *)&e + skip, part);
      if (c->o.trace) trace_entry(c, false, page, e);
      i += part;
    }
    return;
  }
  // What's due happens first: a driver that waits for a bit gives up after some time of its own, however busy this
  // computer is.
  timers_run(c);
  // (A byte of a register is that byte; few drivers want one.)
  if (at % 4 != 0 || n % 4 != 0)
    say(c, NOTE, "%u bytes of BAR 0 are read at %llx: registers have 4", n, (unsigned long long)at);
  for (u32 i = 0; i < n;) {
    const u32 skip = (u32)((at + i) % 4), part = n - i < 4 - skip ? n - i : 4 - skip;
    const u32 v = mmio_read(c, (u32)(at + i - skip));
    memcpy(to + i, (const u8 *)&v + skip, part);
    if (c->o.trace) trace_register(c, false, (u32)(at + i - skip), v);
    i += part;
  }
}
static void bar0_write(struct card *c, u64 at, const u8 *from, u32 n) {
  if (at >= 8 * MIB) {
    for (u32 i = 0; i < n;) {
      const u32 page = (u32)((at + i - 8 * MIB) / 8), skip = (u32)((at + i) % 8);
      const u32 part = n - i < 8 - skip ? n - i : 8 - skip;
      const u64 old = ggtt_entry_read(c, page);
      u64 e = old;
      memcpy((u8 *)&e + skip, from + i, part);
      // Linux writes them whole (xe_ggtt_set_pte's writeq). In halves, the one with the present bit last, nobody sees
      // the difference.
      if (part != 8 && (old & e & 1))
        say(c, WRONG,
            "the GGTT's entry %x is there, and %u bytes of its 8 are written: until the others are, it leads somewhere "
            "else",
            page, part);
      ggtt_entry_write(c, page, e);
      if (c->o.trace) trace_entry(c, true, page, e);
      i += part;
    }
    return;
  }
  for (u32 i = 0; i < n;) {
    const u32 skip = (u32)((at + i) % 4), part = n - i < 4 - skip ? n - i : 4 - skip;
    const u32 reg = (u32)(at + i - skip);
    u32 v = 0;
    if (part != 4) {
      const struct reg *r = reg_find(c, reg);
      if (r != NULL) v = r->value;
      say(c, UNKNOWN,
          "%u bytes of the register at %x are written: it has 4, and whether the card takes less isn't known", part,
          reg);
    }
    memcpy((u8 *)&v + skip, from + i, part);
    if (c->o.trace) trace_register(c, true, reg, v);
    mmio_write(c, reg, v);
    i += part;
  }
}
/** Accesses of BAR 0 have 1 to 8 bytes with QEMU. More at a time would be work for too long. */
enum { AT_ONCE = 4096 };

static u64 region_size(struct card *c, u32 region) {
  switch (region) {
  case BAR0: return 16 * MIB;
  case BAR2: return c->o.bar2;
  case ROM: return c->vfu->rom != NULL ? 2 * MIB : 0;
  case CONFIG: return 4096;
  default: return 0;
  }
}
/** What of BAR 2 is memory: QEMU maps that. What's above, as BAR 2 has 16 GiB and the card 12, comes here, to be told. */
static u64 mappable(struct card *c) { return c->o.bar2 < VRAM ? c->o.bar2 : VRAM; }

static bool region_access(struct card *c, u32 region, u64 at, u8 *bytes, u32 n, bool write) {
  const u64 size = region_size(c, region);
  if (at > size || n > size - at) return false;
  if (n == 0) return true;
  switch (region) {
  case BAR0:
    if (n > AT_ONCE) return false;
    if (!pci_decodes(c, "BAR 0")) {
      if (!write) memset(bytes, 0xff, n);
      return true;
    }
    write ? bar0_write(c, at, bytes, n) : bar0_read(c, at, bytes, n);
    return true;
  case BAR2: {
    u8 *p = at < VRAM && n <= VRAM - at ? vram(c, at, n, "the CPU") : NULL;
    if (p != NULL) {
      memcpy(write ? p : bytes, write ? bytes : p, n);
      return true;
    }
    say(c, WRONG,
        "the CPU %s BAR 2 at %llx, and the card has %llu GiB of memory: BAR 2 is larger than that, SG_TILE_ADDR_RANGE "
        "(1083a0) says how much there is",
        write ? "writes" : "reads", (unsigned long long)at, (unsigned long long)(VRAM / GIB));
    if (!write) memset(bytes, 0xff, n);
    return true;
  }
  case ROM:
    if (write) return true;
    memset(bytes, 0xff, n);
    if (at < c->vfu->rom_size) memcpy(bytes, c->vfu->rom + at, n <= c->vfu->rom_size - at ? n : c->vfu->rom_size - at);
    return true;
  case CONFIG:
    if (write) {
      if (c->o.trace) trace_config(c, true, (u32)at, bytes, n);
      config_write(c, (u32)at, bytes, n);
    } else {
      config_read(c, (u32)at, bytes, n);
      if (c->o.trace) trace_config(c, false, (u32)at, bytes, n);
    }
    return true;
  default: return false;
  }
}

// ---------------------------------------------------------------- messages

struct dma {
  u32 argsz, flags;
  u64 offset, iova, size;
};
struct undma {
  u32 argsz, flags;
  u64 iova, size;
};
struct region {
  u32 argsz, flags, index, cap;
  u64 size, offset;
};
/** VFIO's capability that says which parts of a region can be mapped, here one: it goes right after struct region. */
struct mapped {
  u16 id, version;
  u32 next, areas, reserved;
  u64 offset, size;
};
struct interrupts {
  u32 argsz, flags, index, count;
};
struct set_interrupts {
  u32 argsz, flags, index, start, count;
};
/** Its flags: what comes with it, and what's to be done. */
enum { WITH_NOTHING = 1, WITH_BOOLS = 2, WITH_EVENTFD = 4, TRIGGER = 0x20 };
struct access {
  u64 offset;
  u32 region, count;
};
struct one_write {
  u64 offset;
  u32 region, count;
  u8 data[8];
};
struct version {
  u16 major, minor;
};

/** The body of a message that's all there: n bytes of in, after the header. Fills in the answer, or refuses. */
static void message(struct card *c, const struct header *q, const u8 *in, u32 n) {
  struct vfu *v = c->vfu;
  u8 *out = v->out + sizeof *q;
#define TAKE(type, name)                             \
  type name;                                         \
  if (n < sizeof name) return refuse(v, q, EINVAL);  \
  memcpy(&name, in, sizeof name)

  switch (q->command) {
  case VERSION: {
    TAKE(struct version, theirs);
    if (theirs.major != 0) return refuse(v, q, ENOTSUP);
    const struct version ours = {0, 0};
    memcpy(out, &ours, sizeof ours);
    // Capabilities, only such as the client has too; without any the message is as short as it can be.
    const u8 *caps = in + sizeof theirs;
    const u32 length = n - (u32)sizeof theirs;
    if (length == 0) return answer(v, q, sizeof ours, -1);
    const bool several = memmem(caps, length, "\"write_multiple\"", 16) != NULL;
    const int size =
        snprintf((char *)out + sizeof ours, 200, "{\"capabilities\":{\"max_msg_fds\":%d,\"max_data_xfer_size\":%d%s}}",
                 FDS, MOST, several ? ",\"write_multiple\":true" : "");
    return answer(v, q, (u32)(sizeof ours + (size_t)size + 1), -1);
  }
  case DMA_MAP: {
    TAKE(struct dma, d);
    int fd = -1;
    if (v->nfds > 0) {
      fd = v->fds[0];
      v->fds[0] = -1;
    }
    // (A way to reach it that takes a file, and there's none.)
    if (fd < 0 && (d.flags & 0xc)) return refuse(v, q, EINVAL);
    const int e = guest_map(c, d.iova, d.size, d.offset, fd, (d.flags & 2) != 0);
    return e != 0 ? refuse(v, q, e) : answer(v, q, 0, -1);
  }
  case DMA_UNMAP: {
    TAKE(struct undma, d);
    const int e = guest_unmap(c, d.iova, d.size, (d.flags & 2) != 0);
    if (e != 0) return refuse(v, q, e);
    memcpy(out, &d, sizeof d);
    return answer(v, q, sizeof d, -1);
  }
  case GET_INFO: {
    // A PCI device that can be reset.
    const struct interrupts info = {sizeof info, 3, REGIONS, INTERRUPTS};
    memcpy(out, &info, sizeof info);
    return answer(v, q, sizeof info, -1);
  }
  case GET_REGION_INFO: {
    TAKE(struct region, r);
    if (r.index >= REGIONS) return refuse(v, q, EINVAL);
    const u32 room = r.argsz;
    const u64 size = region_size(c, r.index);
    r = (struct region){sizeof r, size == 0 ? 0 : READABLE | (r.index == ROM ? 0 : WRITABLE), r.index, 0, size, 0};
    // The GGTT's table, the upper half of BAR 0, is mapped as well, since a write that QEMU has to bring here takes it
    // 80 us, and drivers fill all of the million entries. --watch-ggtt has it so all the same.
    // (No page of registers can be mapped: a read of any pushes the GGTT's entries, may be of one that sleeps, or that isn't
    // there; and a write does something, or is wrong. vfio-user could have a write signal an eventfd instead of coming here
    // (GET_REGION_IO_FDS), but QEMU 11.1 doesn't ask for that. And since it maps something of this device it waits for the
    // answer of each write, too: hw/vfio-user/device.c.)
    const bool table = r.index == BAR0 && !c->o.watch_ggtt;
    if (r.index != BAR2 && !table) {
      memcpy(out, &r, sizeof r);
      return answer(v, q, sizeof r, -1);
    }
    r.flags |= MAPPABLE;
    struct mapped part = {.id = 1, .version = 1, .areas = 1, .offset = 0, .size = mappable(c)};
    if (table) {
      part.offset = part.size = 8 * MIB;
      // (Where BAR 0 would begin in the file video memory is in, which has the table.)
      r.offset = VRAM_GSM - 8 * MIB;
    }
    if (part.size < size) {
      // (A client whose room is too small for that sees by argsz how much it takes, and asks again.)
      r.flags |= CAPABILITIES;
      r.cap = sizeof r;
      r.argsz = sizeof r + sizeof part;
    }
    memcpy(out, &r, sizeof r);
    memcpy(out + sizeof r, &part, sizeof part);
    // (Where video memory is the host's card's, QEMU maps that, and what the guest writes goes there.)
    int file = mem_fd(c);
    if (c->host != NULL && !table) {
      file = host_file(c, &r.offset);
      memcpy(out, &r, sizeof r);
    }
    return answer(v, q, room >= r.argsz ? r.argsz : (u32)sizeof r, file);
  }
  case GET_IRQ_INFO: {
    TAKE(struct interrupts, i);
    if (i.index >= INTERRUPTS) return refuse(v, q, EINVAL);
    // By eventfd, and as many as there are from the start on.
    const bool one = i.index == MSI || i.index == ERRORS;
    i = (struct interrupts){sizeof i, one ? 9 : 0, i.index, one ? 1 : 0};
    memcpy(out, &i, sizeof i);
    return answer(v, q, sizeof i, -1);
  }
  case SET_IRQS: {
    TAKE(struct set_interrupts, i);
    if (i.index >= INTERRUPTS) return refuse(v, q, EINVAL);
    const u32 there = i.index == MSI || i.index == ERRORS ? 1 : 0;
    if (i.start > there || i.count > there - i.start) return refuse(v, q, EINVAL);
    // (Masking it is the guest's, in the MSI's capability: pci.c.)
    if (!(i.flags & TRIGGER)) return refuse(v, q, EINVAL);
    if (i.index == MSI && i.count == 1 && !(i.flags & WITH_EVENTFD)) {
      // One is to be sent as if the card had.
      const bool wanted = (i.flags & WITH_BOOLS) == 0 || (n > sizeof i && in[sizeof i] != 0);
      if (wanted) msi_send(c);
      return answer(v, q, 0, -1);
    }
    if (i.index == MSI) {
      // Which eventfd is signalled; none: it's off.
      if (v->msi >= 0) close(v->msi);
      v->msi = -1;
      if ((i.flags & WITH_EVENTFD) && i.count > 0 && v->nfds > 0) {
        v->msi = v->fds[0];
        v->fds[0] = -1;
        // (So that writing to it never waits, whatever it is. An eventfd's flags are of all who have it, but QEMU's are
        // like that anyway.)
        fcntl(v->msi, F_SETFL, fcntl(v->msi, F_GETFL) | O_NONBLOCK);
      }
    }
    return answer(v, q, 0, -1);
  }
  case REGION_READ: {
    TAKE(struct access, a);
    if (a.count > MOST || !region_access(c, a.region, a.offset, out + sizeof a, a.count, false))
      return refuse(v, q, EINVAL);
    memcpy(out, &a, sizeof a);
    return answer(v, q, (u32)sizeof a + a.count, -1);
  }
  case REGION_WRITE: {
    TAKE(struct access, a);
    // (region_access only reads what's to be written.)
    if (a.count > n - sizeof a || !region_access(c, a.region, a.offset, (u8 *)in + sizeof a, a.count, true))
      return refuse(v, q, EINVAL);
    memcpy(out, &a, sizeof a);
    return answer(v, q, sizeof a, -1);
  }
  case REGION_WRITE_MULTI: {
    TAKE(u64, count);
    if (count > (n - 8) / sizeof(struct one_write)) return refuse(v, q, EINVAL);
    for (u64 i = 0; i < count; i++) {
      struct one_write w;
      memcpy(&w, in + 8 + i * sizeof w, sizeof w);
      if (w.count > 8 || !region_access(c, w.region, w.offset, w.data, w.count, true)) return refuse(v, q, EINVAL);
    }
    memcpy(out, &count, 8);
    return answer(v, q, 8, -1);
  }
  case DEVICE_RESET:
    anew(c, false);
    return answer(v, q, 0, -1);
  // (QEMU 11.1 asks for features, DMA buffers of BAR 2 among them. This is what it takes for "there's none": any other
  // error it reports.)
  case DEVICE_FEATURE: return refuse(v, q, ENOTTY);
  default: return refuse(v, q, ENOTSUP);
  }
}

/** Goes on with whoever is there: ALL: a message was carried out; SOME: nothing more for now. */
static enum how go_on(struct card *c) {
  struct vfu *v = c->vfu;
  enum how how = send_rest(v);
  if (how != ALL) return how;
  if ((how = receive(v, sizeof(struct header))) != ALL) return how;
  struct header q;
  memcpy(&q, v->in + v->at, sizeof q);
  if (q.size < sizeof q || q.size > sizeof v->in || (q.flags & 0xf) != 0) {
    v->why = "what it sends isn't vfio-user, or a message is too long";
    return GONE;
  }
  if ((how = receive(v, q.size)) != ALL) return how;
  const u8 *body = v->in + v->at + sizeof q;
  v->at += q.size;
  // (Files that came with a later one stay for that.)
  const int nfds = v->nfds;
  const bool its = v->fds_end <= v->at;
  if (!its) v->nfds = 0;
  message(c, &q, body, q.size - (u32)sizeof q);
  if (its) drop_fds(v);
  else v->nfds = nfds;
  if (guest_gone(c)) {
    v->why = "the file it shared the machine's memory by became shorter";
    return GONE;
  }
  return send_rest(v) == GONE ? GONE : ALL;
}

/** Some messages at a time, so that what's due comes in between; false: there was none. */
static bool several(struct card *c) {
  for (int i = 0; i < 64; i++) {
    const enum how how = go_on(c);
    if (how == GONE) hang_up(c);
    if (how != ALL) return i > 0 || how == GONE;
  }
  return true;
}
/** Messages have come: whether it's worth to stay awake for the next. */
static void came_at(struct card *c, u64 then) {
  enum { SOON = 50 * US };
  struct vfu *v = c->vfu;
  // (It's looked for in vain mostly where all CPUs have something to do: then who has to be woken by the answer waits for this one to
  // sleep. So each time it takes twice as many quick ones until it's tried again.)
  const bool quick = then - v->answered < SOON;
  if (quick && v->patience > 0) v->vain = 0;
  if (quick && v->quick < 1000) v->quick++;
  v->patience = quick && v->quick >= 1u << v->vain ? SOON : 0;
  v->answered = now_ns(c);
}
/** Sleeps until somebody wants something, or for so many ns at the most (< 0: however long). */
static bool sleeps(struct card *c, i64 ns, struct pollfd p[3]) {
  const struct vfu *v = c->vfu;
  // (One that's -1 is none.)
  p[0] = (struct pollfd){v->listening, POLLIN, 0};
  p[1] = (struct pollfd){v->client, v->left > 0 ? POLLOUT : POLLIN, 0};
  p[2] = (struct pollfd){host_wakes(c), POLLIN, 0};
  const struct timespec most = {ns / 1000000000, ns % 1000000000};
  // (Signals are only let in here: main.c.)
  sigset_t none;
  sigemptyset(&none);
  return ppoll(p, 3, ns < 0 ? NULL : &most, &none) > 0;
}
static void breathe(void) {
#ifdef __x86_64__
  for (int i = 0; i < 16; i++) __builtin_ia32_pause();
#endif
}
/**
 * Looks for messages without going to sleep, for a while: to fall asleep and to be woken takes longer than all else about an access. A
 * driver that has read a register reads another one soon: if the last message came right after the answer before, it's looked for as
 * long again, and if none comes, not until that's so again. And what the card does next is often due in some microseconds, which no
 * sleep is as short as. Gives whether there's something to be done.
 *
 * Right after an answer nobody comes: QEMU's thread has to be woken by it, and the guest to go on, which takes 12 us at least, and 18 mostly.
 * The first of that is slept through.
 */
static bool look_around(struct card *c, i64 ns) {
  enum { SHORT = 20 * US, NAP = 5 * US };
  struct vfu *v = c->vfu;
  const u64 began = now_ns(c), due = ns < 0 ? ~0ull : began + (u64)ns;
  const u64 until = ns >= 0 && ns <= SHORT ? due : v->answered + v->patience < due ? v->answered + v->patience : due;
  if (until < began && v->at == v->end) return false;
  struct pollfd p[3];
  if (v->patience > 0 && v->at == v->end && began - v->answered < NAP && due - began > SHORT) sleeps(c, NAP, p);
  for (u64 now = began;; now = now_ns(c)) {
    if (several(c)) return came_at(c, now), true;
    if (host_said(c) && engines_host_woke(c)) return true;
    if (now >= until) break;
    breathe();
  }
  if (v->patience > 0 && until > began && until != due) {
    v->patience = 0;
    v->quick = 0;
    if (v->vain < 8) v->vain++;
  }
  return until == due;
}
void vfu_serve(struct card *c, i64 ns) {
  struct vfu *v = c->vfu;
  // (With an answer that isn't taken there's nothing to look for.)
  if (v->client >= 0 && v->left == 0 && look_around(c, ns)) {
    // Others who want something, and signals, are only looked for now and then.
    const u64 now = now_ns(c);
    if (now - v->asked < 1 * MS) return;
    v->asked = now;
    ns = 0;
  }
  struct pollfd p[3];
  if (!sleeps(c, ns, p)) return;
  const u64 woken = now_ns(c);
  u64 times;
  if (p[2].revents != 0 && read(p[2].fd, &times, sizeof times) == sizeof times) engines_host_woke(c);
  if (v->client >= 0 && p[1].revents != 0 && several(c)) came_at(c, woken);
  if (p[0].revents == 0 || (v->client >= 0 && p[1].revents != 0)) return;
  const int came = accept4(v->listening, NULL, NULL, SOCK_CLOEXEC);
  if (came < 0) return;
  if (v->client >= 0) {
    // (It would wait for its answers in vain.)
    fprintf(stderr, "a second QEMU came, and was sent away: the card is one machine's at a time (start another b580, "
                    "with a socket of its own)\n");
    close(came);
    return;
  }
  v->client = came;
  fprintf(stderr, "QEMU is there\n");
}

void vfu_end(struct card *c) {
  struct vfu *v = c->vfu;
  if (v->client < 0) return;
  // From here on it can't ask any more, and what it has asked is answered: so nobody there waits for this one.
  shutdown(v->client, SHUT_RD);
  for (;;) {
    const enum how how = go_on(c);
    struct pollfd p = {v->client, POLLOUT, 0};
    if (how == GONE || (how == SOME && (v->left == 0 || poll(&p, 1, 100) <= 0))) break;
  }
  drop_fds(v);
  shut(v);
  fprintf(stderr, "QEMU goes on without the card: its guest reads all ones there, as if it had been pulled out\n");
}

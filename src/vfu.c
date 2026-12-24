// The socket to QEMU: vfio-user, as QEMU's docs/interop/vfio-user.rst has it
// and its hw/vfio-user/ speaks it (11.1). QEMU is the client. It asks what
// regions and interrupts there are, tells where the guest's memory is, and
// then sends each access of the guest's to BAR 0. BAR 2, video memory, it maps
// itself, by a file descriptor.
//
// What comes in is checked: a client that isn't QEMU, or is broken, is sent
// away, and the card goes on listening.
#define _GNU_SOURCE
#include "b580.h"
#include <errno.h>
#include <poll.h>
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
};
enum { REPLY = 1, NO_REPLY = 0x10, FAILED = 0x20 };
/** VFIO's regions and interrupts of a PCI device. */
enum { BAR0 = 0, BAR2 = 2, ROM = 6, CONFIG = 7, REGIONS = 9 };
enum { MSI = 1, INTERRUPTS = 5 };
enum { READABLE = 1, WRITABLE = 2, MAPPABLE = 4 };

struct header {
  u16 id, command;
  u32 size, flags, error;
};
enum { MOST = 1 << 20, FDS = 8 };
struct vfu {
  int listening, client;
  /** The MSI's eventfd: -1 if the guest has none. */
  int msi;
  u8 *rom;
  u64 rom_size;
  /** A message, its header first; then room for the answer to it. */
  u8 in[sizeof(struct header) + 64 + MOST];
  u8 out[sizeof(struct header) + 64 + MOST];
  int fds[FDS];
  int nfds;
};

int mem_fd(struct card *c);

int vfu_listen(struct card *c, const char *path) {
  struct vfu *v = c->vfu = calloc(1, sizeof *v);
  v->client = v->msi = -1;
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
  v->listening = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  const mode_t mask = umask(0077);
  const int bound = bind(v->listening, (struct sockaddr *)&to, sizeof to);
  umask(mask);
  if (bound != 0 || listen(v->listening, 1) != 0) return errno;
  if (c->o.rom != NULL) {
    const int f = open(c->o.rom, O_RDONLY | O_CLOEXEC);
    struct stat s;
    if (f < 0 || fstat(f, &s) != 0) return errno;
    v->rom_size = (u64)s.st_size;
    v->rom = mmap(NULL, v->rom_size, PROT_READ, MAP_PRIVATE, f, 0);
    close(f);
    if (v->rom == MAP_FAILED) return errno;
  }
  return 0;
}

const u8 *rom_bytes(struct card *c, u64 *n) {
  *n = c->vfu != NULL ? c->vfu->rom_size : 0;
  return *n != 0 ? c->vfu->rom : NULL;
}

void msi_send(struct card *c) {
  const u64 one = 1;
  if (c->vfu->msi >= 0 && write(c->vfu->msi, &one, sizeof one) < 0) say(c, NOTE, "an MSI is lost");
}

static void drop_fds(struct vfu *v) {
  for (int i = 0; i < v->nfds; i++)
    if (v->fds[i] >= 0) close(v->fds[i]);
  v->nfds = 0;
}
static void hang_up(struct card *c, const char *why) {
  struct vfu *v = c->vfu;
  drop_fds(v);
  if (v->client >= 0) close(v->client);
  if (v->msi >= 0) close(v->msi);
  v->client = v->msi = -1;
  guest_unmap(c, 0, 0, true);
  fprintf(stderr, "QEMU is gone: %s\n", why);
  say_summary(c);
  card_reset(c);
}

/** n bytes, with what file descriptors come along: false if there's nobody any more. */
static bool receive(struct vfu *v, void *to, size_t n) {
  u8 *at = to;
  while (n > 0) {
    union {
      char bytes[CMSG_SPACE(FDS * sizeof(int))];
      struct cmsghdr align;
    } control;
    struct iovec io = {at, n};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof control};
    const ssize_t got = recvmsg(v->client, &m, MSG_CMSG_CLOEXEC);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) return false;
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
    }
    at += got;
    n -= (size_t)got;
  }
  return true;
}
static void answer(struct vfu *v, const struct header *q, size_t n, int fd) {
  if (q->flags & NO_REPLY) return;
  const struct header h = {q->id, q->command, (u32)(sizeof h + n), REPLY, 0};
  memcpy(v->out, &h, sizeof h);
  union {
    char bytes[CMSG_SPACE(sizeof(int))];
    struct cmsghdr align;
  } control = {0};
  struct iovec io = {v->out, h.size};
  struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1};
  if (fd >= 0) {
    m.msg_control = &control;
    m.msg_controllen = sizeof control;
    struct cmsghdr *one = CMSG_FIRSTHDR(&m);
    one->cmsg_level = SOL_SOCKET;
    one->cmsg_type = SCM_RIGHTS;
    one->cmsg_len = CMSG_LEN(sizeof fd);
    memcpy(CMSG_DATA(one), &fd, sizeof fd);
  }
  while (io.iov_len > 0) {
    const ssize_t sent = sendmsg(v->client, &m, MSG_NOSIGNAL);
    if (sent < 0 && errno == EINTR) continue;
    if (sent <= 0) return;
    io.iov_base = (u8 *)io.iov_base + sent;
    io.iov_len -= (size_t)sent;
    m.msg_control = NULL;
    m.msg_controllen = 0;
  }
}
static void refuse(struct vfu *v, const struct header *q, int error) {
  if (q->flags & NO_REPLY) return;
  const struct header h = {q->id, q->command, sizeof h, REPLY | FAILED, (u32)error};
  if (send(v->client, &h, sizeof h, MSG_NOSIGNAL) < 0) return;
}

// ----------------------------------------------------------------- regions

/** BAR 0: registers of 32 bits, and from 8 MiB on the GGTT's entries of 64. */
static void bar0_read(struct card *c, u64 at, u8 *to, u32 n) {
  memset(to, 0xff, n);
  if (at >= 8 * MIB) {
    for (u32 i = 0; i < n; i++) {
      const u64 e = ggtt_entry_read(c, (u32)((at + i - 8 * MIB) / 8));
      to[i] = (u8)(e >> ((at + i) % 8 * 8));
    }
    return;
  }
  if (at % 4 != 0 || n % 4 != 0) {
    // (The hardware gives the byte that's meant; few drivers want that.)
    const u32 v = mmio_read(c, (u32)(at & ~3ull));
    for (u32 i = 0; i < n && at % 4 + i < 4; i++) to[i] = (u8)(v >> ((at % 4 + i) * 8));
    return say(c, NOTE, "%u bytes of BAR 0 are read at %llx: registers have 4", n, (unsigned long long)at);
  }
  for (u32 i = 0; i < n; i += 4) {
    const u32 v = mmio_read(c, (u32)(at + i));
    memcpy(to + i, &v, 4);
  }
}
static void bar0_write(struct card *c, u64 at, const u8 *from, u32 n) {
  if (at >= 8 * MIB) {
    if (at % 8 != 0 || n != 8)
      say(c, WRONG, "%u bytes of the GGTT's table are written at %llx: an entry has 8, and half of one may be used as it is", n,
          (unsigned long long)at);
    for (u32 i = 0; i < n;) {
      const u32 page = (u32)((at + i - 8 * MIB) / 8), skip = (u32)((at + i) % 8);
      const u32 part = n - i < 8 - skip ? n - i : 8 - skip;
      u64 e = ggtt_entry_read(c, page);
      memcpy((u8 *)&e + skip, from + i, part);
      ggtt_entry_write(c, page, e);
      i += part;
    }
    return;
  }
  if (at % 4 != 0 || n % 4 != 0)
    return say(c, WRONG, "%u bytes of BAR 0 are written at %llx: registers have 4", n, (unsigned long long)at);
  for (u32 i = 0; i < n; i += 4) {
    u32 v;
    memcpy(&v, from + i, 4);
    mmio_write(c, (u32)(at + i), v);
  }
}
static u64 region_size(struct card *c, u32 region) {
  switch (region) {
  case BAR0: return 16 * MIB;
  case BAR2: return 16 * GIB;
  case ROM: return c->vfu->rom != NULL ? 2 * MIB : 0;
  case CONFIG: return 4096;
  default: return 0;
  }
}
static bool region_access(struct card *c, u32 region, u64 at, u8 *bytes, u32 n, bool write) {
  const u64 size = region_size(c, region);
  if (at > size || n > size - at) return false;
  switch (region) {
  case BAR0: write ? bar0_write(c, at, bytes, n) : bar0_read(c, at, bytes, n); return true;
  case BAR2: {
    // (QEMU maps it: this is only for who can't.)
    static u8 beyond[MOST];
    u8 *p = at + n <= VRAM ? vram(c, at, n, "the CPU") : beyond;
    memcpy(write ? p : bytes, write ? bytes : p, n);
    return true;
  }
  case ROM:
    if (write) return true;
    memset(bytes, 0xff, n);
    if (at < c->vfu->rom_size) memcpy(bytes, c->vfu->rom + at, n <= c->vfu->rom_size - at ? n : c->vfu->rom_size - at);
    return true;
  case CONFIG: write ? config_write(c, (u32)at, bytes, n) : config_read(c, (u32)at, bytes, n); return true;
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
struct access {
  u64 offset;
  u32 region, count;
};
struct one_write {
  u64 offset;
  u32 region, count;
  u8 data[8];
};
#define VERSION_REPLY "{\"capabilities\":{\"max_msg_fds\":8,\"max_data_xfer_size\":1048576,\"write_multiple\":true}}"

/** One message; false: whoever sent that isn't to be talked with. */
static bool message(struct card *c) {
  struct vfu *v = c->vfu;
  struct header q;
  if (!receive(v, &q, sizeof q)) return false;
  if (q.size < sizeof q || q.size > sizeof v->in || (q.flags & 0xf) != 0) return false;
  const u32 n = q.size - (u32)sizeof q;
  if (!receive(v, v->in, n)) return false;
  u8 *out = v->out + sizeof q;
#define TAKE(type, name)                      \
  type name;                                  \
  if (n < sizeof name) return refuse(v, &q, EINVAL), true; \
  memcpy(&name, v->in, sizeof name)

  switch (q.command) {
  case VERSION: {
    TAKE(u32, version);
    if ((version & 0xffff) != 0) return refuse(v, &q, ENOTSUP), true;
    memset(out, 0, 4);
    memcpy(out + 4, VERSION_REPLY, sizeof VERSION_REPLY);
    answer(v, &q, 4 + sizeof VERSION_REPLY, -1);
    return true;
  }
  case DMA_MAP: {
    TAKE(struct dma, d);
    int fd = -1;
    if (v->nfds > 0) {
      fd = v->fds[0];
      v->fds[0] = -1;
    }
    const int e = guest_map(c, d.iova, d.size, d.offset, fd, (d.flags & 2) != 0);
    if (e != 0) return refuse(v, &q, e), true;
    answer(v, &q, 0, -1);
    return true;
  }
  case DMA_UNMAP: {
    TAKE(struct undma, d);
    const int e = guest_unmap(c, d.iova, d.size, (d.flags & 2) != 0);
    if (e != 0) return refuse(v, &q, e), true;
    memcpy(out, &d, sizeof d);
    answer(v, &q, sizeof d, -1);
    return true;
  }
  case GET_INFO: {
    // A PCI device that can be reset.
    const u32 info[4] = {16, 3, REGIONS, INTERRUPTS};
    memcpy(out, info, sizeof info);
    answer(v, &q, sizeof info, -1);
    return true;
  }
  case GET_REGION_INFO: {
    TAKE(struct region, r);
    if (r.index >= REGIONS) return refuse(v, &q, EINVAL), true;
    const u64 size = region_size(c, r.index);
    const bool mapped = r.index == BAR2;
    r = (struct region){sizeof r, size == 0 ? 0 : READABLE | (r.index == ROM ? 0 : WRITABLE) | (mapped ? MAPPABLE : 0), r.index, 0, size, 0};
    memcpy(out, &r, sizeof r);
    answer(v, &q, sizeof r, mapped ? mem_fd(c) : -1);
    return true;
  }
  case GET_IRQ_INFO: {
    struct {
      u32 argsz, flags, index, count;
    } i;
    if (n < sizeof i) return refuse(v, &q, EINVAL), true;
    memcpy(&i, v->in, sizeof i);
    if (i.index >= INTERRUPTS) return refuse(v, &q, EINVAL), true;
    // By eventfd, and as many as there are from the start on.
    i.argsz = sizeof i;
    i.flags = i.index == MSI ? 9 : 0;
    i.count = i.index == MSI ? 1 : 0;
    memcpy(out, &i, sizeof i);
    answer(v, &q, sizeof i, -1);
    return true;
  }
  case SET_IRQS: {
    struct {
      u32 argsz, flags, index, start, count;
    } i;
    if (n < sizeof i) return refuse(v, &q, EINVAL), true;
    memcpy(&i, v->in, sizeof i);
    if (i.index >= INTERRUPTS) return refuse(v, &q, EINVAL), true;
    // Which eventfd is signalled; none: it's off. (Masking is the guest's MSI capability's, which QEMU has.)
    if (i.index == MSI && (i.flags & 0x20)) {
      if (v->msi >= 0) close(v->msi);
      v->msi = -1;
      if ((i.flags & 4) && i.count > 0 && v->nfds > 0) {
        v->msi = v->fds[0];
        v->fds[0] = -1;
      }
    }
    answer(v, &q, 0, -1);
    return true;
  }
  case REGION_READ: {
    TAKE(struct access, a);
    if (a.count > MOST || !region_access(c, a.region, a.offset, out + sizeof a, a.count, false))
      return refuse(v, &q, EINVAL), true;
    memcpy(out, &a, sizeof a);
    answer(v, &q, sizeof a + a.count, -1);
    return true;
  }
  case REGION_WRITE: {
    TAKE(struct access, a);
    if (a.count > n - sizeof a || !region_access(c, a.region, a.offset, v->in + sizeof a, a.count, true))
      return refuse(v, &q, EINVAL), true;
    memcpy(out, &a, sizeof a);
    answer(v, &q, sizeof a, -1);
    return true;
  }
  case REGION_WRITE_MULTI: {
    TAKE(u64, count);
    if (count > (n - 8) / sizeof(struct one_write)) return refuse(v, &q, EINVAL), true;
    for (u64 i = 0; i < count; i++) {
      struct one_write w;
      memcpy(&w, v->in + 8 + i * sizeof w, sizeof w);
      if (w.count > 8 || !region_access(c, w.region, w.offset, w.data, w.count, true)) return refuse(v, &q, EINVAL), true;
    }
    memcpy(out, &count, 8);
    answer(v, &q, 8, -1);
    return true;
  }
  case DEVICE_RESET:
    card_reset(c);
    answer(v, &q, 0, -1);
    return true;
  default: refuse(v, &q, ENOTSUP); return true;
  }
}

void vfu_serve(struct card *c, i64 ns) {
  struct vfu *v = c->vfu;
  struct pollfd p = {v->client >= 0 ? v->client : v->listening, POLLIN, 0};
  const struct timespec most = {ns / 1000000000, ns % 1000000000};
  if (ppoll(&p, 1, ns < 0 ? NULL : &most, NULL) <= 0) return;
  if (v->client < 0) {
    v->client = accept4(v->listening, NULL, NULL, SOCK_CLOEXEC);
    if (v->client >= 0) fprintf(stderr, "QEMU is there\n");
    return;
  }
  // (Some at a time, so that what's due comes in between.)
  for (int i = 0; i < 64; i++) {
    if (!message(c)) return hang_up(c, "it closed the socket, or sent what makes no sense");
    drop_fds(v);
    if (poll(&p, 1, 0) <= 0) return;
  }
}

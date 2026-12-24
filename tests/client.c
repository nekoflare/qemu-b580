// A vfio-user client: see client.h.
#define _GNU_SOURCE
#include "client.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/** As long as QEMU waits for an answer. */
enum { PATIENCE = 5000 };
enum { NOBODY = -10000 };
struct header {
  u16 id, command;
  u32 size, flags, error;
};

int checks_failed;
void check_at(const char *file, int line, bool ok, const char *fmt, ...) {
  if (ok) return;
  checks_failed++;
  va_list args;
  va_start(args, fmt);
  fprintf(stderr, "%s:%d: ", file, line);
  vfprintf(stderr, fmt, args);
  fputc('\n', stderr);
  va_end(args);
}
static _Noreturn void give_up(struct client *k, const char *what) {
  fprintf(stderr, "%s: %s%s%s\n", program_invocation_short_name, what, k->card ? "; what it said: " : "", k->said);
  if (k->card > 0) kill(k->card, SIGKILL);
  exit(1);
}

// ------------------------------------------------------------ the process

struct client *client_card(const char *const *options) {
  struct client *k = calloc(1, sizeof *k);
  k->socket = k->msi = -1;
  static int nth;
  const char *tmp = getenv("TMPDIR");
  if (tmp == NULL || strlen(tmp) > 60) tmp = "/tmp";
  snprintf(k->path, sizeof k->path, "%s/b580-test-%d-%d", tmp, (int)getpid(), ++nth);
  mkdir("tmp", 0777);
  snprintf(k->said, sizeof k->said, nth == 1 ? "tmp/%s-card.txt" : "tmp/%s-card-%d.txt",
           program_invocation_short_name, nth);
  const char *program = getenv("B580");
  const char *args[32] = {program != NULL ? program : "./b580", "--verbose"};
  int n = 2;
  for (int i = 0; options != NULL && options[i] != NULL && n < 30; i++) args[n++] = options[i];
  args[n] = k->path;
  const int out = open(k->said, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0666);
  k->card = fork();
  if (k->card == 0) {
    dup2(out, 2);
    setenv("NO_COLOR", "1", 1);
    execvp(args[0], (char **)args);
    _exit(127);
  }
  close(out);
  return k;
}
int client_card_ended(struct client *k) {
  int status;
  if (k->card <= 0 || waitpid(k->card, &status, WNOHANG) != k->card) return -1;
  k->card = 0;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
bool client_dial(struct client *k) {
  struct sockaddr_un to = {.sun_family = AF_UNIX};
  strcpy(to.sun_path, k->path);
  for (int i = 0; i < PATIENCE; i++) {
    const int s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(s, (struct sockaddr *)&to, sizeof to) == 0) {
      k->socket = s;
      return true;
    }
    close(s);
    if (k->card > 0 && client_card_ended(k) >= 0) return false;
    usleep(1000);
  }
  return false;
}
void client_hang_up(struct client *k) {
  if (k->socket >= 0) close(k->socket);
  if (k->msi >= 0) close(k->msi);
  k->socket = k->msi = -1;
  if (k->vram != NULL) munmap(k->vram, k->bar2);
  if (k->ram != NULL) munmap(k->ram, RAM);
  k->vram = k->ram = NULL;
}
int client_end(struct client *k) {
  client_hang_up(k);
  if (k->card > 0) {
    // (It ends by itself when it's told to; one that doesn't is a mistake too.)
    kill(k->card, SIGTERM);
    int ended = -1;
    for (int i = 0; i < PATIENCE && (ended = client_card_ended(k)) < 0; i++) usleep(1000);
    if (ended < 0) kill(k->card, SIGKILL);
    check(ended == 0, "the card ended with %d; what it said: %s", ended, k->said);
  }
  if (checks_failed > 0)
    fprintf(stderr, "%s: %d not as they should be; what the card said: %s\n", program_invocation_short_name,
            checks_failed, k->said);
  free(k);
  return checks_failed > 0;
}
struct client *client_start(const char *const *options) {
  struct client *k = client_card(options);
  if (!client_dial(k)) give_up(k, "the card doesn't start");
  client_greet(k);
  return k;
}
struct client *client_connect(const char *path) {
  struct client *k = calloc(1, sizeof *k);
  k->socket = k->msi = -1;
  snprintf(k->path, sizeof k->path, "%s", path);
  if (!client_dial(k)) give_up(k, "there's no card at that socket");
  client_greet(k);
  return k;
}
bool client_said(struct client *k, const char *words) {
  const int f = open(k->said, O_RDONLY | O_CLOEXEC);
  struct stat s;
  if (f < 0) return false;
  bool found = false;
  if (fstat(f, &s) == 0 && s.st_size > 0) {
    char *all = calloc(1, (size_t)s.st_size + 1);
    if (read(f, all, (size_t)s.st_size) > 0) found = strstr(all, words) != NULL;
    free(all);
  }
  close(f);
  return found;
}

// ---------------------------------------------------------------- messages

bool client_send(struct client *k, u16 command, u32 flags, const void *data, u32 n, const int *fds, int nfds) {
  struct header h = {++k->id, command, (u32)sizeof h + n, flags, 0};
  struct iovec io[2] = {{&h, sizeof h}, {(void *)data, n}};
  union {
    char bytes[CMSG_SPACE(16 * sizeof(int))];
    struct cmsghdr align;
  } control = {0};
  struct msghdr m = {.msg_iov = io, .msg_iovlen = n > 0 ? 2 : 1};
  if (nfds > 0) {
    m.msg_control = &control;
    m.msg_controllen = CMSG_SPACE((size_t)nfds * sizeof(int));
    struct cmsghdr *one = CMSG_FIRSTHDR(&m);
    one->cmsg_level = SOL_SOCKET;
    one->cmsg_type = SCM_RIGHTS;
    one->cmsg_len = CMSG_LEN((size_t)nfds * sizeof(int));
    memcpy(CMSG_DATA(one), fds, (size_t)nfds * sizeof(int));
  }
  while (io[0].iov_len + io[1].iov_len > 0) {
    ssize_t sent = sendmsg(k->socket, &m, MSG_NOSIGNAL);
    if (sent < 0 && errno == EINTR) continue;
    if (sent <= 0) return false;
    m.msg_control = NULL;
    m.msg_controllen = 0;
    for (int i = 0; i < 2; i++) {
      const size_t part = (size_t)sent < io[i].iov_len ? (size_t)sent : io[i].iov_len;
      io[i].iov_base = (u8 *)io[i].iov_base + part;
      io[i].iov_len -= part;
      sent -= (ssize_t)part;
    }
  }
  return true;
}
/** n bytes; a file descriptor that comes along is put in fd. */
static bool take(struct client *k, void *to, size_t n, int *fd) {
  while (n > 0) {
    struct pollfd p = {k->socket, POLLIN, 0};
    if (poll(&p, 1, PATIENCE) <= 0) return false;
    union {
      char bytes[CMSG_SPACE(sizeof(int))];
      struct cmsghdr align;
    } control;
    struct iovec io = {to, n};
    struct msghdr m = {.msg_iov = &io, .msg_iovlen = 1, .msg_control = &control, .msg_controllen = sizeof control};
    const ssize_t got = recvmsg(k->socket, &m, MSG_CMSG_CLOEXEC);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) return false;
    const struct cmsghdr *h = CMSG_FIRSTHDR(&m);
    if (h != NULL && h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) {
      int came;
      memcpy(&came, CMSG_DATA(h), sizeof came);
      if (fd != NULL)
        *fd = came;
      else
        close(came);
    }
    to = (u8 *)to + got;
    n -= (size_t)got;
  }
  return true;
}
int client_reply(struct client *k, void *to, u32 most, int *fd) {
  struct header h;
  if (fd != NULL) *fd = -1;
  if (!take(k, &h, sizeof h, fd) || h.size < sizeof h || h.size > 4 * MIB) return NOBODY;
  const u32 n = h.size - (u32)sizeof h, part = n < most ? n : most;
  if (part > 0 && !take(k, to, part, NULL)) return NOBODY;
  for (u32 left = n - part; left > 0;) {
    u8 rest[4096];
    const u32 some = left < sizeof rest ? left : (u32)sizeof rest;
    if (!take(k, rest, some, NULL)) return NOBODY;
    left -= some;
  }
  return h.flags & 0x20 ? -(int)h.error : (int)n;
}
int client_ask(struct client *k, u16 command, const void *data, u32 n, void *to, u32 most) {
  return client_send(k, command, 0, data, n, NULL, 0) ? client_reply(k, to, most, NULL) : NOBODY;
}

// -------------------------------------------------------- what QEMU does

enum { VERSION = 1, DMA_MAP, DMA_UNMAP, GET_INFO, GET_REGION_INFO, SET_IRQS = 8, REGION_READ, REGION_WRITE, RESET = 13 };
enum { BAR0 = 0, BAR2 = 2, CONFIG = 7 };

u8 *client_share(struct client *k, u64 address, u64 size, bool writable) {
  const int fd = memfd_create("machine-memory", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, (off_t)size) != 0) give_up(k, "there's no memory");
  const struct {
    u32 argsz, flags;
    u64 offset, address, size;
  } map = {32, writable ? 3 : 1, 0, address, size};
  u8 *at = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
  const int e = client_send(k, DMA_MAP, 0, &map, sizeof map, &fd, 1) ? client_reply(k, NULL, 0, NULL) : NOBODY;
  close(fd);
  check(e == 0, "%llx bytes of memory at %llx aren't taken: %d", (unsigned long long)size, (unsigned long long)address, e);
  return at;
}
int client_unshare(struct client *k, u64 address, u64 size) {
  const struct {
    u32 argsz, flags;
    u64 address, size;
  } unmap = {24, 0, address, size};
  const int e = client_ask(k, DMA_UNMAP, &unmap, sizeof unmap, NULL, 0);
  return e < 0 ? -e : 0;
}
void client_greet(struct client *k) {
  // (As QEMU 11.1's caps_json() has it.)
  static const char version[] = "\0\0\0\0{\"capabilities\": {\"migration\": {\"max_bitmap_size\": 268435456, \"pgsize\": 4096}, "
                                "\"max_msg_fds\": 16, \"max_data_xfer_size\": 1048576, \"pgsizes\": 4096, "
                                "\"max_dma_maps\": 65535, \"write_multiple\": true}}";
  char theirs[512] = {0};
  if (client_ask(k, VERSION, version, sizeof version, theirs, sizeof theirs - 1) < 4) give_up(k, "it doesn't greet");
  k->ram = client_share(k, 0, RAM, true);
  u32 info[4] = {16};
  client_ask(k, GET_INFO, info, sizeof info, info, sizeof info);
  check((info[1] & 3) == 3, "it isn't a PCI device that can be reset: %x", info[1]);
  struct {
    u32 argsz, flags, index, cap;
    u64 size, offset;
  } region = {.argsz = 32, .index = BAR2};
  int fd = -1;
  if (!client_send(k, GET_REGION_INFO, 0, &region, sizeof region, NULL, 0) ||
      client_reply(k, &region, sizeof region, &fd) != sizeof region || fd < 0)
    give_up(k, "video memory can't be had");
  k->bar2 = region.size;
  k->vram = mmap(NULL, region.size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, (off_t)region.offset);
  close(fd);
  if (k->vram == MAP_FAILED) give_up(k, "video memory isn't mapped");
  k->msi = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  const u32 irq[5] = {20, 0x24, 1, 0, 1};
  if (!client_send(k, SET_IRQS, 0, irq, sizeof irq, &k->msi, 1) || client_reply(k, NULL, 0, NULL) != 0)
    give_up(k, "it doesn't take the interrupt");
}
void client_reset(struct client *k) {
  check(client_ask(k, RESET, NULL, 0, NULL, 0) == 0, "it isn't reset");
}
bool client_msi(struct client *k, int ms) {
  struct pollfd p = {k->msi, POLLIN, 0};
  u64 n;
  return poll(&p, 1, ms) > 0 && read(k->msi, &n, sizeof n) == sizeof n;
}

struct access {
  u64 offset;
  u32 region, count;
  u8 data[8];
};
static u64 rd(struct client *k, u32 region, u32 at, u32 n) {
  struct access a = {at, region, n, {0}};
  if (client_ask(k, REGION_READ, &a, 16, &a, 16 + n) != (int)(16 + n)) {
    fprintf(stderr, "region %u is read at %x: ", region, at);
    give_up(k, "the card doesn't answer");
  }
  u64 v = 0;
  memcpy(&v, a.data, n);
  return v;
}
static void wr(struct client *k, u32 region, u32 at, u64 v, u32 n) {
  struct access a = {at, region, n, {0}};
  memcpy(a.data, &v, n);
  if (client_ask(k, REGION_WRITE, &a, 16 + n, &a, 16) != 16) {
    fprintf(stderr, "region %u is written at %x: ", region, at);
    give_up(k, "the card doesn't answer");
  }
}
u32 rd32(struct client *k, u32 at) { return (u32)rd(k, BAR0, at, 4); }
void wr32(struct client *k, u32 at, u32 v) { wr(k, BAR0, at, v, 4); }
u64 rd64(struct client *k, u32 at) { return rd(k, BAR0, at, 8); }
void wr64(struct client *k, u32 at, u64 v) { wr(k, BAR0, at, v, 8); }
u32 cfg32(struct client *k, u32 at) { return (u32)rd(k, CONFIG, at, 4); }
void cfg_write(struct client *k, u32 at, u32 v, u32 bytes) { wr(k, CONFIG, at, v, bytes); }
bool wait32(struct client *k, u32 at, u32 mask, u32 v, int ms) {
  struct timespec from, now;
  clock_gettime(CLOCK_MONOTONIC, &from);
  for (;;) {
    if ((rd32(k, at) & mask) == v) return true;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if ((now.tv_sec - from.tv_sec) * 1000 + (now.tv_nsec - from.tv_nsec) / 1000000 >= ms) return false;
  }
}
void client_enable(struct client *k) {
  // Command: memory, bus master; the MSI capability is at 0xac: an address and data (the machine's business), and its enable.
  cfg_write(k, 0x04, 0x0006, 2);
  cfg_write(k, 0xb0, 0xfee00000, 4);
  cfg_write(k, 0xb8, 0x0041, 2);
  cfg_write(k, 0xae, cfg32(k, 0xac) >> 16 | 1, 2);
}

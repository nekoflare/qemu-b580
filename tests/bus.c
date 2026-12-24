// The socket: what QEMU sends, what others might, and clients that behave
// badly or are gone. The card has to be there for the next one each time.
// "bus speed" says how long an access takes, from end to end, without QEMU.
#define _GNU_SOURCE
#include "client.h"
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum {
  VERSION = 1,
  DMA_MAP,
  DMA_UNMAP,
  GET_INFO,
  GET_REGION_INFO,
  GET_IRQ_INFO = 7,
  SET_IRQS,
  REGION_READ,
  REGION_WRITE,
  RESET = 13,
  WRITE_MULTI = 15,
  FEATURE = 16,
  NO_REPLY = 0x10
};

/** File descriptors the card has. */
static int files(struct client *k) {
  char path[40];
  snprintf(path, sizeof path, "/proc/%d/fd", (int)k->card);
  DIR *d = opendir(path);
  int n = 0;
  while (d != NULL && readdir(d) != NULL) n++;
  if (d != NULL) closedir(d);
  return n;
}
/** Another client of the same card. */
static struct client other(const struct client *k) {
  struct client o = {.socket = -1, .msi = -1};
  strcpy(o.path, k->path);
  client_dial(&o);
  return o;
}
/** Whether the card has hung up. */
static bool gone(struct client *k) {
  struct pollfd p = {k->socket, POLLIN, 0};
  u8 b[4096];
  for (;;) {
    if (poll(&p, 1, 5000) <= 0) return false;
    if (recv(k->socket, b, sizeof b, 0) <= 0) return true;
  }
}
/** Hangs up, and has the next one greet it and read a register. */
static void still_there(struct client *k, const char *after) {
  client_hang_up(k);
  check(client_dial(k), "nobody's at the socket after %s", after);
  client_greet(k);
  check(rd32(k, 0xd8c) == 0x05004000, "it isn't itself after %s", after);
}

static void greetings(struct client *k) {
  u8 to[600];
  // Without capabilities, as the protocol lets a client; and one that's too new.
  const u32 plain = 0, new = 1;
  check(client_ask(k, VERSION, &plain, 4, to, sizeof to) == 4,
        "a version without capabilities isn't answered with one");
  check(client_ask(k, VERSION, &new, 4, to, sizeof to) == -ENOTSUP, "it takes version 1.0");
  check(client_ask(k, VERSION, &plain, 2, to, sizeof to) == -EINVAL, "it takes half a version");
  // (QEMU's own features: ENOTTY is what it takes for "no".)
  const u32 feature[2] = {8, 1 << 16 | 9};
  check(client_ask(k, FEATURE, feature, 8, to, sizeof to) == -ENOTTY, "device features");
  check(client_ask(k, 77, NULL, 0, to, sizeof to) == -ENOTSUP, "a command there isn't");
  for (u32 i = 0; i < 12; i++) {
    u32 r[8] = {32, 0, i};
    check((client_ask(k, GET_REGION_INFO, r, 32, r, 32) == 32) == (i < 9), "region %u", i);
    u32 q[4] = {16, 0, i};
    const int n = client_ask(k, GET_IRQ_INFO, q, 16, q, 16);
    check((n == 16) == (i < 5) && (n != 16 || q[3] == (i == 1 || i == 3)), "interrupt %u", i);
  }
}

static void pieces(struct client *k) {
  // A message byte by byte is one all the same.
  struct {
    u16 id, command;
    u32 size, flags, error;
    u64 offset;
    u32 region, count;
  } m = {7, REGION_READ, 32, 0, 0, 0xd8c, 0, 4};
  for (u32 i = 0; i < sizeof m; i++) {
    send(k->socket, (u8 *)&m + i, 1, MSG_NOSIGNAL);
    if (i % 8 == 3) usleep(500);
  }
  u8 to[20];
  check(client_reply(k, to, 20, NULL) == 20, "a message in 32 pieces isn't answered");

  // Half of one, and nothing more: the card goes on, and tells a second client that it's taken.
  send(k->socket, &m, 21, MSG_NOSIGNAL);
  struct client o = other(k);
  check(gone(&o), "a second client is left waiting");
  client_hang_up(&o);
  send(k->socket, (u8 *)&m + 21, sizeof m - 21, MSG_NOSIGNAL);
  check(client_reply(k, to, 20, NULL) == 20, "the message's other half isn't answered");

  send(k->socket, &m, 21, MSG_NOSIGNAL);
  still_there(k, "half a message");
  send(k->socket, &m, 5, MSG_NOSIGNAL);
  still_there(k, "half a header");
  m.size = 0xfffffff0;
  send(k->socket, &m, 16, MSG_NOSIGNAL);
  check(gone(k), "a message of 4 GiB is waited for");
  still_there(k, "a message of 4 GiB");
  m.size = 3;
  send(k->socket, &m, 16, MSG_NOSIGNAL);
  check(gone(k), "a message of 3 bytes is taken");
  still_there(k, "a message of 3 bytes");

  // Somebody who asks and asks, and takes no answers.
  struct {
    u64 offset;
    u32 region, count;
  } a = {0, 2, 1 << 20};
  int asked = 0;
  struct pollfd p = {k->socket, POLLOUT, 0};
  while (asked < 100000 && poll(&p, 1, 50) > 0 && client_send(k, REGION_READ, 0, &a, 16, NULL, 0)) asked++;
  struct client late = other(k);
  check(gone(&late), "the card waits for a client that takes no answers");
  client_hang_up(&late);
  still_there(k, "one that takes no answers");

  // It's killed in the middle of everything, and the next is there at once.
  for (int i = 0; i < 20; i++) {
    client_send(k, REGION_READ, 0, &a, 16, NULL, 0);
    still_there(k, "a restart");
  }
}

/** Many messages at once, in pieces that have nothing to do with where they begin; and files with one that comes right after others. */
static void glued(struct client *k) {
  enum { MESSAGES = 300 };
  struct one {
    u16 id, command;
    u32 size, flags, error;
    u64 offset;
    u32 region, count;
    u64 data;
  } __attribute__((packed));
  static struct one all[MESSAGES];
  for (u32 round = 0; round < 20; round++) {
    for (u32 i = 0; i < MESSAGES; i++) all[i] = (struct one){(u16)i, REGION_WRITE, 40, NO_REPLY, 0, 0x800000 + i % 100 * 8, 0, 8, (u64)(round * MESSAGES + i) << 12};
    for (u32 at = 0, n; at < sizeof all; at += n) {
      n = 1 + (at * 7 + round * 1237) % (round < 10 ? 100 : 9000);
      if (n > sizeof all - at) n = sizeof all - at;
      if (send(k->socket, (u8 *)all + at, n, MSG_NOSIGNAL) != (ssize_t)n) return check(false, "%u bytes aren't taken", n);
    }
    bool ok = true;
    for (u32 i = 0; i < 100; i++) ok &= rd64(k, 0x800000 + i * 8) == (u64)(round * MESSAGES + 200 + i) << 12;
    check(ok, "300 writes in one go aren't all there, or not in their order");
  }
  // A file is of the message it came with, whatever was read with that.
  const int f = memfd_create("some", MFD_CLOEXEC);
  check(ftruncate(f, 1 << 20) == 0, "no memory");
  const struct {
    u32 argsz, flags;
    u64 offset, address, size;
  } m = {32, 3, 0, 48 * GIB, 1 << 20};
  for (u32 i = 0; i < 50; i++) {
    for (u32 j = 0; j < i % 5; j++) client_send(k, REGION_WRITE, NO_REPLY, (u8 *)all + 16, 24, NULL, 0);
    client_send(k, DMA_MAP, 0, &m, 32, &f, 1);
    client_send(k, REGION_WRITE, NO_REPLY, (u8 *)all + 16, 24, NULL, 0);
    check(client_reply(k, NULL, 0, NULL) == 0, "a piece of memory isn't taken, after others");
    check(client_unshare(k, 48 * GIB, 1 << 20) == 0, "a piece of memory can't be taken away");
  }
  // (With bit 2 of its flags, a file has to be there.)
  const struct {
    u32 argsz, flags;
    u64 offset, address, size;
  } large = {32, 7, 0, 48 * GIB, 1 << 20};
  client_send(k, REGION_WRITE, NO_REPLY, (u8 *)all + 16, 24, NULL, 0);
  client_send(k, DMA_MAP, 0, &large, 32, &f, 1);
  check(client_reply(k, NULL, 0, NULL) == 0, "a file is another message's");
  client_unshare(k, 48 * GIB, 1 << 20);
  close(f);
}

static int map(struct client *k, u64 offset, u64 address, u64 size, u32 flags, int fd) {
  const struct {
    u32 argsz, flags;
    u64 offset, address, size;
  } m = {32, flags, offset, address, size};
  return client_send(k, DMA_MAP, 0, &m, 32, &fd, fd >= 0) ? client_reply(k, NULL, 0, NULL) : -1000;
}
static void memory(struct client *k) {
  const int f = memfd_create("some", MFD_CLOEXEC);
  check(ftruncate(f, 1 << 20) == 0, "no memory");
  int ends[2];
  check(pipe(ends) == 0, "no pipe");
  const u64 at = 16 * GIB;
  check(map(k, 0, at, 1 << 20, 3, f) == 0, "a piece of memory isn't taken");
  check(map(k, 0, at + 0x1000, 0x1000, 3, f) == -EEXIST, "a piece over another is taken");
  check(map(k, 0, at - 0x1000, 0x2000, 3, f) == -EEXIST,
        "a piece that begins before another, and overlaps it, is taken");
  check(map(k, 0, at + (1 << 20), 0x1000, 1, f) == 0, "the piece after it isn't taken");
  check(map(k, 0, 32 * GIB, 0, 3, f) == -EINVAL, "an empty piece is taken");
  check(map(k, 0, 32 * GIB + 1, 0x1000, 3, f) == -EINVAL, "half a page's address is taken");
  check(map(k, 0, 32 * GIB, 0x1001, 3, f) == -EINVAL, "half a page's size is taken");
  check(map(k, 0x800, 32 * GIB, 0x1000, 3, f) == -EINVAL, "half a page's offset is taken");
  check(map(k, 0, 32 * GIB, 2 << 20, 3, f) == -EINVAL, "more than the file has is taken");
  check(map(k, ~0xfffull, 32 * GIB, 0x2000, 3, f) == -EINVAL, "an offset from the end of the world is taken");
  check(map(k, 0, ~0xfffull, 0x2000, 3, f) == -EINVAL, "a piece beyond all addresses is taken");
  check(map(k, 0, 32 * GIB, 0x1000, 3, ends[0]) == -EINVAL, "a pipe is taken for memory");
  check(map(k, 0, 32 * GIB, 0x1000, 7, -1) == -EINVAL, "memory in a file that isn't there is taken");
  check(map(k, 0, 32 * GIB, 0x1000, 3, -1) == 0, "memory that isn't shared isn't taken");
  check(client_unshare(k, at, 0x1000) == EINVAL, "half a piece can be taken away");
  check(client_unshare(k, at + 0x1000, 64 * GIB) == EINVAL, "all but the beginning of a piece can be taken away");
  check(client_unshare(k, at, 1 << 20) == 0, "a piece can't be taken away");
  check(client_unshare(k, at, 1 << 20) == 0, "nothing can't be taken away");
  check(client_unshare(k, at, 64 * GIB) == 0, "what's left can't be taken away");
  check(client_unshare(k, 1, ~0ull) == EINVAL, "more than there is can be taken away");
  for (int i = 0; i < 300; i++) map(k, 0, 64 * GIB + (u64)(i * 7 % 300) * 0x2000, 0x1000, 3, f);
  check(client_unshare(k, 64 * GIB, 300 * 0x2000) == 0, "300 pieces can't be taken away");
  close(f);
  close(ends[0]);
  close(ends[1]);
}

/** One the client asks for, as if the card had sent it. */
static void trigger(struct client *k) {
  const u32 irq[5] = {20, 0x21, 1, 0, 1};
  check(client_ask(k, SET_IRQS, irq, 20, NULL, 0) == 0, "an MSI can't be asked for");
}
static void interrupts(struct client *k) {
  trigger(k);
  check(!client_msi(k, 0), "there's an MSI, and nobody switched it on");
  client_enable(k);
  trigger(k);
  check(client_msi(k, 100), "there's no MSI");
  // Masked, it waits.
  cfg_write(k, 0xbc, 1, 4);
  trigger(k);
  trigger(k);
  check(!client_msi(k, 0) && (cfg32(k, 0xc0) & 1), "an MSI that's masked is sent, or isn't pending");
  cfg_write(k, 0xbc, 0, 4);
  check(client_msi(k, 100) && !client_msi(k, 0) && cfg32(k, 0xc0) == 0,
        "it isn't sent once when the mask is taken off");
  cfg_write(k, 4, 2, 2);
  trigger(k);
  check(!client_msi(k, 0) && client_said(k, "isn't a bus master"), "it's sent though the card isn't a bus master");
  // Others than the one there is, and none.
  const u32 second[5] = {20, 0x24, 1, 1, 1}, off[5] = {20, 0x21, 1, 0, 0}, intx[5] = {20, 0x24, 0, 0, 1},
            odd[5] = {20, 0xffffffff, 9, 5, 7};
  check(client_ask(k, SET_IRQS, second, 20, NULL, 0) == -EINVAL, "there's a second MSI");
  check(client_ask(k, SET_IRQS, intx, 20, NULL, 0) == -EINVAL, "there's an INTx");
  check(client_ask(k, SET_IRQS, odd, 20, NULL, 0) == -EINVAL, "there's interrupt 9");
  check(client_ask(k, SET_IRQS, off, 20, NULL, 0) == 0, "it can't be switched off");
  client_enable(k);
  trigger(k);
  check(!client_msi(k, 0), "it's sent though it's off");
}

static void resets(struct client *k) {
  client_enable(k);
  // Function level reset, by PCI Express's device control.
  cfg_write(k, 0x78, cfg32(k, 0x78) | 0x8000, 2);
  check((cfg32(k, 4) & 6) == 0 && (cfg32(k, 0x78) & 0x8000) == 0, "it isn't reset");
  rd32(k, 0xd8c);
  check(client_said(k, "within 100 ms"), "nobody says that a reset takes its time");
  client_reset(k);
  // Asleep, there's nothing at the BARs.
  cfg_write(k, 0xd4, 3, 2);
  check(rd32(k, 0xd8c) == ONES && client_said(k, "D3hot"), "it answers in D3hot");
  cfg_write(k, 0xd4, 0, 2);
  check(rd32(k, 0xd8c) == 0x05004000, "it doesn't wake up");
}

static void accesses(struct client *k) {
  // Bytes and halves of registers and of the GGTT's entries; and what isn't there at all.
  struct {
    u64 offset;
    u32 region, count;
    u8 data[8192];
  } a = {0xd8f, 0, 1, {0}};
  check(client_ask(k, REGION_READ, &a, 16, &a, 17) == 17 && a.data[0] == 0x05, "a register's last byte is %02x",
        a.data[0]);
  wr64(k, 0x800010, 0x1122334455667788ull);
  a.offset = 0x800013, a.count = 8;
  check(client_ask(k, REGION_READ, &a, 16, &a, 24) == 24 && a.data[0] == 0x55 && a.data[4] == 0x11,
        "eight bytes across two entries");
  a.offset = 16 * MIB - 4, a.count = 8;
  check(client_ask(k, REGION_READ, &a, 16, &a, 24) == -EINVAL, "BAR 0 goes on after its end");
  a.offset = ~0ull, a.count = 1;
  check(client_ask(k, REGION_READ, &a, 16, &a, 24) == -EINVAL, "BAR 0 is endless");
  a.offset = 0, a.count = 8192;
  check(client_ask(k, REGION_READ, &a, 16, &a, 24) == -EINVAL, "BAR 0 is read as a whole");
  check(client_ask(k, REGION_WRITE, &a, 24, &a, 24) == -EINVAL, "more is written than was sent");
  a.region = 7, a.offset = 4090, a.count = 6;
  check(client_ask(k, REGION_READ, &a, 16, &a, 24) == 22, "configuration space's end");
  a.region = 99;
  check(client_ask(k, REGION_READ, &a, 16, &a, 24) == -EINVAL, "there's a region 99");
  // Several writes in one message, which isn't answered, as QEMU sends them.
  struct {
    u64 count;
    struct {
      u64 offset;
      u32 region, count;
      u64 data;
    } one[3];
  } several = {3, {{0x800020, 0, 8, 0x1001}, {0x800028, 0, 8, 0x2001}, {4, 7, 2, 6}}};
  client_send(k, WRITE_MULTI, NO_REPLY, &several, sizeof several, NULL, 0);
  check(rd64(k, 0x800028) == 0x2001 && (cfg32(k, 4) & 6) == 6, "several writes in one message");
  several.count = 1ull << 61;
  check(client_ask(k, WRITE_MULTI, &several, sizeof several, NULL, 0) == -EINVAL, "2^61 writes in one message");
}

/** BAR 2 has 16 GiB, and the card 12: what's memory can be mapped, and what's above is told. */
static void video_memory(struct client *k, u64 bar2, u64 memory) {
  struct {
    u32 argsz, flags, index, cap;
    u64 size, offset;
    u16 id, version;
    u32 next, areas, reserved;
    u64 from, length;
  } r = {.argsz = 32, .index = 2};
  const bool part = memory < bar2;
  check(client_ask(k, GET_REGION_INFO, &r, 32, &r, sizeof r) == 32 && r.argsz == (part ? 64 : 32) && r.size == bar2,
        "BAR 2 is %llx", (unsigned long long)r.size);
  r.argsz = 64;
  check(client_ask(k, GET_REGION_INFO, &r, 32, &r, sizeof r) == (part ? 64 : 32), "BAR 2 as a whole");
  if (part)
    check((r.flags & 8) && r.cap == 32 && r.id == 1 && r.areas == 1 && r.from == 0 && r.length == memory,
          "BAR 2's part");
  struct {
    u64 offset;
    u32 region, count;
    u32 data;
  } a = {memory, 2, 4, 0};
  if (part)
    check(client_ask(k, REGION_READ, &a, 16, &a, sizeof a) == 20 && a.data == ONES && client_said(k, "the card has"),
          "past video memory");
  check(cfg32(k, 0x424) == 0x7f000 && (256 * MIB << ((cfg32(k, 0x428) >> 8 & 63) - 8)) == bar2,
        "its size in configuration space");
  cfg_write(k, 0x18, ONES, 4);
  cfg_write(k, 0x1c, ONES, 4);
  check(~(((u64)cfg32(k, 0x1c) << 32 | cfg32(k, 0x18)) & ~15ull) + 1 == bar2, "its size by its address");
}

/** Messages by chance, whole ones: each is answered, or it's hung up. */
static void noise(struct client *k) {
  static u8 to[1 << 20];
  u64 seed = 88172645463325252ull;
  u32 words[64];
  for (int i = 0; i < 4000; i++) {
    for (u32 j = 0; j < COUNT(words); j++) {
      seed ^= seed << 13;
      seed ^= seed >> 7;
      seed ^= seed << 17;
      const u32 v = (u32)(seed >> 16);
      // Mostly small numbers and addresses there are.
      words[j] = v % 7 == 0   ? v
                 : v % 7 == 1 ? ONES
                 : v % 7 == 2 ? 0
                 : v % 7 == 3 ? v % 16
                 : v % 7 == 4 ? (v & 0xfff)
                              : (v & 0xfff000);
    }
    const u16 command = (u16)(seed % 19);
    const int fds[3] = {2, k->socket, k->msi};
    if (!client_send(k, command, seed % 50 == 0 ? (u32)seed & ~(u32)NO_REPLY : 0, words,
                     (u32)(seed >> 40) % sizeof words, fds, seed % 5 == 0 ? 3 : 0) ||
        client_reply(k, to, sizeof to, NULL) == -10000)
      still_there(k, "a message by chance");
  }
  still_there(k, "messages by chance");
}

// -------------------------------------------------------------------- speed

static u64 ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000000000 + (u64)t.tv_nsec;
}
static int by_size(const void *a, const void *b) { return *(const u64 *)a < *(const u64 *)b ? -1 : *(const u64 *)a > *(const u64 *)b; }
/** User's and system's time of the card's process, in ms. */
static double card_ms(struct client *k) {
  char path[40], line[1000];
  snprintf(path, sizeof path, "/proc/%d/stat", (int)k->card);
  FILE *f = fopen(path, "r");
  unsigned long user = 0, kernel = 0;
  if (f != NULL && fgets(line, sizeof line, f) != NULL) sscanf(strrchr(line, ')') + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &user, &kernel);
  if (f != NULL) fclose(f);
  return (double)(user + kernel) * 1000 / (double)sysconf(_SC_CLK_TCK);
}
/** `n` of something, each after a pause of so many us: the middle one, and the one that a hundredth takes longer than. */
static void time_it(struct client *k, const char *name, void (*f)(struct client *), u32 n, u32 pause) {
  static u64 took[100000];
  const double c0 = card_ms(k);
  const u64 w0 = ns();
  for (u32 i = 0; i < n; i++) {
    if (pause > 0) usleep(pause);
    const u64 t0 = ns();
    f(k);
    took[i] = ns() - t0;
  }
  const double all = (double)(ns() - w0) / 1e6;
  qsort(took, n, sizeof *took, by_size);
  printf("%-46s %7.1f us, 99 of 100 within %7.1f us; the card computes %3.0f %% of the time\n", name, (double)took[n / 2] / 1e3, (double)took[n / 100 * 99] / 1e3,
         (card_ms(k) - c0) * 100 / all);
}
static void one_read(struct client *k) { rd32(k, 0xd8c); }
static void ten_writes(struct client *k) {
  // As QEMU sends them: nobody waits, but for the read after them.
  struct {
    u64 offset;
    u32 region, count, data;
  } __attribute__((packed)) w = {0x8718, 0, 4, 1};
  for (int i = 0; i < 10; i++) client_send(k, REGION_WRITE, NO_REPLY, &w, sizeof w, NULL, 0);
  rd32(k, 0xd8c);
}
static void one_msi(struct client *k) {
  const u32 irq[5] = {20, 0x21, 1, 0, 1};
  client_send(k, SET_IRQS, NO_REPLY, irq, 20, NULL, 0);
  client_msi(k, 100);
}
static void nothing(struct client *k) { usleep(1000000); }
static void speed(struct client *k) {
  client_enable(k);
  time_it(k, "a register is read", one_read, 50000, 0);
  time_it(k, "a register is read, 20 us after the last", one_read, 5000, 20);
  time_it(k, "a register is read, 1 ms after the last", one_read, 1000, 1000);
  time_it(k, "ten writes and a read", ten_writes, 5000, 0);
  time_it(k, "an MSI", one_msi, 5000, 0);
  time_it(k, "nothing, for a second", nothing, 3, 0);
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "speed") == 0) {
    struct client *k = client_start(argc > 2 ? (const char *[]){argv[2], NULL} : NULL);
    speed(k);
    return client_end(k);
  }
  struct client *k = client_start(NULL);
  const int before = files(k);
  greetings(k);
  pieces(k);
  glued(k);
  memory(k);
  interrupts(k);
  resets(k);
  accesses(k);
  video_memory(k, 16 * GIB, 12 * GIB);
  noise(k);
  still_there(k, "all that");
  // Sixteen files with a message that wants none.
  int many[16];
  for (int i = 0; i < 16; i++) many[i] = 2;
  client_send(k, GET_INFO, 0, "0123456789abcdef", 16, many, 16);
  client_reply(k, NULL, 0, NULL);
  check(files(k) == before, "the card has %d files open, and had %d", files(k), before);

  // Another card beside it, smaller, which knows nothing of the first.
  struct client *small = client_start((const char *[]){"--bar2", "256M", "--vram", "2G", NULL});
  video_memory(small, 256 * MIB, 2 * GIB);
  small->vram[0] = 1;
  k->vram[0] = 2;
  check(small->vram[0] == 1 && small->bar2 == 256 * MIB, "two cards share their memory");
  check((rd32(small, 0x1083a0) >> 8 & 0x7f) == 2, "its memory is %x", rd32(small, 0x1083a0));
  wr64(small, 0x800000, 0x3001);
  wr64(k, 0x800000, 0x5001);
  check(rd64(small, 0x800000) == 0x3001, "two cards share a GGTT");
  client_hang_up(small);
  kill(small->card, SIGTERM);
  while (client_card_ended(small) < 0) usleep(1000);
  check(rd64(k, 0x800000) == 0x5001, "a card ends with another");
  client_end(small);
  return client_end(k);
}

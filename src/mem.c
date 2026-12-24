// Memory, as the card's parts see it: its own (12 GiB, of which only what's
// used takes any of the host's), the guest's, and the two kinds of tables
// that lead there, the GGTT and the address spaces of contexts.
#define _GNU_SOURCE
#include "gt.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

u64 VRAM = 12 * GIB;
enum { ENTRIES = 1 << 20 };
struct piece {
  u64 iova, size;
  u8 *at;
  bool writable;
  /** What's mapped, which is more than the piece where a file has huge pages. */
  void *mapping;
  size_t length;
};
struct memory {
  int fd;
  u8 *vram;
  u64 *ggtt;
  /** In the order of their addresses; none overlaps another. */
  struct piece *pieces;
  int n;
  volatile sig_atomic_t gone;
  /** The largest piece's file, until it was looked into; -1. */
  int file;
  u64 file_size;
};

void mem_new(struct card *c) {
  struct memory *m = c->mem = calloc(1, sizeof *m);
  m->file = -1;
  // (As long as BAR 2: what's above the 12 GiB is there for nobody, but QEMU maps all of it.)
  // (Sealed, as QEMU has it, too: nobody can make it shorter under us.)
  m->fd = memfd_create("b580-video-memory", MFD_CLOEXEC | MFD_ALLOW_SEALING);
  if (m->fd < 0 || ftruncate(m->fd, (off_t)(16 * GIB)) != 0) bug("no video memory: %s", strerror(errno));
  fcntl(m->fd, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
  m->vram = mmap(NULL, 16 * GIB, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, m->fd, 0);
  if (m->vram == MAP_FAILED) bug("video memory isn't mapped: %s", strerror(errno));
  m->ggtt = mmap(NULL, ENTRIES * sizeof(u64), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
}
int mem_fd(struct card *c) { return c->mem->fd; }

u8 *vram(struct card *c, u64 at, u64 n, who_t who) {
  if (at < VRAM && n <= VRAM - at) return c->mem->vram + at;
  say(c, WRONG, "%s reaches for video memory at %llx, past its end", who, (unsigned long long)at);
  return NULL;
}

// ------------------------------------------------------- the guest's memory

// (Whose the memory is, for the signal: there's one card in a process.)
static struct memory *guests;
/** What the other side shared may become shorter at any time, and using it is a SIGBUS then: it goes on with zeroes, and is told. */
static void on_bus(int s, siginfo_t *info, void *context) {
  const u8 *at = info->si_addr;
  for (int i = 0; guests != NULL && i < guests->n; i++) {
    const struct piece *p = &guests->pieces[i];
    if (p->mapping == NULL || at < (u8 *)p->mapping || at >= (u8 *)p->mapping + p->length) continue;
    // (All of it: a huge page can't be replaced by a small one.)
    if (mmap(p->mapping, p->length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
      break;
    guests->gone = 1;
    return;
  }
  signal(SIGBUS, SIG_DFL);
  raise(SIGBUS);
}
bool guest_gone(struct card *c) { return c->mem->gone; }

/** The first piece that ends after this address. */
static int piece_after(const struct memory *m, u64 at) {
  int low = 0, high = m->n;
  while (low < high) {
    const int middle = (low + high) / 2;
    if (m->pieces[middle].iova + (m->pieces[middle].size - 1) < at)
      low = middle + 1;
    else
      high = middle;
  }
  return low;
}
static int map_piece(struct piece *p, u64 offset, int fd) {
  struct stat s;
  if (fstat(fd, &s) != 0) return errno;
  // (Not a device's, whose memory could do anything.)
  if (!S_ISREG(s.st_mode)) return EINVAL;
  if (offset % PAGE != 0 || s.st_size < 0 || offset > (u64)s.st_size || p->size > (u64)s.st_size - offset) return EINVAL;
  // Huge pages are mapped whole.
  const u64 grain = s.st_blksize > (blksize_t)PAGE ? (u64)s.st_blksize : PAGE;
  const u64 skip = offset % grain;
  p->length = (size_t)((skip + p->size + grain - 1) / grain * grain);
  void *at = mmap(NULL, p->length, PROT_READ | (p->writable ? PROT_WRITE : 0), MAP_SHARED | MAP_NORESERVE, fd, (off_t)(offset - skip));
  if (at == MAP_FAILED) return errno;
  p->mapping = at;
  p->at = (u8 *)at + skip;
  return 0;
}
int guest_map(struct card *c, u64 iova, u64 size, u64 offset, int fd, bool writable) {
  struct memory *m = c->mem;
  struct piece p = {.iova = iova, .size = size, .writable = writable};
  const int i = piece_after(m, iova);
  int e = 0;
  if (size == 0 || iova % PAGE != 0 || size % PAGE != 0 || iova + (size - 1) < iova)
    e = EINVAL;
  else if (i < m->n && m->pieces[i].iova <= iova + (size - 1))
    e = EEXIST;
  else if (fd >= 0)
    e = map_piece(&p, offset, fd);
  if (e == 0 && fd >= 0 && size > m->file_size) {
    if (m->file >= 0) close(m->file);
    m->file = fd;
    m->file_size = size;
  } else if (fd >= 0)
    close(fd);
  if (e != 0) return e;
  if (guests == NULL) {
    const struct sigaction act = {.sa_sigaction = on_bus, .sa_flags = SA_SIGINFO};
    sigaction(SIGBUS, &act, NULL);
    guests = m;
  }
  m->pieces = realloc(m->pieces, (size_t)(m->n + 1) * sizeof *m->pieces);
  memmove(m->pieces + i + 1, m->pieces + i, (size_t)(m->n - i) * sizeof *m->pieces);
  m->pieces[i] = p;
  m->n++;
  return 0;
}
int guest_unmap(struct card *c, u64 iova, u64 size, bool all) {
  struct memory *m = c->mem;
  if (all) {
    iova = 0;
    size = ~0ull;
    m->gone = 0;
    if (m->file >= 0) close(m->file);
    m->file = -1;
    m->file_size = 0;
  } else if (size == 0 || iova + (size - 1) < iova)
    return EINVAL;
  // Whole pieces, as many as are there; none is no mistake (an IOMMU's flushes are for more than there is). Half of one can't be.
  const u64 last = all ? ~0ull : iova + (size - 1);
  const int from = piece_after(m, iova);
  int to = from;
  for (; to < m->n && m->pieces[to].iova <= last; to++)
    if (m->pieces[to].iova < iova || m->pieces[to].iova + (m->pieces[to].size - 1) > last) return EINVAL;
  for (int i = from; i < to; i++)
    if (m->pieces[i].mapping != NULL) munmap(m->pieces[i].mapping, m->pieces[i].length);
  memmove(m->pieces + from, m->pieces + to, (size_t)(m->n - to) * sizeof *m->pieces);
  m->n -= to - from;
  return 0;
}
/** Without share=on what the guest writes is QEMU's alone, and the file it gave stays empty. */
static void look_into(struct card *c) {
  struct memory *m = c->mem;
  struct stat s;
  if (fstat(m->file, &s) == 0 && s.st_blocks == 0)
    say(c, UNKNOWN, "the file QEMU shares the guest's memory by is empty, as if nothing had been written to memory yet: is share=on missing from its -object memory-backend-...?");
  close(m->file);
  m->file = -1;
}
u8 *guest(struct card *c, u64 at, u64 n, bool write, who_t who) {
  if (!bus_master(c)) {
    say(c, WRONG, "%s reaches for the machine's memory at %llx, and the card isn't a bus master (PCI's command register, bit 2)",
        who, (unsigned long long)at);
    return NULL;
  }
  const struct memory *m = c->mem;
  if (m->file >= 0) look_into(c);
  const int i = piece_after(m, at);
  if (i < m->n && at >= m->pieces[i].iova && n <= m->pieces[i].size - (at - m->pieces[i].iova)) {
    const struct piece *p = &m->pieces[i];
    if (p->at == NULL) {
      say(c, UNKNOWN,
          "QEMU doesn't share the guest's memory, so the card can't reach it: start QEMU with "
          "-object memory-backend-memfd,id=ram,size=SIZE,share=on -machine memory-backend=ram");
      return NULL;
    }
    if (!write || p->writable) return p->at + (at - p->iova);
    say(c, WRONG, "%s writes the machine's memory at %llx, which can only be read there", who, (unsigned long long)at);
    return NULL;
  }
  say(c, WRONG, "%s %s the machine's memory at %llx, where there's none for it", who, write ? "writes" : "reads",
      (unsigned long long)at);
  return NULL;
}

// ----------------------------------------------------------------- the GGTT

u64 ggtt_entry_read(struct card *c, u32 page) { return c->mem->ggtt[page % ENTRIES]; }
void ggtt_entry_write(struct card *c, u32 page, u64 entry) { c->mem->ggtt[page % ENTRIES] = entry; }

u8 *ggtt_page(struct card *c, u32 at, bool write, who_t who) {
  const u64 e = c->mem->ggtt[at / PAGE];
  const u64 to = e & 0xffffffffff000ull;
  if (!(e & 1)) {
    say(c, WRONG, "%s %s the GGTT at %08x: nothing's there", who, write ? "writes" : "reads", at & ~(PAGE - 1));
    return NULL;
  }
  return e & 2 ? vram(c, to, PAGE, who) : guest(c, to, PAGE, write, who);
}
static bool ggtt_copy(struct card *c, u32 at, u8 *bytes, u64 n, bool write, who_t who) {
  while (n > 0) {
    const u32 skip = at % PAGE;
    const u64 part = n < PAGE - skip ? n : PAGE - skip;
    u8 *p = ggtt_page(c, at, write, who);
    if (p == NULL) return false;
    if (write)
      memcpy(p + skip, bytes, part);
    else
      memcpy(bytes, p + skip, part);
    at += (u32)part;
    bytes += part;
    n -= part;
  }
  return true;
}
bool ggtt_read(struct card *c, u32 at, void *to, u64 n, who_t who) { return ggtt_copy(c, at, to, n, false, who); }
bool ggtt_write(struct card *c, u32 at, const void *from, u64 n, who_t who) {
  return ggtt_copy(c, at, (u8 *)from, n, true, who);
}

// ----------------------------------------------------------- address spaces

u8 *space_at(struct card *c, const struct space *s, u64 va, u64 *left, u32 *pat, bool write, who_t who) {
  // (A null page's: what's read there is 0, and what's written is lost.)
  static u8 nothing[PAGE];
  u64 table = s->root & 0xffffffffff000ull;
  bool system = false;
  for (int level = 4; level >= 0; level--) {
    const u64 size = (u64)PAGE << (9 * level);
    const u64 at = table + (va >> (12 + 9 * level)) % 512 * 8;
    const u8 *from = system ? guest(c, at, 8, false, who) : vram(c, at, 8, who);
    if (from == NULL) return NULL;
    u64 e;
    memcpy(&e, from, 8);
    if (!(e & 1)) return NULL;
    const bool leaf = level == 0 || (e & 0x80) != 0;
    if (!leaf) {
      table = e & 0xffffffffff000ull;
      // (A table's entry says by its PAT where it is only on cards without video memory: here it's always in that.)
      continue;
    }
    if (level > 2) {
      say(c, WRONG, "%s: the level %d entry of %llx (%016llx) is a page, and none is that big", who, level,
          (unsigned long long)va, (unsigned long long)e);
      return NULL;
    }
    if (pat != NULL)
      *pat = FIELD(e, 4, 3) + (level == 0 ? FIELD(e, 7, 7) : FIELD(e, 12, 12)) * 4 + FIELD(e, 62, 62) * 8 +
             FIELD(e, 61, 61) * 16;
    const u64 skip = va % size;
    *left = size - skip;
    if (e & 0x200) {
      memset(nothing, 0, sizeof nothing);
      *left = PAGE - va % PAGE;
      return nothing + va % PAGE;
    }
    if (write && !(e & 2)) return NULL;
    const u64 to = (e & (level == 0 ? 0xffffffffff000ull : 0xfffffffffe000ull)) + skip;
    if (e & 0x800) return vram(c, to, *left, who);
    // (The guest's memory may be in several pieces.)
    *left = PAGE - va % PAGE;
    return guest(c, to, *left, write, who);
  }
  return NULL;
}
static bool space_copy(struct card *c, const struct space *s, u64 va, u8 *bytes, u64 n, bool write, who_t who, u64 *fault) {
  while (n > 0) {
    u64 left;
    u8 *p = space_at(c, s, va, &left, NULL, write, who);
    if (p == NULL) {
      if (fault != NULL) *fault = va;
      return false;
    }
    const u64 part = n < left ? n : left;
    if (write)
      memcpy(p, bytes, part);
    else
      memcpy(bytes, p, part);
    va += part;
    bytes += part;
    n -= part;
  }
  return true;
}
bool space_read(struct card *c, const struct space *s, u64 va, void *to, u64 n, who_t who, u64 *fault) {
  return space_copy(c, s, va, to, n, false, who, fault);
}
bool space_write(struct card *c, const struct space *s, u64 va, const void *from, u64 n, who_t who, u64 *fault) {
  return space_copy(c, s, va, (u8 *)from, n, true, who, fault);
}

void ggtt_drained(struct card *c, bool by_gmd_id) {}
void tlb_forget_ggtt(struct card *c) {}
void tlb_forget(struct card *c, u32 asid, u64 va, u64 size) {}

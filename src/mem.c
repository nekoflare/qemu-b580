// Memory, as the card's parts see it: its own (12 GiB, of which only what's
// used takes any of the host's) and the guest's. The tables that lead there
// are gt_tables.c's.
#define _GNU_SOURCE
#include "gt.h"
#include "host.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __x86_64__
#include <smmintrin.h>
#endif

u64 VRAM = 12 * GIB;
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
  u8 *vram, *table;
  /** In the order of their addresses; none overlaps another. */
  struct piece *pieces;
  int n;
  volatile sig_atomic_t gone;
  /** Counted up when something of the guest's isn't mapped any more. */
  u32 age;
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
  m->table = m->vram + VRAM_GSM;
  if (c->o.native != NULL) {
    if (!host_open(c, VRAM)) exit(1);
    m->vram = host_vram(c);
  }
  tables_new(c);
}
#ifdef __x86_64__
__attribute__((target("sse4.1"))) static void lines_out(u8 *to, const u8 *from, u64 n) {
  for (u64 i = 0; i < n; i += 64) {
    __m128i *const f = (__m128i *)(uintptr_t)(from + i), *const t = (__m128i *)(void *)(to + i);
    const __m128i one = _mm_stream_load_si128(f), two = _mm_stream_load_si128(f + 1), three = _mm_stream_load_si128(f + 2), four = _mm_stream_load_si128(f + 3);
    _mm_storeu_si128(t, one), _mm_storeu_si128(t + 1, two), _mm_storeu_si128(t + 2, three), _mm_storeu_si128(t + 3, four);
  }
}
#endif
void mem_out(struct card *c, void *to, const u8 *from, u64 n) {
#ifdef __x86_64__
  const struct memory *m = c->mem;
  if (c->host != NULL && from >= m->vram && from < m->vram + VRAM && __builtin_cpu_supports("sse4.1")) {
    // (Whole lines are read at once; of one that's needed in part, all of it.)
    const u8 *const begin = (const u8 *)((uintptr_t)from & ~63ull), *const end = (const u8 *)(((uintptr_t)from + n + 63) & ~63ull);
    if (begin == from && end == from + n) return lines_out(to, from, n);
    for (const u8 *at = begin; at < end; at += 64) {
      u8 line[64];
      const u8 *const a = at < from ? from : at, *const b = at + 64 > from + n ? from + n : at + 64;
      lines_out(line, at, 64);
      memcpy((u8 *)to + (a - from), line + (a - at), (size_t)(b - a));
    }
    return;
  }
#endif
  memcpy(to, from, n);
}
u8 *mem_table(struct card *c) { return c->mem->table; }
int mem_fd(struct card *c) { return c->mem->fd; }

void vram_wipe(struct card *c) {
  if (c->host != NULL) memset(c->mem->vram, 0, VRAM_GSM);
  if (fallocate(c->mem->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, (off_t)(16 * GIB)) != 0 && c->host == NULL) memset(c->mem->vram, 0, VRAM);
  l2_flushed(c, true);
  vram_compressed(c, 0, VRAM, false);
}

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
u32 guest_age(struct card *c) { return c->mem->age; }
u8 *mem_mapping(struct card *c, const u8 *at, u64 *bytes) {
  const struct memory *m = c->mem;
  if (at >= m->vram && at < m->vram + VRAM) {
    *bytes = VRAM;
    return m->vram;
  }
  for (int i = 0; i < m->n; i++) {
    const struct piece *p = &m->pieces[i];
    if (p->mapping == NULL || !p->writable || at < (u8 *)p->mapping || at >= (u8 *)p->mapping + p->length) continue;
    *bytes = p->length;
    return p->mapping;
  }
  return NULL;
}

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
  if (from < to && c->recording) record_unmapped(c);
  if (from < to) host_guest_goes(c);
  if (to > from) m->age++;
  for (int i = from; i < to; i++)
    if (m->pieces[i].mapping != NULL) munmap(m->pieces[i].mapping, m->pieces[i].length);
  memmove(m->pieces + from, m->pieces + to, (size_t)(m->n - to) * sizeof *m->pieces);
  m->n -= to - from;
  return 0;
}
/** Without share=on what the guest writes is QEMU's alone, and the file it gave stays empty. */
static void look_into(struct card *c) {
  // (Several threads that draw may come at once: it's one's.)
  const int file = __atomic_exchange_n(&c->mem->file, -1, __ATOMIC_RELAXED);
  struct stat s;
  if (file < 0) return;
  if (fstat(file, &s) == 0 && s.st_blocks == 0)
    say(c, UNKNOWN, "the file QEMU shares the guest's memory by is empty, as if nothing had been written to memory yet: is share=on missing from its -object memory-backend-...?");
  close(file);
}
u8 *guest(struct card *c, u64 at, u64 n, bool write, who_t who) {
  if (!bus_master(c)) {
    say(c, WRONG, "%s reaches for the machine's memory at %llx, and the card isn't a bus master (PCI's command register, bit 2)",
        who, (unsigned long long)at);
    return NULL;
  }
  const struct memory *m = c->mem;
  if (__atomic_load_n(&m->file, __ATOMIC_RELAXED) >= 0) look_into(c);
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
u8 *guest_look(struct card *c, u64 at, u64 n, bool *writable) {
  const struct memory *m = c->mem;
  if (m->gone || !bus_master(c)) return NULL;
  const int i = piece_after(m, at);
  if (i >= m->n || at < m->pieces[i].iova || n > m->pieces[i].size - (at - m->pieces[i].iova) || m->pieces[i].at == NULL) return NULL;
  *writable = m->pieces[i].writable;
  return m->pieces[i].at + (at - m->pieces[i].iova);
}

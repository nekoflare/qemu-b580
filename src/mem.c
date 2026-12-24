// Memory, as the card's parts see it: its own (12 GiB, of which only what's
// used takes any of the host's), the guest's, and the two kinds of tables
// that lead there, the GGTT and the address spaces of contexts.
#define _GNU_SOURCE
#include "gt.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

u64 VRAM = 12 * GIB;
enum { ENTRIES = 1 << 20 };
struct piece {
  u64 iova, size;
  u8 *at;
  bool writable;
};
struct memory {
  int fd;
  u8 *vram;
  u64 *ggtt;
  struct piece *pieces;
  int n;
};

void mem_new(struct card *c) {
  struct memory *m = c->mem = calloc(1, sizeof *m);
  // (As long as BAR 2: what's above the 12 GiB is there for nobody, but QEMU maps all of it.)
  m->fd = memfd_create("b580-video-memory", MFD_CLOEXEC);
  if (m->fd < 0 || ftruncate(m->fd, (off_t)(16 * GIB)) != 0) bug("no video memory: %s", strerror(errno));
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

int guest_map(struct card *c, u64 iova, u64 size, u64 offset, int fd, bool writable) {
  struct memory *m = c->mem;
  void *at = NULL;
  if (fd >= 0) {
    at = mmap(NULL, size, PROT_READ | (writable ? PROT_WRITE : 0), MAP_SHARED | MAP_NORESERVE, fd, (off_t)offset);
    close(fd);
    if (at == MAP_FAILED) return errno;
  }
  m->pieces = realloc(m->pieces, (size_t)(m->n + 1) * sizeof *m->pieces);
  m->pieces[m->n++] = (struct piece){iova, size, at, writable};
  return 0;
}
int guest_unmap(struct card *c, u64 iova, u64 size, bool all) {
  struct memory *m = c->mem;
  int found = 0;
  for (int i = 0; i < m->n;) {
    struct piece *p = &m->pieces[i];
    if (all || (p->iova >= iova && p->iova + p->size <= iova + size)) {
      if (p->at != NULL) munmap(p->at, p->size);
      *p = m->pieces[--m->n];
      found++;
    } else
      i++;
  }
  return found > 0 || all ? 0 : EINVAL;
}
u8 *guest(struct card *c, u64 at, u64 n, bool write, who_t who) {
  if (!bus_master(c)) {
    say(c, WRONG, "%s reaches for the machine's memory at %llx, and the card isn't a bus master (PCI's command register, bit 2)",
        who, (unsigned long long)at);
    return NULL;
  }
  struct memory *m = c->mem;
  for (int i = 0; i < m->n; i++) {
    struct piece *p = &m->pieces[i];
    if (at < p->iova || at - p->iova >= p->size || n > p->size - (at - p->iova)) continue;
    if (p->at == NULL) {
      static bool told;
      if (!told)
        say(c, UNKNOWN,
            "QEMU doesn't share the guest's memory, so the card can't reach it: start QEMU with "
            "-object memory-backend-memfd,id=ram,size=SIZE,share=on -machine memory-backend=ram");
      told = true;
      return NULL;
    }
    if (write && !p->writable) break;
    return p->at + (at - p->iova);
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

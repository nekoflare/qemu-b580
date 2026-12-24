// Mesa's drivers on the card without a machine around it, and without Linux:
// a library that's loaded before a program (LD_PRELOAD), in which
// /dev/dri/renderD128 is a render node of the xe driver's, and that is the
// card's render engine, compute engine and copy engine, in this process. A
// batch is carried out while its ioctl runs, so nothing's ever waited for.
//
//   tests/mesa.sh PROGRAM...       makes it, and runs a program with it, where the computer's own /dev/dri isn't
//
// Buffers are pieces of the card's video memory, whose file the "device" is:
// so mmap() needs nobody's help. XE_SAYS=1 has each ioctl told.
#define _GNU_SOURCE
#include "../../src/engines.h"
#include "../../src/gt.h"
#include <drm/drm.h>
#include <drm/xe_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))
static struct card card;
static struct card *const c = &card;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t signalled = PTHREAD_COND_INITIALIZER;
static int memory = -1;
static ino_t memory_ino;
static bool tells;

// ------------------------------------------------------------- its memory

/** The card's part of it (--wrap): the file it makes for its video memory. */
int __real_memfd_create(const char *name, unsigned flags);
int __wrap_memfd_create(const char *name, unsigned flags) {
  const int fd = __real_memfd_create(name, flags);
  if (memory < 0) memory = fd;
  return fd;
}
/** What engines have to say to GuC, which doesn't run here. */
static bool faulted;
void __wrap_guc_fault(struct card *k, enum engine e, u64 va, bool write, const char *why) {
  faulted = true;
  fprintf(stderr, "xe: %s faults: %s (%llx)\n", ENGINE[e].name, why, (unsigned long long)va);
}
void __wrap_guc_page_fault(struct card *k, enum engine e, u32 asid, u64 va, bool write) { __wrap_guc_fault(k, e, va, write, "a page that isn't there"); }
void __wrap_guc_idle(struct card *k, enum engine e) {}
void __wrap_guc_off(struct card *k, enum engine e) {}

static u32 taken = 0x100000;
static u32 take(u32 bytes) {
  const u32 at = taken;
  taken += (bytes + PAGE - 1) & ~(PAGE - 1);
  if (taken > 512 * MIB) bug("more tables than there's room for");
  for (u32 p = at; p < taken; p += PAGE) ggtt_set(c, p / PAGE, p | 3);
  memset(vram(c, at, taken - at, "xe"), 0, taken - at);
  return at;
}
static u32 *at32(u32 at) { return (u32 *)(void *)vram(c, at, 4, "xe"); }

/** Buffers: from 512 MiB on, 64 KiB at least each. `file`: what it was given away as (a DMA buffer), by its inode. */
enum { MOST = 1 << 16, GRAIN = 64 * KIB };
static struct {
  u64 at, size;
  ino_t file;
} buffers[MOST];
static u64 next_buffer = 512 * MIB;
static struct {
  u64 at, size;
} spare[MOST];
static u32 spares;
/** (All 0, as Linux gives them.) */
static u32 buffer_new(u64 size) {
  size = (size + GRAIN - 1) & ~(u64)(GRAIN - 1);
  u32 handle = 1;
  while (handle < MOST && buffers[handle].size != 0) handle++;
  if (handle == MOST) return 0;
  u64 at = 0;
  for (u32 i = 0; i < spares; i++)
    if (spare[i].size >= size) {
      at = spare[i].at;
      spare[i].at += size;
      spare[i].size -= size;
      if (spare[i].size == 0) spare[i] = spare[--spares];
      break;
    }
  if (at == 0) {
    if (next_buffer + size > VRAM_CCS) return 0;
    at = next_buffer;
    next_buffer += size;
    syscall(SYS_fallocate, memory, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, at, size);
  }
  buffers[handle].at = at;
  buffers[handle].size = size;
  buffers[handle].file = 0;
  return handle;
}
static void buffer_end(u32 handle) {
  if (handle >= MOST || buffers[handle].size == 0) return;
  // (It's all 0 for the next one.)
  syscall(SYS_fallocate, memory, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, buffers[handle].at, buffers[handle].size);
  if (spares < MOST) spare[spares].at = buffers[handle].at, spare[spares++].size = buffers[handle].size;
  buffers[handle].size = 0;
}

// ------------------------------------------------------------- address spaces, queues

enum { SPACES = 64, QUEUES = 256 };
static u32 spaces[SPACES];
/** An entry of a page's: in video memory, by its PAT index (xe_pt.c, pte_encode_pat()). 0: none. */
static void map(u32 top, u64 va, u64 entry) {
  u32 table = top;
  for (int level = 4; level > 0; level--) {
    u64 *e = (u64 *)(void *)vram(c, table + (u32)(va >> (12 + 9 * level)) % 512 * 8, 8, "xe");
    if (*e == 0) {
      if (entry == 0) return;
      *e = take(PAGE) | 3;
    }
    table = (u32)*e & ~(PAGE - 1);
  }
  *(u64 *)(void *)vram(c, table + (u32)(va >> 12) % 512 * 8, 8, "xe") = entry;
}
static u64 pat_bits(u32 pat) {
  return (pat & 1 ? BIT(3) : 0) | (pat & 2 ? BIT(4) : 0) | (pat & 4 ? BIT(7) : 0) | (pat & 8 ? 1ull << 62 : 0) | (pat & 16 ? 1ull << 61 : 0);
}
static int bind(u32 vm, const struct drm_xe_vm_bind_op *o) {
  if (vm >= SPACES || spaces[vm] == 0) return ENOENT;
  if (tells) fprintf(stderr, "xe:   op %u flags %x buffer %u + %llx at %llx for %llx, pat %u\n", o->op, o->flags, o->obj, (unsigned long long)o->obj_offset, (unsigned long long)o->addr, (unsigned long long)o->range, o->pat_index);
  if (o->op == DRM_XE_VM_BIND_OP_PREFETCH) return 0;
  if (o->op == DRM_XE_VM_BIND_OP_MAP_USERPTR) {
    fprintf(stderr, "xe: a program's own memory can't be bound here\n");
    return EINVAL;
  }
  const bool maps = o->op == DRM_XE_VM_BIND_OP_MAP, nothing = o->flags & DRM_XE_VM_BIND_FLAG_NULL;
  if (maps && !nothing && (o->obj >= MOST || o->obj_offset + o->range > buffers[o->obj].size)) return EINVAL;
  // (What's bound as nothing is large: only what's there is taken away, and reads there are 0 by the tables' lack: not yet.)
  if (nothing && o->range > 64 * MIB) return 0;
  for (u64 p = 0; p < o->range; p += PAGE)
    map(spaces[vm], o->addr + p,
        !maps ? 0 : nothing ? 1 | 2 | BIT(9) : (buffers[o->obj].at + o->obj_offset + p) | 1 | (o->flags & DRM_XE_VM_BIND_FLAG_READONLY ? 0 : 2) | BIT(11) | pat_bits(o->pat_index));
  tlb_forget(c, vm, o->addr, o->range);
  return 0;
}

static struct queue {
  bool there, banned;
  enum engine on;
  u32 vm, ring, page, tail;
  u64 descriptor;
} queues[QUEUES];
enum { RING = 4 * PAGE };
static u32 queue_new(enum engine on, u32 vm) {
  static const u16 first[] = {0x244, 0x34, 0x30, 0x38, 0x3c, 0x168, 0x140, 0x110, 0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4, 0x120, 0x124};
  static const u16 second[] = {0x3a8, 0x3ac, 0x108, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270};
  u32 id = 1;
  while (id < QUEUES && queues[id].there) id++;
  if (id == QUEUES || vm >= SPACES || spaces[vm] == 0) return 0;
  struct queue *q = &queues[id];
  *q = (struct queue){.there = true, .on = on, .vm = vm, .ring = take(RING), .page = take(4 * PAGE)};
  q->descriptor = q->page | 0x119;
  u32 *w = at32(q->page + PAGE);
  const u32 base = ENGINE[on].base;
  w[1] = 0x1108101d;
  for (u32 i = 0; i < COUNT(first); i++) w[2 + 2 * i] = base + first[i];
  w[0x21] = 0x11081011;
  for (u32 i = 0; i < COUNT(second); i++) w[0x22 + 2 * i] = base + second[i];
  w[0x03] = 0x00090009;
  w[0x09] = q->ring;
  w[0x0b] = RING - PAGE + 1;
  w[0x33] = spaces[vm] | 0x1b, w[0x2f] = vm;
  return id;
}
static void push(struct queue *q, const u32 *w, u32 n) {
  for (u32 i = 0; i < n; i++) {
    *at32(q->ring + q->tail) = w[i];
    q->tail = (q->tail + 4) % RING;
  }
}
#define PUSH(q, ...) push(q, (const u32[]){__VA_ARGS__}, COUNT(((const u32[]){__VA_ARGS__})))
/** Seconds of a batch, at most, before its engine is said to hang. */
enum { HANGS = 60 };
static double seconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}
/** For tools: the batch with all it may look at, as render_replay has it (XE_KEEP=NAME: NAME-1 and so on). */
static void keep(struct queue *q, u64 batch);
static int exec(struct queue *q, u64 batch) {
  static u32 numbers;
  if (numbers == 0) numbers = take(PAGE);
  if (q->banned) return ECANCELED;
  if (getenv("XE_KEEP") != NULL) keep(q, batch);
  const bool copies = q->on == BCS0;
  // As xe_ring_ops.c has a job: caches forget, the batch, and what it wrote is flushed.
  PUSH(q, 0x04000001, 0);
  if (!copies)
    PUSH(q, 0x02800101, 0x7a000004 | (q->on == RCS0 ? 1 << 10 : 0), 0x20304c0c | (q->on == RCS0 ? 0x10 : 0), 0xd0, 0, 0, 0, 0x02800100);
  PUSH(q, 0x18800101, (u32)batch, (u32)(batch >> 32), 0x04000000);
  if (copies) PUSH(q, 0x13004002, numbers | 4, 0, 1);
  else PUSH(q, 0x7a000004, 0x01104080 | (q->on == RCS0 ? 0x1000 : 0), numbers, 0, 1, 0);
  if (q->tail % 8 != 0) PUSH(q, 0);
  at32(q->page + PAGE)[0x07] = q->tail;
  const u32 base = ENGINE[q->on].base;
  const double began = seconds();
  faulted = false;
  mmio_write(c, base + 0x510, (u32)q->descriptor);
  mmio_write(c, base + 0x514, (u32)(q->descriptor >> 32));
  mmio_write(c, base + 0x550, 1);
  while (engine_running(c, q->on) != 0 && !faulted && seconds() < began + HANGS) {
    const i64 next = card_turn(c);
    if (next > 0) usleep(5);
  }
  if (getenv("XE_TIMES") != NULL) fprintf(stderr, "xe: %s: %.1f ms\n", ENGINE[q->on].name, (seconds() - began) * 1000);
  if (engine_running(c, q->on) != 0) {
    fprintf(stderr, "xe: %s hangs, and is reset\n", ENGINE[q->on].name);
    engine_kill(c, q->on);
    poke(c, base + 0x29c, 8);
    q->banned = true;
  }
  return 0;
}
/** Goes through a table's entries, level by level. */
static void each_page(u32 table, int level, u64 va, void (*f)(u64 va, u64 entry, void *arg), void *arg) {
  const u64 *e = (const u64 *)(const void *)vram(c, table, PAGE, "xe");
  for (u64 i = 0; i < 512; i++) {
    if (e[i] == 0) continue;
    const u64 at = va | i << (12 + 9 * level);
    if (level == 0) f(at, e[i], arg);
    else each_page((u32)e[i] & ~(PAGE - 1), level - 1, at, f, arg);
  }
}
struct keeping {
  FILE *f;
  u64 (*piece)[3], n;
  bool bytes;
};
static void keep_page(u64 va, u64 entry, void *arg) {
  struct keeping *k = arg;
  if (!(entry & BIT(11))) return;
  const u8 *m = vram(c, entry & 0xfffffff000, PAGE, "xe");
  static const u8 nothing[PAGE];
  const bool zero = memcmp(m, nothing, PAGE) == 0;
  if (k->bytes) {
    if (!zero) fwrite(m, 1, PAGE, k->f);
    return;
  }
  const u64 flags = (entry & 2 ? 1 : 0) | (zero ? 2 : 0);
  if (k->n > 0 && k->piece[k->n - 1][0] + k->piece[k->n - 1][1] == va && k->piece[k->n - 1][2] == flags) k->piece[k->n - 1][1] += PAGE;
  else {
    k->piece = realloc(k->piece, (k->n + 1) * sizeof *k->piece);
    k->piece[k->n][0] = va, k->piece[k->n][1] = PAGE, k->piece[k->n++][2] = flags;
  }
}
static void keep(struct queue *q, u64 batch) {
  static u32 number;
  char name[256];
  snprintf(name, sizeof name, "%s-%u", getenv("XE_KEEP"), ++number);
  struct keeping k = {.f = fopen(name, "wb")};
  if (k.f == NULL) return;
  each_page(spaces[q->vm], 4, 0, keep_page, &k);
  const u64 head[3] = {0x7761726430383542, batch, k.n};
  fwrite(head, 8, 3, k.f);
  fwrite(k.piece, 24, k.n, k.f);
  k.bytes = true;
  each_page(spaces[q->vm], 4, 0, keep_page, &k);
  fclose(k.f);
  free(k.piece);
}

// ------------------------------------------------------------- what's waited for

/** Sync objects: all that's asked for is done at once, so one is signalled, or nobody has asked for it yet. */
static struct {
  bool there, on;
  u64 point;
} objects[MOST];
static void signal(u32 handle, u64 point) {
  if (handle >= MOST) return;
  objects[handle].on = true;
  if (point > objects[handle].point) objects[handle].point = point;
  pthread_cond_broadcast(&signalled);
}
static bool is_on(u32 handle, u64 point) { return handle < MOST && (point > 0 ? objects[handle].point >= point : objects[handle].on); }
static int wait_for(const u32 *handles, const u64 *points, u32 n, i64 until, bool all, u32 *first) {
  for (;;) {
    u32 many = 0;
    for (u32 i = 0; i < n; i++)
      if (is_on(handles[i], points == NULL ? 0 : points[i])) {
        if (many++ == 0 && first != NULL) *first = i;
      }
    if (many == n || (!all && many > 0)) return 0;
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    if ((i64)now.tv_sec * 1000000000 + now.tv_nsec >= until) return ETIME;
    struct timespec soon;
    clock_gettime(CLOCK_REALTIME, &soon);
    soon.tv_nsec += 1000000;
    if (soon.tv_nsec >= 1000000000) soon.tv_nsec -= 1000000000, soon.tv_sec++;
    pthread_cond_timedwait(&signalled, &lock, &soon);
  }
}
static void syncs(u64 list, u32 n, u32 vm) {
  const struct drm_xe_sync *s = (const void *)(uintptr_t)list;
  for (u32 i = 0; i < n; i++) {
    if (!(s[i].flags & DRM_XE_SYNC_FLAG_SIGNAL)) continue;
    if (s[i].type != DRM_XE_SYNC_TYPE_USER_FENCE) signal(s[i].handle, s[i].type == DRM_XE_SYNC_TYPE_TIMELINE_SYNCOBJ ? s[i].timeline_value : 0);
    else if (vm == 0) *(volatile u64 *)(uintptr_t)s[i].addr = s[i].timeline_value;
    else {
      const struct space space = {.root = spaces[vm] | 0x1b, .asid = vm};
      u64 fault;
      space_write(c, &space, s[i].addr, &s[i].timeline_value, 8, "xe", &fault);
    }
  }
}

// ------------------------------------------------------------- questions

/** Of the hardware's table (GuC's), what Mesa asks for. */
static const u32 TABLE[][2] = {{1, 5},    {70, 20},  {71, 8},    {4, 2},     {63, 1},    {64, 768},  {15, 8},   {16, 546}, {17, 312},
                               {18, 336}, {19, 546}, {21, 96},   {23, 1},    {24, 2},    {68, 768},  {29, 64},  {30, 5888}, {34, 1548},
                               {35, 2},   {36, 1952}, {37, 50},  {38, 4480}, {39, 32768}, {41, 8192}, {42, 64},  {44, 192}, {45, 324}, {47, 127}};
static int query(struct drm_xe_device_query *q) {
  static u64 answer[512];
  u8 *const a = (u8 *)answer;
  u32 n = 0;
  memset(answer, 0, sizeof answer);
  switch (q->query) {
  case DRM_XE_DEVICE_QUERY_ENGINES: {
    struct drm_xe_query_engines *e = (void *)answer;
    static const u16 classes[] = {DRM_XE_ENGINE_CLASS_RENDER, DRM_XE_ENGINE_CLASS_COPY, DRM_XE_ENGINE_CLASS_COMPUTE};
    e->num_engines = COUNT(classes);
    for (u32 i = 0; i < COUNT(classes); i++) e->engines[i].instance.engine_class = classes[i];
    n = sizeof *e + COUNT(classes) * sizeof e->engines[0];
    break;
  }
  case DRM_XE_DEVICE_QUERY_MEM_REGIONS: {
    struct drm_xe_query_mem_regions *m = (void *)answer;
    m->num_mem_regions = 2;
    m->mem_regions[0] = (struct drm_xe_mem_region){.mem_class = 0, .instance = 0, .min_page_size = PAGE, .total_size = 8ull << 30};
    m->mem_regions[1] = (struct drm_xe_mem_region){.mem_class = 1, .instance = 1, .min_page_size = 65536, .total_size = 8ull << 30, .cpu_visible_size = 8ull << 30};
    n = sizeof *m + 2 * sizeof m->mem_regions[0];
    break;
  }
  case DRM_XE_DEVICE_QUERY_CONFIG: {
    struct drm_xe_query_config *k = (void *)answer;
    k->num_params = 5;
    k->info[0] = 0xe20b;
    k->info[1] = DRM_XE_QUERY_CONFIG_FLAG_HAS_VRAM;
    k->info[2] = 65536;
    k->info[3] = 48;
    k->info[4] = 2;
    n = sizeof *k + 5 * 8;
    break;
  }
  case DRM_XE_DEVICE_QUERY_GT_LIST: {
    struct drm_xe_query_gt_list *g = (void *)answer;
    g->num_gt = 1;
    g->gt_list[0] = (struct drm_xe_gt){.reference_clock = 19200000, .near_mem_regions = 2, .far_mem_regions = 1, .ip_ver_major = 20, .ip_ver_minor = 1, .ip_ver_rev = 4};
    n = sizeof *g + sizeof g->gt_list[0];
    break;
  }
  case DRM_XE_DEVICE_QUERY_HWCONFIG:
    for (u32 i = 0; i < COUNT(TABLE); i++) {
      const u32 three[3] = {TABLE[i][0], 1, TABLE[i][1]};
      memcpy(a + n, three, 12);
      n += 12;
    }
    break;
  case DRM_XE_DEVICE_QUERY_GT_TOPOLOGY: {
    static const struct {
      u16 type;
      u8 bytes, mask[8];
    } masks[] = {{DRM_XE_TOPO_DSS_GEOMETRY, 8, {0xff, 0x0f, 0x0f}}, {DRM_XE_TOPO_DSS_COMPUTE, 8, {0xff, 0x0f, 0x0f}}, {DRM_XE_TOPO_L3_BANK, 8, {0x0f}}, {DRM_XE_TOPO_SIMD16_EU_PER_DSS, 4, {0xff}}};
    for (u32 i = 0; i < COUNT(masks); i++) {
      const struct drm_xe_query_topology_mask m = {.type = masks[i].type, .num_bytes = masks[i].bytes};
      memcpy(a + n, &m, 8);
      memcpy(a + n + 8, masks[i].mask, masks[i].bytes);
      n += 8 + masks[i].bytes;
    }
    break;
  }
  case DRM_XE_DEVICE_QUERY_ENGINE_CYCLES: {
    struct drm_xe_query_engine_cycles *e = (void *)answer;
    if (q->size != 0) memcpy(e, (const void *)(uintptr_t)q->data, sizeof *e);
    struct timespec t;
    clock_gettime(e->clockid, &t);
    e->width = 36;
    e->engine_cycles = gt_ticks(c);
    e->cpu_timestamp = (u64)t.tv_sec * 1000000000 + (u64)t.tv_nsec;
    e->cpu_delta = 100;
    n = sizeof *e;
    break;
  }
  case DRM_XE_DEVICE_QUERY_UC_FW_VERSION: {
    struct drm_xe_query_uc_fw_version *v = (void *)answer;
    if (q->size != 0) memcpy(v, (const void *)(uintptr_t)q->data, sizeof *v);
    v->major_ver = 70, v->minor_ver = 44, v->patch_ver = 1;
    n = sizeof *v;
    break;
  }
  default: return EINVAL;
  }
  if (q->size == 0) {
    q->size = n;
    return 0;
  }
  if (q->size != n) return EINVAL;
  memcpy((void *)(uintptr_t)q->data, answer, n);
  return 0;
}

// ------------------------------------------------------------- the ioctls

/** By a call's number: programs' structures may be older or newer ones, longer or shorter than ours. */
static int called(u32 nr, void *arg) {
  switch (nr) {
  case _IOC_NR(DRM_IOCTL_VERSION): {
    struct drm_version *v = arg;
    static const char *const names[] = {"xe", "20260101", "the card itself"};
    char *to[] = {v->name, v->date, v->desc};
    __kernel_size_t *n[] = {&v->name_len, &v->date_len, &v->desc_len};
    v->version_major = 1, v->version_minor = 1, v->version_patchlevel = 0;
    for (int i = 0; i < 3; i++) {
      const size_t have = strlen(names[i]);
      if (to[i] != NULL) memcpy(to[i], names[i], *n[i] < have ? *n[i] : have);
      *n[i] = have;
    }
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_GET_CAP): {
    struct drm_get_cap *g = arg;
    g->value = g->capability == DRM_CAP_SYNCOBJ || g->capability == DRM_CAP_SYNCOBJ_TIMELINE || g->capability == DRM_CAP_PRIME;
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_SET_CLIENT_CAP): return 0;
  case _IOC_NR(DRM_IOCTL_GEM_CLOSE): buffer_end(((struct drm_gem_close *)arg)->handle); return 0;
  // A file of a buffer's size stands for it: only this process gets it back.
  case _IOC_NR(DRM_IOCTL_PRIME_HANDLE_TO_FD): {
    struct drm_prime_handle *h = arg;
    struct stat s;
    if (h->handle >= MOST || buffers[h->handle].size == 0) return ENOENT;
    h->fd = __real_memfd_create("a buffer", MFD_CLOEXEC);
    if (h->fd < 0 || ftruncate(h->fd, (off_t)buffers[h->handle].size) != 0 || syscall(SYS_fstat, h->fd, &s) != 0) return EMFILE;
    buffers[h->handle].file = s.st_ino;
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_PRIME_FD_TO_HANDLE): {
    struct drm_prime_handle *h = arg;
    struct stat s;
    if (syscall(SYS_fstat, h->fd, &s) != 0) return EBADF;
    for (u32 i = 1; i < MOST; i++)
      if (buffers[i].size != 0 && buffers[i].file == s.st_ino) {
        h->handle = i;
        return 0;
      }
    return EINVAL;
  }
  case _IOC_NR(DRM_IOCTL_XE_DEVICE_QUERY): return query(arg);
  case _IOC_NR(DRM_IOCTL_XE_GEM_CREATE): {
    struct drm_xe_gem_create *g = arg;
    g->handle = buffer_new(g->size);
    return g->handle == 0 ? ENOMEM : 0;
  }
  case _IOC_NR(DRM_IOCTL_XE_GEM_MMAP_OFFSET): {
    struct drm_xe_gem_mmap_offset *g = arg;
    static u32 barrier;
    if (g->flags & DRM_XE_MMAP_OFFSET_FLAG_PCI_BARRIER) {
      if (barrier == 0) barrier = buffer_new(PAGE);
      g->offset = buffers[barrier].at;
      return 0;
    }
    if (g->handle >= MOST || buffers[g->handle].size == 0) return ENOENT;
    g->offset = buffers[g->handle].at;
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_XE_VM_CREATE): {
    struct drm_xe_vm_create *v = arg;
    u32 id = 1;
    while (id < SPACES && spaces[id] != 0) id++;
    if (id == SPACES) return ENOMEM;
    spaces[id] = take(PAGE);
    v->vm_id = id;
    return 0;
  }
  // (Its tables stay: a program has few.)
  case _IOC_NR(DRM_IOCTL_XE_VM_DESTROY): return 0;
  case _IOC_NR(DRM_IOCTL_XE_VM_BIND): {
    const struct drm_xe_vm_bind *b = arg;
    const struct drm_xe_vm_bind_op *o = b->num_binds == 1 ? &b->bind : (const void *)(uintptr_t)b->vector_of_binds;
    for (u32 i = 0; i < b->num_binds; i++) {
      const int e = bind(b->vm_id, &o[i]);
      if (e != 0) return e;
    }
    syncs(b->syncs, b->num_syncs, 0);
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_XE_EXEC_QUEUE_CREATE): {
    struct drm_xe_exec_queue_create *q = arg;
    const struct drm_xe_engine_class_instance *e = (const void *)(uintptr_t)q->instances;
    // (One that binds: there's no such thing here, but it has a number.)
    q->exec_queue_id = queue_new(e->engine_class == DRM_XE_ENGINE_CLASS_COPY ? BCS0 : e->engine_class == DRM_XE_ENGINE_CLASS_COMPUTE ? CCS0 : RCS0,
                                 e->engine_class == DRM_XE_ENGINE_CLASS_VM_BIND && q->vm_id == 0 ? 1 : q->vm_id);
    return q->exec_queue_id == 0 ? EINVAL : 0;
  }
  case _IOC_NR(DRM_IOCTL_XE_EXEC_QUEUE_DESTROY): {
    const u32 id = ((struct drm_xe_exec_queue_destroy *)arg)->exec_queue_id;
    if (id < QUEUES) queues[id].there = false;
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY): {
    struct drm_xe_exec_queue_get_property *p = arg;
    p->value = p->exec_queue_id < QUEUES && queues[p->exec_queue_id].banned;
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_XE_EXEC): {
    const struct drm_xe_exec *e = arg;
    if (e->exec_queue_id >= QUEUES || !queues[e->exec_queue_id].there) return ENOENT;
    struct queue *q = &queues[e->exec_queue_id];
    const int error = e->num_batch_buffer == 0 ? 0 : exec(q, e->address);
    if (error == 0) syncs(e->syncs, e->num_syncs, q->vm);
    return error;
  }
  case _IOC_NR(DRM_IOCTL_XE_WAIT_USER_FENCE): {
    const struct drm_xe_wait_user_fence *w = arg;
    const u64 v = *(volatile u64 *)(uintptr_t)w->addr & w->mask, to = w->value & w->mask;
    const bool is[] = {v == to, v != to, v > to, v >= to, v < to, v <= to};
    return w->op < 6 && is[w->op] ? 0 : ETIME;
  }
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_CREATE): {
    struct drm_syncobj_create *s = arg;
    u32 id = 1;
    while (id < MOST && objects[id].there) id++;
    if (id == MOST) return ENOMEM;
    objects[id].there = true;
    objects[id].on = s->flags & DRM_SYNCOBJ_CREATE_SIGNALED;
    objects[id].point = 0;
    s->handle = id;
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_DESTROY): {
    const u32 id = ((struct drm_syncobj_destroy *)arg)->handle;
    if (id < MOST) objects[id].there = false;
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_WAIT): {
    struct drm_syncobj_wait *w = arg;
    const u32 *h = (const void *)(uintptr_t)w->handles;
    return wait_for(h, NULL, w->count_handles, w->timeout_nsec, w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &w->first_signaled);
  }
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT): {
    struct drm_syncobj_timeline_wait *w = arg;
    return wait_for((const void *)(uintptr_t)w->handles, (const void *)(uintptr_t)w->points, w->count_handles, w->timeout_nsec,
                    w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL, &w->first_signaled);
  }
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_RESET):
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_SIGNAL): {
    const struct drm_syncobj_array *a = arg;
    const u32 *h = (const void *)(uintptr_t)a->handles;
    for (u32 i = 0; i < a->count_handles; i++) {
      if (nr == _IOC_NR(DRM_IOCTL_SYNCOBJ_SIGNAL)) signal(h[i], 0);
      else if (h[i] < MOST) objects[h[i]].on = false;
    }
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL):
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_QUERY): {
    const struct drm_syncobj_timeline_array *a = arg;
    const u32 *h = (const void *)(uintptr_t)a->handles;
    u64 *points = (void *)(uintptr_t)a->points;
    for (u32 i = 0; i < a->count_handles; i++) {
      if (nr == _IOC_NR(DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL)) signal(h[i], points[i]);
      else points[i] = h[i] < MOST ? objects[h[i]].point : 0;
    }
    return 0;
  }
  // A file for one: all's done already, so it can be read at once, and whoever takes it back has one that's signalled.
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD): {
    struct drm_syncobj_handle *h = arg;
    h->fd = eventfd(1, EFD_CLOEXEC);
    return h->fd < 0 ? EMFILE : 0;
  }
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE): {
    struct drm_syncobj_handle *h = arg;
    if (!(h->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE)) return EINVAL;
    signal(h->handle, 0);
    return 0;
  }
  case _IOC_NR(DRM_IOCTL_SYNCOBJ_TRANSFER): {
    const struct drm_syncobj_transfer *t = arg;
    if (is_on(t->src_handle, t->src_point)) signal(t->dst_handle, t->dst_point);
    return 0;
  }
  default: return EINVAL;
  }
}

// ------------------------------------------------------------- the program's calls

static void begin(void) {
  static bool begun;
  if (begun) return;
  begun = true;
  tells = getenv("XE_SAYS") != NULL;
  c->o.verbose = getenv("VERBOSE") != NULL;
  c->o.record = getenv("RECORD");
  card_new(c);
  struct stat s;
  if (syscall(SYS_fstat, memory, &s) != 0) bug("no memory");
  memory_ino = s.st_ino;
  static const u32 domains[] = {0xa188, 0xa278, 0x38a188, 0x38a540, 0x38a548, 0x38a560, 0x38a564};
  for (u32 i = 0; i < COUNT(domains); i++) mmio_write(c, domains[i], 0x00010001);
  const u64 until = now_ns(c) + 2 * MS;
  while (now_ns(c) < until) card_turn(c);
  poke(c, 0x14800, 3);
  static const enum engine used[] = {RCS0, BCS0, CCS0};
  for (u32 i = 0; i < COUNT(used); i++) {
    poke(c, ENGINE[used[i]].base + 0x29c, 8);
    gt_first_since_reset(c, used[i]);
  }
}
static bool ours(int fd) {
  struct stat s;
  return memory >= 0 && fd >= 0 && syscall(SYS_fstat, fd, &s) == 0 && s.st_ino == memory_ino && S_ISREG(s.st_mode);
}
static bool is_card(const char *path) { return path != NULL && strcmp(path, "/dev/dri/renderD128") == 0; }
static int open_card(void) {
  pthread_mutex_lock(&lock);
  begin();
  pthread_mutex_unlock(&lock);
  return (int)syscall(SYS_fcntl, memory, F_DUPFD_CLOEXEC, 100);
}
static int opened(int dir, const char *path, int flags, mode_t mode) {
  return is_card(path) ? open_card() : (int)syscall(SYS_openat, dir, path, flags, mode);
}
#define MODE(last)                                                                                                                                           \
  va_list l;                                                                                                                                                 \
  va_start(l, last);                                                                                                                                         \
  const mode_t mode = (last & (O_CREAT | O_TMPFILE)) != 0 ? va_arg(l, mode_t) : 0;                                                                           \
  va_end(l)
EXPORT int open(const char *path, int flags, ...) {
  MODE(flags);
  return opened(AT_FDCWD, path, flags, mode);
}
EXPORT int open64(const char *path, int flags, ...) {
  MODE(flags);
  return opened(AT_FDCWD, path, flags | O_LARGEFILE, mode);
}
EXPORT int openat(int dir, const char *path, int flags, ...) {
  MODE(flags);
  return opened(dir, path, flags, mode);
}
EXPORT int openat64(int dir, const char *path, int flags, ...) {
  MODE(flags);
  return opened(dir, path, flags | O_LARGEFILE, mode);
}
EXPORT int __open_2(const char *path, int flags) { return opened(AT_FDCWD, path, flags, 0); }
EXPORT int __open64_2(const char *path, int flags) { return opened(AT_FDCWD, path, flags | O_LARGEFILE, 0); }

/** A node of DRM's: its numbers are 226 and 128. */
static int as_node(int result, struct stat *s, bool is) {
  if (result == 0 && is) {
    s->st_mode = S_IFCHR | 0666;
    s->st_rdev = makedev(226, 128);
  }
  return result;
}
EXPORT int fstat(int fd, struct stat *s) { return as_node((int)syscall(SYS_fstat, fd, s), s, ours(fd)); }
EXPORT int fstat64(int fd, struct stat64 *s) { return fstat(fd, (struct stat *)s); }
EXPORT int stat(const char *path, struct stat *s) { return as_node((int)syscall(SYS_newfstatat, AT_FDCWD, path, s, 0), s, is_card(path)); }
EXPORT int stat64(const char *path, struct stat64 *s) { return stat(path, (struct stat *)s); }
EXPORT int lstat(const char *path, struct stat *s) {
  return as_node((int)syscall(SYS_newfstatat, AT_FDCWD, path, s, AT_SYMLINK_NOFOLLOW), s, is_card(path));
}
EXPORT int lstat64(const char *path, struct stat64 *s) { return lstat(path, (struct stat *)s); }

EXPORT int ioctl(int fd, unsigned long req, ...) {
  va_list l;
  va_start(l, req);
  void *arg = va_arg(l, void *);
  va_end(l);
  if (_IOC_TYPE(req) != DRM_IOCTL_BASE || !ours(fd)) return (int)syscall(SYS_ioctl, fd, req, arg);
  u64 words[64] = {0};
  const size_t size = _IOC_SIZE(req) < sizeof words ? _IOC_SIZE(req) : sizeof words;
  memcpy(words, arg, size);
  pthread_mutex_lock(&lock);
  const int error = called(_IOC_NR(req), words);
  pthread_mutex_unlock(&lock);
  if (_IOC_DIR(req) & _IOC_READ) memcpy(arg, words, size);
  if (tells || (error != 0 && error != ETIME && getenv("XE_ERRORS") != NULL)) fprintf(stderr, "xe: ioctl %02lx: %s\n", _IOC_NR(req), error == 0 ? "done" : strerror(error));
  if (error == 0) return 0;
  errno = error;
  return -1;
}

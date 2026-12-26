#include "native.h"
#include <drm/drm.h>
#include <drm/xe_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PTR(p) ((u64)(uintptr_t)(p))
/** Entries of the PAT, as xe has it (xe_pat.c, xe2_pat_table): both cached by the card and not compressed, the first one snooped. */
enum { SNOOPED = 1, PLAIN = 0 };
/** How long a batch is looked for before this goes to sleep: to be waked takes some 50 us. And how many mappings are asked for at once. */
enum { LOOKS = 300000, AT_ONCE = 512 };
/** Until xe has stopped a batch it's told to stop, at the most. */
#define GIVES_UP 20000000000ll

static bool no(struct native *n, const char *fmt, ...) {
  const int e = errno;
  va_list a;
  va_start(a, fmt);
  const int at = vsnprintf(n->why, sizeof n->why, fmt, a);
  va_end(a);
  if (e != 0 && at > 0 && at < (int)sizeof n->why) snprintf(n->why + at, sizeof n->why - (size_t)at, ": %s", strerror(e));
  return false;
}
static int ask(struct native *n, unsigned long what, void *with) {
  int r;
  do r = ioctl(n->fd, what, with);
  while (r != 0 && (errno == EINTR || errno == EAGAIN));
  return r;
}
static void rest(void) {
#ifdef __x86_64__
  for (int i = 0; i < 32; i++) __builtin_ia32_pause();
#endif
}
static i64 now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000000ll + t.tv_nsec;
}

// ---------------------------------------------------------------- the card

static void *query(struct native *n, u32 what) {
  struct drm_xe_device_query q = {.query = what};
  if (ask(n, DRM_IOCTL_XE_DEVICE_QUERY, &q) != 0 || q.size == 0) return NULL;
  void *data = calloc(1, q.size);
  q.data = PTR(data);
  if (data != NULL && ask(n, DRM_IOCTL_XE_DEVICE_QUERY, &q) == 0) return data;
  free(data);
  return NULL;
}
static bool look(struct native *n, const char *path) {
  char name[8] = "";
  struct drm_version v = {.name = name, .name_len = sizeof name - 1};
  if (ask(n, DRM_IOCTL_VERSION, &v) != 0) return no(n, "%s isn't a graphics card", path);
  errno = 0;
  if (strcmp(name, "xe") != 0) return no(n, "%s is driven by %s, and this takes xe", path, name);
  struct drm_xe_query_config *config = query(n, DRM_XE_DEVICE_QUERY_CONFIG);
  struct drm_xe_query_gt_list *gts = query(n, DRM_XE_DEVICE_QUERY_GT_LIST);
  struct drm_xe_query_mem_regions *memory = query(n, DRM_XE_DEVICE_QUERY_MEM_REGIONS);
  const bool all = config != NULL && gts != NULL && memory != NULL;
  if (all) {
    n->device = config->info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID] & 0xffff;
    n->revision = config->info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID] >> 16 & 0xff;
    for (u32 i = 0; i < gts->num_gt; i++)
      if (gts->gt_list[i].type == DRM_XE_QUERY_GT_TYPE_MAIN) n->major = gts->gt_list[i].ip_ver_major, n->minor = gts->gt_list[i].ip_ver_minor;
    for (u32 i = 0; i < memory->num_mem_regions; i++) {
      const struct drm_xe_mem_region *r = &memory->mem_regions[i];
      if (r->mem_class != DRM_XE_MEM_REGION_CLASS_VRAM) n->ours = r->instance;
      else if (n->vram == 0) n->cards = r->instance, n->vram = r->total_size;
    }
  }
  free(config);
  free(gts);
  free(memory);
  if (!all) return no(n, "%s doesn't say what it has", path);
  errno = 0;
  if (n->major != 20) return no(n, "%s is a card of version %u.%02u, and Xe2 is 20", path, n->major, n->minor);
  return true;
}
bool native_open(struct native *n, const char *path) {
  *n = (struct native){.fd = open(path, O_RDWR | O_CLOEXEC)};
  if (n->fd < 0) return no(n, "%s doesn't open", path);
  if (look(n, path)) return true;
  native_close(n);
  return false;
}
void native_close(struct native *n) {
  if (n->fd >= 0) close(n->fd);
  n->fd = -1;
}

// ------------------------------------------------------------------ memory

/** Whether it's signalled by then. */
static bool over(struct native_space *s, u32 sync, i64 until) {
  struct drm_syncobj_wait w = {.handles = PTR(&sync), .count_handles = 1, .timeout_nsec = until};
  return ask(s->n, DRM_IOCTL_SYNCOBJ_WAIT, &w) == 0;
}
bool native_buffer_new(struct native *n, struct native_buffer *b, u64 bytes, bool cards) {
  *b = (struct native_buffer){.bytes = bytes, .cards = cards};
  errno = 0;
  if (bytes == 0 || bytes % NATIVE_PAGES != 0) return no(n, "%llu bytes aren't whole pages", (unsigned long long)bytes);
  if (cards && n->vram == 0) return no(n, "this card has no video memory of its own");
  struct drm_xe_gem_create g = {.size = bytes,
                                .placement = 1u << (cards ? n->cards : n->ours),
                                .cpu_caching = cards ? DRM_XE_GEM_CPU_CACHING_WC : DRM_XE_GEM_CPU_CACHING_WB,
                                .flags = cards ? DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM : 0};
  if (ask(n, DRM_IOCTL_XE_GEM_CREATE, &g) != 0) return no(n, "there are no %llu KiB of memory to be had", (unsigned long long)bytes / 1024);
  b->handle = g.handle;
  struct drm_xe_gem_mmap_offset m = {.handle = g.handle};
  void *cpu = MAP_FAILED;
  if (ask(n, DRM_IOCTL_XE_GEM_MMAP_OFFSET, &m) == 0) cpu = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, n->fd, (off_t)m.offset);
  if (cpu != MAP_FAILED) {
    b->cpu = cpu;
    return true;
  }
  no(n, "the CPU doesn't get the memory");
  native_buffer_free(n, b);
  return false;
}
void native_buffer_free(struct native *n, struct native_buffer *b) {
  if (b->cpu != NULL) munmap(b->cpu, b->bytes);
  if (b->handle != 0) ask(n, DRM_IOCTL_GEM_CLOSE, &(struct drm_gem_close){.handle = b->handle});
  *b = (struct native_buffer){0};
}

// ---------------------------------------------------------- address spaces

static bool queue_new(struct native_space *s, enum native_engine e) {
  struct drm_xe_engine_class_instance on = {.engine_class = e == NATIVE_RENDER ? DRM_XE_ENGINE_CLASS_RENDER : DRM_XE_ENGINE_CLASS_COMPUTE};
  struct drm_xe_exec_queue_create q = {.width = 1, .num_placements = 1, .vm_id = s->vm, .instances = PTR(&on)};
  if (ask(s->n, DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &q) != 0) return no(s->n, "there's no queue to be had");
  s->queue[e] = q.exec_queue_id;
  return true;
}
static void queue_free(struct native_space *s, enum native_engine e) {
  if (s->queue[e] != 0) ask(s->n, DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, &(struct drm_xe_exec_queue_destroy){.exec_queue_id = s->queue[e]});
  s->queue[e] = 0;
}
bool native_space_new(struct native *n, struct native_space *s, u64 fence_va, bool scratch) {
  *s = (struct native_space){.n = n, .fence_va = fence_va};
  struct drm_xe_vm_create v = {.flags = scratch ? DRM_XE_VM_CREATE_FLAG_SCRATCH_PAGE : 0};
  if (ask(n, DRM_IOCTL_XE_VM_CREATE, &v) != 0) return no(n, "there's no address space to be had");
  s->vm = v.vm_id;
  struct drm_syncobj_create a = {0}, b = {0};
  const bool syncs = ask(n, DRM_IOCTL_SYNCOBJ_CREATE, &a) == 0 && ask(n, DRM_IOCTL_SYNCOBJ_CREATE, &b) == 0;
  s->mapped = a.handle, s->done = b.handle;
  if ((syncs || no(n, "there are no syncobjs to be had")) && native_buffer_new(n, &s->fence, NATIVE_PAGES, false) &&
      native_map(s, &(struct native_piece){&s->fence, 0, fence_va, NATIVE_PAGES}, 1))
    return true;
  native_space_free(s);
  return false;
}
void native_space_free(struct native_space *s) {
  for (u32 e = 0; e < NATIVE_ENGINES; e++) queue_free(s, e);
  if (s->vm != 0) ask(s->n, DRM_IOCTL_XE_VM_DESTROY, &(struct drm_xe_vm_destroy){.vm_id = s->vm});
  if (s->mapped != 0) ask(s->n, DRM_IOCTL_SYNCOBJ_DESTROY, &(struct drm_syncobj_destroy){.handle = s->mapped});
  if (s->done != 0) ask(s->n, DRM_IOCTL_SYNCOBJ_DESTROY, &(struct drm_syncobj_destroy){.handle = s->done});
  native_buffer_free(s->n, &s->fence);
  *s = (struct native_space){0};
}
static bool map(struct native_space *s, struct drm_xe_vm_bind_op *ops, u32 n) {
  struct drm_xe_sync done = {.type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL, .handle = s->mapped};
  struct drm_xe_vm_bind b = {.vm_id = s->vm, .num_binds = n, .num_syncs = 1, .syncs = PTR(&done)};
  if (n == 1) b.bind = ops[0];
  else b.vector_of_binds = PTR(ops);
  if (ask(s->n, DRM_IOCTL_XE_VM_BIND, &b) == 0) return s->mapping = true;
  // (Too many for the kernel to do at once.)
  if (n > 1 && (errno == ENOBUFS || errno == ENOSPC || errno == E2BIG)) return map(s, ops, n / 2) && map(s, ops + n / 2, n - n / 2);
  return no(s->n, "%u mappings aren't made, the first at %llx", n, (unsigned long long)ops[0].addr);
}
bool native_map(struct native_space *s, const struct native_piece *pieces, u32 n) {
  struct drm_xe_vm_bind_op ops[AT_ONCE];
  for (u32 i = 0; i < n;) {
    u32 k = 0;
    for (; k < AT_ONCE && i < n; k++, i++) {
      const struct native_piece *p = &pieces[i];
      ops[k] = p->of == NULL ? (struct drm_xe_vm_bind_op){.op = DRM_XE_VM_BIND_OP_UNMAP, .addr = p->va, .range = p->bytes}
                             : (struct drm_xe_vm_bind_op){.op = DRM_XE_VM_BIND_OP_MAP,
                                                          .obj = p->of->handle,
                                                          .obj_offset = p->offset,
                                                          .pat_index = p->of->cards ? PLAIN : SNOOPED,
                                                          .addr = p->va,
                                                          .range = p->bytes};
    }
    if (!map(s, ops, k)) return false;
  }
  return true;
}

// ----------------------------------------------------------------- batches

static bool banned(struct native_space *s, enum native_engine e) {
  struct drm_xe_exec_queue_get_property p = {.exec_queue_id = s->queue[e], .property = DRM_XE_EXEC_QUEUE_GET_PROPERTY_BAN};
  return ask(s->n, DRM_IOCTL_XE_EXEC_QUEUE_GET_PROPERTY, &p) != 0 || p.value != 0;
}
enum native_end native_run(struct native_space *s, enum native_engine e, u64 batch, i64 most, u64 *ns) {
  if (s->queue[e] == 0 && !queue_new(s, e)) return NATIVE_REFUSED;
  // (The card waits for what's being mapped, not the CPU.)
  const u64 number = ++s->runs;
  struct drm_xe_sync syncs[3] = {
      {.type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL, .handle = s->done},
      {.type = DRM_XE_SYNC_TYPE_USER_FENCE, .flags = DRM_XE_SYNC_FLAG_SIGNAL, .addr = s->fence_va, .timeline_value = number},
      {.type = DRM_XE_SYNC_TYPE_SYNCOBJ, .handle = s->mapped},
  };
  struct drm_xe_exec x = {
      .exec_queue_id = s->queue[e], .num_syncs = s->mapping ? 3 : 2, .syncs = PTR(syncs), .address = batch, .num_batch_buffer = 1};
  const i64 began = now();
  if (ask(s->n, DRM_IOCTL_XE_EXEC, &x) != 0) {
    no(s->n, "the batch isn't taken");
    if (banned(s, e)) queue_free(s, e);
    return NATIVE_REFUSED;
  }
  s->mapping = false;
  const u64 *const fence = (const u64 *)(const void *)s->fence.cpu;
  i64 at = now();
  bool done;
  while (!(done = __atomic_load_n(fence, __ATOMIC_ACQUIRE) == number) && at - began < LOOKS && at - began < most)
    rest(), at = now();
  if (!done) {
    // (What's given up is over, too, and only its queue tells.)
    const bool ended = over(s, s->done, began + most);
    done = ended && !banned(s, e);
    if (!done) {
      errno = 0;
      if (ended) no(s->n, "the card hung in it, or it came to an address where nothing is");
      else no(s->n, "it isn't done after %lld ms", (long long)most / 1000000);
      // Its memory is whoever's who asked only when the card has let go of it.
      queue_free(s, e);
      if (!ended && !over(s, s->done, now() + GIVES_UP)) no(s->n, "it isn't done after %lld ms, and can't be stopped", (long long)most / 1000000);
    }
  }
  if (ns != NULL) *ns = (u64)(now() - began);
  return done ? NATIVE_DONE : NATIVE_HUNG;
}

// A program of the smallest kind that draws nothing: by xe's own interface
// (drm/xe_drm.h, no library) it makes an address space, and on each engine a
// queue whose batch stores a number, in video memory and in the machine's,
// and has the copy engine take a page from the one to the other. It's for the
// VM of tests/linux.sh, whose init runs it with test=store, and runs nowhere
// else.
#include <drm/drm.h>
#include <drm/xe_drm.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

typedef uint32_t u32;
typedef uint64_t u64;
#define MIB (1024ull * 1024)
/** In the address space: where each buffer is. */
enum { BATCH_AT = 0x100000, OURS_AT = 0x1000000, CARDS_AT = 0x2000000, BYTES = 65536 };
/** Cache behaviour, by index: a snooped one for the machine's memory, a plain one for the card's (Mesa's choices). */
enum { SNOOPED = 1, PLAIN = 0 };

static int card;
static int failed;

static void step(bool ok, const char *what) {
  printf("store: %s %s%s%s\n", ok ? "yes:" : "NO: ", what, ok ? "" : ": ", ok ? "" : strerror(errno));
  fflush(stdout);
  if (!ok) failed++;
}
static int ask(unsigned long what, void *with) {
  int r;
  do r = ioctl(card, what, with);
  while (r != 0 && (errno == EINTR || errno == EAGAIN));
  return r;
}
static void *query(u32 what, u32 *size) {
  struct drm_xe_device_query q = {.query = what};
  if (ask(DRM_IOCTL_XE_DEVICE_QUERY, &q) != 0) return NULL;
  void *data = calloc(1, q.size);
  q.data = (u64)(uintptr_t)data;
  if (size != NULL) *size = q.size;
  return ask(DRM_IOCTL_XE_DEVICE_QUERY, &q) == 0 ? data : NULL;
}

static u32 vm;
static u32 sync_new(void) {
  struct drm_syncobj_create s = {0};
  step(ask(DRM_IOCTL_SYNCOBJ_CREATE, &s) == 0, "a syncobj");
  return s.handle;
}
/** Until it's signalled, or two seconds have passed. */
static bool sync_wait(u32 handle) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  struct drm_syncobj_wait w = {.handles = (u64)(uintptr_t)&handle,
                               .count_handles = 1,
                               .timeout_nsec = (t.tv_sec + 2) * 1000000000ll + t.tv_nsec,
                               .flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT};
  if (ask(DRM_IOCTL_SYNCOBJ_WAIT, &w) != 0) return false;
  struct drm_syncobj_array a = {.handles = (u64)(uintptr_t)&handle, .count_handles = 1};
  return ask(DRM_IOCTL_SYNCOBJ_RESET, &a) == 0;
}
/** A buffer of that kind of memory, at that address of ours and of the CPU's. */
static u32 *buffer(u32 region, bool cards, u64 at, u32 sync, const char *what) {
  char name[100];
  struct drm_xe_gem_create g = {.size = BYTES, .placement = 1u << region, .vm_id = vm,
                                .cpu_caching = cards ? DRM_XE_GEM_CPU_CACHING_WC : DRM_XE_GEM_CPU_CACHING_WB,
                                .flags = cards ? DRM_XE_GEM_CREATE_FLAG_NEEDS_VISIBLE_VRAM : 0};
  snprintf(name, sizeof name, "%s: made", what);
  step(ask(DRM_IOCTL_XE_GEM_CREATE, &g) == 0, name);
  struct drm_xe_gem_mmap_offset m = {.handle = g.handle};
  void *cpu = MAP_FAILED;
  if (ask(DRM_IOCTL_XE_GEM_MMAP_OFFSET, &m) == 0)
    cpu = mmap(NULL, BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, card, (off_t)m.offset);
  snprintf(name, sizeof name, "%s: the CPU has it", what);
  step(cpu != MAP_FAILED, name);
  struct drm_xe_sync done = {.type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL, .handle = sync};
  struct drm_xe_vm_bind b = {.vm_id = vm, .num_binds = 1, .num_syncs = 1, .syncs = (u64)(uintptr_t)&done};
  b.bind = (struct drm_xe_vm_bind_op){
      .obj = g.handle, .pat_index = cards ? PLAIN : SNOOPED, .range = BYTES, .addr = at, .op = DRM_XE_VM_BIND_OP_MAP};
  snprintf(name, sizeof name, "%s: the card has it", what);
  step(ask(DRM_IOCTL_XE_VM_BIND, &b) == 0 && sync_wait(sync), name);
  return cpu == MAP_FAILED ? NULL : cpu;
}

int main(void) {
  // (It would be this computer's own card anywhere else.)
  if (access("/modules/order", F_OK) != 0 || getppid() != 1)
    return fprintf(stderr, "this is for the VM of tests/linux.sh\n"), 2;
  setvbuf(stdout, NULL, _IOLBF, 0);
  card = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
  step(card >= 0, "/dev/dri/renderD128 opens");
  if (card < 0) return 1;

  const struct drm_xe_query_config *config = query(DRM_XE_DEVICE_QUERY_CONFIG, NULL);
  const struct drm_xe_query_mem_regions *memory = query(DRM_XE_DEVICE_QUERY_MEM_REGIONS, NULL);
  const struct drm_xe_query_engines *engines = query(DRM_XE_DEVICE_QUERY_ENGINES, NULL);
  step(config != NULL && memory != NULL && engines != NULL, "it says what it has");
  if (config == NULL || memory == NULL || engines == NULL) return 1;
  printf("store: device %llx, addresses of %llu bits\n", config->info[DRM_XE_QUERY_CONFIG_REV_AND_DEVICE_ID],
         config->info[DRM_XE_QUERY_CONFIG_VA_BITS]);
  int ours = -1, cards = -1;
  for (u32 i = 0; i < memory->num_mem_regions; i++) {
    const struct drm_xe_mem_region *r = &memory->mem_regions[i];
    printf("store: memory %u: %s, %llu MiB, pages of %u KiB\n", r->instance,
           r->mem_class == DRM_XE_MEM_REGION_CLASS_VRAM ? "the card's" : "the machine's", r->total_size / MIB,
           r->min_page_size / 1024);
    *(r->mem_class == DRM_XE_MEM_REGION_CLASS_VRAM ? &cards : &ours) = r->instance;
  }
  step(ours >= 0 && cards >= 0, "both kinds of memory");
  if (ours < 0 || cards < 0) return 1;

  struct drm_xe_vm_create v = {0};
  step(ask(DRM_IOCTL_XE_VM_CREATE, &v) == 0, "an address space");
  vm = v.vm_id;
  const u32 sync = sync_new();
  u32 *batch = buffer((u32)ours, false, BATCH_AT, sync, "batches");
  u32 *in_ours = buffer((u32)ours, false, OURS_AT, sync, "the machine's memory");
  u32 *in_cards = buffer((u32)cards, true, CARDS_AT, sync, "the card's memory");
  if (batch == NULL || in_ours == NULL || in_cards == NULL) return 1;

  for (u32 i = 0; i < engines->num_engines; i++) {
    static const char *const classes[] = {"render", "copy", "decode", "enhance", "compute"};
    struct drm_xe_engine_class_instance e = engines->engines[i].instance;
    char name[100];
    if (e.engine_class >= 5) continue;
    snprintf(name, sizeof name, "%s %u of GT %u: a queue", classes[e.engine_class], e.engine_instance, e.gt_id);
    struct drm_xe_exec_queue_create q = {.width = 1, .num_placements = 1, .vm_id = vm, .instances = (u64)(uintptr_t)&e};
    const bool made = ask(DRM_IOCTL_XE_EXEC_QUEUE_CREATE, &q) == 0;
    step(made, name);
    if (!made) continue;

    // A batch each: two MI_STORE_DATA_IMMs of a word, on a copy engine a MEM_COPY of a page, and the end.
    u32 *b = batch + i * 256, n = 0;
    const u32 number = 0x580b0000 + i;
    in_ours[i] = in_cards[i] = 0;
    b[n++] = 0x10000002, b[n++] = OURS_AT + i * 4, b[n++] = 0, b[n++] = number;
    b[n++] = 0x10000002, b[n++] = CARDS_AT + i * 4, b[n++] = 0, b[n++] = ~number;
    const bool copies = e.engine_class == DRM_XE_ENGINE_CLASS_COPY;
    if (copies) {
      for (u32 k = 0; k < 1024; k++) in_cards[4096 + k] = (k + i) * 0x9e3779b1u, in_ours[4096 + k] = 0;
      // Rows of 256 bytes, 16 of them, as they are (xe_migrate.c, emit_mem_copy).
      b[n++] = 2u << 29 | 0x5a << 22 | 1 << 17 | 8, b[n++] = 255, b[n++] = 15, b[n++] = 255, b[n++] = 255;
      b[n++] = CARDS_AT + 16384, b[n++] = 0, b[n++] = OURS_AT + 16384, b[n++] = 0;
      b[n++] = 3u << 28 | 3 << 3;
    }
    b[n++] = 0x05000000;

    struct drm_xe_sync done = {.type = DRM_XE_SYNC_TYPE_SYNCOBJ, .flags = DRM_XE_SYNC_FLAG_SIGNAL, .handle = sync};
    struct drm_xe_exec x = {.exec_queue_id = q.exec_queue_id, .num_syncs = 1, .syncs = (u64)(uintptr_t)&done,
                            .address = BATCH_AT + i * 1024, .num_batch_buffer = 1};
    snprintf(name, sizeof name, "%s %u: its batch ends", classes[e.engine_class], e.engine_instance);
    step(ask(DRM_IOCTL_XE_EXEC, &x) == 0 && sync_wait(sync), name);
    snprintf(name, sizeof name, "%s %u: the numbers are there (%08x, %08x)", classes[e.engine_class], e.engine_instance,
             in_ours[i], in_cards[i]);
    errno = 0;
    step(in_ours[i] == number && in_cards[i] == ~number, name);
    if (copies) {
      u32 wrong = 0;
      for (u32 k = 0; k < 1024; k++) wrong += in_ours[4096 + k] != (k + i) * 0x9e3779b1u;
      snprintf(name, sizeof name, "copy %u: the page is copied (%u words aren't)", e.engine_instance, wrong);
      errno = 0;
      step(wrong == 0, name);
    }
    struct drm_xe_exec_queue_destroy d = {.exec_queue_id = q.exec_queue_id};
    ask(DRM_IOCTL_XE_EXEC_QUEUE_DESTROY, &d);
  }
  struct drm_xe_vm_destroy gone = {.vm_id = vm};
  step(ask(DRM_IOCTL_XE_VM_DESTROY, &gone) == 0, "all of it goes");
  printf("store: %s\n", failed == 0 ? "all is well" : "something is wrong");
  return failed != 0;
}

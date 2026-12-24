// Compute shaders on the host's GPU, against the same by the CPU: batches,
// memory by tables that change, threads that stop and go on here. By
// llvmpipe, Mesa's GPU that's the CPU: the test is left out where there's
// none. $GPU names another; $GPU_VALIDATE has Vulkan's validation layer look on.
//
// Two shaders stand in for what the translator makes (tests/gpu/*.comp): one
// stops every thread at once, whatever its program, which goes on on the CPU
// with the registers that came back; one does what the first program does.
// Then it's the translator's turn (src/gpu_code*.c).
#define _GNU_SOURCE
#include "../src/gpu_run.h"
#include "client.h"
#include "gpu/memory.h"
#include "gpu/stand_in.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/**
 * The programs, by Mesa's gentool (asm -p bmg). r0.1 is the group's number, r1 each lane's place in it, r2.0 and r2.1 where to read and to
 * write. The first: to[i] = from[i] ^ (i + 7).
 */
static const u32 PROGRAM_ADD[] = {
    0x00100061, 0x03050120, 0x00100104, 0x00000000, 0x80000069, 0x04058220, 0x02000014, 0x00000006, //
    0x00101940, 0x03050220, 0x02100304, 0x00000404, 0x00101969, 0x05058220, 0x02100304, 0x00000002, //
    0x00101940, 0x06050220, 0x02100504, 0x00000204, 0x00132031, 0x070c0000, 0xfa00060c, 0x00000000, //
    0x00100040, 0x08058220, 0x02100304, 0x00000007, 0x80000001, 0x00010200, 0x30100000, 0x00000000, //
    0x00101a67, 0x09050220, 0x02100704, 0x00100804, 0x00100040, 0x0a050220, 0x02100504, 0x00000214, //
    0x00132131, 0x00000000, 0xfa080a0c, 0x0000090c, 0x800c0031, 0x00000004, 0x3020000c, 0x00000000};
/** Each lane writes i to shared memory, waits for the others, and gives on what the one opposite wrote: to[i] = i - i % 64 + 63 - i % 64. */
static const u32 PROGRAM_SHARE[] = {
    0x00100061, 0x03050120, 0x00100104, 0x00000000, 0x80000069, 0x04058220, 0x02000014, 0x00000006, //
    0x00101940, 0x05050220, 0x02100304, 0x00000404, 0x00100069, 0x06058220, 0x02100304, 0x00000002, //
    0x00132031, 0x00000000, 0xea08060c, 0x0000050c, 0x80000001, 0x00010200, 0x20100000, 0x00000000, //
    0x8000c131, 0x00000000, 0x3008000c, 0x00000000, 0x80000001, 0x00010200, 0xe0100000, 0x00000000, //
    0x00100040, 0x0705a660, 0x06100604, 0x000000fc, 0x00132231, 0x080c0000, 0xea00070c, 0x00000000, //
    0x00100069, 0x09058220, 0x02100504, 0x00000002, 0x00101940, 0x09050220, 0x02100904, 0x00000214, //
    0x80000001, 0x00010200, 0x30100000, 0x00000000, 0x00132331, 0x00000000, 0xfa08090c, 0x0000080c, //
    0x800c0031, 0x00000004, 0x3020000c, 0x00000000};
/** A loop that lanes leave after i % 1024 turns. */
static const u32 PROGRAM_LOOP[] = {
    0x00100061, 0x03050120, 0x00100104, 0x00000000, 0x80000069, 0x04058220, 0x02000014, 0x00000006, //
    0x00101940, 0x03050220, 0x02100304, 0x00000404, 0x00101965, 0x05058220, 0x02100304, 0x000003ff, //
    0x00100061, 0x06054220, 0x00000000, 0x00000000, 0x00100061, 0x07050220, 0x00100304, 0x00000000, //
    0x00101970, 0x00010220, 0x42100604, 0x00100504, 0x04100028, 0x0000c000, 0x00000040, 0x00000040, //
    0x00100040, 0x06058220, 0x02100604, 0x00000001, 0x00101967, 0x08050220, 0x02100704, 0x00100604, //
    0x00101940, 0x07050220, 0x02100704, 0x00100804, 0x00100027, 0x00004000, 0x00000000, 0xffffffb0, //
    0x00100069, 0x09058220, 0x02100304, 0x00000002, 0x00101940, 0x09050220, 0x02100904, 0x00000214, //
    0x00132131, 0x00000000, 0xfa08090c, 0x0000070c, 0x800c0031, 0x00000004, 0x3020000c, 0x00000000};
/**
 * Each lane writes two numbers to its thread's part of scratch memory, i to memory (as nobody asked for that page before, threads stop there
 * at first, and it's the CPU that has to find the numbers), and then what they add up to: to[i] = i * 2 + (i ^ 0x5555).
 */
static const u32 PROGRAM_SCRATCH[] = {
    0x00100061, 0x03050120, 0x00100104, 0x00000000, 0x80000069, 0x04058220, 0x02000014, 0x00000006, //
    0x00101940, 0x03050220, 0x02100304, 0x00000404, 0x80000065, 0x05058220, 0x02000054, 0xfffffc00, //
    0x80001968, 0x10218220, 0x02000504, 0x00000004, 0x00100065, 0x06058220, 0x02100304, 0x0000000f, //
    0x00101969, 0x06058220, 0x02100604, 0x00000002, 0x00101940, 0x07058220, 0x02100604, 0x00000040, //
    0x00100069, 0x08058220, 0x02100304, 0x00000001, 0x00100067, 0x09058220, 0x02100304, 0x00005555, //
    0x80000901, 0x00010000, 0x00000000, 0x00000000, 0x00112031, 0x00020200, 0xfa08060c, 0x0400080c, //
    0x00112131, 0x00020200, 0xfa08070c, 0x0400090c, 0x00100069, 0x0a058220, 0x02100304, 0x00000002, //
    0x00101940, 0x0a050220, 0x02100a04, 0x00000214, 0x80000001, 0x00010000, 0x20000000, 0x00000000, //
    0x00132231, 0x00000000, 0xfa080a0c, 0x0000030c, 0x80000001, 0x00010000, 0x20000000, 0x00000000, //
    0x00100061, 0x08054220, 0x00000000, 0x00000000, 0x00100061, 0x09054220, 0x00000000, 0x00000000, //
    0x00132331, 0x080e0200, 0xfa00060c, 0x04000000, 0x00132431, 0x090e0200, 0xfa00070c, 0x04000000, //
    0x80000001, 0x00010000, 0x30000000, 0x00000000, 0x00100040, 0x0b050220, 0x02100804, 0x00100904, //
    0x00132531, 0x00000000, 0xfa080a0c, 0x00000b0c, 0x800c0031, 0x00000004, 0x3020000c, 0x00000000};

static int checks, failures;
#define OK(good, ...)            \
  do {                           \
    checks++;                    \
    if (!(good)) {               \
      if (failures++ < 20) {     \
        printf("gpu: ");         \
        printf(__VA_ARGS__);     \
        printf("\n");            \
      }                          \
    }                            \
  } while (0)

// ---------------------------------------------------------- memory, commands

static struct job job = {.engine = CCS0, .who = "ccs0"};
static bool command(const u32 *words, u32 n) {
  enum result r = render_command(c, &job, words, n);
  while (r == MORE) r = render_command(c, &job, words, n);
  return r == DONE;
}
enum { CODE = 0x100000, STATES = 0x200000, FROM = 0x10000000, TO = 0x20000000, SCRATCH = 0x50000000 };
/** The surface that scratch memory is, by its number, and each thread's part of it. */
enum { SCRATCH_STATE = 2, SCRATCH_EACH = 1024 };
static void state(void) {
  u32 w[22] = {OP_SBA << 16 | 20};
  put(w, SBA_InstructionBaseAddressModifyEnable, 1);
  put(w, SBA_InstructionBaseAddress, CODE);
  put(w, SBA_SurfaceStateBaseAddressModifyEnable, 1);
  put(w, SBA_SurfaceStateBaseAddress, STATES);
  command(w, 22);
  u32 p[4] = {OP_POOL << 16 | 2}, f[6] = {OP_CFE << 16 | 4};
  put(f, CFE_ScratchSpaceBuffer, SCRATCH_STATE);
  command(p, 4);
  command(f, 6);
}
/** Groups of four threads with 16 lanes, places in the group along X alone. */
static bool walk(u32 kernel, const u32 groups[3], u32 from, u32 to, bool shares) {
  u32 w[40] = {OP_CW << 16 | 38};
  u32 *const b = &w[1], *const id = &b[18];
  put(b, CWB_SIMDSize, 1);
  put(b, CWB_MessageSIMD, 1);
  put(b, CWB_EmitLocal, 1);
  put(b, CWB_GenerateLocalID, 1);
  put(b, CWB_EmitInlineParameter, 1);
  put(b, CWB_ExecutionMask, 0xffff);
  put(b, CWB_LocalXMaximum, 63);
  put(b, CWB_ThreadGroupIDXDimension, groups[0]);
  put(b, CWB_ThreadGroupIDYDimension, groups[1]);
  put(b, CWB_ThreadGroupIDZDimension, groups[2]);
  put(b, CWB_InlineData_0, from);
  put(b, CWB_InlineData_1, to);
  put(id, ID_KernelStartPointer, kernel);
  put(id, ID_NumberOfThreadsInGPGPUThreadGroup, 4);
  if (shares) {
    put(id, ID_SharedLocalMemorySize, 1);
    put(id, ID_NumberOfBarriers, 1);
  }
  return command(w, 40);
}

static const u32 ADD[] = {
#include "gpu/add.spv.h"
};
static bool adds(const struct gpu_ask *a, struct gpu_made *m) { return a->bytes == sizeof PROGRAM_ADD && stand_in(a, m, ADD, COUNT(ADD)); }

// ---------------------------------------------------------------- the tests

static const char *name;
static struct gpu *open_gpu(bool (*translate)(const struct gpu_ask *, struct gpu_made *)) {
  if (c->gpu != NULL) gpu_free(c->gpu);
  gpu_translate = translate;
  c->o.gpu = true;
  c->o.gpu_name = name;
  c->gpu_none = false;
  struct gpu *const g = gpu_of(c);
  if (g != NULL) g->always = true;
  return g;
}
static void close_gpu(void) {
  if (c->gpu != NULL) {
    OK(gpu_device_mistakes(c->gpu->d) == 0, "Vulkan was used wrongly, %u times", gpu_device_mistakes(c->gpu->d));
    gpu_free(c->gpu);
  }
  c->o.gpu = false;
}
enum { N = 512 * 1024, KERNELS = 4 };
static const struct {
  const char *name;
  const u32 *words;
  u32 bytes;
  bool shares;
  /** Lanes it's tried with. */
  u32 lanes;
} KERNEL[KERNELS] = {{"add", PROGRAM_ADD, sizeof PROGRAM_ADD, false, N},
                     {"share", PROGRAM_SHARE, sizeof PROGRAM_SHARE, true, N},
                     {"loop", PROGRAM_LOOP, sizeof PROGRAM_LOOP, false, N / 16},
                     {"scratch", PROGRAM_SCRATCH, sizeof PROGRAM_SCRATCH, false, N}};
static u64 root, from_at, to_at;
static u32 *to_words(void) { return (u32 *)(void *)vram(c, to_at, N * 4, "the test"); }
static u32 *wanted[KERNELS];
/** Groups along X, as the programs count only those. */
static bool run(u32 k, u32 threads_n) {
  const u32 groups[3] = {threads_n / 4, 1, 1};
  return walk(k * PAGE, groups, FROM, TO, KERNEL[k].shares);
}
static u32 wrong(u32 k, u32 lanes) {
  const u32 *const to = to_words();
  u32 n = 0;
  for (u32 i = 0; i < lanes; i++) n += to[i] != wanted[k][i];
  return n;
}
static double seconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/** What the CPU makes of each program: all the others are to be the same. */
static void by_the_cpu(void) {
  c->o.gpu = false;
  for (u32 k = 0; k < KERNELS; k++) {
    memset(to_words(), 0xee, N * 4);
    OK(run(k, KERNEL[k].lanes / 16), "%s: a fault, on the CPU", KERNEL[k].name);
    wanted[k] = malloc(N * 4);
    memcpy(wanted[k], to_words(), N * 4);
  }
  const u32 *const from = (const u32 *)(const void *)vram(c, from_at, 4, "the test");
  OK(wanted[0][1000] == (from[1000] ^ 1007) && wanted[1][64 * 5 + 3] == 64 * 5 + 60 && wanted[3][1000] == 2000 + (1000 ^ 0x5555), "the programs don't do what they should");
}
static void all(const char *what, bool (*translate)(const struct gpu_ask *, struct gpu_made *), u32 kernels, bool stop) {
  struct gpu *const g = open_gpu(translate);
  for (int turn = 0; turn < 3; turn++)
    for (u32 k = 0; k < kernels; k++) {
      memset(to_words(), 0xee, N * 4);
      const u64 ended = g->ended, stopped = g->stopped, lost = g->lost, dispatches = g->dispatches;
      const double began = seconds();
      const u32 lanes = KERNEL[k].lanes;
      OK(run(k, lanes / 16), "%s, %s: a fault", what, KERNEL[k].name);
      if (getenv("TIMES") != NULL)
        printf("%s, %s: %.2f ms, %llu dispatches, %llu threads ended, %llu stopped, %llu lost\n", what, KERNEL[k].name, (seconds() - began) * 1000,
               (unsigned long long)(g->dispatches - dispatches), (unsigned long long)(g->ended - ended),
               (unsigned long long)(g->stopped - stopped), (unsigned long long)(g->lost - lost));
      OK(wrong(k, lanes) == 0, "%s, %s: %u of %u numbers aren't the CPU's", what, KERNEL[k].name, wrong(k, lanes), lanes);
      const u64 did = g->ended - ended + g->stopped - stopped;
      // (Some are the CPU's, as they're looked at closely; the first time some may want pages they don't get.)
      if (translate != gpu_code) OK(did >= lanes / 16 * 9 / 10, "%s, %s: only %llu of %u threads were on the GPU", what, KERNEL[k].name, (unsigned long long)did, lanes / 16);
      if (translate != gpu_code) OK(stop ? g->ended == ended : g->stopped == stopped, "%s, %s: threads don't end as they should", what, KERNEL[k].name);
    }
}
/** The page tables change between dispatches, and what's told of pages that are written. */
static void tables(void) {
  struct gpu *const g = open_gpu(adds);
  OK(run(0, 1024), "tables: a fault");
  OK(run(0, 1024) && wrong(0, 1024 * 16) == 0, "tables: it isn't right to begin with");
  // Pages of `to` elsewhere, in another order: and nothing's written where they were.
  const u64 other = take(16 * PAGE, PAGE);
  u64 was[16];
  memset(to_words(), 0xee, 16 * PAGE);
  for (u32 p = 0; p < 16; p++) {
    u64 *const e = entry(root, TO + p * PAGE, false);
    was[p] = *e;
    *e = (other + (15 - p) * (u64)PAGE) | NEAR | WRITABLE;
  }
  tlb_forget(c, ONES, 0, ~0ull);
  OK(run(0, 1024), "tables: a fault after they changed");
  for (u32 p = 0; p < 16; p++)
    OK(memcmp(vram(c, other + (15 - p) * (u64)PAGE, PAGE, "the test"), &wanted[0][p * 1024], PAGE) == 0, "tables: page %u went elsewhere", p);
  OK(to_words()[0] == 0xeeeeeeee && to_words()[16 * 1024 - 1] == 0xeeeeeeee, "tables: written to where they had been");
  for (u32 p = 0; p < 16; p++) *entry(root, TO + p * PAGE, false) = was[p];
  tlb_forget(c, ONES, 0, ~0ull);
  // An entry of the PAT that says "compressed": written pages are, others aren't.
  poke(c, 0x4808, peek(c, 0x4808) | BIT(9));
  for (u32 p = 0; p < 64; p++) *entry(root, TO + p * PAGE, false) |= 2 << 3;
  tlb_forget(c, ONES, 0, ~0ull);
  const u64 ended = g->ended;
  OK(run(0, 1024) && wrong(0, 1024 * 16) == 0, "tables: not right by a PAT entry that compresses");
  OK(g->ended > ended + 900, "tables: the GPU left that to the CPU");
  OK(vram_is_compressed(c, to_at) && vram_is_compressed(c, to_at + 15 * PAGE) && !vram_is_compressed(c, to_at + 16 * PAGE),
     "tables: what was written isn't told as the CPU's writes are");
  for (u32 p = 0; p < 64; p++) *entry(root, TO + p * PAGE, false) = was[0] - (to_at & ~(u64)(PAGE - 1)) + (to_at + p * (u64)PAGE);
  tlb_forget(c, ONES, 0, ~0ull);
  vram_compressed(c, to_at, 64 * PAGE, false);
}
/** Where nothing is mapped, and where nothing may be written: a fault, and the GPU goes on being of use. */
static void faults(void) {
  struct gpu *const g = open_gpu(adds);
  OK(run(0, 1024), "faults: a fault too early");
  const u32 groups[3] = {256, 1, 1};
  OK(!walk(0, groups, 0x70000000, TO, false), "faults: none where nothing's mapped");
  u64 *const e = entry(root, TO + 5 * PAGE, false);
  *e &= ~(u64)WRITABLE;
  tlb_forget(c, ONES, 0, ~0ull);
  OK(!run(0, 1024), "faults: none where nothing may be written");
  *e |= WRITABLE;
  tlb_forget(c, ONES, 0, ~0ull);
  const u64 ended = g->ended;
  OK(run(0, 1024) && wrong(0, 1024 * 16) == 0 && g->ended > ended + 900, "faults: it isn't right afterwards");
}
/** Memory of the guest's, page by page in an order of its own; and then it's gone. */
static void guests(void) {
  struct gpu *const g = open_gpu(adds);
  enum { PAGES = 1024 };
  const int fd = memfd_create("guest", MFD_CLOEXEC);
  OK(fd >= 0 && ftruncate(fd, PAGES * PAGE) == 0, "guests: no memory");
  u8 *const here = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  // (By an entry of the PAT that's coherent with the CPU's caches.)
  poke(c, 0x4804, peek(c, 0x4804) | 3);
  const u32 master = 6;
  config_write(c, 4, &master, 2);
  for (int turn = 0; turn < 2; turn++) {
    OK(guest_map(c, 0x40000000, PAGES * PAGE, 0, dup(fd), true) == 0, "guests: it isn't mapped");
    for (u64 p = 0; p < PAGES; p++) *entry(root, 0x30000000 + p * PAGE, false) = (0x40000000 + (p * 37 + (u64)turn) % PAGES * PAGE) | 1 << 3 | 3;
    tlb_forget(c, ONES, 0, ~0ull);
    memset(here, 0, PAGES * PAGE);
    const u32 groups[3] = {PAGES * 1024 / 64, 1, 1};
    const u64 ended = g->ended;
    OK(walk(0, groups, FROM, 0x30000000, false), "guests: a fault");
    u32 bad = 0;
    for (u64 p = 0; p < PAGES; p++) {
      const u32 *const page = (const u32 *)(const void *)(here + (p * 37 + (u64)turn) % PAGES * PAGE);
      const u32 *const from = (const u32 *)(const void *)vram(c, from_at, 4, "the test");
      for (u32 i = 0; i < 1024 && p * 1024 + i < N; i++) bad += page[i] != (from[p * 1024 + i] ^ ((u32)p * 1024 + i + 7));
    }
    OK(bad == 0, "guests: %u numbers are wrong", bad);
    OK(g->ended > ended + PAGES * 32, "guests: the GPU left it to the CPU");
    OK(guest_unmap(c, 0x40000000, PAGES * PAGE, false) == 0, "guests: it isn't let go of");
    OK(!walk(0, groups, FROM, 0x30000000, false), "guests: no fault though it's gone");
  }
  munmap(here, PAGES * PAGE);
  close(fd);
}
/** What's read is copied: and copies are what memory was at the last flush, at the least. */
static void copies(void) {
  struct gpu *const g = open_gpu(adds);
  gpu_table_eager(g->table);
  u32 *const from = (u32 *)(void *)vram(c, from_at, 4 * MIB, "the test");
  for (int turn = 0; turn < 4; turn++) {
    memset(to_words(), 0xee, N * 4);
    const u32 flush[6] = {0};
    render_flush(c, &job, flush[0], flush[1]);
    for (u32 i = (u32)turn; i < N; i += 5000) from[i] += 0x01010101;
    OK(run(0, N / 16), "copies: a fault");
    u32 bad = 0;
    for (u32 i = 0; i < N; i++) bad += to_words()[i] != (from[i] ^ (i + 7));
    OK(bad == 0, "copies: %u numbers are wrong", bad);
  }
  OK(gpu_table_copied(g->table) >= 2 * MIB && gpu_table_copied(g->table) < 16 * MIB, "copies: %llu KiB were copied", (unsigned long long)gpu_table_copied(g->table) / 1024);
  // What's read is what's written: there's no copy of that.
  const u32 groups[3] = {N / 64, 1, 1};
  u32 *const before = malloc(N * 4);
  for (int turn = 0; turn < 2; turn++) {
    memcpy(before, to_words(), N * 4);
    OK(walk(0, groups, TO, TO, false), "copies: a fault, in place");
    u32 bad = 0;
    for (u32 i = 0; i < N; i++) bad += to_words()[i] != (before[i] ^ (i + 7));
    OK(bad == 0, "copies: %u numbers are wrong in place", bad);
  }
  free(before);
  for (int turn = 0; turn < 4; turn++)
    for (u32 i = (u32)turn; i < N; i += 5000) from[i] -= 0x01010101;
}
/** The GPU goes away in the middle: the CPU does it all, and that's all that's to be seen of it. */
static void lost(void) {
  struct gpu *const g = open_gpu(stops);
  for (u32 k = 0; k < KERNELS; k++) {
    if (k == 1) gpu_device_lose(g->d, "the test says so");
    memset(to_words(), 0xee, N * 4);
    const u32 lanes = KERNEL[k].lanes;
    OK(run(k, lanes / 16) && wrong(k, lanes) == 0, "lost: %s isn't right", KERNEL[k].name);
    OK((gpu_of(c) != NULL) == (k == 0), "lost: it isn't known that it is");
  }
}
/** Threads that stop have written to a scratch memory that isn't the guest's: whoever goes on with them needs what's in it. */
static void scratch(void) {
  struct gpu *const g = c->gpu;
  const u64 ended = g->ended;
  OK(run(3, 1024) && wrong(3, 1024 * 16) == 0, "scratch: it isn't right to begin with");
  OK(g->ended > ended + 900, "scratch: the GPU left that to the CPU");
  // (Pages it may write now, and couldn't: it stops there.)
  for (int turn = 0; turn < 2; turn++) {
    for (u32 p = 0; p < 16; p++) *entry(root, TO + p * PAGE, false) ^= WRITABLE;
    tlb_forget(c, ONES, 0, ~0ull);
    const u64 stopped = g->stopped;
    memset(to_words(), 0xee, N * 4);
    const bool good = run(3, 1024);
    if (turn == 0) OK(!good, "scratch: no fault where nothing may be written");
    else OK(good && wrong(3, 1024 * 16) == 0, "scratch: %u numbers are wrong of threads that went on here", wrong(3, 1024 * 16));
    if (getenv("TIMES") != NULL) printf("scratch: %llu threads stopped\n", (unsigned long long)(g->stopped - stopped));
  }
}
/** Without being told to always, whatever it decides. */
static void rule(void) {
  struct gpu *const g = open_gpu(adds);
  g->always = false;
  for (int turn = 0; turn < 12; turn++) {
    memset(to_words(), 0xee, N * 4);
    OK(run(0, N / 16) && wrong(0, N) == 0, "the rule: %u numbers are wrong", wrong(0, N));
    // (So that the program's there for some of them.)
    usleep(5000);
  }
}

int main(int n, char **args) {
  name = getenv("GPU") != NULL ? getenv("GPU") : "llvmpipe";
  char why[200];
  struct gpu_device *const d = gpu_device_open(name, why, sizeof why);
  if (d == NULL) {
    printf("gpu: left out: %s\n", why);
    return 0;
  }
  gpu_device_close(d);
  if (getenv("LOUD") == NULL) c->o.monitor = MONITOR_NONE;
  c->o.shaders = SHADERS_SOME;
  card_new(c);
  root = take(PAGE, PAGE);
  job.space = (struct space){root, 1};
  const u64 code = take(KERNELS * PAGE, PAGE);
  from_at = take(4 * MIB, 2 * MIB);
  to_at = take(4 * MIB, 2 * MIB) + 0;
  for (u32 k = 0; k < KERNELS; k++) memcpy(vram(c, code + k * PAGE, PAGE, "the test"), KERNEL[k].words, KERNEL[k].bytes);
  map(root, CODE, code, KERNELS * PAGE, NEAR);
  // What's read is of large pages, what's written of small ones.
  for (u64 at = 0; at < 4 * MIB; at += 2 * MIB) *entry(root, FROM + at, true) = (from_at + at) | 0x80 | NEAR;
  map(root, TO, to_at, 4 * MIB, NEAR | WRITABLE);
  map(root, SCRATCH, take(MIB, PAGE), MIB, NEAR | WRITABLE);
  const u64 states = take(PAGE, PAGE);
  map(root, STATES, states, PAGE, NEAR);
  u32 *const own = (u32 *)(void *)vram(c, states + SCRATCH_STATE * 64, 64, "the test");
  own[0] = (u32)TYPE_SCRATCH << 29;
  own[3] = SCRATCH_EACH - 1;
  own[8] = SCRATCH;
  u32 *const from = (u32 *)(void *)vram(c, from_at, 4 * MIB, "the test");
  for (u32 i = 0, x = 1; i < MIB; i++) from[i] = x = x * 1664525 + 1013904223;
  state();

  by_the_cpu();
  all("stop", stops, KERNELS, true);
  all("add", adds, 1, false);
  tables();
  faults();
  guests();
  copies();
  rule();
  lost();
  all("translated", gpu_code, KERNELS, false);
  scratch();
  close_gpu();
  printf("gpu: %d checks, %d failed\n", checks, failures);
  return failures == 0 ? 0 : 1;
}

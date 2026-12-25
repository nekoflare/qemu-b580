// The math unit of the host's GPU in place of eu_math.c's, for the CPU's way
// of doing shaders: linked with a test (gpu_math-render_replay, see the
// Makefile), it has 1/x and the like be to the last bit what a translated
// shader on that GPU has. Whatever is still different between the two isn't
// rounding then, but somebody's mistake.
//
//   MATH=NAME       the device; without it nothing's changed
//   MATH_KEPT=FILE  what it said is kept there for the next time, so that it's
//                   seldom asked (a file with holes, which looks huge); with
//                   this alone the device isn't touched, and has to have been
//   SAMPLER=cpu     messages to the sampler stop on the device: what filters
//                   round is the CPU's then, too
//
// Results are asked of the device by the translator's own code, for 65536
// numbers at a time that differ in their lower half, when the first of them
// is wanted.
#include "../src/gpu_code.h"
#include "../src/gpu_device.h"
#include "../src/gpu_sampler.h"
#include "eu_encode.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <xmmintrin.h>

void __real_eu_math16(enum math f, float *to, const float *from);
float __real_eu_math(enum math f, float x, float y);

enum { NUMBERS = 1 << 16, ASKING = NUMBERS / 16, KEEPS = 2, MATHS_ALL = 16 };
static struct {
  struct gpu_device *d;
  struct gpu_buffer near, back;
  struct gpu_pipeline *p[MATHS_ALL][KEEPS];
  struct gpu_made made[MATHS_ALL][KEEPS];
  pthread_mutex_t lock;
  int kept;
} it = {.lock = PTHREAD_MUTEX_INITIALIZER, .kept = -1};
/** By function, whether denormals are kept, and the upper half of x: NUMBERS results. */
static u32 *_Atomic known[MATHS_ALL][KEEPS][1 << 16];

static struct operand grf(u32 nr, bool to) { return (struct operand){.file = GRF, .type = F, .nr = (u8)nr, .vstride = !to, .width = 1, .hstride = to}; }
/** r6 = f(r4), and then something that a thread stops at. */
static struct gpu_pipeline *program(enum math f, bool keeps) {
  u32 code[16] = {0}, sources;
  struct inst i = {.op = OP_MATH, .bytes = 16, .lanes = 16, .function = (u8)f, .sources = 1};
  i.form = (u8)eu_form(OP_MATH, &sources);
  i.dst = grf(6, true);
  i.src[0] = grf(4, false);
  i.src[1] = (struct operand){.file = ARF, .type = F, .nr = A_NULL << 4, .vstride = 1, .width = 1};
  eu_encode(&i, code);
  struct inst s = {.op = OP_SEND, .form = FORM_SEND, .bytes = 16, .sources = 2, .lanes = 16, .function = TO_SAMPLER, .descriptor = 1u << 25};
  s.dst = s.src[1] = (struct operand){.file = ARF, .type = UD, .nr = A_NULL << 4, .hstride = 1};
  s.src[0] = (struct operand){.file = GRF, .type = UD, .nr = 6};
  eu_encode(&s, code + 4);
  s.function = TO_GATEWAY, s.ends = s.no_mask = true, s.lanes = 8, s.descriptor = 0x02000010;
  eu_encode(&s, code + 8);
  const struct gpu_ask ask = {.code = (const u8 *)code, .bytes = 48, .grfs = 128, .lanes = 16, .cr0 = keeps ? CR_KEEP_F : 0, .given = {{GPU_THREAD, 4, 1}}, .can = gpu_device_can(it.d)};
  struct gpu_made *const m = &it.made[f][keeps];
  if (!gc_make(&ask, m, 0)) {
    fprintf(stderr, "gpu_math: %s\n", m->why);
    exit(3);
  }
  struct gpu_pipeline *const p = gpu_pipeline_new(it.d, m->words, m->count, m->subgroup, NULL, 0);
  free(m->words);
  return p;
}
enum { GIVEN = ASKING * 16, HOWS = 0, LEFTS = 0x8000, REGISTERS_AT = LEFTS + ASKING * 256 };
static const u32 *ask_device(enum math f, bool keeps, u32 upper) {
  pthread_mutex_lock(&it.lock);
  u32 *all = atomic_load(&known[f][keeps][upper]);
  // (In the file each block is behind a word that says it's there.)
  enum { BLOCK = NUMBERS * 4 + PAGE };
  const u64 at = (((u64)f * KEEPS + keeps) << 16 | upper) * BLOCK;
  u32 there = 0;
  if (all == NULL && it.kept < 0 && getenv("MATH_KEPT") != NULL) it.kept = open(getenv("MATH_KEPT"), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (all == NULL && it.kept >= 0 && pread(it.kept, &there, 4, (off_t)at) == 4 && there == 1) {
    all = malloc(NUMBERS * 4);
    if (pread(it.kept, all, NUMBERS * 4, (off_t)(at + PAGE)) != NUMBERS * 4) fprintf(stderr, "gpu_math: $MATH_KEPT is cut off\n"), exit(3);
    atomic_store(&known[f][keeps][upper], all);
  }
  if (all == NULL) {
    if (it.d == NULL) {
      char why[200];
      if (getenv("MATH") == NULL) fprintf(stderr, "gpu_math: $MATH_KEPT doesn't have function %u of %04x0000 on\n", f, upper), exit(3);
      it.d = gpu_device_open(getenv("MATH"), why, sizeof why);
      if (it.d == NULL || !gpu_buffer_new(it.d, &it.near, MIB, GPU_FAR) || !gpu_buffer_new(it.d, &it.back, 16 * MIB, GPU_FAR)) {
        fprintf(stderr, "gpu_math: there's no %s: %s\n", getenv("MATH"), why);
        exit(3);
      }
    }
    struct gpu_pipeline **const p = &it.p[f][keeps];
    if (*p == NULL) *p = program(f, keeps);
    const struct gpu_made *const m = &it.made[f][keeps];
    u32 each = 0, place = 0;
    for (u32 r = 0; r < GRFS; r++) {
      const bool kept = m->kept[r / 64] >> r % 64 & 1;
      if (r < 6) place += kept;
      each += kept;
    }
    struct gpu_start *const starts = it.near.map;
    for (u32 t = 0; t < ASKING; t++) starts[t] = (struct gpu_start){.lanes = 0xffff, .number = t};
    for (u32 n = 0; n < NUMBERS; n++) ((u32 *)(void *)((u8 *)it.near.map + GIVEN))[n] = upper << 16 | n;
    memset(it.back.map, 0, REGISTERS_AT);
    const struct gpu_push push = {.threads = ASKING, .budget = 10, .starts = it.near.at, .given = {it.near.at + GIVEN}, .hows = it.back.at + HOWS, .lefts = it.back.at + LEFTS, .registers = it.back.at + REGISTERS_AT};
    u64 number = 0;
    if (gpu_begin(it.d)) {
      gpu_dispatch(it.d, *p, &push, sizeof push, (ASKING * m->of_thread + m->invocations - 1) / m->invocations);
      number = gpu_submit(it.d);
    }
    if (number == 0 || !gpu_wait(it.d, number, NULL)) {
      fprintf(stderr, "gpu_math: the device didn't do it\n");
      exit(3);
    }
    all = malloc(NUMBERS * 4);
    for (u32 t = 0; t < ASKING; t++) {
      const struct gpu_left *const left = (const struct gpu_left *)(const void *)((const u8 *)it.back.map + LEFTS) + t;
      if (((const u32 *)it.back.map)[t] != GPU_STOPPED || left->ip != 16)
        fprintf(stderr, "gpu_math: thread %u ended as %u at %x\n", t, ((const u32 *)it.back.map)[t], left->ip), exit(3);
      memcpy(all + 16 * t, (const u8 *)it.back.map + REGISTERS_AT + (t * each + place) * 64, 64);
    }
    there = 1;
    if (it.kept >= 0 && (pwrite(it.kept, all, NUMBERS * 4, (off_t)(at + PAGE)) != NUMBERS * 4 || pwrite(it.kept, &there, 4, (off_t)at) != 4)) fprintf(stderr, "gpu_math: $MATH_KEPT can't be written\n"), exit(3);
    atomic_store(&known[f][keeps][upper], all);
  }
  pthread_mutex_unlock(&it.lock);
  return all;
}
static bool wanted(enum math f) {
  static int state;
  if (state == 0) state = getenv("MATH") != NULL || getenv("MATH_KEPT") != NULL ? 1 : -1;
  return state > 0 && (f == M_INV || f == M_SQRT || f == M_RSQ || f == M_LOG || f == M_EXP || f == M_SIN || f == M_COS || f == M_RSQRTM);
}
void __wrap_eu_math16(enum math f, float *to, const float *from) {
  if (!wanted(f)) {
    __real_eu_math16(f, to, from);
    return;
  }
  // (Of denormals cr0 is known by the host's own modes.)
  const bool keeps = (_mm_getcsr() & 0x8000) == 0;
  u32 x[16], y[16];
  memcpy(x, from, 64);
  for (u32 n = 0; n < 16; n++) {
    const u32 *all = atomic_load_explicit(&known[f][keeps][x[n] >> 16], memory_order_acquire);
    if (all == NULL) all = ask_device(f, keeps, x[n] >> 16);
    y[n] = all[x[n] & 0xffff];
  }
  memcpy(to, y, 64);
}
float __wrap_eu_math(enum math f, float x, float y) {
  if (!wanted(f)) return __real_eu_math(f, x, y);
  float from[16], to[16];
  for (u32 n = 0; n < 16; n++) from[n] = x;
  __wrap_eu_math16(f, to, from);
  return to[0];
}
struct gpu_pipeline *__real_gpu_sampling_of(struct gpu_samplers *s, const struct gpu_message *m, const u64 *kept, struct gpu_sampling *to);
struct gpu_pipeline *__wrap_gpu_sampling_of(struct gpu_samplers *s, const struct gpu_message *m, const u64 *kept, struct gpu_sampling *to) {
  return getenv("SAMPLER") != NULL ? NULL : __real_gpu_sampling_of(s, m, kept, to);
}
__attribute__((constructor)) static void begins(void) {
  // (What's translated for the CPU has 1/x and roots written out.)
  if (getenv("MATH") != NULL || getenv("MATH_KEPT") != NULL) eu_ways.jit = NOT_TRANSLATED;
}

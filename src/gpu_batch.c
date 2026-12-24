// Many threads of one program on the host's GPU at once: what they begin with
// goes there, a dispatch or some, and what's left of them comes back. A thread
// that wanted a page the table doesn't have is begun anew once it's there, if
// it says that it can be; one that stopped is made one of the CPU's again
// (gpu_batch_thread()), which goes on with it from where it was.
//
// A dispatch is to take some milliseconds and no more, as the desktop's own
// drawing waits for it, and so do the guest's accesses to registers: how many
// threads are begun at once is by how long the last ones took.
#include "gpu_run.h"
#include <stdlib.h>
#include <string.h>

enum {
  /** How long a dispatch is to take, in ns, and how much larger one may be than the one before. */
  WANTED = 4000000,
  GROWS = 4,
  /** Threads of a program's first dispatch. */
  SCOUTS = 512,
  THREADS_MOST = 1 << 18,
  NEAR_MOST = 64 << 20,
  FAR_MOST = 192 << 20,
  /** How often what wanted pages is begun anew. */
  ROUNDS = 16,
  BUDGET_MOST = 1 << 16,
};

static u64 aligned(u64 n) { return (n + 63) & ~63ull; }
/** What the buffers have to have, with where everything is in them, if b isn't NULL. */
static void sizes(const struct gpu *g, const struct gpu_program *p, struct gpu_batch *b, u32 threads, u64 *near, u64 *far) {
  const struct gpu_ask *const a = &p->ask;
  const u32 group = a->group != 0 ? a->group : 1;
  u64 n = 0, f = 0;
  struct gpu_push *const push = b != NULL ? &b->push : NULL;
  u8 *const near_map = g->near.map, *const far_map = g->far.map;
  if (b != NULL) {
    push->starts = g->near.at + n;
    b->starts = (struct gpu_start *)(void *)(near_map + n);
  }
  n = aligned(n + threads * sizeof(struct gpu_start));
  for (int i = 0; i < GPU_GIVEN; i++) {
    const struct gpu_given *const v = &a->given[i];
    if (b != NULL) {
      push->given[i] = v->count != 0 ? g->near.at + n : 0;
      b->given[i] = v->count != 0 ? near_map + n : NULL;
    }
    n += (u64)v->count * GRF_BYTES * (v->per == GPU_THREAD ? threads : v->per == GPU_PLACE ? group : 1);
  }
  if (b != NULL) {
    push->hows = g->far.at + f;
    b->hows = (const u32 *)(void *)(far_map + f);
  }
  f = aligned(f + threads * 4ull);
  if (b != NULL) {
    push->lefts = g->far.at + f;
    b->lefts = (const struct gpu_left *)(void *)(far_map + f);
  }
  f = aligned(f + threads * sizeof(struct gpu_left));
  if (b != NULL) {
    push->registers = g->far.at + f;
    b->registers = far_map + f;
  }
  f += (u64)threads * p->kept * GRF_BYTES;
  if (b != NULL) {
    push->slm = g->far.at + f;
    b->slm = far_map + f;
  }
  if (a->slm != 0) f += (u64)(threads / group) * a->slm;
  *near = n;
  *far = f;
}
static bool room(struct gpu *g, struct gpu_buffer *b, u64 size, enum gpu_home home) {
  if (b->size >= size) return true;
  u64 n = MIB;
  while (n < size) n *= 2;
  gpu_buffer_free(g->d, b);
  return gpu_buffer_new(g->d, b, n, home);
}

u32 gpu_batch_most(const struct gpu *g, const struct gpu_program *p) {
  const u32 group = p->ask.group != 0 ? p->ask.group : 1;
  u64 near, far, n = THREADS_MOST;
  sizes(g, p, NULL, 1024 * group, &near, &far);
  if (n * near / (1024 * group) > NEAR_MOST) n = (u64)NEAR_MOST * 1024 * group / near;
  if (n * far / (1024 * group) > FAR_MOST) n = (u64)FAR_MOST * 1024 * group / far;
  const u64 grown = p->last == 0 ? SCOUTS : (u64)p->last * GROWS;
  if (n > grown) n = grown;
  if (p->gpu > 0 && (double)n * (double)p->gpu > WANTED) n = (u64)(WANTED / (double)p->gpu);
  if (n < group) n = group;
  return (u32)(n / group * group);
}
bool gpu_batch_new(struct gpu *g, struct gpu_batch *b) {
  u64 near, far;
  sizes(g, b->program, NULL, b->threads, &near, &far);
  if (!room(g, &g->near, near, GPU_NEAR) || !room(g, &g->far, far, GPU_FAR)) {
    gpu_is_lost(g);
    return false;
  }
  sizes(g, b->program, b, b->threads, &near, &far);
  return true;
}

/** Whether pages that threads stopped at are in the table now: at least one that they want. */
static bool pages(struct gpu *g, const struct gpu_batch *b, struct worker *w, u32 *again) {
  u64 seen[64] = {0};
  bool more = false;
  *again = 0;
  for (u32 n = 0; n < b->threads; n++) {
    const u32 how = b->hows[n];
    if (how == GPU_AGAIN) ++*again;
    else if (how != GPU_STOPPED) continue;
    const struct gpu_left *const l = &b->lefts[n];
    if (l->why != GPU_PAGE && l->why != GPU_SURFACE) continue;
    const bool surface = l->why == GPU_SURFACE;
    const u64 what = surface ? l->address << 8 | 2 : (l->address & 0xffffffffffffull) / PAGE * 4 + (l->more & 1) * 2 + 1;
    const u32 i = (u32)(what * 0x9e3779b1u >> 20) % COUNT(seen);
    if (seen[i] == what) continue;
    seen[i] = what;
    if (surface) more |= gpu_surface_want(g->surfaces, w, b->shader, l->address);
    else more |= gpu_table_want(g->table, &w->x->job.space, l->address, l->more & 1);
  }
  return more;
}
bool gpu_batch_run(struct gpu *g, struct gpu_batch *b, struct worker *w) {
  struct gpu_program *const p = b->program;
  const struct space *const space = &w->x->job.space;
  const u32 group = p->ask.group != 0 ? p->ask.group : p->made.invocations / (p->made.of_thread != 0 ? p->made.of_thread : 1);
  const u32 groups = (b->threads + group - 1) / group;
  struct gpu_push *const push = &b->push;
  push->threads = b->threads;
  push->budget = p->budget;
  push->surfaces = b->shader->surfaces;
  push->bindless = b->shader->bindless;
  push->binding_table = b->shader->binding_table;
  push->general = 0;
  push->instructions = b->shader->instructions;
  push->dynamic = b->shader->dynamic;
  push->samplers = b->shader->samplers;
  memset((void *)(uintptr_t)b->hows, 0, b->threads * 4ull);
  u64 all = 0;
  u32 begun = b->threads, again = 0;
  for (u32 round = 0;; round++) {
    if (!gpu_table_ready(g->table, space, push)) return false;
    gpu_surfaces_ready(g->surfaces, w, push);
    u64 ns = 0;
    bool good = gpu_begin(g->d);
    if (good) {
      gpu_together(g->d);
      for (u32 first = 0; first < groups; first += 65535) {
        push->first = first;
        gpu_dispatch(g->d, p->pipeline, push, sizeof *push, groups - first < 65535 ? groups - first : 65535);
      }
      gpu_in_turn(g->d);
      gpu_table_after(g->table);
      good = gpu_wait(g->d, gpu_submit(g->d), &ns);
    }
    if (!good) {
      gpu_is_lost(g);
      return false;
    }
    gpu_table_written(g->table, w->x->job.who);
    gpu_table_spent(g->table, ns);
    g->dispatches++;
    g->ns += ns;
    all += ns;
    const bool more = pages(g, b, w, &again);
    // (How long one takes is by those that got anywhere: one that only wanted a page says nothing of that.)
    if (begun > again) {
      const float each = (float)ns / (float)(begun - again);
      p->gpu = p->gpu == 0 || each > p->gpu ? each : 0.75f * p->gpu + 0.25f * each;
      p->last = begun - again;
    }
    if (again == 0 || !more || round == ROUNDS || !pool_goes_on(w)) break;
    for (u32 n = 0; n < b->threads; n++)
      if (b->hows[n] != GPU_AGAIN) b->starts[n].lanes = 0;
    begun = again;
  }
  u32 ended = 0, stopped = 0, longs = 0;
  for (u32 n = 0; n < b->threads; n++) {
    const u32 how = b->hows[n];
    ended += how == GPU_ENDED;
    if (how != GPU_STOPPED && how != GPU_WAITS) continue;
    stopped++;
    longs += how == GPU_STOPPED && b->lefts[n].why == GPU_LONG;
  }
  g->ended += ended;
  g->stopped += stopped;
  g->lost += b->threads - ended - stopped;
  if (longs > 0 && all < WANTED && p->budget < BUDGET_MOST) p->budget *= 4;
  else if (all > 4ull * WANTED && p->budget > 64) p->budget /= 4;
  return true;
}

void gpu_batch_thread(const struct gpu_batch *b, u32 n, struct thread *t) {
  const struct gpu_program *const p = b->program;
  const struct gpu_left *const l = &b->lefts[n];
  const u8 *from = b->registers + (u64)n * p->kept * GRF_BYTES;
  for (u32 i = 0; i < 4; i++)
    for (u64 m = p->made.kept[i]; m != 0; m &= m - 1, from += GRF_BYTES) memcpy(t->grf[i * 64 + (u32)__builtin_ctzll(m)], from, GRF_BYTES);
  t->ip = l->ip;
  t->left = l->left;
  t->ran = l->ran;
  t->notified = l->barriers & 0xffff;
  memcpy(t->at, l->at, sizeof t->at);
  eu_resume(t, l->flags, l->address_register);
}

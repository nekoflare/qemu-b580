// Many threads of one program on the host's GPU at once: what they begin with
// goes there, a dispatch or some, and what's left of them comes back. A thread
// that wanted a page the table doesn't have is begun anew once it's there, if
// it says that it can be; one that stopped is made one of the CPU's again
// (gpu_batch_thread()), which goes on with it from where it was.
//
// A program that asks the sampler is a chain: its first module, then for each
// message a pipeline that carries it out for all threads, and the module that
// goes on behind it. All of it is one submission; whoever comes to a message
// again, in a loop, or was in want of something, goes through the chain again.
// What threads left lies in the GPU's memory then, and is copied in the end.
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
  /** Times that a program's links are gone through again within one submission, at most, and batches after which it's tried with one less. */
  TURNS_MOST = 7, TURNS_KEPT = 64,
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
  // (Where threads leave what the next module begins with.)
  const u64 leaves = p->links_n != 0 ? g->middle.at : g->far.at;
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
    push->hows = leaves + f;
    b->hows = (const u32 *)(void *)(far_map + f);
  }
  f = aligned(f + threads * 4ull);
  if (b != NULL) {
    push->lefts = leaves + f;
    b->lefts = (const struct gpu_left *)(void *)(far_map + f);
  }
  f = aligned(f + threads * sizeof(struct gpu_left));
  if (b != NULL) {
    push->registers = leaves + f;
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
  if (!room(g, &g->near, near, GPU_NEAR) || !room(g, &g->far, far, GPU_FAR) || (b->program->links_n != 0 && !room(g, &g->middle, far, GPU_NEAR))) {
    gpu_is_lost(g);
    return false;
  }
  sizes(g, b->program, b, b->threads, &near, &far);
  return true;
}

/** What's to be known of threads after a submission. */
struct progress {
  /** Those that are to begin anew, those at a message to the sampler that they can go on from, and all that did begin. */
  u32 again, linked, all;
  /** Something that some wanted is there now. */
  bool more;
};
/** Looks at all threads: what they stopped for the want of comes to be there, if it may. */
static struct progress look(struct gpu *g, const struct gpu_batch *b, struct worker *w) {
  struct gpu_program *const p = b->program;
  struct progress now = {0};
  struct {
    u64 what;
    bool there;
  } seen[64] = {0};
  for (u32 n = 0; n < b->threads; n++) {
    const u32 how = b->hows[n];
    now.all += how != GPU_LOST;
    if (how != GPU_AGAIN && how != GPU_STOPPED) continue;
    now.again += how == GPU_AGAIN;
    const struct gpu_left *const l = &b->lefts[n];
    struct gpu_link *link = NULL;
    for (u32 i = 0; i < p->links_n && how == GPU_STOPPED && link == NULL; i++)
      if (p->links[i].sampling.ip == l->ip) link = &p->links[i];
    if (l->why != GPU_PAGE && l->why != GPU_SURFACE) {
      now.linked += link != NULL && l->why == GPU_BY_CODE;
      continue;
    }
    const bool surface = l->why == GPU_SURFACE;
    const u64 what = surface ? l->address << 8 | 2 : (l->address & 0xffffffffffffull) / PAGE * 4 + (l->more & 1) * 2 + 1;
    const u32 i = (u32)(what * 0x9e3779b1u >> 20) % COUNT(seen);
    if (seen[i].what != what) {
      seen[i].what = what;
      seen[i].there = surface ? gpu_surface_want(g->surfaces, w, b->shader, l->address) : gpu_table_want(g->table, &w->x->job.space, l->address, l->more & 1);
      now.more |= seen[i].there;
    }
    now.linked += link != NULL && seen[i].there;
    if (surface && link != NULL) link->wanted = true;
  }
  return now;
}
/** The program's links, one after the other. */
static void chain(struct gpu *g, const struct gpu_batch *b, u32 groups) {
  const struct gpu_program *const p = b->program;
  struct gpu_push push = b->push;
  for (u32 i = 0; i < p->links_n; i++) {
    const struct gpu_link *const l = &p->links[i];
    struct gpu_sampling s = l->sampling;
    s.table = push.table;
    s.slots = push.slots;
    s.surfaces = push.surfaces;
    s.bindless = push.bindless;
    s.binding_table = push.binding_table;
    s.dynamic = push.dynamic;
    s.samplers = push.samplers;
    s.starts = push.starts;
    s.hows = push.hows;
    s.lefts = push.lefts;
    s.registers = push.registers;
    s.regions = push.regions;
    s.slots_n = push.slots_n;
    s.threads = push.threads;
    gpu_in_turn(g->d);
    gpu_together(g->d);
    for (s.first = 0; s.first < b->threads; s.first += 65535) gpu_dispatch(g->d, l->sampler, &s, sizeof s, b->threads - s.first < 65535 ? b->threads - s.first : 65535);
    if (l->goes_on == NULL) continue;
    gpu_in_turn(g->d);
    gpu_together(g->d);
    for (push.first = 0; push.first < groups; push.first += 65535)
      gpu_dispatch(g->d, l->goes_on, &push, sizeof push, groups - push.first < 65535 ? groups - push.first : 65535);
  }
}
/** One submission: threads from their start (`begins`), then the links. false: the GPU's lost, or there can't be a table. */
static bool go(struct gpu *g, struct gpu_batch *b, struct worker *w, u32 groups, bool begins, u64 far, u64 *ns) {
  struct gpu_program *const p = b->program;
  struct gpu_push *const push = &b->push;
  if (!gpu_table_ready(g->table, &w->x->job.space, push)) return false;
  gpu_surfaces_ready(g->surfaces, w, push);
  for (u32 i = 0; i < p->links_n; i++)
    if (p->links[i].wanted && p->links[i].slot < 240) gpu_surface_want_slot(g->surfaces, w, b->shader, p->links[i].slot);
  bool good = gpu_begin(g->d);
  if (good) {
    gpu_together(g->d);
    for (push->first = 0; begins && push->first < groups; push->first += 65535)
      gpu_dispatch(g->d, p->pipeline, push, sizeof *push, groups - push->first < 65535 ? groups - push->first : 65535);
    if (p->links_n != 0) {
      for (u32 n = 0; n <= p->turns; n++) chain(g, b, groups);
      gpu_in_turn(g->d);
      gpu_copy(g->d, &g->middle, 0, &g->far, 0, far);
    }
    gpu_in_turn(g->d);
    gpu_table_after(g->table);
    good = gpu_wait(g->d, gpu_submit(g->d), ns);
  }
  if (!good) {
    gpu_is_lost(g);
    return false;
  }
  gpu_table_written(g->table, w->x->job.who);
  gpu_table_spent(g->table, *ns);
  g->dispatches++;
  g->ns += *ns;
  return true;
}
bool gpu_batch_run(struct gpu *g, struct gpu_batch *b, struct worker *w) {
  struct gpu_program *const p = b->program;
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
  if (p->links_n != 0) memset(g->middle.map, 0, b->threads * 4ull);
  // (What's copied: how they ended, what they left, and their registers.)
  const u64 far = (u64)(b->registers - (const u8 *)g->far.map) + (u64)b->threads * p->kept * GRF_BYTES;
  u64 all = 0;
  u32 *lanes = NULL, begun = b->threads;
  bool begins = true;
  for (u32 round = 0;; round++) {
    u64 ns = 0;
    if (!go(g, b, w, groups, begins, far, &ns)) {
      free(lanes);
      return false;
    }
    all += ns;
    const struct progress now = look(g, b, w);
    // (How long one takes is by those that got anywhere: one that only wanted a page says nothing of that.)
    if (round == 0 && begun > now.again) {
      const float each = (float)ns / (float)(begun - now.again);
      p->gpu = p->gpu == 0 || each > p->gpu ? each : 0.75f * p->gpu + 0.25f * each;
      p->last = begun - now.again;
    }
    if (round == ROUNDS || !pool_goes_on(w)) break;
    if (now.again != 0 && now.more) {
      // Those begin anew, and no others: for as long as it takes, the others are none. (That memory is slow to read, but this is seldom.)
      if (lanes == NULL && (lanes = malloc(b->threads * sizeof *lanes)) != NULL)
        for (u32 n = 0; n < b->threads; n++) lanes[n] = b->starts[n].lanes;
      if (lanes == NULL) break;
      for (u32 n = 0; n < b->threads; n++) b->starts[n].lanes = b->hows[n] == GPU_AGAIN ? lanes[n] : 0;
      begins = true;
      continue;
    }
    if (lanes != NULL)
      for (u32 n = 0; n < b->threads; n++) b->starts[n].lanes = lanes[n];
    // (Some few are sooner done by the CPU.)
    begins = false;
    if (now.linked * 16ull < now.all || now.linked == 0) break;
    // They're in a loop, or something came to be there: if it's the loop, the next time it's done without coming back here.
    if (!now.more && p->turns < TURNS_MOST) p->turns++, p->turned = 0;
  }
  free(lanes);
  if (p->turns > 0 && ++p->turned == TURNS_KEPT) p->turns--, p->turned = 0;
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

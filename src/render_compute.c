// Compute: COMPUTE_WALKER and its indirect sibling, whose groups are spread
// over the host's threads. What a group's threads begin with is by Mesa's
// brw_thread_payload.cpp and jay; the walker's fields by anv's
// genX_cmd_compute.c.
//
// With --gpu worker 0 gives groups to the host's GPU, many at a time, while the
// others go on with those after them; and what the GPU doesn't bring to its end
// (gpu.h says why that may be) all of them finish from where it stopped.
#include "gpu_run.h"
#include "render.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/** Shared local memory by its field: xe2_slm_allocation_size_table (intel_compute_slm.c). In KiB. */
static const u16 SLM[16] = {0, 1, 2, 4, 8, 16, 32, 64, 24, 48, 96, 128, 192, 256, 384, 0};

struct dispatch {
  struct context *x;
  const u32 *body;
  struct shader shader;
  /** Threads of a group, and lanes of a thread. */
  u32 threads, lanes, slm;
  /** Groups: from where, how many, and which is next. */
  u32 from[3], groups[3];
  u64 all;
  _Atomic u64 next;
  _Atomic u64 ran;
  /** The GPU's part. The program; NULL: there's none. The CPU isn't to work beside it (atomics). */
  struct gpu *gpu;
  struct gpu_program *program;
  _Atomic bool alone;
  /** Worker 0 is still at batches, which may leave the others something. */
  _Atomic bool batching;
  /** Its groups that the CPU is to finish, by their places in the batch, which begins with group `batch_first`: the next, and how many aren't done. */
  struct gpu_batch batch;
  u64 batch_first;
  u32 *rest;
  _Atomic u32 rest_next, rest_n, rest_left;
};
/** A worker's threads, for a group at a time, which it keeps from one dispatch to the next. */
struct group {
  struct user user;
  struct dispatch *d;
  struct thread *threads;
  u32 room;
  u8 *slm;
  /** How many of its threads came to the barrier; how many are there yet. */
  u32 came, running;
};
static struct group groups[WORKERS];

static bool gateway(struct card *c, struct thread *t, const struct message *m) {
  struct group *g = t->of;
  if (m->ends) return true;
  if ((m->descriptor & 7) != 4) {
    say(c, UNKNOWN, "%s: a compute shader's message %u to the gateway isn't known (4 is a barrier)", t->job->who, m->descriptor & 7);
    return false;
  }
  if (!on(&g->d->body[18], ID_NumberOfBarriers))
    say(c, WRONG, "%s: a compute shader comes to a barrier, and its interface descriptor says there are none (Number Of Barriers): the card hangs",
        t->job->who);
  if (++g->came == g->d->threads) {
    g->came = 0;
    for (u32 i = 0; i < g->d->threads; i++) g->threads[i].notified++;
  }
  return true;
}

/** A lane's place in its group, by its number: the order the walker goes in. */
static void local(const struct dispatch *d, u32 n, u32 to[3]) {
  const u32 *b = d->body;
  const u32 size[3] = {(u32)get(b, CWB_LocalXMaximum) + 1, (u32)get(b, CWB_LocalYMaximum) + 1, (u32)get(b, CWB_LocalZMaximum) + 1};
  static const u8 orders[8][3] = {{0, 1, 2}, {0, 2, 1}, {1, 0, 2}, {1, 2, 0}, {2, 0, 1}, {2, 1, 0}, {0, 1, 2}, {0, 1, 2}};
  const u8 *order = orders[get(b, CWB_WalkOrder)];
  for (int i = 0; i < 3; i++) {
    to[order[i]] = n % size[order[i]];
    n /= size[order[i]];
  }
}

/** Lanes that run of a group's thread. */
static u32 lanes_of(const struct dispatch *d, u32 i) {
  const u32 every = d->lanes == 32 ? ~0u : (1u << d->lanes) - 1;
  return i == d->threads - 1 ? (u32)get(d->body, CWB_ExecutionMask) & every : every;
}
/** What r0 has besides what's every thread's. */
static void first_register(const struct dispatch *d, u32 *r, const u32 id[3], u32 i) {
  r[0] = (u32)get(d->body, CWB_IndirectDataStartAddress);
  r[1] = id[0];
  r[2] = (i & 0xff) | d->threads << 24;
  r[6] = id[1];
  r[7] = id[2];
}
static void group_id(const struct dispatch *d, u64 n, u32 id[3]) {
  const u64 row = n / d->groups[0];
  id[0] = d->from[0] + (u32)(n % d->groups[0]);
  id[1] = d->from[1] + (u32)(row % d->groups[1]);
  id[2] = d->from[2] + (u32)(row / d->groups[1]);
}
/** Makes the threads of a group; watched: the first is to be looked at closely. */
static void group_begin(struct worker *w, struct group *g, const u32 id[3], bool watched) {
  struct dispatch *d = g->d;
  const u32 *b = d->body;
  const u32 emits = (u32)get(b, CWB_EmitLocal);
  const bool in_line = on(b, CWB_EmitInlineParameter);
  for (u32 i = 0; i < d->threads; i++) {
    struct thread *t = thread_begin(w, &g->threads[i], &d->shader, (u32)w->n * d->threads + i, lanes_of(d, i));
    t->of = g;
    t->gateway = gateway;
    t->slm = g->slm;
    t->slm_bytes = d->slm;
    t->watched = watched && i == 0;
    first_register(d, grf_words(t, 0), id, i);
    u32 at = 1;
    for (u32 axis = 0; axis < 3; axis++) {
      if (!(emits >> axis & 1)) continue;
      u16 ids[LANES] = {0};
      for (u32 lane = 0; lane < d->lanes; lane++) {
        u32 place[3];
        local(d, i * d->lanes + lane, place);
        ids[lane] = (u16)place[axis];
      }
      eu_give(t, at, 0, ids, sizeof ids);
      grf_given(t, at++, 1);
    }
    if (in_line) {
      eu_give(t, at, 0, &b[CWB_InlineData_0 / 32 % 256], 32);
      grf_given(t, at++, 1);
    }
  }
  g->came = 0;
  g->running = d->threads;
}
/** They take turns: each runs until it ends or waits for the others. */
static bool group_go(struct worker *w, struct group *g) {
  struct dispatch *d = g->d;
  while (g->running > 0) {
    bool moved = false;
    for (u32 i = 0; i < d->threads; i++) {
      struct thread *t = &g->threads[i];
      if (t->ended) continue;
      const u64 before = t->ran;
      bool waits;
      if (!thread_run(w, t, &waits)) return false;
      moved |= t->ran != before || !waits;
      if (!waits) {
        t->ended = true;
        g->running--;
      }
    }
    if (!moved && g->running > 0) {
      say(w->x->c, WRONG, "%s: %u of the %u threads of a compute shader's group came to a barrier, the others ended without it: those wait for ever, and "
                          "GuC resets the engine",
          w->x->job.who, g->came, d->threads);
      pool_fault(w, 0, false, "a barrier that not all threads of a group come to");
      return false;
    }
  }
  atomic_fetch_add(&d->ran, d->threads * d->lanes);
  return true;
}
static u64 clock_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000000000 + (u64)t.tv_nsec;
}
/** Until somebody else has got further. */
static void doze(void) {
  const struct timespec t = {.tv_nsec = 20000};
  nanosleep(&t, NULL);
}
static bool group_run(struct worker *w, struct group *g, u64 n, bool watched) {
  struct dispatch *const d = g->d;
  // (Not of those that are looked at closely, which takes twenty times as long, and there may be few others.)
  const bool counts = d->program != NULL && !watched;
  const u64 began = counts ? clock_ns() : 0;
  u32 id[3];
  group_id(d, n, id);
  group_begin(w, g, id, watched);
  if (!group_go(w, g)) return false;
  // (How long the CPU takes: for whether the GPU is worth it.)
  if (counts) {
    const float now = (float)(clock_ns() - began) / (float)d->threads, was = atomic_load_explicit(&d->program->cpu, memory_order_relaxed);
    atomic_store_explicit(&d->program->cpu, was == 0 ? now : was + (now - was) / 32, memory_order_relaxed);
  }
  return true;
}

// ---------------------------------------------------------------- the GPU's

/** Of so many groups one is the CPU's, whose first thread is looked at closely, as of any shader's threads one in so many is. */
static u32 watched_each(const struct dispatch *d) { return most(EU_WATCHED_EACH / d->threads, 1); }
static u32 how_of(const struct gpu_batch *b, u32 n) { return b->hows == NULL ? GPU_LOST : b->hows[n]; }
/** Whether group k of a batch is the CPU's from the start. */
static bool cpus_own(const struct dispatch *d, u32 k) {
  return d->program->watches && (k % watched_each(d) == 0 || d->program->begun + k * d->threads < EU_WATCHED_FIRST);
}
/** Goes on with a group that the GPU had, from wherever its threads are. */
static bool group_finish(struct worker *w, struct group *g, u32 k) {
  struct dispatch *const d = g->d;
  const struct gpu_batch *const b = &d->batch;
  const u32 first = k * d->threads;
  bool begun = false;
  for (u32 i = 0; i < d->threads; i++) begun |= how_of(b, first + i) != GPU_LOST && how_of(b, first + i) != GPU_AGAIN;
  if (!begun) return group_run(w, g, d->batch_first + k, cpus_own(d, k));
  u32 id[3];
  group_id(d, d->batch_first + k, id);
  group_begin(w, g, id, false);
  for (u32 i = 0; i < d->threads; i++) {
    struct thread *const t = &g->threads[i];
    const u32 how = b->hows[first + i];
    if (how == GPU_ENDED) {
      t->ended = true;
      g->running--;
    } else if (how == GPU_STOPPED || how == GPU_WAITS) {
      gpu_batch_thread(b, first + i, w, t);
      g->came += b->lefts[first + i].barriers >> 16;
    }
  }
  if (d->slm != 0) memcpy(g->slm, b->slm + (u64)k * d->slm, d->slm);
  return group_go(w, g);
}
/** Does what's there of that: any worker. false: the draw's to be given up. */
static bool rest_run(struct worker *w, struct group *g) {
  struct dispatch *const d = g->d;
  for (;;) {
    u32 n = atomic_load(&d->rest_next);
    do
      if (n >= atomic_load(&d->rest_n)) return true;
    while (!atomic_compare_exchange_weak(&d->rest_next, &n, n + 1));
    const bool good = pool_goes_on(w) && group_finish(w, g, d->rest[n]);
    atomic_fetch_sub(&d->rest_left, 1);
    if (!good) return false;
  }
}
/** What the groups from n on begin with. */
static void batch_fill(struct dispatch *d, u64 n, u32 groups_n) {
  struct gpu_batch *const b = &d->batch;
  for (u32 k = 0; k < groups_n; k++) {
    u32 id[3];
    group_id(d, n + k, id);
    const bool cpus = cpus_own(d, k);
    for (u32 i = 0; i < d->threads; i++) {
      const u32 lanes = lanes_of(d, i), at = k * d->threads + i;
      b->starts[at] = (struct gpu_start){cpus ? 0 : lanes, lanes, lanes, gpu_batch_number(b, at)};
      u32 r[GRF_BYTES / 4] = {0};
      r[3] = d->shader.r0_3;
      r[5] = d->shader.r0_5 | (at & 0x3ff);
      first_register(d, r, id, i);
      memcpy(b->given[0] + (u64)at * GRF_BYTES, r, sizeof r);
    }
  }
  // Which of the group's each lane is, is the same in all; and so is what the walker has for all.
  if (b->given[1] != NULL) {
    const u32 emits = (u32)get(d->body, CWB_EmitLocal);
    u8 *to = b->given[1];
    for (u32 i = 0; i < d->threads; i++)
      for (u32 axis = 0; axis < 3; axis++) {
        if (!(emits >> axis & 1)) continue;
        u16 ids[LANES] = {0};
        for (u32 lane = 0; lane < d->lanes; lane++) {
          u32 place[3];
          local(d, i * d->lanes + lane, place);
          ids[lane] = (u16)place[axis];
        }
        memcpy(to, ids, sizeof ids);
        to += GRF_BYTES;
      }
  }
  if (b->given[2] != NULL) memcpy(b->given[2], &d->body[CWB_InlineData_0 / 32 % 256], 32);
}
/** Worker 0's part: has the GPU do groups, a batch after the other, until there are none left or the CPU's as fast by itself. */
static void batches_run(struct worker *w, struct group *g) {
  struct dispatch *const d = g->d;
  struct gpu_program *const p = d->program;
  while (pool_goes_on(w)) {
    const u64 began = clock_ns(), next = atomic_load(&d->next);
    if (next >= d->all) return;
    u64 many = gpu_batch_most(d->gpu, p) / d->threads;
    // (In the end all are to be through at the same time: the GPU isn't given what the others would have done before it.)
    const float cpu = atomic_load(&p->cpu);
    if (!d->alone && p->whole > 0 && cpu > 0) {
      const double part = 1 / (double)p->whole, others = (pool_workers(w->pool) - 1) / (double)cpu;
      const u64 fair = (u64)((double)(d->all - next) * part / (part + others)) + 1;
      if (many > fair) many = fair;
    }
    const u64 n = atomic_fetch_add(&d->next, many);
    if (n >= d->all) return;
    if (many > d->all - n) many = d->all - n;
    d->batch = (struct gpu_batch){.program = p, .shader = &d->shader, .threads = (u32)many * d->threads};
    d->batch_first = n;
    const bool there = gpu_batch_new(d->gpu, &d->batch);
    if (there) batch_fill(d, n, (u32)many);
    if (there) gpu_batch_begin(d->gpu, &d->batch, w);
    const bool good = there && gpu_batch_end(d->gpu, &d->batch, w);
    // What's left of them is everybody's.
    u32 left = 0;
    u32 *const larger = realloc(d->rest, many * sizeof *d->rest);
    if (larger == NULL) {
      pool_fault(w, 0, false, "there's no memory for a list of groups");
      return;
    }
    d->rest = larger;
    for (u32 k = 0; k < many; k++) {
      bool done = there;
      for (u32 i = 0; i < d->threads && done; i++) done = how_of(&d->batch, k * d->threads + i) == GPU_ENDED;
      if (!done) d->rest[left++] = k;
    }
    atomic_fetch_add(&d->ran, (many - left) * d->threads * d->lanes);
    atomic_store(&d->rest_next, 0);
    atomic_store(&d->rest_left, left);
    atomic_store(&d->rest_n, left);
    if (!rest_run(w, g)) return;
    // (The others may still be at the last of them.)
    while (atomic_load(&d->rest_left) != 0) {
      if (!pool_goes_on(w)) return;
      doze();
    }
    atomic_store(&d->rest_n, 0);
    p->begun += many * d->threads;
    if (!good || !gpu_program_was(d->gpu, p, (u32)many * d->threads, clock_ns() - began)) return;
  }
}

static void groups_run(struct worker *w, void *arg) {
  struct dispatch *d = arg;
  struct group *g = &groups[w->n];
  g->user = (struct user){w, &d->shader};
  g->d = d;
  if (g->room < d->threads) {
    free(g->threads);
    g->threads = calloc(d->threads, sizeof *g->threads);
    g->room = g->threads == NULL ? 0 : d->threads;
  }
  if (g->slm == NULL) g->slm = calloc(384, 1024);
  if (g->threads == NULL || g->slm == NULL) {
    pool_fault(w, 0, false, "there's no memory for a group's threads");
    return;
  }
  if (w->n == 0 && d->program != NULL) {
    batches_run(w, g);
    atomic_store(&d->alone, false);
    atomic_store(&d->batching, false);
  }
  for (;;) {
    if (!pool_goes_on(w) || !rest_run(w, g)) return;
    // (While the GPU is at what the CPU mustn't be at, there's only what it leaves.)
    if (atomic_load(&d->alone)) {
      doze();
      continue;
    }
    const u64 n = atomic_fetch_add(&d->next, 1);
    if (n >= d->all) break;
    if (!group_run(w, g, n, false)) return;
  }
  // The last batch may still leave something.
  while (atomic_load(&d->batching)) {
    if (!pool_goes_on(w) || !rest_run(w, g)) return;
    doze();
  }
}

/** By an interface descriptor: what a compute shader's threads have in common. */
static bool shader_by(struct worker *w, struct dispatch *d) {
  struct context *x = w->x;
  const u32 *id = &d->body[18], *base = packet(&x->state, OP_SBA);
  struct shader *s = &d->shader;
  memset(s, 0, sizeof *s);
  s->kind = "compute shader";
  s->surfaces = get(base, SBA_SurfaceStateBaseAddress);
  s->bindless = get(base, SBA_BindlessSurfaceStateBaseAddress);
  s->dynamic = get(base, SBA_DynamicStateBaseAddress);
  s->instructions = get(base, SBA_InstructionBaseAddress) + get(id, ID_KernelStartPointer);
  s->binding_table = get(packet(&x->state, OP_POOL), POOL_BindingTablePoolBaseAddress) + get(id, ID_BindingTablePointer);
  s->r0_3 = (u32)get(id, ID_SamplerStatePointer);
  s->samplers = s->dynamic + s->r0_3;
  s->slots = (u32)get(id, ID_BindingTableEntryCount);
  s->r0_5 = (u32)get(packet(&x->state, OP_CFE), CFE_ScratchSpaceBuffer) << 10;
  s->cr0 = (on(id, ID_FloatingPointMode) ? 1 : 0) | (u32)get(id, ID_RoundingMode) << 4 | (on(id, ID_DenormMode) ? 0 : 0x80);
  if (on(id, ID_BTDMode)) {
    say(x->c, UNKNOWN, "%s: a compute shader starts others by bindless dispatch (ray tracing), which isn't there", x->job.who);
    return false;
  }
  return true;
}
/** Whether the GPU has the shader, and it's worth it: then `program` is there. */
static void to_gpu(struct worker *w, struct dispatch *d) {
  d->program = NULL;
  atomic_store(&d->batching, false);
  atomic_store(&d->alone, false);
  atomic_store(&d->rest_n, 0);
  d->gpu = gpu_of(w->x->c);
  if (d->gpu == NULL || w->x->c->o.shaders == SHADERS_ALL || d->all * d->threads > ONES) return;
  const u32 *const b = d->body;
  const u32 emits = (u32)__builtin_popcount((u32)get(b, CWB_EmitLocal));
  struct gpu_ask a = {.grfs = GRFS, .lanes = d->lanes, .cr0 = d->shader.cr0, .group = d->threads, .slm = d->slm, .barriers = on(&b[18], ID_NumberOfBarriers),
                      .given = {{GPU_THREAD, 0, 1}, {GPU_PLACE, 1, (u8)emits}, {GPU_ALL, (u8)(1 + emits), on(b, CWB_EmitInlineParameter)}}};
  const struct gpu_can *const can = gpu_device_can(d->gpu->d);
  if (a.slm > can->shared || a.group > can->invocations) return;
  d->program = gpu_program_of(d->gpu, w, &d->shader, &a);
  if (d->program == NULL) return;
  if (!gpu_program_worth(d->gpu, d->program, d->all * d->threads, (u32)pool_workers(w->pool))) {
    d->program = NULL;
    return;
  }
  d->program->watches = w->x->c->o.shaders == SHADERS_SOME;
  atomic_store(&d->batching, true);
  atomic_store(&d->alone, d->program->atomics || d->gpu->always);
}
static u32 clock_of(struct worker *w) { return (u32)gt_ticks(w->x->c); }
/** One dispatch, whose groups are filled in. */
static bool dispatch(struct worker *w, struct dispatch *d) {
  struct context *x = w->x;
  const u32 *b = d->body, *id = &b[18];
  const u32 began = clock_of(w);
  d->lanes = get(b, CWB_SIMDSize) == 2 ? 32 : 16;
  d->threads = (u32)get(id, ID_NumberOfThreadsInGPGPUThreadGroup);
  if (get(b, CWB_SIMDSize) == 0 || get(b, CWB_SIMDSize) == 3)
    say(x->c, WRONG, "%s: COMPUTE_WALKER has threads of SIMD size %u, which Xe2 doesn't have (1: 16 lanes, 2: 32)", x->job.who,
        (u32)get(b, CWB_SIMDSize));
  if (get(b, CWB_SIMDSize) != get(b, CWB_MessageSIMD))
    say(x->c, NOTE, "%s: COMPUTE_WALKER's Message SIMD is another than its SIMD size", x->job.who);
  if (d->threads == 0) {
    say(x->c, WRONG, "%s: COMPUTE_WALKER's interface descriptor has no threads in a group: the card hangs", x->job.who);
    return true;
  }
  const u32 field = (u32)get(id, ID_SharedLocalMemorySize);
  d->slm = SLM[least(field, 15)] * 1024u;
  if (field >= 15) say(x->c, WRONG, "%s: an interface descriptor's Shared Local Memory Size is %u, which is none", x->job.who, field);
  const u32 in_group = ((u32)get(b, CWB_LocalXMaximum) + 1) * ((u32)get(b, CWB_LocalYMaximum) + 1) * ((u32)get(b, CWB_LocalZMaximum) + 1);
  if (get(b, CWB_EmitLocal) != 0 && round_up(in_group, d->lanes) != d->threads * d->lanes)
    say(x->c, WRONG, "%s: COMPUTE_WALKER has groups of %u lanes by its local maximums, and %u threads of %u in its interface descriptor", x->job.who, in_group,
        d->threads, d->lanes);
  if (get(b, CWB_ExecutionMask) == 0)
    say(x->c, WRONG, "%s: COMPUTE_WALKER's Execution Mask is 0: the last thread of each group does nothing", x->job.who);
  if (!shader_by(w, d)) return true;
  d->all = (u64)d->groups[0] * d->groups[1] * d->groups[2];
  atomic_store(&d->next, 0);
  atomic_store(&d->ran, 0);
  to_gpu(w, d);
  const u64 since = clock_ns();
  const struct gpu was = d->gpu != NULL ? *d->gpu : (struct gpu){0};
  if (d->all == 1) groups_run(w, d);
  else if (d->all > 0) pool_all(w, groups_run, d);
  if (d->program != NULL && d->gpu->tells)
    fprintf(stderr, "%.3f %llu threads in groups of %u by a program of %u bytes: %.1f ms, by the CPU %.1f (%.0f ns a thread; the GPU %.0f); %llu dispatches, %.1f ms of the GPU's; %llu threads ended, "
            "%llu stopped, %llu were the CPU's\n",
            (double)now_ns(x->c) / 1e9, (unsigned long long)(d->all * d->threads), d->threads, d->program->ask.bytes, (double)(clock_ns() - since) / 1e6,
            (double)(d->all * d->threads) * (double)d->program->cpu / pool_workers(w->pool) / 1e6, (double)d->program->cpu, (double)d->program->whole,
            (unsigned long long)(d->gpu->dispatches - was.dispatches), (double)(d->gpu->ns - was.ns) / 1e6, (unsigned long long)(d->gpu->ended - was.ended),
            (unsigned long long)(d->gpu->stopped - was.stopped), (unsigned long long)(d->all * d->threads - (d->gpu->ended - was.ended) - (d->gpu->stopped - was.stopped)));
  if (!pool_goes_on(w)) return false;
  const u32 counter = ENGINE[x->engine].base + 0x290;
  const u64 now = (peek(x->c, counter) | (u64)peek(x->c, counter + 4) << 32) + d->ran;
  poke(x->c, counter, (u32)now);
  poke(x->c, counter + 4, (u32)(now >> 32));
  const u32 *post = &b[26];
  const u64 to = get(post, SYNC_DestinationAddress);
  if (get(post, SYNC_Operation) == 1) {
    const u64 v = get(post, SYNC_ImmediateData);
    reach_write(&w->reach, to, &v, 8);
  } else if (get(post, SYNC_Operation) == 3) {
    // Its start and end: the context's clock, and the card's, each time (anv_utrace_timestamp).
    const u32 v[4] = {began, began, clock_of(w), clock_of(w)};
    reach_write(&w->reach, to, v, 16);
  }
  return pool_goes_on(w);
}

void compute_run(struct worker *w, void *arg) {
  const struct request *q = arg;
  const u32 *p = q->words;
  struct context *x = w->x;
  struct card *c = x->c;
  const u32 base = ENGINE[x->engine].base;
  static struct dispatch d;
  d.x = x;
  eu_look(c);
  const bool many = p[0] >> 16 == OP_EID;
  d.body = &p[many ? 6 : 1];
  if (on(p, CW_PredicateEnable) && !(peek(c, base + 0x418) & 1)) return;
  if (!many) {
    const bool indirect = on(p, CW_IndirectParameterEnable);
    d.from[0] = (u32)get(d.body, CWB_ThreadGroupIDStartingX);
    d.from[1] = (u32)get(d.body, CWB_ThreadGroupIDStartingY);
    d.from[2] = (u32)get(d.body, CWB_ThreadGroupIDStartingZ);
    const u32 ends[3] = {indirect ? peek(c, base + 0x500) : (u32)get(d.body, CWB_ThreadGroupIDXDimension),
                         indirect ? peek(c, base + 0x504) : (u32)get(d.body, CWB_ThreadGroupIDYDimension),
                         indirect ? peek(c, base + 0x508) : (u32)get(d.body, CWB_ThreadGroupIDZDimension)};
    for (int i = 0; i < 3; i++) d.groups[i] = ends[i] > d.from[i] ? ends[i] - d.from[i] : 0;
    dispatch(w, &d);
    return;
  }
  u32 n = (u32)get(p, EID_MaxCount), said;
  if (on(p, EID_CountBufferIndirectEnable)) {
    if (!reach_read(&w->reach, get(p, EID_CountBufferAddress), &said, 4)) {
      pool_goes_on(w);
      return;
    }
    n = least(n, said);
  }
  for (u32 i = 0; i < n; i++) {
    d.from[0] = d.from[1] = d.from[2] = 0;
    if (!reach_read(&w->reach, get(p, EID_ArgumentBufferStartAddress) + i * 12ull, d.groups, 12)) break;
    if (!dispatch(w, &d)) break;
  }
  pool_goes_on(w);
}

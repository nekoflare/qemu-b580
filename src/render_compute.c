// Compute: COMPUTE_WALKER and its indirect sibling, whose groups are spread
// over the host's threads. What a group's threads begin with is by Mesa's
// brw_thread_payload.cpp and jay; the walker's fields by anv's
// genX_cmd_compute.c.
#include "render.h"
#include <stdatomic.h>
#include <stdlib.h>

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

static bool group_run(struct worker *w, struct group *g, const u32 id[3]) {
  struct dispatch *d = g->d;
  const u32 *b = d->body;
  const u32 emits = (u32)get(b, CWB_EmitLocal), last = (u32)get(b, CWB_ExecutionMask);
  const bool in_line = on(b, CWB_EmitInlineParameter);
  for (u32 i = 0; i < d->threads; i++) {
    const u32 every = d->lanes == 32 ? ~0u : (1u << d->lanes) - 1;
    struct thread *t = thread_begin(w, &g->threads[i], &d->shader, (u32)w->n * d->threads + i, i == d->threads - 1 ? last & every : every);
    t->of = g;
    t->gateway = gateway;
    t->slm = g->slm;
    t->slm_bytes = d->slm;
    u32 *r = grf_words(t, 0);
    r[0] = (u32)get(b, CWB_IndirectDataStartAddress);
    r[1] = id[0];
    r[2] = (i & 0xff) | d->threads << 24;
    r[6] = id[1];
    r[7] = id[2];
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
  // They take turns: each runs until it ends or waits for the others.
  g->came = 0;
  g->running = d->threads;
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
  for (u64 n; (n = atomic_fetch_add(&d->next, 1)) < d->all;) {
    if (!pool_goes_on(w)) return;
    const u64 row = n / d->groups[0];
    const u32 id[3] = {d->from[0] + (u32)(n % d->groups[0]), d->from[1] + (u32)(row % d->groups[1]), d->from[2] + (u32)(row / d->groups[1])};
    if (!group_run(w, g, id)) return;
  }
  pool_goes_on(w);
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
  if (d->all == 1) groups_run(w, d);
  else if (d->all > 0) pool_all(w, groups_run, d);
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

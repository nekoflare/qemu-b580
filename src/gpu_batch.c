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
//
// What threads leave lies in the GPU's memory. In the end what the CPU wants
// of it is put together there (src/gpu/pack.comp) and copied: of threads at
// their message to the render target, that's a few registers of dozens. Only
// if some stopped elsewhere all is copied, by a submission of its own.
//
// A dispatch is to take some milliseconds and no more, as the desktop's own
// drawing waits for it, and so do the guest's accesses to registers: how many
// threads are begun at once is by how long the last ones took.
#include "gpu_run.h"
#include <stdlib.h>
#include <string.h>

enum {
  /** How long a dispatch is to take, in ns, and how much larger one may be than the one before. */
  WANTED = 8000000,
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

static const u32 PACK[] = {
#include "gpu/pack.h"
};
struct gpu_pipeline *gpu_pack_new(struct gpu_device *d) {
  struct gpu_pipeline *const p = gpu_pipeline_new(d, PACK, COUNT(PACK), 0, NULL, 0);
  gpu_name(d, p, "pack");
  return p;
}
struct packing {
  u64 starts, hows, lefts, registers, briefs, wanted;
  u32 threads, kept, packed, ip[2], many[2];
  u8 places[2][32];
};

static u64 aligned(u64 n) { return (n + 63) & ~63ull; }
/**
 * What copies begin and end at multiples of. Measured on an Arc B580 by Mesa: 6 GB/s then, and 0.95 with two thirds of all other sizes (4 MiB
 * and 64 bytes, for one).
 */
enum { EVEN = 65536 };
static u64 evenly(u64 n) { return (n + EVEN - 1) & ~(u64)(EVEN - 1); }
/** Copies a part of `middle` to the same place in `far`, and what's beside it. */
static void take(struct gpu *g, const struct gpu_batch *b, u64 at, u64 bytes) {
  const u64 from = at & ~(u64)(EVEN - 1);
  if (bytes != 0) gpu_copy(g->d, &b->room->middle, from, &b->room->far, from, evenly(at + bytes) - from);
}
/** What the buffers have to have, with where everything is in them, if b isn't NULL. */
static void sizes(const struct gpu *g, const struct gpu_program *p, struct gpu_batch *b, u32 threads, u64 *near, u64 *far) {
  const struct gpu_ask *const a = &p->ask;
  const u32 group = a->group != 0 ? a->group : 1;
  u64 n = 0, f = 0;
  struct gpu_push *const push = b != NULL ? &b->push : NULL;
  const struct gpu_room none = {0}, *const r = b != NULL ? b->room : &none;
  u8 *const near_map = r->near.map, *const far_map = r->far.map;
  if (b != NULL) {
    push->starts = r->near.at + n;
    b->starts = (struct gpu_start *)(void *)(near_map + n);
  }
  n = aligned(n + threads * sizeof(struct gpu_start));
  for (int i = 0; i < GPU_GIVEN; i++) {
    const struct gpu_given *const v = &a->given[i];
    if (b != NULL) {
      push->given[i] = v->count != 0 ? r->near.at + n : 0;
      b->given[i] = v->count != 0 ? near_map + n : NULL;
    }
    n += (u64)v->count * GRF_BYTES * (v->per == GPU_THREAD ? threads : v->per == GPU_PLACE ? group : 1);
  }
  // What the CPU gets of all batches, and then what only some want. (Both buffers have the same places.)
  if (b != NULL) {
    push->hows = r->middle.at + f;
    b->hows = (const u32 *)(void *)(far_map + f);
  }
  f = aligned(f + threads * 4ull);
  if (b != NULL) b->briefs = (const struct gpu_brief *)(void *)(far_map + f);
  f = aligned(f + threads * sizeof(struct gpu_brief));
  if (b != NULL) b->wanted = far_map + f;
  f += (u64)threads * p->packed * GRF_BYTES;
  if (b != NULL) {
    push->lefts = r->middle.at + f;
    b->lefts = (const struct gpu_left *)(void *)(far_map + f);
  }
  f = aligned(f + threads * sizeof(struct gpu_left));
  if (b != NULL) {
    push->registers = r->middle.at + f;
    b->registers = far_map + f;
  }
  // (It's written there by shaders: no copy may come over it.)
  f = evenly(f + (u64)threads * p->kept * GRF_BYTES);
  if (b != NULL) {
    push->slm = r->far.at + f;
    b->slm = far_map + f;
  }
  if (a->slm != 0) f += (u64)(threads / group) * a->slm;
  *near = n;
  *far = evenly(f);
}
static bool larger(struct gpu *g, struct gpu_buffer *b, u64 size, enum gpu_home home) {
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
  if (p->scratch != 0 && n > (GPU_SCRATCH_MOST - 4 * MIB) / p->scratch) n = (GPU_SCRATCH_MOST - 4 * MIB) / p->scratch;
  if (p->gpu > 0 && (double)n * (double)p->gpu > WANTED) n = (u64)(WANTED / (double)p->gpu);
  if (n < group) n = group;
  return (u32)(n / group * group);
}
bool gpu_batch_new(struct gpu *g, struct gpu_batch *b) {
  u64 near, far;
  sizes(g, b->program, NULL, b->threads, &near, &far);
  struct gpu_room *const r = b->room = &g->rooms[b->which];
  b->number = 0;
  if (!larger(g, &r->near, near, GPU_NEAR) || !larger(g, &r->far, far, GPU_FAR) || !larger(g, &r->middle, far, GPU_NEAR) ||
      (b->program->scratch != 0 && !larger(g, &r->scratch, b->threads * (u64)b->program->scratch + 2 * MIB, GPU_NEAR))) {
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
    const struct gpu_brief *const l = &b->briefs[n];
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
/** The guest's address, as the thread takes it, of its scratch memory. It's 2 MiB from a multiple of that at the most. */
static u64 scratch_from(const struct gpu_batch *b, u32 n) { return b->program->scratch_at + gpu_batch_number(b, n) * (u64)b->program->scratch; }
/** One submission: threads from their start (`begins`), then the links. Its number is 0 if the GPU's lost, or there can't be a table. */
static void send(struct gpu *g, struct gpu_batch *b, struct worker *w, bool begins) {
  struct gpu_program *const p = b->program;
  struct gpu_push *const push = &b->push;
  const u32 group = p->ask.group != 0 ? p->ask.group : p->made.invocations / (p->made.of_thread != 0 ? p->made.of_thread : 1);
  const u32 groups = (b->threads + group - 1) / group;
  b->number = 0;
  if (!gpu_table_ready(g->table, w, &w->x->job.space, push)) return;
  if (p->scratch != 0 && !gpu_table_own(g->table, scratch_from(b, 0) & ~(2 * MIB - 1ull), &b->room->scratch, push)) return;
  gpu_surfaces_ready(g->surfaces, w, push);
  for (u32 i = 0; i < p->links_n; i++)
    if (p->links[i].wanted && p->links[i].slot < 240) gpu_surface_want_slot(g->surfaces, w, b->shader, p->links[i].slot);
  if (p->made.samples && p->ask.textures_n != 0)
    gpu_surfaces_bind(g->surfaces, w, gpu_device_can(g->d), g->table, b->shader, p->ask.textures, p->asked, p->ask.textures_n, (u64)b->threads * p->ask.lanes, push);
  if (!gpu_begin(g->d)) return;
  gpu_together(g->d);
  for (push->first = 0; begins && push->first < groups; push->first += 65535)
    gpu_dispatch(g->d, p->pipeline, push, sizeof *push, groups - push->first < 65535 ? groups - push->first : 65535);
  for (u32 n = 0; n <= p->turns && p->links_n != 0; n++) chain(g, b, groups);
  const u8 *const map = b->room->far.map;
  struct packing k = {push->starts, push->hows, push->lefts, push->registers, b->room->middle.at + (u64)((const u8 *)b->briefs - map), b->room->middle.at + (u64)(b->wanted - map),
                      b->threads, p->kept, p->packed, {p->finals[0].ip, p->finals[1].ip}, {p->finals[0].many, p->finals[1].many}, {{0}}};
  for (int n = 0; n < 2; n++) memcpy(k.places[n], p->finals[n].places, sizeof k.places[n]);
  gpu_in_turn(g->d);
  gpu_together(g->d);
  gpu_dispatch(g->d, g->pack, &k, sizeof k, (b->threads + 63) / 64);
  gpu_in_turn(g->d);
  gpu_together(g->d);
  take(g, b, push->hows - b->room->middle.at, b->threads * 4ull);
  take(g, b, k.briefs - b->room->middle.at, b->threads * sizeof(struct gpu_brief));
  take(g, b, k.wanted - b->room->middle.at, (u64)b->threads * p->packed * GRF_BYTES);
  gpu_in_turn(g->d);
  gpu_table_after(g->table);
  b->number = gpu_submit(g->d);
}
/** It's waited for. false: it's lost, or there was none. */
static bool landed(struct gpu *g, struct gpu_batch *b, struct worker *w, u64 *ns) {
  const u64 number = b->number;
  b->number = 0;
  // (The guest's accesses to registers go on meanwhile.)
  pool_aside(w);
  const bool good = number != 0 && gpu_wait(g->d, number, ns);
  pool_back(w);
  gpu_table_settle(g->table);
  if (!good) {
    if (gpu_device_lost(g->d) != NULL) gpu_is_lost(g);
    return false;
  }
  gpu_table_written(g->table, w->x->job.who);
  gpu_table_spent(g->table, *ns);
  g->dispatches++;
  g->ns += *ns;
  return true;
}
/** Which of the places that most threads come back from it's at; NULL: another. */
static const struct gpu_final *final_of(const struct gpu_batch *b, u32 n) {
  const struct gpu_program *const p = b->program;
  if (b->hows[n] != GPU_STOPPED || b->briefs[n].elsewhere != 0) return NULL;
  return b->briefs[n].ip == p->finals[0].ip ? &p->finals[0] : b->briefs[n].ip == p->finals[1].ip ? &p->finals[1] : NULL;
}
/** All that threads left, if some are somewhere else. */
static bool is_other(const struct gpu_batch *b, u32 n) { return (b->hows[n] == GPU_STOPPED || b->hows[n] == GPU_WAITS) && final_of(b, n) == NULL; }
static bool get_others(struct gpu *g, const struct gpu_batch *b, struct worker *w) {
  const struct gpu_program *const p = b->program;
  u32 n = 0;
  while (n < b->threads && !is_other(b, n)) n++;
  if (n == b->threads) return true;
  u32 last = b->threads - 1;
  while (!is_other(b, last)) last--;
  struct gpu_room *const r = b->room;
  u32 all = 0;
  if (p->scratch != 0) {
    if (r->whose_n < b->threads) {
      free(r->whose);
      r->whose = malloc((r->whose_n = b->threads) * sizeof *r->whose);
      if (r->whose == NULL) bug("no memory");
    }
    for (u32 k = n; k <= last; k++) r->whose[k] = is_other(b, k) ? all++ : ONES;
    if (!larger(g, &r->stopped, all * (u64)p->scratch, GPU_FAR)) {
      gpu_is_lost(g);
      return false;
    }
  }
  const u64 each = p->kept * (u64)GRF_BYTES, many = last + 1 - n;
  const u64 lefts = b->push.lefts - b->room->middle.at + n * sizeof(struct gpu_left), registers = b->push.registers - b->room->middle.at + n * each;
  u64 ns = 0;
  if (gpu_begin(g->d)) {
    gpu_together(g->d);
    take(g, b, lefts, many * sizeof(struct gpu_left));
    take(g, b, registers, many * each);
    for (u32 k = n; k <= last && all != 0; k++)
      if (r->whose[k] != ONES) gpu_copy(g->d, &r->scratch, scratch_from(b, k) - (scratch_from(b, 0) & ~(2 * MIB - 1ull)), &r->stopped, r->whose[k] * (u64)p->scratch, p->scratch);
    const u64 number = gpu_submit(g->d);
    pool_aside(w);
    const bool good = gpu_wait(g->d, number, &ns);
    pool_back(w);
    gpu_table_settle(g->table);
    if (good) {
      g->ns += ns;
      return true;
    }
  }
  gpu_is_lost(g);
  return false;
}
/** Nobody has what those that stopped left: they're to be done from their start. */
static void give_up(struct gpu_batch *b) {
  u32 *const hows = (u32 *)(uintptr_t)b->hows;
  for (u32 n = 0; n < b->threads; n++)
    if (hows[n] != GPU_ENDED) hows[n] = GPU_LOST;
}
void gpu_batch_begin(struct gpu *g, struct gpu_batch *b, struct worker *w) {
  struct gpu_push *const push = &b->push;
  push->threads = b->threads;
  push->budget = b->program->budget;
  push->surfaces = b->shader->surfaces;
  push->bindless = b->shader->bindless;
  push->binding_table = b->shader->binding_table;
  push->general = 0;
  push->instructions = b->shader->instructions;
  push->dynamic = b->shader->dynamic;
  push->samplers = b->shader->samplers;
  memset((void *)(uintptr_t)b->hows, 0, b->threads * 4ull);
  memset((u8 *)b->room->middle.map + (push->hows - b->room->middle.at), 0, b->threads * 4ull);
  send(g, b, w, true);
}
bool gpu_batch_end(struct gpu *g, struct gpu_batch *b, struct worker *w) {
  struct gpu_program *const p = b->program;
  u64 all = 0;
  u32 *lanes = NULL, begun = b->threads;
  bool begins = true;
  for (u32 round = 0;; round++) {
    u64 ns = 0;
    if (round > 0) send(g, b, w, begins);
    if (!landed(g, b, w, &ns)) {
      free(lanes);
      give_up(b);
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
  if (!get_others(g, b, w)) {
    give_up(b);
    return false;
  }
  u32 ended = 0, stopped = 0, longs = 0;
  for (u32 n = 0; n < b->threads; n++) {
    const u32 how = b->hows[n];
    ended += how == GPU_ENDED;
    if (how != GPU_STOPPED && how != GPU_WAITS) continue;
    stopped++;
    longs += how == GPU_STOPPED && b->briefs[n].why == GPU_LONG;
  }
  g->ended += ended;
  g->stopped += stopped;
  g->lost += b->threads - ended - stopped;
  if (longs > 0 && all < WANTED && p->budget < BUDGET_MOST) p->budget *= 4;
  else if (all > 2ull * WANTED && p->budget > 64) p->budget /= 4;
  return true;
}

void gpu_batch_thread(const struct gpu_batch *b, u32 n, struct worker *w, struct thread *t) {
  const struct gpu_program *const p = b->program;
  const struct gpu_final *const f = final_of(b, n);
  if (f != NULL) {
    const struct gpu_brief *const l = &b->briefs[n];
    for (u32 i = 0; i < f->many; i++) memcpy(t->grf[f->grfs[i]], b->wanted + ((u64)n * p->packed + i) * GRF_BYTES, GRF_BYTES);
    t->ip = l->ip;
    t->left = l->left;
    t->ran = t->notified = 0;
    for (u32 i = 0; i < LANES; i++) t->at[i] = l->ip;
    // (a0 isn't wanted there.)
    eu_resume(t, l->flags, (const u32[8]){0});
    return;
  }
  const struct gpu_left *const l = &b->lefts[n];
  const u8 *from = b->registers + (u64)n * p->kept * GRF_BYTES;
  for (u32 i = 0; i < 4; i++)
    for (u64 m = p->made.kept[i]; m != 0; m &= m - 1, from += GRF_BYTES) memcpy(t->grf[i * 64 + (u32)__builtin_ctzll(m)], from, GRF_BYTES);
  if (p->scratch != 0) {
    // (It goes on with a part of the guest's, as it's here.)
    reach_write(&w->reach, p->scratch_at + t->number * (u64)p->scratch, (const u8 *)b->room->stopped.map + b->room->whose[n] * (u64)p->scratch, p->scratch);
  }
  t->ip = l->ip;
  t->left = l->left;
  t->ran = l->ran;
  t->notified = l->barriers & 0xffff;
  memcpy(t->at, l->at, sizeof t->at);
  if (l->cr0 != 0 && l->cr0 != t->cr0) t->cr0 = l->cr0, t->root = t->ip;
  eu_resume(t, l->flags, l->address_register);
}

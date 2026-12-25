// Pixels' threads on the host's GPU. What's drawn is gone through three times:
//
//   gathered   Tiles are drawn as always (render_raster.c), but that threads
//              aren't run: what each begins with goes into a batch. Tests
//              that come before the shader are done here, in order.
//   shaded     The GPU runs them to their messages to the render target.
//   finished   Each tile's threads go on on the CPU, one after the other in the
//              order they were drawn in, with their depth, blending and all
//              that's written to targets.
//
// So what's written is as if they had been run one by one. A thread that comes
// back before its message runs on here from there.
//
// While the GPU works on one batch the next is gathered and the last one
// finished. Tests before the shader, if it has a say in them, see a depth
// buffer then that others are yet to write to: that lets too many pass (they're
// tested again when they're finished), but with some functions it would be too
// few, and then it's not done here.
#include "gpu_run.h"
#include "render_draw.h"
#include <stdio.h>
#include <stdlib.h>

enum {
  /** Threads that a worker takes for itself at a time, at most: so many times what one primitive may have in a tile. */
  TIMES = 5,
  NONE = ONES,
};
/** One that was gathered. */
struct pixel_thread {
  const struct prim *p;
  struct square q[8];
  u8 n, kernel;
  /** The tile's next. */
  u32 next;
};
struct pixels {
  struct gpu *gpu;
  /** The kernel the GPU has, and its program. The other one's threads, if there's another, are run here in their turn. */
  u32 kernel;
  struct gpu_program *program;
  /** Batches, two in turn; which of them is gathered, or finished. */
  struct half {
    struct gpu_batch batch;
    _Atomic u32 taken;
    u32 room;
    /** For each thread of the batch; those that aren't for the GPU, too, whose lanes are 0 there. */
    struct pixel_thread *threads;
    u32 threads_room;
    /** Each tile's first and last thread. */
    struct {
      u32 first, last;
    } *tiles;
    u32 tiles_room;
    u64 begins;
  } halves[2], *half;
  /** With which primitive each tile goes on. */
  u32 *from, tiles_n, from_room;
  /** Threads at most that a primitive has in a tile. Workers take TIMES as many at once for themselves, and what's left over has to be copied, too:
   *  so there are only as many of them as are worth it. */
  u32 most, workers;
  struct {
    /** Threads it has taken and not used, from here to there; and the tile it's at. */
    u32 at, end, tile;
  } worker[WORKERS];
};
/** (There's one draw at a time.) */
static struct pixels all;

// --------------------------------------------------------------- gathering

bool pixels_room(struct worker *w, struct draw *d) {
  struct pixels *const a = d->gathers;
  struct half *const h = a->half;
  u32 *const at = &a->worker[w->n].at, *const end = &a->worker[w->n].end;
  if (*end - *at >= a->most) return true;
  // (What's left over is for nobody.)
  for (u32 i = *at; i < *end; i++) h->batch.starts[i].lanes = 0;
  const u32 want = a->most * TIMES;
  *at = *end = 0;
  const u32 from = atomic_fetch_add(&h->taken, want);
  if (from > h->room || want > h->room - from) {
    for (u32 i = from; i < h->room; i++) h->batch.starts[i].lanes = 0;
    return false;
  }
  *at = from;
  *end = from + want;
  return true;
}
void pixels_add(struct worker *w, struct draw *d, const struct prim *p, const struct square *q, u32 n, u32 kernel) {
  struct pixels *const a = d->gathers;
  struct half *const h = a->half;
  u32 *const first = &h->tiles[a->worker[w->n].tile].first, *const last = &h->tiles[a->worker[w->n].tile].last;
  if (a->worker[w->n].at == a->worker[w->n].end) bug("a tile has more threads than there may be");
  const u32 i = a->worker[w->n].at++;
  struct pixel_thread *const one = &h->threads[i];
  one->p = p;
  memcpy(one->q, q, n * sizeof *q);
  one->n = (u8)n;
  one->kernel = (u8)kernel;
  one->next = NONE;
  if (*last == NONE) *first = i;
  else h->threads[*last].next = i;
  *last = i;

  struct gpu_batch *const b = &h->batch;
  // (Some are looked at closely, which is done here.)
  if (kernel != a->kernel || (b->program->watches && (i % EU_WATCHED_EACH == 0 || b->program->begun + i < EU_WATCHED_FIRST))) {
    b->starts[i].lanes = 0;
    return;
  }
  struct shading s;
  struct thread *const t = shade_new(w, d, p, one->q, n, kernel, &s);
  shade_given(w, t, &s);
  if (s.given > s.user.shader->start && s.user.shader->start > 0) {
    b->starts[i].lanes = 0;
    return;
  }
  b->starts[i] = (struct gpu_start){t->lanes, s.pixels, s.whole, gpu_batch_number(b, i)};
  const struct gpu_given *const g = b->program->ask.given;
  for (u32 k = 0; k < GPU_GIVEN; k++)
    if (g[k].count != 0 && g[k].per == GPU_THREAD) memcpy(b->given[k] + (u64)i * g[k].count * GRF_BYTES, t->grf[g[k].first], g[k].count * GRF_BYTES);
}
static void gather(struct worker *w, void *arg) {
  struct draw *const d = arg;
  struct pixels *const a = d->gathers;
  struct half *const h = a->half;
  a->worker[w->n].at = a->worker[w->n].end = 0;
  for (u32 n; (n = atomic_fetch_add(&d->next, 1)) < a->tiles_n;) {
    if (!pool_goes_on(w)) break;
    a->worker[w->n].tile = n;
    if (a->from[n] < d->batch.ready) a->from[n] = raster_tile(w, d, n, a->from[n]);
  }
  for (u32 i = a->worker[w->n].at; i < a->worker[w->n].end; i++) h->batch.starts[i].lanes = 0;
  raster_count(w, d);
  pool_goes_on(w);
}

// --------------------------------------------------------------- finishing

static void finish_thread(struct worker *w, struct draw *d, struct pixels *a, u32 i) {
  struct half *const h = a->half;
  struct pixel_thread *const one = &h->threads[i];
  const u32 how = one->kernel != a->kernel || h->batch.hows == NULL ? GPU_LOST : h->batch.hows[i];
  // What was drawn before it is in the depth buffer by now: some pixels wouldn't have been shaded.
  if (pixels_looks(d)) {
    u32 any = 0;
    for (u32 k = 0; k < one->n * 4u; k++) {
      struct square *const q = &one->q[k / 4];
      if (q->cover[k % 4] != 0) any |= q->cover[k % 4] = pixel_test(w, d, one->p, q->x + (i32)(k & 1), q->y + (i32)(k >> 1 & 1), q->cover[k % 4], NULL, NULL, false) != 0 ? q->cover[k % 4] : 0;
    }
    if (any == 0) return;
  }
  struct shading s;
  struct thread *const t = shade_new(w, d, one->p, one->q, one->n, one->kernel, &s);
  if (how == GPU_STOPPED) gpu_batch_thread(&h->batch, i, w, t);
  else if (how == GPU_ENDED) t->ended = true;
  else {
    shade_given(w, t, &s);
    const struct gpu_program *const p = h->batch.program;
    t->watched = p->watches && one->kernel == a->kernel && i % EU_WATCHED_EACH == 0;
  }
  shade_run(w, t, &s);
}
static void finish(struct worker *w, void *arg) {
  struct draw *const d = arg;
  struct pixels *const a = &all;
  const struct half *const h = a->half;
  for (u32 n; (n = atomic_fetch_add(&d->next, 1)) < a->tiles_n;)
    for (u32 i = h->tiles[n].first; i != NONE; i = h->threads[i].next) {
      if (!pool_goes_on(w)) break;
      finish_thread(w, d, a, i);
    }
  raster_count(w, d);
  pool_goes_on(w);
}
/** Tiles that aren't through, without the GPU. */
static void go_without(struct worker *w, void *arg) {
  struct draw *const d = arg;
  for (u32 n; (n = atomic_fetch_add(&d->next, 1)) < all.tiles_n;) {
    if (!pool_goes_on(w)) break;
    if (all.from[n] < d->batch.ready) all.from[n] = raster_tile(w, d, n, all.from[n]);
  }
  raster_count(w, d);
  pool_goes_on(w);
}

// ----------------------------------------------------------------- draws

/** The program of one of a draw's kernels, if the GPU has it. */
static struct gpu_program *program_of(struct gpu *g, struct worker *w, const struct draw *d, u32 kernel) {
  const struct shader *const ps = &d->ps[kernel];
  const u32 grows = (d->attributes * 4 + 4) / 5 * d->polygons[kernel], after = ps->start + ps->push_grfs;
  // (Where constants begin says how much lanes are given.)
  if (ps->start == 0 || after + grows > GRFS) return NULL;
  struct gpu_ask a = {.grfs = GRFS, .lanes = d->ps_wide[kernel] ? 32 : 16, .cr0 = ps->cr0,
                      .given = {{GPU_THREAD, 0, (u8)ps->start}, {GPU_ALL, (u8)ps->start, (u8)ps->push_grfs}, {GPU_THREAD, (u8)after, (u8)grows}}};
  return gpu_program_of(g, w, ps, &a);
}
static bool larger(void **at, u32 *room, u32 n, size_t each) {
  if (*room >= n) return true;
  void *const now = realloc(*at, n * each);
  if (now == NULL) return false;
  *at = now;
  *room = n;
  return true;
}
/** The next batch: as many of the tiles' threads as there's room for. false: there can't be one. */
static bool next_batch(struct worker *w, struct draw *d, struct half *h) {
  struct pixels *const a = &all;
  h->begins = pool_clock();
  h->room = most(gpu_batch_most(a->gpu, a->program), a->workers * a->most * TIMES);
  h->batch = (struct gpu_batch){.program = a->program, .shader = &d->ps[a->kernel], .threads = h->room, .which = (u32)(h - a->halves)};
  if (!larger((void **)&h->threads, &h->threads_room, h->room, sizeof *h->threads) || !larger((void **)&h->tiles, &h->tiles_room, a->tiles_n, sizeof *h->tiles) ||
      !gpu_batch_new(a->gpu, &h->batch))
    return false;
  if (h->batch.given[1] != NULL) memcpy(h->batch.given[1], d->ps[a->kernel].push, a->program->ask.given[1].count * GRF_BYTES);
  for (u32 n = 0; n < a->tiles_n; n++) h->tiles[n].first = h->tiles[n].last = NONE;
  atomic_store(&h->taken, 0);
  atomic_store(&d->next, 0);
  a->half = h;
  d->gathers = a;
  pool_some(w, gather, d, a->workers);
  d->gathers = NULL;
  h->batch.threads = least(atomic_load(&h->taken), h->room);
  a->gpu->gathering += pool_clock() - h->begins;
  return true;
}
static bool is_through(const struct draw *d) {
  for (u32 n = 0; n < all.tiles_n; n++)
    if (all.from[n] < d->batch.ready) return false;
  return true;
}
/** How much of it was gathered: 0 to 1. */
static double part_of(const struct draw *d) {
  u64 n = 0;
  for (u32 i = 0; i < all.tiles_n; i++) n += least(all.from[i], d->batch.ready);
  return (double)n / ((double)all.tiles_n * d->batch.ready);
}
/** How a draw goes, against the CPU: which would take `by_cpu` for all of it. */
struct pace {
  double by_cpu, part;
  u64 began, at;
};
/**
 * Whether the rest is better left to the CPU, by how long the last batch took. A draw that takes twenty times as long as it should, as some do, isn't
 * only slow: a guest's driver has the engine reset after a second. So the most that's lost in one is about as long as it takes the CPU.
 */
static bool falls_behind(struct pace *p, const struct draw *d) {
  const u64 now = pool_clock();
  const double part = part_of(d), all_so = part > p->part ? (double)(now - p->at) / (part - p->part) : 1e18, gone = (double)(now - p->began);
  p->part = part;
  p->at = now;
  return (all_so > p->by_cpu && gone > p->by_cpu) || (all_so > 3 * p->by_cpu && gone > p->by_cpu / 4 && gone > 5e6);
}
bool pixels_draw(struct worker *w, struct draw *d, i64 area, u32 tiles, float cost) {
  struct pixels *const a = &all;
  struct gpu *const g = gpu_of(w->x->c);
  if (g == NULL || w->x->c->o.shaders == SHADERS_ALL || !d->shades || d->fast_clear || d->resolves) return false;
  const u32 workers = (u32)pool_workers(w->pool);
  // (What the CPU does in no time isn't even looked up.)
  if (!g->always && (double)area * (double)cost / workers < GPU_TRIP) return false;
  if (pixels_looks(d) && d->depth.write && (d->bounds || (d->depth.test && d->depth.function == 6 /* not equal */))) return false;
  a->gpu = g;
  a->kernel = d->ps_there[0] && d->ps_there[1] ? d->ps_wide[1] : d->ps_there[1];
  struct gpu_program *const p = a->program = program_of(g, w, d, a->kernel);
  if (p == NULL) return false;
  atomic_store(&p->cpu, cost);
  if (!gpu_program_worth(g, p, (u64)area, workers)) return false;
  p->watches = w->x->c->o.shaders == SHADERS_SOME;
  const u32 lanes = d->ps_wide[a->kernel] ? 32 : 16;
  a->tiles_n = tiles;
  // (Of 32 squares together none may be left but some of the last thread's.)
  a->most = (TILE / 2 * TILE / 2 / 4 + 8) * (d->per_sample ? d->samples : 1);
  const i64 shares = 1 + area * (d->per_sample ? d->samples : 1) / lanes / (3 * a->most);
  a->workers = shares < workers ? (u32)shares : workers;
  if (!larger((void **)&a->from, &a->from_room, tiles, sizeof *a->from)) return false;
  memset(a->from, 0, tiles * sizeof *a->from);
  const u64 began = pool_clock();
  const struct gpu was = *g;
  struct half *h = &a->halves[0];
  bool there = next_batch(w, d, h);
  if (there) gpu_batch_begin(g, &h->batch, w);
  struct pace pace = {(double)area * (double)cost / workers, 0, began, began};
  bool goes_on = true;
  while (there && pool_goes_on(w)) {
    // Another one is gathered as long as that one takes. (Not if shaders write: the guest may be told that nobody does any more, when this stands still.)
    struct half *const other = &a->halves[h == a->halves];
    there = goes_on && !d->side_effects && !is_through(d) && next_batch(w, d, other);
    const u64 waits = pool_clock();
    gpu_batch_end(g, &h->batch, w);
    g->shading += pool_clock() - waits;
    if (there) gpu_batch_begin(g, &other->batch, w);
    if (!pool_goes_on(w)) break;
    const u64 finishes = pool_clock();
    a->half = h;
    atomic_store(&d->next, 0);
    pool_all(w, finish, d);
    g->finishing += pool_clock() - finishes;
    p->begun += h->batch.threads;
    goes_on = goes_on && (g->always || !falls_behind(&pace, d));
    if (!there && goes_on && !is_through(d) && pool_goes_on(w)) {
      there = next_batch(w, d, other);
      if (there) gpu_batch_begin(g, &other->batch, w);
    }
    h = other;
  }
  // (Whatever it's given up for, the GPU has to be through with it.)
  for (int n = 0; n < 2; n++)
    if (a->halves[n].batch.number != 0) gpu_batch_end(g, &a->halves[n].batch, w);
  if (g->tells)
    fprintf(stderr, "%.3f a draw of %lld pixels by a program of %u bytes: %.1f ms, by the CPU %.1f; %llu dispatches, %.1f ms of the GPU's; %.1f gathering, %.1f waiting, %.1f finishing; "
            "%llu threads stopped, %llu are the CPU's%s\n",
            (double)now_ns(w->x->c) / 1e9, (long long)area, p->ask.bytes, (double)(pool_clock() - began) / 1e6, (double)area * (double)cost / workers / 1e6, (unsigned long long)(g->dispatches - was.dispatches),
            (double)(g->ns - was.ns) / 1e6, (double)(g->gathering - was.gathering) / 1e6, (double)(g->shading - was.shading) / 1e6, (double)(g->finishing - was.finishing) / 1e6,
            (unsigned long long)(g->stopped - was.stopped), (unsigned long long)(g->lost - was.lost), is_through(d) ? "" : "; not to its end");
  if (!pool_goes_on(w)) return true;
  const double part = part_of(d);
  if (part > 0) gpu_program_was(g, p, (u64)((double)area * part) + 1, (pool_clock() - began) * workers);
  if (!is_through(d)) {
    atomic_store(&d->next, 0);
    pool_all(w, go_without, d);
  }
  return true;
}

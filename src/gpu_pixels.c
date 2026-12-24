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
// back before its message (as it samples a texture) runs on here from there.
#include "gpu_run.h"
#include "render_draw.h"
#include <stdlib.h>
#include <time.h>

enum {
  /** Threads that a worker takes for itself at a time. */
  SOME = 256,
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
  struct gpu_batch batch;
  _Atomic u32 taken;
  u32 room;
  /** For each thread of the batch; those that aren't for the GPU, too, whose lanes are 0 there. */
  struct pixel_thread *threads;
  u32 threads_room;
  struct tile {
    /** Its first and last thread, and with which primitive it goes on. */
    u32 first, last, from;
  } *tiles;
  u32 tiles_n, tiles_room;
  /** Threads at most that a primitive has in a tile. */
  u32 most;
  struct {
    /** Threads it has taken and not used, from here to there; and the tile it's at. */
    u32 at, end, tile;
  } worker[WORKERS];
  /** The CPU does a draw of this program's, and it's to be seen how long that takes. */
  struct gpu_program *measured;
};
/** (There's one draw at a time.) */
static struct pixels all;

static u64 clock_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000000000 + (u64)t.tv_nsec;
}

// --------------------------------------------------------------- gathering

bool pixels_room(struct worker *w, struct draw *d) {
  struct pixels *const a = d->gathers;
  u32 *const at = &a->worker[w->n].at, *const end = &a->worker[w->n].end;
  if (*end - *at >= a->most) return true;
  // (What's left over is for nobody.)
  for (u32 i = *at; i < *end; i++) a->batch.starts[i].lanes = 0;
  const u32 want = most(a->most, SOME);
  *at = *end = 0;
  const u32 from = atomic_fetch_add(&a->taken, want);
  if (from > a->room || want > a->room - from) return false;
  *at = from;
  *end = from + want;
  return true;
}
void pixels_add(struct worker *w, struct draw *d, const struct prim *p, const struct square *q, u32 n, u32 kernel) {
  struct pixels *const a = d->gathers;
  struct tile *const tile = &a->tiles[a->worker[w->n].tile];
  if (a->worker[w->n].at == a->worker[w->n].end) bug("a tile has more threads than there may be");
  const u32 i = a->worker[w->n].at++;
  struct pixel_thread *const one = &a->threads[i];
  one->p = p;
  memcpy(one->q, q, n * sizeof *q);
  one->n = (u8)n;
  one->kernel = (u8)kernel;
  one->next = NONE;
  if (tile->last == NONE) tile->first = i;
  else a->threads[tile->last].next = i;
  tile->last = i;

  struct gpu_batch *const b = &a->batch;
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
  b->starts[i] = (struct gpu_start){t->lanes, s.pixels, s.whole, t->number};
  const struct gpu_given *const g = b->program->ask.given;
  for (u32 k = 0; k < GPU_GIVEN; k++)
    if (g[k].count != 0 && g[k].per == GPU_THREAD) memcpy(b->given[k] + (u64)i * g[k].count * GRF_BYTES, t->grf[g[k].first], g[k].count * GRF_BYTES);
}
static void gather(struct worker *w, void *arg) {
  struct draw *const d = arg;
  struct pixels *const a = d->gathers;
  a->worker[w->n].at = a->worker[w->n].end = 0;
  for (u32 n; (n = atomic_fetch_add(&d->next, 1)) < a->tiles_n;) {
    if (!pool_goes_on(w)) break;
    struct tile *const tile = &a->tiles[n];
    tile->first = tile->last = NONE;
    a->worker[w->n].tile = n;
    if (tile->from < d->batch.ready) tile->from = raster_tile(w, d, n, tile->from);
  }
  for (u32 i = a->worker[w->n].at; i < a->worker[w->n].end; i++) a->batch.starts[i].lanes = 0;
  raster_count(w, d);
  pool_goes_on(w);
}

// --------------------------------------------------------------- finishing

static void finish_thread(struct worker *w, struct draw *d, struct pixels *a, u32 i) {
  struct pixel_thread *const one = &a->threads[i];
  const u32 how = one->kernel != a->kernel || a->batch.hows == NULL ? GPU_LOST : a->batch.hows[i];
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
  if (how == GPU_STOPPED) gpu_batch_thread(&a->batch, i, t);
  else if (how == GPU_ENDED) t->ended = true;
  else {
    shade_given(w, t, &s);
    const struct gpu_program *const p = a->batch.program;
    t->watched = p->watches && one->kernel == a->kernel && i % EU_WATCHED_EACH == 0;
  }
  shade_run(w, t, &s);
}
static void finish(struct worker *w, void *arg) {
  struct draw *const d = arg;
  struct pixels *const a = &all;
  for (u32 n; (n = atomic_fetch_add(&d->next, 1)) < a->tiles_n;)
    for (u32 i = a->tiles[n].first; i != NONE; i = a->threads[i].next) {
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
    if (all.tiles[n].from < d->batch.ready) raster_tile(w, d, n, all.tiles[n].from);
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
bool pixels_draw(struct worker *w, struct draw *d, i64 area) {
  struct pixels *const a = &all;
  a->measured = NULL;
  struct gpu *const g = gpu_of(w->x->c);
  if (g == NULL || w->x->c->o.shaders == SHADERS_ALL || !d->shades || d->fast_clear || d->resolves) return false;
  a->gpu = g;
  a->kernel = d->ps_there[0] && d->ps_there[1] ? d->ps_wide[1] : d->ps_there[1];
  struct gpu_program *const p = program_of(g, w, d, a->kernel);
  if (p == NULL) return false;
  p->watches = w->x->c->o.shaders == SHADERS_SOME;
  const u32 workers = (u32)pool_workers(w->pool), lanes = d->ps_wide[a->kernel] ? 32 : 16;
  if ((!g->always && atomic_load(&p->cpu) == 0) || !gpu_program_worth(g, p, (u64)area / lanes, workers)) {
    a->measured = p;
    return false;
  }
  a->tiles_n = (u32)(d->tiles[2] - d->tiles[0]) * (u32)(d->tiles[3] - d->tiles[1]);
  // (Of 32 squares together none may be left but some of the last thread's.)
  a->most = (TILE / 2 * TILE / 2 / 4 + 8) * (d->per_sample ? d->samples : 1);
  if (!larger((void **)&a->tiles, &a->tiles_room, a->tiles_n, sizeof *a->tiles)) return false;
  for (u32 n = 0; n < a->tiles_n; n++) a->tiles[n].from = 0;
  bool good = true, more = true;
  while (more) {
    const u64 began = clock_ns(), shaded = atomic_load(&d->shaded);
    if (good) {
      a->room = most(gpu_batch_most(g, p), workers * most(a->most, SOME));
      a->batch = (struct gpu_batch){.program = p, .shader = &d->ps[a->kernel], .threads = a->room};
      good = larger((void **)&a->threads, &a->threads_room, a->room, sizeof *a->threads) && gpu_batch_new(g, &a->batch);
    }
    atomic_store(&d->next, 0);
    if (!good) {
      pool_all(w, go_without, d);
      break;
    }
    if (p->ask.given[1].count != 0) memcpy(a->batch.given[1], d->ps[a->kernel].push, p->ask.given[1].count * GRF_BYTES);
    atomic_store(&a->taken, 0);
    d->gathers = a;
    pool_all(w, gather, d);
    d->gathers = NULL;
    if (!pool_goes_on(w)) break;
    const u64 gathered = clock_ns();
    a->batch.threads = least(atomic_load(&a->taken), a->room);
    if (a->batch.threads > 0) good = gpu_batch_run(g, &a->batch, w);
    if (!pool_goes_on(w)) break;
    const u64 ran = clock_ns();
    atomic_store(&d->next, 0);
    pool_all(w, finish, d);
    if (!pool_goes_on(w)) break;
    g->gathering += gathered - began;
    g->shading += ran - gathered;
    g->finishing += clock_ns() - ran;
    p->begun += a->batch.threads;
    const u64 pixels = atomic_load(&d->shaded) - shaded;
    if (pixels >= lanes) gpu_program_was(g, p, (u32)(pixels / lanes), (clock_ns() - began) * workers);
    more = false;
    for (u32 n = 0; n < a->tiles_n && !more; n++) more = a->tiles[n].from < d->batch.ready;
  }
  return true;
}
void pixels_was(struct worker *w, u64 pixels, u64 ns) {
  struct gpu_program *const p = all.measured;
  all.measured = NULL;
  if (p == NULL || pixels < 1024) return;
  const float now = (float)ns * (float)pool_workers(w->pool) * (float)p->ask.lanes / (float)pixels, was = atomic_load(&p->cpu);
  atomic_store(&p->cpu, was == 0 ? now : was + (now - was) / 4);
}

// The host's threads that draw and dispatch. The card's main loop hands them a
// piece of work and waits some ms for its end; if that doesn't come, they stand
// still until the loop is back: so nothing of the card's changes while they
// run, and what they're told by a pointer they may look at without a lock.
//
// A draw is often a few pixels, done sooner than a thread that sleeps is awake.
// So whoever waits looks for a while before it sleeps, and nobody waits for
// one that isn't there: what's for all of them is done by those that come, and
// is over when nothing's left of it and they have gone.
#include "render.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/** How long the main loop waits; how long anybody looks before it sleeps, and the main loop, which has nothing else to do until then. */
enum { SLICE = 4 * MS, LOOKS = 60 * US, LOOKS_LONG = 250 * US };
/** What's for all: whether one may still come, which piece of work it is, and how many are at it. */
#define OPEN (1ull << 63)
#define CREW 0xffffull
#define WHICH(c) ((c) >> 16 & 0xffffffffffull)
struct pool {
  struct card *c;
  struct worker workers[WORKERS];
  int n;
  bool slowly;
  /** The main loop's piece of work, for worker 0: how many there were, and whether it's done. */
  struct context *x;
  work_fn *f;
  void *arg;
  _Atomic u32 pieces;
  _Atomic bool busy;
  /** The main loop goes on with something else, or gives the work up; and how often it did the first. */
  _Atomic bool still, off;
  _Atomic u32 stills;
  /** Workers that may look at the card now; it's only when there are none that the main loop goes on. */
  _Atomic int running;
  /** Worker 0's work for all of them, and of those how many. */
  _Atomic u64 crew;
  work_fn *all;
  void *all_arg;
  _Atomic u32 most;
  /** Worker 0 is at work for all of them: only it looks at that. */
  bool shared;
  /** For sleeping: who does. The main loop and worker 0 are waked by `came`. */
  pthread_mutex_t lock;
  pthread_cond_t came, go, wake[WORKERS];
  _Atomic bool asleep[WORKERS];
  _Atomic int sleepers, waiters;
  /** The first fault. */
  bool faulted, writing;
  u64 fault;
  char why[160];
};

static inline void relax(void) {
#ifdef __x86_64__
  __builtin_ia32_pause();
#endif
}
u64 pool_clock(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000000000 + (u64)t.tv_nsec;
}
/** Looks until it's so, for so long. */
#define LOOK_UNTIL(so, ns)                                             \
  for (u64 until_ = 0; !(so);) {                                       \
    for (int i_ = 0; i_ < 32 && !(so); i_++) relax();                  \
    const u64 now_ = pool_clock();                                       \
    if (until_ == 0) until_ = now_ + (ns);                             \
    else if (now_ >= until_) break;                                    \
  }

/** For the main loop, or worker 0, if one of them sleeps: something came to its end. */
static void tell(struct pool *p) {
  if (atomic_load(&p->waiters) == 0) return;
  pthread_mutex_lock(&p->lock);
  pthread_cond_broadcast(&p->came);
  pthread_mutex_unlock(&p->lock);
}
static void stops(struct pool *p) {
  if (atomic_fetch_sub(&p->running, 1) == 1) tell(p);
}
/** It's to look at the card from now on: once the main loop lets it. */
static void starts(struct pool *p) {
  for (;;) {
    atomic_fetch_add(&p->running, 1);
    // (Either it sees that, or the main loop sees it running.)
    if (!atomic_load(&p->still)) return;
    stops(p);
    LOOK_UNTIL(!atomic_load(&p->still), LOOKS)
    pthread_mutex_lock(&p->lock);
    while (atomic_load(&p->still)) pthread_cond_wait(&p->go, &p->lock);
    pthread_mutex_unlock(&p->lock);
  }
}
/** Pages may have gone since, if the main loop did something else meanwhile. */
static void look_anew(struct worker *w) {
  const u32 now = atomic_load(&w->pool->stills);
  if (w->stills == now) return;
  w->stills = now;
  memset(w->reach.seen, 0, sizeof w->reach.seen);
  eu_memory_forget();
}

static void prepare(struct worker *w) {
  w->x = w->pool->x;
  // (What it did last may have been for the same draw, whose shaders keep pages.)
  look_anew(w);
  reach_new(&w->reach, w->pool->c, &w->x->job);
  surfaces_forget(w);
}
static void finish(struct worker *w) {
  w->pool->c->threads += w->count.threads;
  w->pool->c->instructions += w->count.instructions;
  w->count.threads = w->count.instructions = 0;
}
static void *first(void *arg) {
  struct worker *w = arg;
  struct pool *p = w->pool;
  for (u32 done = 0;; done++) {
    LOOK_UNTIL(atomic_load(&p->pieces) != done, LOOKS)
    if (atomic_load(&p->pieces) == done) {
      pthread_mutex_lock(&p->lock);
      atomic_store(&p->asleep[0], true);
      while (atomic_load(&p->pieces) == done) pthread_cond_wait(&p->wake[0], &p->lock);
      atomic_store(&p->asleep[0], false);
      pthread_mutex_unlock(&p->lock);
    }
    starts(p);
    prepare(w);
    p->f(w, p->arg);
    finish(w);
    atomic_store(&p->busy, false);
    stops(p);
  }
  return NULL;
}
/** Whether there's something for a worker that did the last one already. */
static bool for_all(struct pool *p, u64 last) {
  const u64 c = atomic_load(&p->crew);
  return (c & OPEN) && WHICH(c) != last && (c & CREW) < atomic_load(&p->most);
}
/** If more are wanted than are awake, one of those who sleep is waked, who does the same: so nobody has to wake them all. */
static void wake_one(struct pool *p) {
  const int sleep = atomic_load(&p->sleepers), wanted = (int)least(atomic_load(&p->most), (u32)p->n - 1);
  if (sleep == 0 || p->n - 1 - sleep >= wanted) return;
  pthread_mutex_lock(&p->lock);
  for (int i = 1; i < p->n; i++)
    if (atomic_load(&p->asleep[i])) {
      // (It counts as awake from now on.)
      atomic_store(&p->asleep[i], false);
      atomic_fetch_sub(&p->sleepers, 1);
      pthread_cond_signal(&p->wake[i]);
      break;
    }
  pthread_mutex_unlock(&p->lock);
}
static void *other(void *arg) {
  struct worker *w = arg;
  struct pool *p = w->pool;
  for (u64 last = 0;;) {
    LOOK_UNTIL(for_all(p, last), LOOKS)
    if (!for_all(p, last)) {
      pthread_mutex_lock(&p->lock);
      atomic_store(&p->asleep[w->n], true);
      atomic_fetch_add(&p->sleepers, 1);
      while (!for_all(p, last) && atomic_load(&p->asleep[w->n])) pthread_cond_wait(&p->wake[w->n], &p->lock);
      if (atomic_exchange(&p->asleep[w->n], false)) atomic_fetch_sub(&p->sleepers, 1);
      pthread_mutex_unlock(&p->lock);
      if (for_all(p, last)) wake_one(p);
    }
    u64 c = atomic_load(&p->crew);
    if (!(c & OPEN) || WHICH(c) == last || (c & CREW) >= atomic_load(&p->most) || !atomic_compare_exchange_strong(&p->crew, &c, c + 1)) continue;
    // (Worker 0 waits for whoever is of the crew: what it's about stays.)
    last = WHICH(c);
    starts(p);
    prepare(w);
    p->all(w, p->all_arg);
    finish(w);
    stops(p);
    if ((atomic_fetch_sub(&p->crew, 1) & (OPEN | CREW)) == 1) tell(p);
  }
  return NULL;
}

struct pool *pool_new(struct card *c) {
  struct pool *p = calloc(1, sizeof *p);
  p->c = c;
  pthread_mutex_init(&p->lock, NULL);
  pthread_cond_init(&p->go, NULL);
  pthread_condattr_t a;
  pthread_condattr_init(&a);
  pthread_condattr_setclock(&a, CLOCK_MONOTONIC);
  pthread_cond_init(&p->came, &a);
  // Three quarters of the computer's, as the guest and its user want some too: they sleep when there's nothing to draw.
  const char *said = getenv("B580_THREADS");
  long n = said != NULL ? atol(said) : sysconf(_SC_NPROCESSORS_ONLN) * 3 / 4;
  p->n = n < 1 ? 1 : n > WORKERS ? WORKERS : (int)n;
  const char *how = getenv("B580_DRAW");
  p->slowly = how != NULL && strcmp(how, "slow") == 0;
  // (Signals are the main loop's, but the one that says that the guest's memory is shorter now: mem.c.)
  sigset_t most, was;
  sigfillset(&most);
  sigdelset(&most, SIGBUS);
  pthread_sigmask(SIG_SETMASK, &most, &was);
  for (int i = 0; i < p->n; i++) {
    struct worker *w = &p->workers[i];
    w->pool = p;
    w->n = i;
    w->thread = calloc(1, sizeof *w->thread);
    w->surfaces = calloc(1, sizeof *w->surfaces);
    pthread_cond_init(&p->wake[i], NULL);
    pthread_t t;
    if (pthread_create(&t, NULL, i == 0 ? first : other, w) != 0) bug("no thread to draw with");
    pthread_detach(t);
  }
  pthread_sigmask(SIG_SETMASK, &was, NULL);
  return p;
}
int pool_workers(const struct pool *p) { return p->n; }
bool pool_slowly(const struct pool *p) { return p->slowly; }
bool pool_busy(struct pool *p) { return atomic_load(&p->busy); }

/** Sleeps until the pool has nothing that `what` is about, or it's that late (0: never). Whether it has. */
static bool sleep_until(struct pool *p, bool (*so)(struct pool *), u64 late) {
  const struct timespec until = {.tv_sec = (time_t)(late / 1000000000), .tv_nsec = (long)(late % 1000000000)};
  pthread_mutex_lock(&p->lock);
  atomic_fetch_add(&p->waiters, 1);
  while (!so(p)) {
    if (late == 0) pthread_cond_wait(&p->came, &p->lock);
    else if (pthread_cond_timedwait(&p->came, &p->lock, &until) == ETIMEDOUT) break;
  }
  atomic_fetch_sub(&p->waiters, 1);
  pthread_mutex_unlock(&p->lock);
  return so(p);
}
static bool is_done(struct pool *p) { return !atomic_load(&p->busy) && atomic_load(&p->running) == 0; }
static bool stands(struct pool *p) { return atomic_load(&p->running) == 0; }
static bool are_gone(struct pool *p) { return (atomic_load(&p->crew) & CREW) == 0; }

enum result pool_more(struct pool *p) {
  // (A small one may be over already, and what it met is still to be told: nobody asks a second time.)
  const u64 late = pool_clock() + SLICE;
  if (atomic_load(&p->still)) {
    pthread_mutex_lock(&p->lock);
    atomic_store(&p->still, false);
    pthread_cond_broadcast(&p->go);
    pthread_mutex_unlock(&p->lock);
  }
  LOOK_UNTIL(is_done(p), LOOKS_LONG)
  if (!is_done(p) && !sleep_until(p, is_done, late)) {
    atomic_store(&p->still, true);
    LOOK_UNTIL(stands(p), LOOKS)
    if (!stands(p)) sleep_until(p, stands, 0);
    // (Not before all stand: whoever began meanwhile would take what it finds until then for what's there later.)
    atomic_fetch_add(&p->stills, 1);
  }
  if (atomic_load(&p->busy)) return MORE;
  atomic_store(&p->still, false);
  if (!p->faulted) return DONE;
  engine_fault(p->c, p->x->engine, p->fault, p->writing, p->why);
  return FAULTED;
}
enum result pool_start(struct pool *p, struct context *x, work_fn *f, void *arg) {
  if (atomic_load(&p->busy)) bug("two draws at once");
  p->x = x;
  p->f = f;
  p->arg = arg;
  p->faulted = false;
  atomic_store(&p->off, false);
  atomic_store(&p->busy, true);
  atomic_fetch_add(&p->pieces, 1);
  if (atomic_load(&p->asleep[0])) {
    pthread_mutex_lock(&p->lock);
    pthread_cond_signal(&p->wake[0]);
    pthread_mutex_unlock(&p->lock);
  }
  return pool_more(p);
}
u64 pool_faulted(const struct pool *p) { return p->fault; }
void pool_stop(struct pool *p) {
  if (!atomic_load(&p->busy)) return;
  atomic_store(&p->off, true);
  while (atomic_load(&p->busy)) pool_more(p);
  p->faulted = false;
}

void pool_aside(struct worker *w) { stops(w->pool); }
void pool_back(struct worker *w) {
  starts(w->pool);
  look_anew(w);
}
void pool_some(struct worker *w, work_fn *f, void *arg, u32 most) {
  struct pool *p = w->pool;
  // (There's one crew: what comes up within its work is done by worker 0 alone. The others are busy.)
  if (p->n == 1 || most <= 1 || p->shared) {
    f(w, arg);
    return;
  }
  p->shared = true;
  p->all = f;
  p->all_arg = arg;
  atomic_store(&p->most, most - 1);
  atomic_store(&p->crew, OPEN | (WHICH(atomic_load(&p->crew)) + 1) << 16);
  wake_one(p);
  f(w, arg);
  p->shared = false;
  if ((atomic_fetch_and(&p->crew, ~OPEN) & CREW) == 0) return;
  pool_aside(w);
  LOOK_UNTIL(are_gone(p), LOOKS)
  if (!are_gone(p)) sleep_until(p, are_gone, 0);
  pool_back(w);
}
void pool_all(struct worker *w, work_fn *f, void *arg) { pool_some(w, f, arg, WORKERS); }
bool pool_goes_on(struct worker *w) {
  struct pool *p = w->pool;
  if (atomic_load_explicit(&p->still, memory_order_relaxed)) {
    stops(p);
    starts(p);
    look_anew(w);
  }
  if (w->reach.faulted) pool_fault(w, w->reach.fault, w->reach.writing, NULL);
  return !atomic_load_explicit(&p->off, memory_order_relaxed);
}
void pool_fault(struct worker *w, u64 va, bool write, const char *why) {
  struct pool *p = w->pool;
  pthread_mutex_lock(&p->lock);
  if (!p->faulted && !atomic_load(&p->off)) {
    p->faulted = true;
    p->fault = va;
    p->writing = write;
    snprintf(p->why, sizeof p->why, "%s", why == NULL ? "a shader or a draw met an address that isn't there" : why);
  }
  pthread_mutex_unlock(&p->lock);
  atomic_store(&p->off, true);
}

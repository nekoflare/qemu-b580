// The host's threads that draw and dispatch. The card's main loop hands them a
// piece of work and waits some ms for its end; if that doesn't come, they stand
// still until the loop is back: so nothing of the card's changes while they
// run, and what they're told by a pointer they may look at without a lock.
#include "render.h"
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

/** How long the main loop waits. */
enum { SLICE = 4 * MS };
struct pool {
  struct card *c;
  pthread_mutex_t lock;
  /** What a worker waits for changed; and what the main loop does. */
  pthread_cond_t go, came;
  struct worker workers[WORKERS];
  int n;
  /** Workers that run now; it's only when there are none that the main loop goes on. */
  int running;
  /** The piece of work, and its state: `busy` until it's done. */
  struct context *x;
  work_fn *f;
  void *arg;
  u64 serial;
  bool busy, taken;
  /** Something for all of them: its number, and how many are still at it. */
  work_fn *all;
  void *all_arg;
  u64 all_serial;
  int all_left;
  _Atomic bool still, off;
  bool slowly;
  /** The first fault. */
  bool faulted, writing;
  u64 fault;
  char why[160];
};

/** Has the lock. Waits until what it's for is there and nobody has to stand still. */
static void rest(struct pool *p, bool (*there)(struct pool *, struct worker *, u64), struct worker *w, u64 n) {
  p->running--;
  if (p->running == 0) pthread_cond_signal(&p->came);
  while (atomic_load(&p->still) || !there(p, w, n)) pthread_cond_wait(&p->go, &p->lock);
  p->running++;
  // (Pages may have gone since.)
  memset(w->reach.seen, 0, sizeof w->reach.seen);
}
static bool at_once(struct pool *p, struct worker *w, u64 n) { return true; }
static bool has_work(struct pool *p, struct worker *w, u64 n) { return p->busy && !p->taken; }
static bool has_all(struct pool *p, struct worker *w, u64 n) { return p->all_serial != n; }
static bool all_done(struct pool *p, struct worker *w, u64 n) { return p->all_left == 0; }

static void prepare(struct worker *w) {
  w->x = w->pool->x;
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
  pthread_mutex_lock(&p->lock);
  for (;;) {
    rest(p, has_work, w, 0);
    p->taken = true;
    pthread_mutex_unlock(&p->lock);
    prepare(w);
    p->f(w, p->arg);
    finish(w);
    pthread_mutex_lock(&p->lock);
    p->busy = false;
  }
  return NULL;
}
static void *other(void *arg) {
  struct worker *w = arg;
  struct pool *p = w->pool;
  u64 seen = 0;
  pthread_mutex_lock(&p->lock);
  for (;;) {
    rest(p, has_all, w, seen);
    seen = p->all_serial;
    work_fn *f = p->all;
    pthread_mutex_unlock(&p->lock);
    prepare(w);
    f(w, p->all_arg);
    finish(w);
    pthread_mutex_lock(&p->lock);
    p->all_left--;
    pthread_cond_broadcast(&p->go);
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
  // A third of the computer's, as the guest and its user want some too.
  const char *said = getenv("B580_THREADS");
  long n = said != NULL ? atol(said) : sysconf(_SC_NPROCESSORS_ONLN) / 3;
  p->n = n < 1 ? 1 : n > WORKERS ? WORKERS : (int)n;
  const char *how = getenv("B580_DRAW");
  p->slowly = how != NULL && strcmp(how, "slow") == 0;
  p->still = true;
  p->running = p->n;
  // (Signals are the main loop's.)
  sigset_t none, was;
  sigfillset(&none);
  pthread_sigmask(SIG_SETMASK, &none, &was);
  for (int i = 0; i < p->n; i++) {
    struct worker *w = &p->workers[i];
    w->pool = p;
    w->n = i;
    w->thread = calloc(1, sizeof *w->thread);
    w->surfaces = calloc(1, sizeof *w->surfaces);
    pthread_t t;
    if (pthread_create(&t, NULL, i == 0 ? first : other, w) != 0) bug("no thread to draw with");
    pthread_detach(t);
  }
  pthread_sigmask(SIG_SETMASK, &was, NULL);
  pthread_mutex_lock(&p->lock);
  while (p->running > 0) pthread_cond_wait(&p->came, &p->lock);
  pthread_mutex_unlock(&p->lock);
  return p;
}
int pool_workers(const struct pool *p) { return p->n; }
bool pool_slowly(const struct pool *p) { return p->slowly; }
bool pool_busy(struct pool *p) { return p->busy; }

enum result pool_more(struct pool *p) {
  if (!p->busy) return DONE;
  pthread_mutex_lock(&p->lock);
  atomic_store(&p->still, false);
  pthread_cond_broadcast(&p->go);
  struct timespec until;
  clock_gettime(CLOCK_MONOTONIC, &until);
  until.tv_nsec += SLICE;
  if (until.tv_nsec >= 1000000000) {
    until.tv_nsec -= 1000000000;
    until.tv_sec++;
  }
  while (p->busy || p->running > 0)
    if (pthread_cond_timedwait(&p->came, &p->lock, &until) == ETIMEDOUT) break;
  atomic_store(&p->still, true);
  while (p->running > 0) pthread_cond_wait(&p->came, &p->lock);
  pthread_mutex_unlock(&p->lock);
  if (p->busy) return MORE;
  if (!p->faulted) return DONE;
  guc_fault(p->c, p->x->engine, p->fault, p->writing, p->why);
  return FAULTED;
}
enum result pool_start(struct pool *p, struct context *x, work_fn *f, void *arg) {
  if (p->busy) bug("two draws at once");
  p->x = x;
  p->f = f;
  p->arg = arg;
  p->busy = true;
  p->taken = false;
  p->faulted = false;
  atomic_store(&p->off, false);
  return pool_more(p);
}
void pool_stop(struct pool *p) {
  if (!p->busy) return;
  atomic_store(&p->off, true);
  while (p->busy) pool_more(p);
  p->faulted = false;
}

void pool_all(struct worker *w, work_fn *f, void *arg) {
  struct pool *p = w->pool;
  if (p->n > 1) {
    pthread_mutex_lock(&p->lock);
    p->all = f;
    p->all_arg = arg;
    p->all_left = p->n - 1;
    p->all_serial++;
    pthread_cond_broadcast(&p->go);
    pthread_mutex_unlock(&p->lock);
  }
  f(w, arg);
  if (p->n > 1) {
    pthread_mutex_lock(&p->lock);
    if (p->all_left > 0) rest(p, all_done, w, 0);
    pthread_mutex_unlock(&p->lock);
  }
}
bool pool_goes_on(struct worker *w) {
  struct pool *p = w->pool;
  if (atomic_load_explicit(&p->still, memory_order_relaxed)) {
    pthread_mutex_lock(&p->lock);
    rest(p, at_once, w, 0);
    pthread_mutex_unlock(&p->lock);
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

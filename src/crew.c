// Threads for what's divided: crew.h.
#define _GNU_SOURCE
#include "crew.h"
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <unistd.h>

enum { MOST = 4 };
static struct {
  pthread_mutex_t lock;
  pthread_cond_t go, over;
  void (*f)(void *arg, u32 i);
  void *arg;
  u32 n;
  /** The next that nobody has begun with. */
  _Atomic u32 next;
  /** Which piece of work it is; whether others may still come to it, and how many are at it. */
  u64 serial;
  bool open;
  u32 at_it;
} work = {.lock = PTHREAD_MUTEX_INITIALIZER, .go = PTHREAD_COND_INITIALIZER, .over = PTHREAD_COND_INITIALIZER};

static void take_part(void) {
  for (u32 i; (i = atomic_fetch_add_explicit(&work.next, 1, memory_order_relaxed)) < work.n;) work.f(work.arg, i);
}
static void *one(void *arg) {
  u64 seen = 0;
  pthread_mutex_lock(&work.lock);
  for (;;) {
    while (!work.open || work.serial == seen) pthread_cond_wait(&work.go, &work.lock);
    seen = work.serial;
    work.at_it++;
    pthread_mutex_unlock(&work.lock);
    take_part();
    pthread_mutex_lock(&work.lock);
    if (--work.at_it == 0) pthread_cond_signal(&work.over);
  }
  return NULL;
}
u32 crew_size(void) {
  static u32 size;
  if (size != 0) return size;
  // As many as draw (render_pool.c), who rest while this is done.
  const char *said = getenv("B580_THREADS");
  const long n = said != NULL ? atol(said) : sysconf(_SC_NPROCESSORS_ONLN) / 3;
  size = n < 1 ? 1 : n > MOST ? MOST : (u32)n;
  // (Signals are the main loop's, but for the one that says that the guest's memory has gone: mem.c.)
  sigset_t most, was;
  sigfillset(&most);
  sigdelset(&most, SIGBUS);
  pthread_sigmask(SIG_SETMASK, &most, &was);
  for (u32 i = 1; i < size; i++) {
    pthread_t t;
    if (pthread_create(&t, NULL, one, NULL) == 0) pthread_detach(t);
  }
  pthread_sigmask(SIG_SETMASK, &was, NULL);
  return size;
}
void crew(void (*f)(void *arg, u32 i), void *arg, u32 n) {
  if (n < 2 || crew_size() < 2) {
    for (u32 i = 0; i < n; i++) f(arg, i);
    return;
  }
  pthread_mutex_lock(&work.lock);
  work.f = f;
  work.arg = arg;
  work.n = n;
  atomic_store_explicit(&work.next, 0, memory_order_relaxed);
  work.serial++;
  work.open = true;
  pthread_cond_broadcast(&work.go);
  pthread_mutex_unlock(&work.lock);
  take_part();
  // (Who hasn't come by now needn't.)
  pthread_mutex_lock(&work.lock);
  work.open = false;
  while (work.at_it > 0) pthread_cond_wait(&work.over, &work.lock);
  pthread_mutex_unlock(&work.lock);
}

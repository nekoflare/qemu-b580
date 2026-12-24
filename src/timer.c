// What happens later. Few are waiting at a time, so they're a list in order.
#include "b580.h"
#include <stdlib.h>
#include <time.h>

struct timer {
  u64 at;
  timer_fn *f;
  void *arg;
  struct timer *next;
};
struct timers {
  u64 began;
  struct timer *first;
};

static u64 clock_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}
static struct timers *timers(struct card *c) {
  if (c->timers == NULL) {
    c->timers = calloc(1, sizeof *c->timers);
    c->timers->began = clock_ns();
  }
  return c->timers;
}
u64 now_ns(struct card *c) { return clock_ns() - timers(c)->began; }

void later(struct card *c, u64 ns, timer_fn *f, void *arg) {
  struct timer *t = malloc(sizeof *t);
  *t = (struct timer){now_ns(c) + ns, f, arg, NULL};
  struct timer **p = &timers(c)->first;
  while (*p != NULL && (*p)->at <= t->at) p = &(*p)->next;
  t->next = *p;
  *p = t;
}
void never(struct card *c, timer_fn *f, void *arg) {
  for (struct timer **p = &timers(c)->first; *p != NULL;) {
    struct timer *t = *p;
    if (t->f == f && t->arg == arg) {
      *p = t->next;
      free(t);
    } else
      p = &t->next;
  }
}
i64 timers_run(struct card *c) {
  struct timers *all = timers(c);
  // (Only what's due now: one that asks for another at once lets others have their turn.)
  const u64 now = now_ns(c);
  while (all->first != NULL && all->first->at <= now) {
    struct timer t = *all->first;
    free(all->first);
    all->first = t.next;
    t.f(c, t.arg);
  }
  if (all->first == NULL) return -1;
  const u64 then = now_ns(c);
  return all->first->at <= then ? 0 : (i64)(all->first->at - then);
}

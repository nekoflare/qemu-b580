// The threads that draw (src/render_pool.c), and what they keep of memory:
// while they stand still the main loop may change tables, take the machine's
// memory away, or be told that it's shorter now. The card is in this process.
#define _GNU_SOURCE
// (Two names the renderer has for something else.)
#define OP_CALL EU_CALL
#define BINDLESS EU_BINDLESS
#include "../src/eu_mem.h"
#undef OP_CALL
#undef BINDLESS
#include "../src/gt.h"
#include "../src/render.h"
#include "client.h"
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static struct card card;
static struct card *const c = &card;
static struct pool *pool;
static struct context x;

enum { THREADS = 4, ROOT = 0x100000, L3 = 0x101000, L2 = 0x102000, L1 = 0x103000, L0 = 0x104000, ONE = 0x200000, OTHER = 0x201000 };
#define VA (1ull << 30)
#define SYSTEM (256 * MIB)
static void put(u64 at, u64 v) { memcpy(vram(c, at, 8, "the test"), &v, 8); }

/** Counts whoever has come, and waits for the others: all of them are to have a part. */
static _Atomic u32 there;
static void all_here(struct worker *w) {
  atomic_fetch_add(&there, 1);
  for (const u64 until = pool_clock() + 5000 * MS; atomic_load(&there) < THREADS && pool_clock() < until; sched_yield()) pool_goes_on(w);
  check(atomic_load(&there) >= THREADS, "only %u threads have come to what's for all of them", there);
}
/** What the page at VA says to each worker, as a shader's message to memory and as the renderer looks for it. */
static _Atomic u32 by_shaders[THREADS], by_reach[THREADS];
static u64 draws;
static void look_now(struct worker *w) {
  eu_memory_for(c, &x.job.space, draws);
  static _Thread_local struct thread t;
  t.job = &x.job;
  const u64 page = VA / PAGE;
  const struct page_seen *const p = page_seen(page, false);
  const u32 *at = (const u32 *)(const void *)(p->page == page + eu_seen.key ? p->at : eu_memory_page(c, &t, VA, false));
  by_shaders[w->n] = at == NULL ? ONES : *at;
  at = (const u32 *)(const void *)reach_at(&w->reach, VA, false);
  by_reach[w->n] = at == NULL ? ONES : *at;
}
static void look(struct worker *w, void *arg) {
  all_here(w);
  look_now(w);
}
/** One draw that has all look twice, and comes back to the main loop between. */
static _Atomic bool waits, goes;
static void draw(struct worker *w, void *arg) {
  pool_all(w, look, NULL);
  atomic_store(&waits, true);
  // (The others aren't at work meanwhile, and don't notice that the main loop was out.)
  while (!atomic_load(&goes)) pool_goes_on(w);
  atomic_store(&there, 0);
  pool_all(w, look, NULL);
}
static void all_have(u32 v, const char *when) {
  for (u32 n = 0; n < THREADS; n++) {
    check(by_shaders[n] == v, "%s a shader of thread %u reads %x, not %x", when, n, by_shaders[n], v);
    check(by_reach[n] == v, "%s thread %u reads %x, not %x", when, n, by_reach[n], v);
  }
}
static void twice(void (*between)(void), u32 first, u32 then, const char *when) {
  atomic_store(&there, 0);
  atomic_store(&waits, false);
  atomic_store(&goes, false);
  draws++;
  enum result r = pool_start(pool, &x, draw, NULL);
  while (r == MORE && !atomic_load(&waits)) r = pool_more(pool);
  check(r == MORE, "the draw is over");
  all_have(first, "at first");
  between();
  atomic_store(&goes, true);
  while (r == MORE) r = pool_more(pool);
  check(r == DONE, "the draw is lost");
  all_have(then, when);
}

/** The page is another one, and GuC was told. */
static void other_page(void) {
  put(L0, OTHER | 0x803);
  tlb_forget(c, ONES, 0, ~0ull);
}
/** It was the machine's, which is taken away: nobody may look there any more. */
static void machine(void) {
  const int fd = memfd_create("machine", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, MIB) != 0 || pwrite(fd, &(u32){0x33}, 4, 0) != 4) bug("no memory");
  check(guest_map(c, SYSTEM, MIB, 0, fd, true) == 0, "the machine's memory isn't taken");
  put(L0, SYSTEM | 0xb);
  tlb_forget(c, ONES, 0, ~0ull);
}
static void machine_goes(void) {
  other_page();
  check(guest_unmap(c, SYSTEM, MIB, false) == 0, "it can't be taken away");
}

/** A draw of many small pieces of work, while the page is another one each time that the main loop is out. */
static _Atomic u32 is, wrong;
static void look_often(struct worker *w, void *arg) {
  look_now(w);
  if (by_shaders[w->n] != atomic_load(&is) || by_reach[w->n] != atomic_load(&is)) atomic_fetch_add(&wrong, 1);
}
static void pieces(struct worker *w, void *arg) {
  while (!atomic_load(&goes)) {
    pool_all(w, look_often, NULL);
    pool_goes_on(w);
  }
}
static void often(void) {
  atomic_store(&goes, false);
  atomic_store(&is, 0x22);
  draws++;
  enum result r = pool_start(pool, &x, pieces, NULL);
  for (u32 n = 0; n < 50 && r == MORE; n++, r = pool_more(pool)) {
    put(L0, (n % 2 ? OTHER : ONE) | 0x803);
    tlb_forget(c, ONES, 0, ~0ull);
    atomic_store(&is, n % 2 ? 0x22 : 0x11);
  }
  atomic_store(&goes, true);
  while (r == MORE) r = pool_more(pool);
  check(wrong == 0, "%u times a page of before is taken for what's there", wrong);
}

/** Whoever shares its memory may make that shorter while threads draw: they go on with zeroes. */
static void touch(struct worker *w, void *arg) {
  all_here(w);
  const volatile u8 *const at = arg;
  if (at[w->n * PAGE] != 0) atomic_fetch_add(&by_reach[0], 1);
}
static void touches(struct worker *w, void *arg) { pool_all(w, touch, arg); }
static void shorter_memory(void) {
  const int shorter = memfd_create("machine", MFD_CLOEXEC);
  if (shorter < 0 || ftruncate(shorter, MIB) != 0) bug("no memory");
  check(guest_map(c, SYSTEM, MIB, 0, dup(shorter), true) == 0, "the machine's memory isn't taken");
  u8 *const at = guest(c, SYSTEM, MIB, false, "the test");
  atomic_store(&there, 0);
  atomic_store(&by_reach[0], 0);
  if (ftruncate(shorter, 0) != 0) bug("no memory");
  enum result r = pool_start(pool, &x, touches, at);
  while (r == MORE) r = pool_more(pool);
  check(by_reach[0] == 0 && guest_gone(c), "it isn't zeroes, or nobody was told");
}

int main(void) {
  setenv("B580_THREADS", "4", 1);
  VRAM = 1 * GIB;
  card_new(c);
  const u16 command = 6;
  config_write(c, 4, &command, 2);
  poke(c, 0x4804, 2);
  put(ROOT, L3 | 3);
  put(L3, L2 | 3);
  put(L2 + 8, L1 | 3);
  put(L1, L0 | 3);
  put(L0, ONE | 0x803);
  put(ONE, 0x11);
  put(OTHER, 0x22);
  x = (struct context){.c = c, .engine = RCS0, .job = {.engine = RCS0, .who = "rcs0", .space = {ROOT, 7}}};
  pool = pool_new(c);
  x.pool = pool;
  twice(other_page, 0x11, 0x22, "after the tables changed");
  machine();
  twice(machine_goes, 0x33, 0x22, "after the machine's memory went");
  often();
  shorter_memory();
  return checks_failed != 0;
}

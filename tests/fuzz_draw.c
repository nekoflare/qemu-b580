// Batches that draw and compute, damaged by chance: render_replay's files
// are put into memory, some of their words are changed (commands, states,
// shaders, vertices), and their engine carries them out. None may end the
// card, reach past its memory (make SAN=1 test sees that) or keep its main loop
// busy: an engine that hangs is stopped by force, as GuC would.
//
//   fuzz_draw [MILLISECONDS [SEED]]     FUZZ_MS, FUZZ_SEED do the same
//
// The card is in a process of its own; this one says how it ended, in which
// round. ROUND=N does only that one of the seed's, and says what it changes (but for
// what a second thread changes meanwhile, in one of three).
#define _GNU_SOURCE
#include "../src/engines.h"
#include "../src/gt.h"
#include "client.h"
#include <glob.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/** What the one process tells the other. */
struct state {
  u64 round, beat, done, killed, longest;
  char doing[200];
  bool ended;
};
static struct state *state;
/** One turn of the main loop may take that long at most, of a CPU's time. (The sanitizers make it slower.) */
enum { MOST_US = 300000 };

static _Thread_local u64 seed;
static u64 any(void) {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return seed * 0x2545f4914f6cdd1dull;
}
static u32 below(u32 n) { return (u32)((any() >> 20) % n); }
static u64 time_of(clockid_t which) {
  struct timespec t;
  clock_gettime(which, &t);
  return (u64)t.tv_sec * 1000000 + (u64)t.tv_nsec / 1000;
}

static struct card card;
static struct card *const c = &card;

// ----------------------------------------------------------------- memory

/** Video memory: what the GGTT has, from 1 MiB on; and the files' pieces, from 64 MiB on. */
static u32 taken = 0x100000;
static u64 pieces = 64 * MIB;
static u32 take(u32 bytes) {
  const u32 at = taken;
  taken += (bytes + PAGE - 1) & ~(PAGE - 1);
  if (taken > 64 * MIB) abort();
  for (u32 p = at; p < taken; p += PAGE) ggtt_set(c, p / PAGE, p | 3);
  memset(vram(c, at, taken - at, "the test"), 0, taken - at);
  return at;
}
static u32 *at32(u32 at) { return (u32 *)(void *)vram(c, at, 4, "the test"); }
static void map(u32 top, u64 va, u64 to, bool writable) {
  u32 table = top;
  for (int level = 4; level > 0; level--) {
    u64 *e = (u64 *)(void *)vram(c, table + (u32)(va >> (12 + 9 * level)) % 512 * 8, 8, "the test");
    if (*e == 0) *e = take(PAGE) | 3;
    table = (u32)*e & ~(PAGE - 1);
  }
  *(u64 *)(void *)vram(c, table + (u32)(va >> 12) % 512 * 8, 8, "the test") = to | 0x801 | (writable ? 2 : 0);
}

/** A file (its form is in render_replay.c), and its pieces as they are at first. */
struct piece {
  u64 va, size, flags, at;
  u8 *first;
};
struct batch {
  const char *name;
  /** The engine it's for. */
  enum engine on;
  u64 at, n;
  u32 space;
  struct piece *piece;
};
static bool load(const char *name, struct batch *b) {
  FILE *f = fopen(name, "rb");
  u64 head[3];
  if (f == NULL || fread(head, 8, 3, f) != 3 || head[2] > 100000) return false;
  const bool compute = memcmp(head, "B580comp", 8) == 0;
  if (!compute && memcmp(head, "B580draw", 8) != 0) return false;
  *b = (struct batch){name, compute ? CCS0 : RCS0, head[1], head[2], take(PAGE), calloc(head[2], sizeof *b->piece)};
  for (u64 i = 0; i < b->n; i++)
    if (fread(&b->piece[i], 8, 3, f) != 3) return false;
  for (u64 i = 0; i < b->n; i++) {
    struct piece *p = &b->piece[i];
    p->at = pieces;
    pieces += (p->size + PAGE - 1) & ~(u64)(PAGE - 1);
    if (!(p->flags & 2)) {
      p->first = malloc(p->size);
      if (fread(p->first, 1, p->size, f) != p->size) return false;
    }
    for (u64 o = 0; o < p->size; o += PAGE) map(b->space, p->va + o, p->at + o, p->flags & 1);
  }
  fclose(f);
  return true;
}
static void put_back(const struct batch *b) {
  for (u64 i = 0; i < b->n; i++) {
    const struct piece *p = &b->piece[i];
    u8 *to = vram(c, p->at, p->size, "the test");
    if (p->first != NULL) memcpy(to, p->first, p->size);
    else memset(to, 0, p->size);
  }
}

/** Changes a word that isn't 0, mostly, of a piece that has something in it, as often as not the one with the batch. */
static void change(const struct batch *b, bool say_it) {
  const struct piece *p;
  do p = &b->piece[below((u32)b->n)];
  while (p->first == NULL);
  if (below(2) == 0)
    for (u64 i = 0; i < b->n; i++)
      if (b->at >= b->piece[i].va && b->at < b->piece[i].va + b->piece[i].size) p = &b->piece[i];
  _Atomic u32 *w = (_Atomic u32 *)(void *)vram(c, p->at, p->size, "the test");
  const u32 n = (u32)(p->size / 4);
  u32 at = below(n);
  for (u32 tries = 0; tries < 2000 && w[at] == 0; tries++) at = below(n);
  const u32 old = w[at];
  u32 v;
  switch (below(10)) {
  case 0: v = (u32)any(); break;
  case 1: v = 0; break;
  case 2: v = ONES; break;
  case 3: v = w[below(n)]; break;
  case 4: v = old + PAGE * (1 + below(16)); break;
  case 5: v = old & 0xffff0000; break;
  default: v = old ^ BIT(below(32)); break;
  }
  w[at] = v;
  if (say_it) fprintf(stderr, "%llx: %08x is %08x now\n", (unsigned long long)(p->va + at * 4ull), old, v);
}

// ----------------------------------------------------------------- the engine

enum { RING = 4 * PAGE };
/** A context for its engine, in the same memory each time, whose ring calls the batch; its descriptor. */
static u64 put_context(const struct batch *b) {
  static const u16 first[] = {0x244, 0x34,  0x30,  0x38,  0x3c,  0x168, 0x140, 0x110,
                              0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4, 0x120, 0x124};
  static const u16 second[] = {0x3a8, 0x3ac, 0x108, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270};
  static u32 ring, page;
  if (ring == 0) ring = take(RING), page = take(4 * PAGE);
  memset(at32(page), 0, 4 * PAGE);
  u32 *w = at32(page + PAGE);
  const u32 base = ENGINE[b->on].base;
  w[1] = 0x1108101d;
  for (u32 i = 0; i < COUNT(first); i++) w[2 + 2 * i] = base + first[i];
  w[0x21] = 0x11081011;
  for (u32 i = 0; i < COUNT(second); i++) w[0x22 + 2 * i] = base + second[i];
  w[0x03] = 0x00090009;
  w[0x09] = ring;
  w[0x0b] = RING - PAGE + 1;
  w[0x33] = b->space | 0x1b, w[0x2f] = 1;
  const u32 words[] = {0x04000001, 0, 0x18800101, (u32)b->at, (u32)(b->at >> 32), 0};
  memcpy(at32(ring), words, sizeof words);
  w[0x07] = sizeof words;
  return page | 0x119;
}
/** Whether it had anything to do. */
static bool turn(void) {
  const u64 from = time_of(CLOCK_THREAD_CPUTIME_ID);
  const i64 next = card_turn(c);
  const u64 took = time_of(CLOCK_THREAD_CPUTIME_ID) - from;
  if (took > state->longest) state->longest = took;
  state->beat++;
  if (next > 0) usleep(5);
  return next <= 0;
}
static void set_right(void) {
  static const u32 domains[] = {0xa188, 0xa278};
  for (u32 i = 0; i < COUNT(domains); i++) mmio_write(c, domains[i], 0x00010001);
  const u64 until = now_ns(c) + 2 * MS;
  while (now_ns(c) < until) turn();
  poke(c, ENGINE[RCS0].base + 0x29c, 8);
  poke(c, ENGINE[CCS0].base + 0x29c, 8);
  poke(c, 0x14800, 3);
  gt_first_since_reset(c, RCS0);
  gt_first_since_reset(c, CCS0);
}

/** The guest's CPUs, which write there while the card's threads read: the batch that's drawn, while it's to be so. */
static _Atomic(const struct batch *) meanwhile;
static void *others(void *arg) {
  seed = 12345;
  for (;;) {
    const struct batch *b = atomic_load(&meanwhile);
    if (b != NULL) change(b, false);
    usleep(20);
  }
  return NULL;
}

static void round_of(const struct batch *b, bool say_it) {
  put_back(b);
  for (u32 n = 1 + below(12); n > 0; n--) change(b, say_it);
  // Now and then somebody writes there while the card does.
  if (below(3) == 0) atomic_store(&meanwhile, b);
  const u32 base = ENGINE[b->on].base;
  const u64 descriptor = put_context(b);
  mmio_write(c, base + 0x510, (u32)descriptor);
  mmio_write(c, base + 0x514, (u32)(descriptor >> 32));
  mmio_write(c, base + 0x550, 1);
  // One that hangs has the card do nothing; and nobody waits for a second.
  const u64 end = time_of(CLOCK_MONOTONIC) + 1000000;
  for (u32 idle = 0; engine_running(c, b->on) != 0 && idle < 200 && time_of(CLOCK_MONOTONIC) < end;)
    idle = turn() ? 0 : idle + 1;
  atomic_store(&meanwhile, NULL);
  if (engine_running(c, b->on) == 0) state->done++;
  else {
    snprintf(state->doing, sizeof state->doing, "%s, stopped by force", b->name);
    engine_kill(c, b->on);
    set_right();
    state->killed++;
  }
}

static void run(u64 ms, u64 only) {
  card_new(c);
  set_right();
  glob_t files;
  if (glob("tests/render_replay/*.b580", 0, NULL, &files) != 0) _exit(5);
  struct batch *b = calloc(files.gl_pathc, sizeof *b);
  for (size_t i = 0; i < files.gl_pathc; i++)
    if (!load(files.gl_pathv[i], &b[i])) _exit(5);
  pthread_t thread;
  if (pthread_create(&thread, NULL, others, NULL) != 0) _exit(5);
  const u64 began = seed, end = time_of(CLOCK_MONOTONIC) + ms * 1000;
  for (u64 r = only != 0 ? only : 1; time_of(CLOCK_MONOTONIC) < end; r++) {
    state->round = r;
    // (Each round's chances are its own, so that it can be had again.)
    seed = (began + r) * 0x9e3779b97f4a7c15ull | 1;
    any();
    const struct batch *which = &b[below((u32)files.gl_pathc)];
    snprintf(state->doing, sizeof state->doing, "%s", which->name);
    round_of(which, only != 0);
    if (only != 0) break;
    say_forget(c);
    if (ftruncate(2, 0) == 0) lseek(2, 0, SEEK_SET);
  }
  state->ended = true;
}

int main(int n, char **args) {
  const char *time = n > 1 ? args[1] : getenv("FUZZ_MS"), *with = n > 2 ? args[2] : getenv("FUZZ_SEED");
  const u64 ms = time != NULL ? strtoull(time, NULL, 0) : 600, began = with != NULL ? strtoull(with, NULL, 0) : 1;
  const char *only = getenv("ROUND");
  state = mmap(NULL, sizeof *state, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  const pid_t child = fork();
  if (child == 0) {
    mkdir("tmp", 0777);
    if (freopen("tmp/fuzz-draw-card.txt", "w+", stderr) == NULL) _exit(3);
    seed = began * 1000003;
    run(ms, only != NULL ? strtoull(only, NULL, 0) : 0);
    fflush(stderr);
    _exit(0);
  }
  int status = 0;
  bool stuck = true;
  u64 last = ~0ull;
  for (u64 since = time_of(CLOCK_MONOTONIC); time_of(CLOCK_MONOTONIC) - since < 20000000;) {
    if (waitpid(child, &status, WNOHANG) == child) {
      stuck = false;
      break;
    }
    if (state->beat != last) last = state->beat, since = time_of(CLOCK_MONOTONIC);
    usleep(2000);
  }
  if (stuck) {
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
  }
  printf("%llu batches: %llu done, %llu stopped; the longest turn %llu us\n", (unsigned long long)state->round,
         (unsigned long long)state->done, (unsigned long long)state->killed, (unsigned long long)state->longest);
  if (!stuck && WIFEXITED(status) && WEXITSTATUS(status) == 0 && state->ended && state->longest < MOST_US) return 0;
  printf("%s in round %llu of seed %llu, %s (ROUND=%llu does it again); what the card said: tmp/fuzz-draw-card.txt\n",
         stuck          ? "stuck"
         : state->ended ? "too slow"
                        : "ended",
         (unsigned long long)state->round, (unsigned long long)began, state->doing, (unsigned long long)state->round);
  return 1;
}

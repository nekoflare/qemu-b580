// Accesses of all kinds, by chance: none may end the card, reach past its
// memory (make SAN=1 test sees that), or keep it busy for long. Most are
// nearly right, as nonsense is turned away at the door: registers there are,
// bits one at a time, entries and tables that lead to memory with commands
// in it.
//
//   fuzz [MILLISECONDS [SEED]]     FUZZ_MS, FUZZ_SEED do the same
//
// The card is in a process of its own; this one says how it ended, after
// which step.
#define _GNU_SOURCE
#include "../src/parts.h"
#include "client.h"
#include <malloc.h>
#include <pthread.h>
#include <signal.h>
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
  u64 step;
  char doing[200];
  /** The step that took longest, in µs. */
  u64 longest;
  char slow[200];
  /** How often GuC was started, and its rings were on. */
  u32 gucs;
  bool done;
};
static struct state *state;
/** One step may take that long at most, of a CPU's time: a guest's stands still meanwhile. (The sanitizers make it
 * slower.) */
enum { MOST_US = 300000 };

static u64 seed;
static u64 any(void) {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return seed * 0x2545f4914f6cdd1dull;
}
static u32 below(u32 n) { return (u32)((any() >> 20) % n); }
static bool one_in(u32 n) { return below(n) == 0; }
static u64 time_of(clockid_t which) {
  struct timespec t;
  clock_gettime(which, &t);
  return (u64)t.tv_sec * 1000000 + (u64)t.tv_nsec / 1000;
}
static u64 us(void) { return time_of(CLOCK_MONOTONIC); }
#define DOING(...) snprintf(state->doing, sizeof state->doing, __VA_ARGS__)

// ------------------------------------------------------- what's nearly right

/** Memory of both kinds that things are put into, and mapped from: 4 MiB of each. */
enum { AREA = 4 << 20 };
#define AREA_AT (1 * GIB)
/** The GGTT's pages that lead there: video memory's, then the machine's. */
enum { GGTT_VRAM = 0x10000, GGTT_SYSTEM = GGTT_VRAM + AREA / PAGE, GGTT_END = GGTT_SYSTEM + AREA / PAGE };

/** An address somebody might give: mostly of the GGTT's that lead to memory. */
static u32 ggtt_address(void) {
  const u32 page = GGTT_VRAM + below(GGTT_END - GGTT_VRAM);
  switch (below(8)) {
  case 0: return (u32)any();
  case 1: return page * PAGE + (PAGE - 4);
  case 2: return page * PAGE + below(PAGE);
  default: return page * PAGE;
  }
}
static u32 value(u32 old) {
  const u32 bit = BIT(below(32)), low = BIT(below(16));
  switch (below(12)) {
  case 0: return (u32)any();
  case 1: return 0;
  case 2: return ONES;
  case 3: return bit;
  case 4: return low << 16 | low;
  case 5: return low << 16;
  case 6: return old ^ bit;
  case 7: return old | bit;
  case 8: return below(64);
  case 9: return 0xffff0000 | (u32)(any() & 0xffff);
  default: return ggtt_address();
  }
}
static u64 entry(void) {
  const u64 page = below(AREA / PAGE);
  switch (below(10)) {
  case 0: return any();
  case 1: return 0;
  case 2: return (any() & 0xffffffffff000ull) | (any() & 3);
  // Around the end of video memory.
  case 3: return (VRAM - 2 * PAGE + below(4) * PAGE) | 3;
  case 4: return VRAM_DSM + page * PAGE + 3;
  default: return (AREA_AT + page * PAGE) | (one_in(2) ? 3 : 1) | (u64)below(4) << 52;
  }
}
/** A page of tables' entries that lead back into the area. */
static u64 table_entry(void) {
  u64 e = (AREA_AT + (u64)below(AREA / PAGE) * PAGE) | 3;
  if (one_in(2)) e |= 0x800;
  if (one_in(4)) e |= 0x80;
  if (one_in(16)) e |= 0x200;
  return one_in(12) ? any() : e;
}
/** Words as a ring or a batch has them: some commands with their right lengths, and what goes with them. */
static u32 command(void) {
  static const u32 known[] = {
      0x00000000, 0x01000000, 0x02800000, 0x02800101, 0x04000000, 0x04000001, 0x05000000, 0x05000001,
      0x10400002, 0x10000002, 0x11080001, 0x11081001, 0x12480002, 0x13004002, 0x13000001, 0x14800002,
      0x15000001, 0x17000003, 0x18800001, 0x18800101, 0x1a000001, 0x1c004003, 0x5c000000, 0x6904000a,
      0x7a000004, 0x7a000204, 0x54c00008, 0x51000010, 0x52000010, 0x5240000e, 0x5a000000, 0x60040000,
  };
  switch (below(8)) {
  case 0: return (u32)any();
  // Any client's, with any opcode, and few words.
  case 1: return below(8) << 29 | below(64) << 23 | below(4) << 16 | below(20);
  // 3D's and compute's.
  case 2: return 0x60000000 | below(4) << 27 | below(8) << 24 | below(256) << 16 | below(20);
  default: return known[below(COUNT(known))] ^ (one_in(6) ? BIT(below(32)) : 0);
  }
}
static u8 *area(struct card *c, bool system) {
  return system ? guest(c, AREA_AT, AREA, true, "the test") : vram(c, AREA_AT, AREA, "the test");
}
static void put_page(struct card *c) {
  u8 *a = area(c, one_in(2));
  if (a == NULL) return;
  u8 *page = a + below(AREA / PAGE) * PAGE;
  const u32 kind = below(6);
  DOING("puts a page of kind %u at %zx", kind, (size_t)(page - a));
  for (u32 i = 0; i < PAGE;) {
    u64 v;
    u32 n = 4;
    switch (kind) {
    case 0: v = any(), n = 8; break;
    case 1: v = table_entry(), n = 8; break;
    case 2:
      v = command();
      memcpy(page + i, &v, 4);
      // (Its other words: addresses and numbers.)
      for (u32 k = below(6); k > 0 && i + 8 <= PAGE; k--) {
        i += 4;
        v = value(0);
        memcpy(page + i, &v, 4);
      }
      break;
    case 3: v = ggtt_address(); break;
    case 4: v = value(0); break;
    default: v = 0;
    }
    memcpy(page + i, &v, n);
    i += n;
  }
}
/** A context's image, as far as it's one for the engine: its registers' offsets and what's in them. */
static u32 put_context(struct card *c, enum engine e) {
  u8 *a = area(c, false);
  const u32 page = below(AREA / PAGE - 8), at = (GGTT_VRAM + page) * PAGE;
  u32 *w = (u32 *)(a + (page + 1) * PAGE);
  const u32 base = ENGINE[e].base;
  static const u16 first[] = {0x244, 0x34,  0x30,  0x38,  0x3c,  0x168, 0x140, 0x110,
                              0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4, 0x120, 0x124};
  static const u16 second[] = {0x3a8, 0x3ac, 0x108, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270};
  memset(w, 0, PAGE);
  w[1] = 0x11081000 | (2 * COUNT(first) - 1);
  for (u32 i = 0; i < COUNT(first); i++) w[2 + 2 * i] = base + first[i];
  w[0x21] = 0x11081000 | (2 * COUNT(second) - 1);
  for (u32 i = 0; i < COUNT(second); i++) w[0x22 + 2 * i] = base + second[i];
  w[3] = 0x00090009;
  w[5] = one_in(8) ? value(0) : below(16) * 8;
  w[7] = one_in(8) ? value(0) : below(512) * 8;
  w[9] = one_in(8) ? value(0) : (GGTT_VRAM + below(AREA / PAGE)) * PAGE;
  w[0xb] = one_in(8) ? value(0) : 0x3001;
  const u64 root = table_entry();
  w[0x31] = (u32)(root >> 32);
  w[0x33] = (u32)root;
  if (one_in(3)) w[below(1024)] = value(0);
  return at;
}

// --------------------------------------------------------------------- GuC

/** Its memory, apart from the area, where nothing's written by chance: firmware that's made up, its ADS, its rings. */
enum {
  GUC_PAGE = 0x20000,
  GUC_BYTES = 0x240000,
  ADS_AT = 0x20000,
  LOG_AT = 0x100000,
  RINGS_AT = 0x210000,
  CODE = 64 << 10,
};
#define GUC_AT (2 * GIB)
static u32 *guc_word(struct card *c, u32 at) { return (u32 *)vram(c, GUC_AT + at, 4, "the test"); }

/** Until its bits are v, or ms are over. */
static bool until(struct card *c, u32 at, u32 mask, u32 v, u32 ms) {
  const u64 end = us() + ms * 1000;
  while ((mmio_read(c, at) & mask) != v) {
    if (us() > end) return false;
    card_turn(c);
    usleep(20);
  }
  return true;
}
static bool guc_runs(struct card *c) { return FIELD(peek(c, 0xc000), 15, 8) == 0xf0; }
static bool ask_guc(struct card *c, u32 a, u32 b, u32 d, u32 e) {
  const u32 w[4] = {a, b, d, e};
  for (u32 i = 0; i < 4; i++) mmio_write(c, 0x190240 + i * 4, w[i]);
  mmio_write(c, 0x1901f0, 0);
  return until(c, 0x190240, BIT(31), BIT(31), 50) && FIELD(mmio_read(c, 0x190240), 30, 28) == 7;
}
/** Loads it, and has its rings on, as tests/guc.c and first-driver.c do it, with the least it takes. */
static void start_guc(struct card *c) {
  const u32 at = (u32)GUC_PAGE * PAGE;
  for (u32 i = 0; i < GUC_BYTES / PAGE; i++) ggtt_set(c, GUC_PAGE + i, (GUC_AT + (u64)i * PAGE) | 3);
  tlb_forget_ggtt(c);
  memset(guc_word(c, 0), 0, GUC_BYTES);
  // A header, code and a key.
  u32 *file = guc_word(c, 0);
  file[0] = 6, file[1] = 32 + 96 + 96 + 1, file[4] = 0x8086, file[6] = file[1] + CODE / 4;
  file[7] = file[8] = 96, file[9] = 1, file[16] = 70 << 16 | 99 << 8, file[30] = 0x10000, file[31] = 0x00610100;
  for (u32 i = 32; i < 32 + CODE / 4 + 96; i++) file[i] = i * 0x9e3779b9u;
  // The ADS: policies, which engines there are, memory of its own.
  u32 *ads = guc_word(c, ADS_AT);
  ads[4100 / 4] = at + ADS_AT + 4572;
  ads[(4572 + 64) / 4] = 500000, ads[(4572 + 68) / 4] = 1, ads[(4572 + 72) / 4] = 15;
  ads[4104 / 4] = at + ADS_AT + 4668;
  u8 *map = (u8 *)ads + 4668;
  memset(map, 32, 16 * 32);
  for (enum engine e = RCS0; e <= CCS1; e++) {
    map[ENGINE[e].guc_class * 32 + ENGINE[e].logical] = ENGINE[e].irq_instance;
    ads[(4668 + 512 + ENGINE[e].guc_class * 4) / 4] |= BIT(ENGINE[e].irq_instance);
  }
  ads[4244 / 4] = at + ADS_AT + 0x1a000;

  if (!(peek(c, 0xc050) & 1)) mmio_write(c, 0xc050, 0x7f3000);
  if (!(peek(c, 0xc340) & 1)) mmio_write(c, 0xc340, 0x4000);
  mmio_write(c, 0x941c, 1 << 3);
  until(c, 0x941c, ONES, 0, 5);
  const u32 parameters[14] = {(at + LOG_AT) | 0x3f7, 0x800, 0x10, 0x40, (at + ADS_AT) / PAGE * 2, 0xe20b0000};
  for (u32 i = 0; i < 14; i++) mmio_write(c, 0xc184 + i * 4, parameters[i]);
  mmio_write(c, 0xc064, 0x03008602);
  mmio_write(c, 0xc200, at + 128 + CODE);
  const u32 dma[5] = {at, 8 << 16, 0x2000, 7 << 16, 128 + CODE};
  for (u32 i = 0; i < 5; i++) mmio_write(c, 0xc300 + i * 4, dma[i]);
  mmio_write(c, 0xc314, 0x00110011);
  until(c, 0xc000, 0xff00, 0xf000, 200);
  const u32 rings = at + RINGS_AT;
  const u32 keys[6][3] = {{0x903, 2, rings},         {0x902, 2, rings + 0x1000}, {0x904, 1, 4096},
                          {0x906, 2, rings + 0x800}, {0x905, 2, rings + 0x2000}, {0x907, 1, 131072}};
  bool all = guc_runs(c);
  for (u32 i = 0; i < 6 && all; i++) all = ask_guc(c, 0x508, keys[i][0] << 16 | keys[i][1], keys[i][2], 0);
  if (all && ask_guc(c, 0x4509, 1, 0, 0)) state->gucs++;
}
/** A message on its ring, nearly right; now and then the ring itself isn't. */
static void tell_guc(struct card *c) {
  static const u16 actions[] = {0x1000, 0x1000, 0x1001, 0x1001, 0x100b, 0x4502, 0x4502, 0x4503, 0x7000,
                                0x7002, 0x0509, 0x550e, 0x3003, 0x3004, 0x4100, 0x0506, 0x550c, 0x550d,
                                0x5507, 0x4000, 0x0030, 0x4601, 0x4602, 0x7003, 0x0508, 0x4509};
  u32 *to = guc_word(c, RINGS_AT), *from = guc_word(c, RINGS_AT + 0x800), *ring = guc_word(c, RINGS_AT + 0x1000);
  // What it said is taken; or it isn't.
  if (!one_in(20)) from[0] = from[1];
  u32 w[32], n = 1 + below(16);
  const u32 action = one_in(12) ? (u32)any() & 0xffff : actions[below(COUNT(actions))];
  w[0] = (one_in(12) ? below(8) : one_in(3) ? 0 : 2) << 28 | action;
  for (u32 i = 1; i < 32; i++) w[i] = one_in(3) ? value(0) : below(6);
  if (action == 0x4502 && !one_in(6)) {
    const enum engine e = below(CCS1 + 1);
    const u32 at = put_context(c, e) | 0x119;
    const u32 context[] = {w[0], 1, below(6), ENGINE[e].guc_class, 1, 0, 0, 0, 0, 0, at, 0};
    memcpy(w, context, sizeof context);
    n = COUNT(context);
  }
  if ((action == 0x1000 || action == 0x4503) && !one_in(6)) n = 2;
  if (action == 0x1001 && !one_in(6)) n = 3, w[2] = below(2);
  if (action == 0x100b) {
    for (u32 i = 2; i < 32; i += 2) w[i] = (0x2001 + below(6)) << 16 | 1;
    n = 2 + below(4) * 2;
  }
  u32 tail = to[1];
  if (tail >= 1024 || tail + n + 1 > 1024) {
    for (; tail < 1024; tail++) ring[tail] = 0;
    tail = 0;
  }
  ring[tail] = (u32)any() << 16 | (one_in(200) ? below(256) : n);
  memcpy(ring + tail + 1, w, n * 4);
  to[1] = one_in(500) ? value(0) : (tail + n + 1) % 1024;
  if (one_in(800)) to[below(3)] = value(0);
  DOING("tells GuC %x, %x, %x, %x (%u words)", w[0], w[1], w[2], w[3], n);
  mmio_write(c, 0x1901f0, 0);
}

// ------------------------------------------------------------------- steps

static struct reg **all;
static u32 known;

static void step(struct card *c) {
  const u32 what = below(100);
  if (what < 40) {
    struct reg *r = all[below(known)];
    const u32 v = value(r->value);
    DOING("writes %x to %s (%x)", v, r->name, r->at);
    mmio_write(c, r->at, v);
  } else if (what < 55) {
    struct reg *r = all[below(known)];
    DOING("reads %s (%x)", r->name, r->at);
    mmio_read(c, r->at);
  } else if (what < 58) {
    const u32 at = below(2 << 20) * 4, v = (u32)any();
    DOING("writes %x to %x, and reads it", v, at);
    mmio_write(c, at, v);
    mmio_read(c, at);
  } else if (what < 68) {
    const u32 page = one_in(6) ? below(1 << 20) : GGTT_VRAM + below(GGTT_END - GGTT_VRAM);
    const u64 e = entry();
    DOING("writes %llx to the GGTT's entry %x", (unsigned long long)e, page);
    ggtt_entry_write(c, page, e);
  } else if (what < 78) {
    put_page(c);
  } else if (what < 82) {
    tell_guc(c);
  } else if (what < 86) {
    const enum engine e = below(ENGINES);
    const u32 at = put_context(c, e);
    DOING("runs the context at %x on %s", at, ENGINE[e].name);
    engine_run(c, e, at | (one_in(2) ? 0x119 : 0x19));
  } else if (what < 88) {
    const enum engine e = below(ENGINES);
    DOING("has %s look, let go, or end", ENGINE[e].name);
    if (one_in(2)) engine_look(c, e);
    else if (one_in(2)) engine_take_off(c, e);
    else engine_kill(c, e);
  } else if (what < 97) {
    DOING("a turn");
    card_turn(c);
  } else if (what < 98) {
    const u32 at = below(1024) * 4, v = value(0);
    DOING("writes %x to configuration space %x", v, at);
    // (Asleep, or no bus master, it's of no use to this test for long.)
    config_write(c, at, &v, 4);
    config_write(c, 0xd4, (u8[]){0, 0}, 2);
    config_write(c, 4, (u8[]){6, 0}, 2);
  } else if (what < 99) {
    if (!one_in(8)) return;
    DOING("a reset");
    card_reset(c);
    config_write(c, 4, (u8[]){6, 0}, 2);
  } else {
    // The machine's memory goes, and comes back.
    DOING("unmaps memory");
    guest_unmap(c, AREA_AT, AREA, false);
    card_turn(c);
    const int f = memfd_create("machine-memory", MFD_CLOEXEC);
    if (f < 0 || ftruncate(f, AREA) != 0 || guest_map(c, AREA_AT, AREA, 0, f, !one_in(8)) != 0) abort();
  }
}

static void put_back(struct card *c) {
  // What makes the rest reachable: the GGTT's entries, both domains awake.
  for (u32 i = 0; i < AREA / PAGE; i++) {
    if (one_in(2)) ggtt_entry_write(c, GGTT_VRAM + i, (AREA_AT + (u64)i * PAGE) | 3);
    if (one_in(2)) ggtt_entry_write(c, GGTT_SYSTEM + i, (AREA_AT + (u64)i * PAGE) | 1);
  }
  mmio_write(c, 0xa188, 0x00010001);
  mmio_write(c, 0xa278, 0x00010001);
  DOING("loads GuC");
  start_guc(c);
}

/**
 * The guest's other CPUs, which write to memory at any time, also while the card reads there: whatever it looks at
 * twice may be something else the second time.
 */
static void *others(void *arg) {
  struct card *c = arg;
  u64 r = 0x1234567;
  u32 *words = (u32 *)vram(c, AREA_AT, AREA, "the test");
  u64 *table = (u64 *)vram(c, VRAM_GSM + GGTT_VRAM * 8, (GGTT_END - GGTT_VRAM) * 8, "the test");
  for (u32 i = 0;; i++) {
    r = r * 6364136223846793005ull + 1442695040888963407ull;
    const u32 at = (u32)(r >> 34) % (AREA / 4), n = (u32)(r >> 30) % 16;
    // (A bit, a word of nonsense, or what's a word further on.)
    if (n == 0) __atomic_store_n(&words[at], (u32)(r >> 32), __ATOMIC_RELAXED);
    else if (n < 8) __atomic_fetch_xor(&words[at], BIT(r >> 40 & 31), __ATOMIC_RELAXED);
    else if (at > 0) __atomic_store_n(&words[at], __atomic_load_n(&words[at - 1], __ATOMIC_RELAXED), __ATOMIC_RELAXED);
    if (i % 1024 == 0) {
      __atomic_fetch_xor(&table[at % (GGTT_END - GGTT_VRAM)], BIT64(r >> 50 & 63), __ATOMIC_RELAXED);
      usleep(100);
    }
  }
  return NULL;
}

static void run(u64 ms) {
  static struct card card;
  struct card *c = &card;
  c->o.verbose = true;
  card_new(c);
  const int f = memfd_create("machine-memory", MFD_CLOEXEC);
  if (f < 0 || ftruncate(f, AREA) != 0 || guest_map(c, AREA_AT, AREA, 0, f, true) != 0) abort();
  config_write(c, 4, (u8[]){6, 0}, 2);
  all = calloc(2 << 20, sizeof *all);
  for (u32 at = 0; at < 8 << 20; at += 4)
    if (reg_find(c, at) != NULL) all[known++] = reg_find(c, at);
  pthread_t thread;
  if (pthread_create(&thread, NULL, others, c) != 0) abort();
  const u64 end = us() + ms * 1000;
  size_t held = 0;
  for (u64 from = time_of(CLOCK_THREAD_CPUTIME_ID); us() < end;) {
    if (state->step % 5000 == 0) {
      // As it was at first, it has as much memory as then. (The sanitizers' malloc() doesn't say.)
      DOING("a reset, and memory that's lost");
      card_reset(c);
      say_forget(c);
      const size_t now = mallinfo2().uordblks;
      if (held == 0 && state->step >= 10000) held = now;
      if (held != 0 && now > held + (1 << 20)) {
        fprintf(stderr, "it holds %zu bytes, and held %zu at step 10000\n", now, held);
        fflush(stderr);
        _exit(4);
      }
      config_write(c, 4, (u8[]){6, 0}, 2);
      put_back(c);
      // (What it says fills no disk.)
      if (ftruncate(2, 0) == 0) lseek(2, 0, SEEK_SET);
    }
    state->step++;
    step(c);
    const u64 now = time_of(CLOCK_THREAD_CPUTIME_ID);
    if (now - from > state->longest) {
      state->longest = now - from;
      strcpy(state->slow, state->doing);
    }
    from = now;
  }
  state->done = true;
}

int main(int n, char **args) {
  const char *time = n > 1 ? args[1] : getenv("FUZZ_MS"), *with = n > 2 ? args[2] : getenv("FUZZ_SEED");
  const u64 ms = time != NULL ? strtoull(time, NULL, 0) : 600;
  const u64 began = with != NULL ? strtoull(with, NULL, 0) : 1;
  state = mmap(NULL, sizeof *state, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  const pid_t child = fork();
  if (child == 0) {
    mkdir("tmp", 0777);
    if (freopen("tmp/fuzz-card.txt", "w+", stderr) == NULL) _exit(3);
    setvbuf(stderr, NULL, _IOFBF, 1 << 16);
    seed = began * 0x9e3779b97f4a7c15ull | 1;
    run(ms);
    fflush(stderr);
    _exit(0);
  }
  // It has as long as it was given, and some more for its last step.
  int status = 0;
  bool stuck = true;
  u64 last = ~0ull;
  for (u64 since = us(); us() - since < 20000000;) {
    if (waitpid(child, &status, WNOHANG) == child) {
      stuck = false;
      break;
    }
    if (state->step != last) {
      last = state->step;
      since = us();
    }
    usleep(2000);
  }
  if (stuck) {
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
  }
  printf("%llu steps, GuC started %u times, the longest step %llu us: %s\n", (unsigned long long)state->step,
         state->gucs, (unsigned long long)state->longest, state->slow);
  if (!stuck && WIFEXITED(status) && WEXITSTATUS(status) == 0 && state->done && state->longest < MOST_US) return 0;
  printf("%s in step %llu of seed %llu: it %s; what the card said: tmp/fuzz-card.txt\n",
         stuck         ? "stuck"
         : state->done ? "too slow"
                       : "ended",
         (unsigned long long)state->step, (unsigned long long)began, state->doing);
  return 1;
}

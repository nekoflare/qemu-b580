// Pictures on the monitor, composed from planes of all kinds by chance: they
// have to be what one pixel after the other gives (screen_slow.h), and what's
// said to have changed from one to the next has to be all that has. The card is
// in this process.
//
//   screen [ROUNDS [SEED]]
//   screen speed      what they cost, and a window that SDL draws nowhere
#include "client.h"
#include "screen_slow.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static struct card card;
static struct card *const c = &card;

/** Pictures' memory: 128 MiB of video memory from there on, and of the GGTT. */
enum { MEMORY = 128 << 20, PICTURE = 0x10000000 };
#define PICTURE_AT (64 * MIB)
static u8 *memory;

static void set_up(void) {
  card_new(c);
  memory = vram(c, PICTURE_AT, MEMORY, "the test");
  for (u32 i = 0; i < MEMORY / PAGE; i++) ggtt_set(c, PICTURE / PAGE + i, (PICTURE_AT + (u64)i * PAGE) | 3);
}
static u64 ns(clockid_t which) {
  struct timespec t;
  clock_gettime(which, &t);
  return (u64)t.tv_sec * 1000000000 + (u64)t.tv_nsec;
}

// ---------------------------------------------------------------- by chance

static u64 seed = 88172645463325252ull;
static u32 below(u32 n) {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return (u32)((seed * 0x2545f4914f6cdd1dull >> 20) % n);
}
static bool one_in(u32 n) { return below(n) == 0; }
/** What pictures are in, 8 MiB; here and there a page of it isn't there. */
enum { USED = 8 << 20 };
/** Tables of pages of those, for planes in tiles: so many pages, from there on. */
enum { TABLES = 16 << 20, TABLE_PAGES = 64 };
static void random_entry(u32 i) { ((u64 *)(void *)(memory + TABLES))[i] = one_in(50) ? 0 : (PICTURE_AT + (u64)below(USED / PAGE) * PAGE) | 3; }

static u32 some_bits(void) { return below(1 << 16) << 16 | below(1 << 16); }
static void random_plane(struct pipe *p, int i, u32 width, u32 height) {
  struct layer *l = &p->layer[i];
  static const u8 formats[] = {8, 8, 8, 8, 4, 12, 28, 24, 0, 16, 2, 6, 10, 14, 1, 13};
  static const u32 tilings[] = {0, 1, 5};
  const u32 format = formats[below(COUNT(formats))], tiling = tilings[below(3)];
  const bool whole = one_in(4);
  l->on = i == 1 || one_in(3);
  l->live[CTL] = 1u << 31 | format << 23 | tiling << 10 | below(2) << 20 | below(4) << 16 | (one_in(6) ? 1 << 8 : 0) | (one_in(6) ? 2 : 0) | (i >= 4 && one_in(3) ? 1 << 19 : 0);
  // (An odd column of YUV's is half a pair.)
  const u32 w = whole ? (width + (format == 0)) & ~(u32)(format == 0) : 2 * (1 + below(width / 2)), h = whole ? height : 1 + below(height);
  l->live[SIZE] = (h - 1) << 16 | (w - 1);
  l->live[POS] = whole ? 0 : below(height) << 16 | below(width);
  l->live[OFFSET] = one_in(2) ? 0 : below(40) << 16 | below(20) * 2;
  const u32 bytes = (w + 40) * format_bytes(l->live[CTL]), unit = tiling == 0 ? 64 : tiling == 1 ? 512 : 128;
  l->live[STRIDE] = one_in(20) ? below(20) : (bytes + unit - 1) / unit + below(3);
  l->live[COLOR_CTL] = below(4) << 17 | below(4) << 4 | below(2) << 28 | (one_in(2) ? 1 << 13 : 0);
  if (one_in(2)) l->live[COLOR_CTL] = 1 << 13;
  l->live[KEYMSK] = one_in(5) ? 1u << 31 : 0;
  l->live[KEYMAX] = some_bits();
  l->live[CUS_CTL] = one_in(2) ? 1u << 31 | below(2) << 30 : 0;
  // (Half of those in tiles without a table, as PLANE_CHICKEN's bit 19 has it.)
  l->live[PLANE_MORE] = one_in(2) ? BIT(19) : 0;
  l->live[SURF] = PICTURE + (layer_by_table(l, i) ? TABLES + below(TABLE_PAGES - 16) * PAGE : below(USED / 2 / PAGE) * PAGE);
}
static void random_pointer(struct pipe *p, u32 width, u32 height) {
  struct layer *l = &p->layer[0];
  l->on = one_in(2);
  l->live[CTL] = (u32[]){0x27, 0x22, 0x23, 0x21}[below(4)] | below(2) << 15;
  l->live[CURBASE] = PICTURE + below(USED / 2 / PAGE) * PAGE;
  l->live[CURPOS] = (one_in(4) ? 1u << 31 | below(100) << 16 : below(height + 20) << 16) | (one_in(4) ? 0x8000 | below(100) : below(width + 20));
  l->live[CUR_FBC] = one_in(4) ? 1u << 31 | below(256) : 0;
}
static void random_scaler(u32 s, u32 width, u32 height) {
  const u32 at = 0x68100 + s * 0x100;
  poke(c, at + 0x80, one_in(3) ? 1u << 31 | below(6) << 25 : 0);
  poke(c, at + 0x70, one_in(2) ? 0 : below(width) << 16 | below(height));
  poke(c, at + 0x74, (1 + below(2 * width)) << 16 | (1 + below(2 * height)));
}
static void random_colors(void) {
  const u32 mode = below(4);
  poke(c, 0x4a480, (mode & 1 ? 1u << 31 : 0) | (mode & 2 ? 1 << 30 : 0) | below(2));
  poke(c, 0x49028, one_in(2) ? 1u << 31 : 0);
  if (one_in(2)) poke(c, 0x4a480, 0), poke(c, 0x49028, 0);
  const bool same = one_in(3);
  for (u32 i = 0; i < 256; i++) poke(c, 0x4a000 + i * 4, same ? i * 0x010101 : some_bits());
  mmio_write(c, 0x4a400, 1 << 15);
  for (u32 i = 0; i < 1024; i++) mmio_write(c, 0x4a404, some_bits());
  mmio_write(c, 0x4a484, 1 << 10);
  for (u32 i = 0; i < 129; i++) mmio_write(c, 0x4a488, i << 17);
  for (u32 i = 0; i < 6; i++) poke(c, 0x49010 + i * 4, some_bits());
  for (u32 i = 0; i < 3; i++) poke(c, 0x49030 + i * 4, one_in(2) ? 0 : some_bits() & 0x1fff), poke(c, 0x49040 + i * 4, one_in(2) ? 0 : some_bits() & 0x1fff);
}
/** Something small, as from one picture to the next. */
static const char *random_change(struct pipe *p, u32 width, u32 height) {
  const u32 i = 1 + below(LAYERS - 1);
  switch (below(10)) {
  case 0: return "nothing";
  case 1: case 2: {
    const u32 at = below(USED), n = one_in(2) ? 1 : 1 + below(20000);
    for (u32 k = at; k < at + n && k < USED; k++) memory[k] ^= (u8)(1 + below(255));
    return "memory";
  }
  case 3: random_pointer(p, width, height); return "the pointer";
  case 4: p->layer[0].live[CURPOS] = below(height) << 16 | below(width); return "the pointer's place";
  case 5: random_plane(p, (int)i, width, height); return "a plane";
  // (A flip to a picture that's the same, or isn't.)
  case 6: p->layer[i].live[SURF] ^= PAGE; return "a flip";
  case 7: random_colors(); return "colors";
  case 8: for (u32 k = 0; k < 40; k++) random_entry(below(TABLE_PAGES * PAGE / 8)); return "tables of pages";
  default: ggtt_set(c, PICTURE / PAGE + below(USED / PAGE), one_in(3) ? 0 : (PICTURE_AT + (u64)below(USED / PAGE) * PAGE) | 3); return "the GGTT";
  }
}
static bool alike(const u32 *a, const u32 *b, size_t n, size_t *where) {
  for (size_t i = 0; i < n; i++)
    if ((a[i] ^ b[i]) & 0xffffff) return *where = i, false;
  return true;
}
/** What was on the screen when it went wrong. */
static void tell(const struct pipe *p) {
  for (int i = 0; i < LAYERS; i++) {
    const struct layer *l = &p->layer[i];
    if (!l->on) continue;
    fprintf(stderr, "  layer %d:", i);
    for (u32 k = 0; k < 20; k++) fprintf(stderr, " %x", l->live[k]);
    fprintf(stderr, "\n");
  }
  fprintf(stderr, "  PIPESRC %x, scalers", peek(c, 0x6001c));
  for (u32 s = 0; s < 2; s++) fprintf(stderr, " %x %x %x", peek(c, 0x68180 + s * 0x100), peek(c, 0x68170 + s * 0x100), peek(c, 0x68174 + s * 0x100));
  fprintf(stderr, ", colors %x %x\n", peek(c, 0x4a480), peek(c, 0x49028));
}
static void by_chance(u32 rounds) {
  struct pipe *p = &c->display->pipe[0];
  static u32 last[1920 * 1080];
  for (u32 i = 0; i < USED / 4; i++) ((u32 *)(void *)memory)[i] = some_bits();
  for (u32 i = 0; i < TABLE_PAGES * PAGE / 8; i++) random_entry(i);
  u32 looks = 0, nothing = 0;
  u64 rows_changed = 0, rows_all = 0;
  for (u32 round = 0; round < rounds && checks_failed < 5; round++) {
    const u64 began = seed;
    for (u32 i = 0; i < USED / PAGE; i++) ggtt_set(c, PICTURE / PAGE + i, one_in(50) ? 0 : (PICTURE_AT + (u64)i * PAGE) | 3);
    // Mostly the pipe's picture is as large as the monitor's.
    const bool fits = !one_in(4), small = !one_in(4);
    const u32 width = small ? 64 + below(300) : 1920, height = small ? 64 + below(200) : 1080;
    p->t.width = width, p->t.height = height;
    poke(c, 0x6001c, fits ? (width - 1) << 16 | (height - 1) : (63 + below(400)) << 16 | (63 + below(300)));
    poke(c, 0x70034, some_bits());
    for (int i = 1; i < LAYERS; i++) random_plane(p, i, width, height);
    random_pointer(p, width, height);
    for (u32 s = 0; s < 2; s++) random_scaler(s, width, height);
    random_colors();
    const char *what = "all";
    for (u32 look = 0; look < 6; look++) {
      u32 w = 0, h = 0;
      size_t at = 0;
      const u8 *changed;
      if (look > 0) what = random_change(p, width, height);
      const u32 *right = slow_picture(c, &w, &h);
      if (right == NULL || w != width || h != height) bug("it's dark");
      const size_t n = (size_t)w * h;
      check(alike(right, display_picture(c, &w, &h), n, &at), "pixel %zu,%zu of a picture is wrong: round %u, seed %llu", at % w, at / w, round, (unsigned long long)began);
      bool later;
      const u32 *is = display_look(c, &w, &h, &changed, &later);
      check(alike(right, is, n, &at), "pixel %zu,%zu isn't right after a change (%s): round %u, look %u, seed %llu", at % w, at / w, what, round, look,
            (unsigned long long)began);
      for (u32 y = 0; y < h && look > 0; y++) {
        const bool new = changed != NULL && changed[y];
        rows_changed += new;
        rows_all++;
        if (!new) check(alike(last + (size_t)y * w, is + (size_t)y * w, w, &at), "row %u has changed (%s), and nobody was told: round %u, look %u, seed %llu", y, what, round, look, (unsigned long long)began);
        if (checks_failed > 0) return tell(p);
      }
      if (checks_failed > 0) return tell(p);
      memcpy(last, is, n * 4);
      looks++;
      nothing += changed == NULL;
    }
  }
  printf("%u pictures; of those with a small change %llu %% of the rows were made anew, and %u had none\n", looks, (unsigned long long)(rows_changed * 100 / (rows_all + 1)), nothing);
}

// -------------------------------------------------------------------- speed

/** Plane 1 as that, over all of the screen. */
static void plane(u32 control, u32 stride, u32 color) {
  struct layer *l = &c->display->pipe[0].layer[1];
  l->live[CTL] = 1u << 31 | control;
  l->live[STRIDE] = stride;
  l->live[POS] = 0;
  l->live[SIZE] = 1079u << 16 | 1919;
  l->live[OFFSET] = 0;
  l->live[COLOR_CTL] = color;
  l->live[SURF] = PICTURE;
  l->live[PLANE_MORE] = BIT(19);
  l->on = true;
}
/** Until it's there, and what all threads together computed. */
static void time_it(const char *name) {
  u64 best = ~0ull, all = ~0ull;
  u32 w, h;
  for (int i = 0; i < 20; i++) {
    const u64 t0 = ns(CLOCK_MONOTONIC), p0 = ns(CLOCK_PROCESS_CPUTIME_ID);
    if (display_picture(c, &w, &h) == NULL) bug("it's dark: %s", display_status(c));
    const u64 took = ns(CLOCK_MONOTONIC) - t0, computed = ns(CLOCK_PROCESS_CPUTIME_ID) - p0;
    if (took < best) best = took;
    if (computed < all) all = computed;
  }
  printf("%-40s %7.2f ms, %5.2f ms of CPU\n", name, (double)best / 1e6, (double)all / 1e6);
}
static void speed(void) {
  for (u32 i = 0; i < MEMORY / 4; i++) ((u32 *)(void *)memory)[i] = i * 0x9e3779b1u;
  static const struct {
    const char *name;
    u32 control, stride, color;
  } KINDS[] = {
      {"XRGB8888, linear", 8u << 23, 1920 * 4 / 64, 0x2000},
      {"XRGB8888, X", 8u << 23 | 1 << 10, 1920 * 4 / 512, 0x2000},
      {"XRGB8888, Tile4", 8u << 23 | 5 << 10, 1920 * 4 / 128, 0x2000},
      {"XBGR8888, Tile4", 8u << 23 | 1 << 20 | 5 << 10, 1920 * 4 / 128, 0x2000},
      {"XRGB2101010, Tile4", 4u << 23 | 5 << 10, 1920 * 4 / 128, 0x2000},
      {"XBGR16161616F, Tile4", 12u << 23 | 1 << 20 | 5 << 10, 1920 * 8 / 128, 0x2000},
      {"RGB565, linear", 28u << 23, 1920 * 2 / 64, 0x2000},
      {"YUYV, linear", 0, 1920 * 2 / 64, 0x2000 | 2 << 17},
      {"ARGB8888 premultiplied, Tile4", 8u << 23 | 5 << 10, 1920 * 4 / 128, 0x2000 | 2 << 4},
  };
  for (u32 i = 0; i < COUNT(KINDS); i++) {
    plane(KINDS[i].control, KINDS[i].stride, KINDS[i].color);
    time_it(KINDS[i].name);
  }
  plane(KINDS[2].control, KINDS[2].stride, KINDS[2].color);
  for (u32 i = 0; i < 256; i++) poke(c, 0x4a000 + i * 4, i * 0x010101);
  poke(c, 0x4a480, 1 << 30);
  time_it("Tile4, and a table for colors");
  static const u32 matrix[6] = {0x7800u << 16, 0, 0x7800, 0, 0, 0x7800u << 16};
  for (u32 i = 0; i < 6; i++) poke(c, 0x49010 + i * 4, matrix[i]);
  poke(c, 0x49028, 1u << 31);
  time_it("Tile4, a table and a matrix");
  poke(c, 0x4a480, 0);
  poke(c, 0x49028, 0);
  if (!window_open(c)) return;
  // The window, as the main loop has it, for two seconds each: nothing changes, some rows do, all of it does; and that 100 times a second.
  struct pipe *p = &c->display->pipe[0];
  for (int i = 0; i < 6; i++) {
    const int kind = i % 3;
    const u32 hz = i < 3 ? 60 : 100;
    if (i == 3) {
      // (The monitor's fourth mode: 1920x1080 at 99.93 Hz.)
      p->t.clock = 235500, p->t.htotal = 2080, p->t.vtotal = 1133;
      p->since = now_ns(c), p->blanks = 0;
    }
    const u64 t0 = ns(CLOCK_PROCESS_CPUTIME_ID), w0 = ns(CLOCK_MONOTONIC), until = w0 + 2000 * MS;
    // (Without what the changes themselves take.)
    u64 changed = 0, own = 0;
    for (u64 now; (now = ns(CLOCK_MONOTONIC)) < until;) {
      if (now - changed > 1000 * MS / hz && kind > 0) {
        changed = now;
        const u32 rows = kind == 1 ? 20 : 1080;
        const u64 t1 = ns(CLOCK_PROCESS_CPUTIME_ID);
        for (u32 k = 0; k < rows * 1920; k++) ((u32 *)(void *)memory)[k] += 0x10101;
        own += ns(CLOCK_PROCESS_CPUTIME_ID) - t1;
      }
      card_turn(c);
      window_turn(c);
      usleep(1000);
    }
    printf("a window at %3u Hz, %-20s %5.1f %% of a core\n", hz, kind == 0 ? "nothing changes" : kind == 1 ? "20 rows change" : "all changes",
           (double)(ns(CLOCK_PROCESS_CPUTIME_ID) - t0 - own) * 100 / (double)(ns(CLOCK_MONOTONIC) - w0));
  }
}

int main(int argc, char **argv) {
  set_up();
  if (argc > 1 && strcmp(argv[1], "speed") == 0) return speed(), 0;
  if (argc > 2) seed = strtoull(argv[2], NULL, 10);
  by_chance(argc > 1 ? (u32)atoi(argv[1]) : 150);
  return checks_failed != 0;
}

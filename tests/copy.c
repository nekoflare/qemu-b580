// The copy engine's commands, done fast (src/copy_fast.c) and as src/copy.c
// has them, a piece after the other: memory, compression's state, what's said
// and where a fault is have to be the same, for rectangles, pitches, tiles,
// pages and overlaps by chance. The card is in this process.
//
//   copy [ROUNDS [SEED]]
//   copy speed      how fast each kind of copy is
#define _GNU_SOURCE
#include "../src/copy.h"
#include "../src/gt.h"
#include "client.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int mem_fd(struct card *c);

static struct card card;
static struct card *const c = &card;

static u64 seed = 88172645463325252ull;
static u64 any(void) {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return seed * 0x2545f4914f6cdd1dull;
}
static u32 below(u32 n) { return (u32)((any() >> 20) % n); }
static bool one_in(u32 n) { return below(n) == 0; }

// ---------------------------------------------------------------- memory

/** Video memory for data and for tables, and the machine's; what a program sees of them begins at VA. */
#define DATA (1 * GIB)
#define TABLES (512 * MIB)
#define SYSTEM (256 * MIB)
#define VA 0x7f0000000000ull
static u8 *video, *machine;
static u64 tables_taken;
static const struct space space = {.root = TABLES, .asid = 7};
static u64 *entry_of(u64 va, int down_to) {
  u64 table = TABLES;
  for (int level = 4; level > down_to; level--) {
    u64 *e = (u64 *)(void *)vram(c, table + (va >> (12 + 9 * level)) % 512 * 8, 8, "the test");
    if (*e == 0) {
      tables_taken += PAGE;
      *e = (TABLES + tables_taken) | 3;
    }
    table = *e & 0xffffffffff000ull;
  }
  return (u64 *)(void *)vram(c, table + (va >> (12 + 9 * down_to)) % 512 * 8, 8, "the test");
}
/** Bit 11: it's video memory; bits 4:3 its PAT entry, of which the second is coherent. */
static void map(u64 va, u64 to, bool in_video, bool writable) {
  *entry_of(va, 0) = to | 1 | (writable ? 2 : 0) | (in_video ? 0x800 : 1 << 3);
}
static void map_large(u64 va, u64 to) { *entry_of(va, 1) = to | 0x80 | 0x800 | 3; }
static void unmap(void) {
  memset(vram(c, TABLES, tables_taken + PAGE, "the test"), 0, tables_taken + PAGE);
  tables_taken = 0;
  tlb_forget(c, ONES, 0, ~0ull);
}

static void set_up(void) {
  card_new(c);
  const u16 command = 6;
  config_write(c, 4, &command, 2);
  const int fd = memfd_create("machine", MFD_CLOEXEC);
  if (fd < 0 || ftruncate(fd, 256 << 20) != 0) bug("no memory");
  machine = mmap(NULL, 256 << 20, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (guest_map(c, SYSTEM, 256 * MIB, 0, fd, true) != 0) bug("the machine's memory isn't taken");
  // PAT 1 is coherent, and what's written by 2 may be compressed.
  poke(c, 0x4804, 2);
  poke(c, 0x4808, 1 << 9);
  video = vram(c, DATA, 1, "the test");
}

/** One command, all of its turns. */
static enum result run(const u32 *w, u32 n, u32 *turns) {
  struct engine_state *e = state_of(c, BCS0);
  e->has_space = e->by_ports = true;
  e->space = space;
  e->stuck = false;
  e->progress = 0;
  memcpy(e->words, w, n * 4);
  const struct job j = {.engine = BCS0, .who = "bcs0", .space = space};
  enum result r;
  u32 times = 0;
  do r = copy_command(c, &j, e->words, n), times++;
  while (r == MORE);
  if (turns != NULL) *turns = times;
  return r;
}
#define AT(va) (u32)(va), (u32)((u64)(va) >> 32)

// ----------------------------------------------------------------- speed

static u64 ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (u64)t.tv_sec * 1000000000 + (u64)t.tv_nsec;
}
static void time_it(const char *name, const u32 *w, u32 n, u64 bytes) {
  u64 best[2] = {~0ull, ~0ull};
  u32 turns = 0;
  for (int slow = 1; slow >= 0; slow--) {
    copy_slowly = slow;
    for (int i = 0; i < 12; i++) {
      const u64 t0 = ns();
      run(w, n, &turns);
      const u64 took = ns() - t0;
      if (took < best[slow]) best[slow] = took;
    }
  }
  printf("%-52s %8.2f GB/s %8.2f GB/s %9.1f us, %u turns\n", name, (double)bytes / (double)best[1], (double)bytes / (double)best[0],
         (double)best[0] / 1000, turns);
}
/** Two pictures of 32 bits a pixel, by XY_BLOCK_COPY_BLT. */
static void copy_words(u32 *w, u32 width, u32 height, u32 to_tile, u64 to, u32 from_tile, u64 from, u32 from_x) {
  static const u32 number[] = {[LINEAR] = 0, [TILE_X] = 1, [TILE4] = 2, [TILE64] = 3};
  const u32 bytes = 4, row = (width + from_x) * bytes, a = to_tile == LINEAR ? row : round_up(row, 512) / 4,
            b = from_tile == LINEAR ? row : round_up(row, 512) / 4;
  const u32 size = 1u << 29 | (width + from_x - 1) << 14 | (height - 1);
  const u32 all[22] = {0x50400014 | 2 << 19, (a - 1) | number[to_tile] << 30, 0, height << 16 | width, AT(to), 0, from_x,
                       (b - 1) | number[from_tile] << 30, AT(from), 0, 0, 0, 0, 0, size, 0, 15 << 8 | 8, size, 0, 15 << 8 | 8};
  memcpy(w, all, sizeof all);
}
static void speed(void) {
  // 64 MiB each: large pages of video memory, small ones of it in no order, the machine's.
  enum { LARGE = 0, SMALL = 256 << 20, MACHINES = 512 << 20 };
  for (u64 at = 0; at < 256 * MIB; at += 2 * MIB) map_large(VA + LARGE + at, DATA + at);
  for (u64 at = 0; at < 256 * MIB; at += PAGE) map(VA + SMALL + at, DATA + 256 * MIB + (at / PAGE * 40503 % (256 * MIB / PAGE)) * PAGE, true, true);
  for (u64 at = 0; at < 256 * MIB; at += PAGE) map(VA + MACHINES + at, SYSTEM + at, false, true);
  memset(video, 1, 512 * MIB);
  memset(machine, 1, 256 * MIB);
  printf("%-52s %13s %13s\n", "", "slow", "fast");
  u32 w[22];
  static const struct {
    const char *name;
    u32 to_tile, from_tile;
    u32 to, from, from_x;
  } PICTURES[] = {
      {"linear to linear", LINEAR, LINEAR, LARGE, LARGE + (64 << 20), 0},
      {"linear to linear, small pages", LINEAR, LINEAR, SMALL, SMALL + (64 << 20), 0},
      {"linear (machine) to Tile4", TILE4, LINEAR, LARGE, MACHINES, 0},
      {"linear to Tile4", TILE4, LINEAR, LARGE, LARGE + (64 << 20), 0},
      {"linear to Tile4, small pages", TILE4, LINEAR, SMALL, SMALL + (64 << 20), 0},
      {"linear to Tile4, from column 5", TILE4, LINEAR, LARGE, LARGE + (64 << 20), 5},
      {"Tile4 to linear", LINEAR, TILE4, LARGE, LARGE + (64 << 20), 0},
      {"Tile4 to linear (machine)", LINEAR, TILE4, MACHINES, LARGE, 0},
      {"linear to Tile64", TILE64, LINEAR, LARGE, LARGE + (64 << 20), 0},
      {"Tile64 to linear", LINEAR, TILE64, LARGE, LARGE + (64 << 20), 0},
      {"linear to X", TILE_X, LINEAR, LARGE, LARGE + (64 << 20), 0},
      {"Tile4 to Tile4", TILE4, TILE4, LARGE, LARGE + (64 << 20), 0},
      {"Tile4 to Tile4, from column 5", TILE4, TILE4, LARGE, LARGE + (64 << 20), 5},
      {"Tile4 to Tile64", TILE64, TILE4, LARGE, LARGE + (64 << 20), 0},
  };
  static const u32 SIZES[][2] = {{1920, 1080}, {256, 256}, {16, 16}};
  for (u32 s = 0; s < COUNT(SIZES); s++) {
    printf("%u x %u:\n", SIZES[s][0], SIZES[s][1]);
    for (u32 i = 0; i < COUNT(PICTURES); i++) {
      copy_words(w, SIZES[s][0], SIZES[s][1], PICTURES[i].to_tile, VA + PICTURES[i].to, PICTURES[i].from_tile, VA + PICTURES[i].from,
                 PICTURES[i].from_x);
      time_it(PICTURES[i].name, w, 22, (u64)SIZES[s][0] * SIZES[s][1] * 4);
    }
  }
  printf("memory:\n");
  static const u32 LENGTHS[] = {4096, 65536, 16 << 20};
  for (u32 i = 0; i < COUNT(LENGTHS); i++) {
    const u32 n = LENGTHS[i], pages = n / 256;
    char name[80];
    snprintf(name, sizeof name, "MEM_COPY of %u KiB", n / 1024);
    const u32 copy[10] = {0x56880008, pages - 1, 0, 0, 0, AT(VA + LARGE), AT(VA + LARGE + (64 << 20)), 0};
    time_it(name, copy, 10, n);
    snprintf(name, sizeof name, "MEM_COPY of %u KiB, to the machine's", n / 1024);
    const u32 out[10] = {0x56880008, pages - 1, 0, 0, 0, AT(VA + LARGE), AT(VA + MACHINES), 0};
    time_it(name, out, 10, n);
    snprintf(name, sizeof name, "MEM_SET of %u KiB, as Linux clears", n / 1024);
    const u32 set[7] = {0x56c20005, PAGE - 1, n / PAGE - 1, PAGE - 1, AT(VA + LARGE), 0};
    time_it(name, set, 7, n);
    snprintf(name, sizeof name, "XY_FAST_COLOR_BLT of %u KiB, as Linux clears", n / 1024);
    const u32 color[16] = {0x5110000e, PAGE - 1, 0, (n / PAGE) << 16 | PAGE / 4, AT(VA + LARGE), 0};
    if (n / PAGE < 65536) time_it(name, color, 16, n);
  }
  // Memory that nobody has used yet, as a driver's new buffers mostly are: 256 MiB.
  for (int slow = 1; slow >= 0; slow--) {
    fallocate(mem_fd(c), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, DATA, 256 << 20);
    const u32 all[7] = {0x56c20005, PAGE - 1, 65535, PAGE - 1, AT(VA + LARGE), 0};
    copy_slowly = slow;
    const u64 t0 = ns();
    run(all, 7, NULL);
    const u64 took = ns() - t0;
    struct stat after;
    fstat(mem_fd(c), &after);
    printf("%-52s %8.2f GB/s, %llu MiB taken for all of video memory\n", slow ? "MEM_SET of 256 MiB nobody used, slowly" : "MEM_SET of 256 MiB nobody used", (double)(256 * MIB) / (double)took,
           (unsigned long long)after.st_blocks / 2048);
  }
  const u32 tiled[16] = {0x5110000e, 7680 / 4 - 1 | 2u << 30, 0, 1080 << 16 | 1920, AT(VA + LARGE), 0, 0x55667788, 0, 0, 0, 0, 0,
                         1u << 29 | 1919 << 14 | 1079, 0, 15 << 8 | 8};
  time_it("a color, 1920 x 1080 of Tile4", tiled, 16, 1920 * 1080 * 4);
}

// ---------------------------------------------------------------- by chance

/** What a program sees: two pieces of addresses, a hole after each; and the pages they may lead to. */
enum { WINDOW = 2 << 20, VIDEO = 4 << 20, MACHINE = 1 << 20, STATE = VIDEO / 512, NOTED = VIDEO / 256 / 8 };
static const u64 WINDOWS[2] = {VA, VA + 2 * WINDOW};
static u8 *at_first, *by_slow;
static FILE *said_to;

/** Pages in some order; now and then two are the same one, some aren't there, or can't be written, or are null pages. */
static const char *map_all(void) {
  static u32 order[VIDEO / PAGE];
  static char how[100];
  unmap();
  for (u32 i = 0; i < COUNT(order); i++) order[i] = i;
  const bool mixed = !one_in(4), twice = one_in(6), odd = one_in(6), machines = one_in(3), large = one_in(5), compressed = one_in(3);
  for (u32 i = COUNT(order) - 1; mixed && i > 0; i--) {
    const u32 j = below(i + 1), was = order[i];
    order[i] = order[j];
    order[j] = was;
  }
  for (u32 w = 0; w < 2; w++) {
    if (large && w == 1) {
      map_large(WINDOWS[w], DATA + (one_in(2) ? VIDEO / 2 : 0));
      continue;
    }
    const bool machines_all = machines && one_in(3);
    for (u32 i = 0; i < WINDOW / PAGE; i++) {
      const u64 va = WINDOWS[w] + i * PAGE;
      const u32 page = order[(twice && one_in(8) ? below(COUNT(order)) : w * WINDOW / PAGE + i) % COUNT(order)];
      const u32 kind = odd ? below(100) : 100;
      if (kind == 0) continue;
      if (kind == 1) *entry_of(va, 0) = 0x203;
      else if (machines && (machines_all || one_in(4))) map(va, SYSTEM + (u64)(twice ? page : i + w * 37) % (MACHINE / PAGE) * PAGE, false, kind != 2);
      else map(va, DATA + (u64)page * PAGE, true, kind != 2);
      if (compressed && one_in(2) && (*entry_of(va, 0) & 0x801) == 0x801) *entry_of(va, 0) |= 1 << 4;
    }
  }
  snprintf(how, sizeof how, "pages%s%s%s%s%s%s", mixed ? " mixed" : "", twice ? " twice" : "", odd ? " missing" : "", machines ? " of the machine's" : "",
           large ? " large" : "", compressed ? " compressed" : "");
  return how;
}
static u32 *put_address(u32 *w, u32 window, u32 grain) {
  const u64 at = WINDOWS[window] + (one_in(3) ? 0 : below(WINDOW / grain / 2) * grain);
  w[0] = (u32)at;
  w[1] = (u32)(at >> 32);
  return w;
}
/** Bytes of a linear address's grain: elements begin at multiples of their size, mostly. */
static u32 grain_of(u32 tile, u32 bytes) { return tile == 3 ? 65536 : tile != 0 ? PAGE : one_in(4) ? 1 : bytes == 12 ? 4 : bytes; }
static u32 pitch_of(u32 tile, u32 bytes, u32 width) {
  const u32 wide = tile == 0 ? 1 : tile == 1 ? 512 : tile == 2 ? 128 : 1024;
  u32 pitch = round_up(width * bytes, wide) + (one_in(2) ? 0 : below(4) * wide);
  // (Too short a one is wrong, and its rows overlap.)
  if (one_in(12)) pitch = round_up(pitch / 2 + 1, wide);
  if (one_in(40)) pitch += 4;
  return tile == 0 ? pitch - 1 : pitch / 4 - 1;
}
static const u8 BYTES[6] = {1, 2, 4, 8, 12, 16};
/** XY_BLOCK_COPY_BLT's words of one side: its type, size, levels and layers. */
static void put_picture(u32 *w, u32 width, u32 height, u32 tile) {
  const u32 type = one_in(5) ? 0 : one_in(4) ? 2 : one_in(20) ? 3 : 1, level = one_in(4) ? below(6) : 0, layer = one_in(4) ? below(3) : 0;
  w[0] = type << 29 | ((width << level) - 1) % 16384 << 14 | ((height << level) - 1) % 16384;
  w[1] = 2u << 21 | round_up(height, 4) / 4 << 4 | level;
  w[2] = layer << 21 | (tile == 3 && one_in(2) ? below(8) : 15) << 8 | below(3) << 3 | below(4);
}
static u32 command(u32 *w, char *name, size_t room) {
  const u32 depth = below(6), bytes = BYTES[depth];
  u32 a = below(4), b = below(4);
  if (bytes == 12 && !one_in(10)) a = b = 0;
  const u32 width = 1 + below(one_in(3) ? 24 : one_in(2) ? 1500 / bytes : 5000 / bytes), height = 1 + below(one_in(3) ? 8 : one_in(6) ? 1500 : 130);
  const u32 x = one_in(2) ? 0 : below(100), y = one_in(2) ? 0 : below(50), from_x = one_in(2) ? x : below(100), from_y = one_in(2) ? y : below(50);
  const u32 other = one_in(6) ? 0 : 1, kind = below(10);
  memset(w, 0, 22 * 4);
  if (kind < 5) {
    w[0] = 0x50400014 | depth << 19;
    w[1] = pitch_of(a, bytes, x + width) | a << 30;
    w[2] = y << 16 | x, w[3] = (y + height) << 16 | (x + width);
    put_address(w + 4, 0, grain_of(a, bytes));
    w[6] = one_in(3) ? below(9) << 16 | below(40) : 0;
    w[7] = from_y << 16 | from_x;
    w[8] = pitch_of(b, bytes, from_x + width) | b << 30;
    put_address(w + 9, other, grain_of(b, bytes));
    w[11] = one_in(3) ? below(9) << 16 | below(40) : 0;
    put_picture(w + 16, x + width, y + height, a);
    put_picture(w + 19, from_x + width, from_y + height, b);
    snprintf(name, room, "%u x %u of %u bytes to %u,%u in tiles %u from %u,%u in tiles %u", width, height, bytes, x, y, a, from_x, from_y, b);
    return 22;
  }
  if (kind == 5) {
    static const u8 numbers[6] = {0, 1, 3, 4, 3, 5};
    if (bytes == 12) return command(w, name, room);
    w[0] = 0x50800008 | a << 13 | b << 20;
    w[1] = numbers[depth] << 24 | (pitch_of(a, bytes, x + width) + 1) % 65536;
    w[2] = y << 16 | x, w[3] = (y + height) << 16 | (x + width);
    put_address(w + 4, 0, grain_of(a, bytes));
    w[6] = from_y << 16 | from_x;
    w[7] = (pitch_of(b, bytes, from_x + width) + 1) % 65536;
    put_address(w + 8, other, grain_of(b, bytes));
    snprintf(name, room, "XY_FAST_COPY_BLT of %u x %u of %u bytes to tiles %u from %u", width, height, bytes, a, b);
    return 10;
  }
  if (kind < 8) {
    w[0] = 0x5100000e | depth << 19;
    w[1] = pitch_of(a, bytes, x + width) | a << 30;
    w[2] = y << 16 | x, w[3] = (y + height) << 16 | (x + width);
    put_address(w + 4, 0, grain_of(a, bytes));
    for (u32 i = 0; i < 4; i++) w[7 + i] = one_in(4) ? 0x01010101 * below(3) : (u32)any();
    if (one_in(3)) w[8] = w[9] = w[10] = w[7] = 0;
    put_picture(w + 13, x + width, y + height, a);
    snprintf(name, room, "a color of %u bytes, %u x %u at %u,%u in tiles %u", bytes, width, height, x, y, a);
    return 16;
  }
  const u32 one = one_in(3) ? below(WINDOW / 2) : below(5000), rows = one > 5000 ? 1 + below(3) : 1 + below(100);
  const u32 stride = one_in(3) ? one : one_in(8) ? below(one + 1) : one + below(300), stride2 = one_in(2) ? stride : one + below(300);
  if (kind == 8) {
    w[0] = 0x56820008;
    w[1] = one, w[2] = rows - 1, w[3] = stride2, w[4] = stride;
    put_address(w + 5, other, 1);
    put_address(w + 7, 0, 1);
    // (Both a few bytes from each other.)
    if (one_in(6)) w[7] = w[5] + below(9000), w[8] = w[6];
    snprintf(name, room, "MEM_COPY of %u rows of %u bytes, %u from %u apart", rows, one + 1, stride + 1, stride2 + 1);
    return 10;
  }
  w[0] = 0x56c20005;
  w[1] = one, w[2] = rows - 1, w[3] = stride;
  put_address(w + 4, 0, 1);
  w[6] = one_in(2) ? 0 : (u32)any();
  snprintf(name, room, "MEM_SET of %u rows of %u bytes, %u apart", rows, one + 1, stride + 1);
  return 7;
}

/** What was said since the last time, without when. */
static void what_was_said(char *to, size_t room) {
  static long from;
  char line[1000];
  size_t n = 0;
  fflush(stderr);
  fseek(said_to, from, SEEK_SET);
  to[0] = 0;
  while (fgets(line, sizeof line, said_to) != NULL) {
    const size_t skip = strspn(line, " 0123456789.");
    n += (size_t)snprintf(to + n, room - n, "%s", line + (skip > 12 ? skip : 0));
    if (n >= room) break;
  }
  fseek(said_to, 0, SEEK_END);
  from = ftell(said_to);
}
/** What's noted of video memory, that something compressed it: a bit for each 256 bytes. */
static void compressed(u8 *to) {
  memset(to, 0, NOTED);
  for (u32 i = 0; i < VIDEO / 256; i++) to[i / 8] |= (u8)(vram_is_compressed(c, DATA + i * 256) << i % 8);
}
static bool was_compressed[VIDEO / 256];
static void fresh(void) {
  memcpy(video, at_first, VIDEO);
  memcpy(vram(c, VRAM_CCS + DATA / 512, STATE, "the test"), at_first + VIDEO, STATE);
  memcpy(machine, at_first + VIDEO + STATE, MACHINE);
  // (Some of it was, before.)
  vram_compressed(c, DATA, VIDEO, false);
  for (u32 i = 0; i < 64; i++) vram_compressed(c, DATA + at_first[i * 2] * 0x3f00ull, at_first[i * 2 + 1] * 256ull, true);
  for (u32 i = 0; i < VIDEO / 256; i++) was_compressed[i] = vram_is_compressed(c, DATA + i * 256);
  tlb_forget(c, ONES, 0, ~0ull);
  say_forget(c);
}
/**
 * A page that either way has lost sight of it comes to again, by another of its bytes, and hears then, too, whether that's compressed, or notes that it
 * is: so what's said of that depends on the order of things (compression() asks for it), and of what's noted only that it was written is asked here.
 */
static void leave_out_compression(char *words) {
  char *to = words;
  bool told = false;
  for (char *line = words, *end; *line != 0; line = end) {
    end = strchr(line, '\n');
    end = end == NULL ? line + strlen(line) : end + 1;
    const char was = *end;
    *end = 0;
    const bool of_it = strstr(line, "what compression made of it") != NULL;
    told |= of_it;
    const size_t n = of_it || (told && strstr(line, "said in all") != NULL) ? 0 : (size_t)(end - line);
    *end = was;
    memmove(to, line, n);
    to += n;
  }
  *to = 0;
}
static bool rightly_noted(const u8 *slow, const u8 *fast) {
  for (u32 i = 0; i < VIDEO / 256; i++)
    if ((fast[i / 8] & ~slow[i / 8]) >> i % 8 & 1 && !was_compressed[i] && memcmp(by_slow + i * 256, at_first + i * 256, 256) == 0) return false;
  return true;
}
static void by_chance(u32 rounds) {
  const size_t all = VIDEO + STATE + MACHINE;
  at_first = malloc(all);
  by_slow = malloc(all);
  for (size_t i = 0; i + 8 <= all; i += 8) {
    const u64 v = any();
    memcpy(at_first + i, &v, 8);
  }
  memset(at_first + VIDEO, 0x33, STATE);
  static char words[2][1 << 16];
  const char *how = map_all();
  u32 results[3] = {0}, fast = 0, slow = 0;
  for (u32 i = 0; i < rounds && checks_failed < 5; i++) {
    const u64 began = seed;
    if (i % 4 == 0) how = map_all();
    u32 w[22];
    char name[200];
    const u32 n = command(w, name, sizeof name);
    fresh();
    copy_slowly = true;
    const enum result right = run(w, n, NULL);
    what_was_said(words[0], sizeof words[0]);
    say_summary(c, false);
    what_was_said(words[1], sizeof words[1]);
    strncat(words[0], words[1], sizeof words[0] - strlen(words[0]) - 1);
    memcpy(by_slow, video, VIDEO);
    memcpy(by_slow + VIDEO, vram(c, VRAM_CCS + DATA / 512, STATE, "the test"), STATE);
    memcpy(by_slow + VIDEO + STATE, machine, MACHINE);
    static u8 noted[2][NOTED];
    compressed(noted[0]);
    fresh();
    copy_slowly = false;
    const u64 fast_before = copied_fast, slow_before = copied_slowly;
    const enum result is = run(w, n, NULL);
    fast += copied_fast != fast_before;
    slow += copied_slowly != slow_before;
    results[is]++;
    what_was_said(words[1], sizeof words[1]);
    static char more[1 << 16];
    say_summary(c, false);
    what_was_said(more, sizeof more);
    strncat(words[1], more, sizeof words[1] - strlen(words[1]) - 1);
    compressed(noted[1]);
    for (u32 k = 0; k < 2; k++) leave_out_compression(words[k]);
    const char *wrong = NULL;
    if (is != right) wrong = "how it ends";
    else if (memcmp(by_slow, video, VIDEO) != 0) wrong = "video memory";
    else if (memcmp(by_slow + VIDEO + STATE, machine, MACHINE) != 0) wrong = "the machine's memory";
    else if (memcmp(by_slow + VIDEO, vram(c, VRAM_CCS + DATA / 512, STATE, "the test"), STATE) != 0) wrong = "compression's state";
    else if (strcmp(words[0], words[1]) != 0) wrong = "what's said";
    else if (!rightly_noted(noted[0], noted[1])) wrong = "what's noted as compressed";
    if (wrong == NULL) continue;
    checks_failed++;
    printf("%s isn't the same, round %u, seed %llu: %s; %s\n", wrong, i, (unsigned long long)began, name, how);
    if (strcmp(words[0], words[1]) != 0) printf("--- slow:\n%s--- fast:\n%s", words[0], words[1]);
  }
  printf("%u copies and fills, %u of them faults: all or some of %u were done fast, of %u slowly\n", rounds, results[FAULTED], fast, slow);
}

/** Of a page only what's really read is asked for, and only what's written is noted, wherever its first bytes are. */
static void compression(void) {
  static char words[1 << 16];
  unmap();
  for (u32 i = 0; i < 16; i++) map(VA + i * PAGE, DATA + i * PAGE, true, true);
  for (u32 i = 8; i < 16; i++) *entry_of(VA + i * PAGE, 0) |= 1 << 4;
  copy_slowly = false;
  for (u32 tiled = 0; tiled < 2; tiled++)
    for (u32 at = 0; at < 2; at++) {
      // 1 KiB, or two rows of blocks, from 2 KiB into a page on, and either its beginning or that is compressed.
      vram_compressed(c, DATA, VIDEO, false);
      vram_compressed(c, DATA + at * 2048, 256, true);
      tlb_forget(c, ONES, 0, ~0ull);
      say_forget(c);
      what_was_said(words, sizeof words);
      const u32 plain[10] = {0x56820008, 1023, 0, 1023, 1023, AT(VA + 2048), AT(VA + 9 * PAGE + 2048)};
      const u32 tiles[10] = {0x50800008 | 2 << 13 | 2 << 20, 3u << 24 | 32, 16 << 16, 24 << 16 | 32, AT(VA + 9 * PAGE), 16 << 16, 32, AT(VA)};
      const u64 before = copied_fast;
      check(run(tiled ? tiles : plain, 10, NULL) == DONE && copied_fast != before, "it isn't copied, or not fast");
      what_was_said(words, sizeof words);
      check((strstr(words, "what compression made of it") != NULL) == (at != 0), "of %s with compression at its byte %u it's said: %s",
            tiled ? "a tile" : "a page", at * 2048, words[0] != 0 ? words : "nothing");
      for (u32 i = 0; i < 16; i++) {
        const bool is = vram_is_compressed(c, DATA + 9 * PAGE + i * 256), in = i >= 8 && i < 12;
        check(!is || in, "%s: byte %u of what was written is noted, and it wasn't", tiled ? "a tile" : "a page", i * 256);
        check(is || i != 8, "%s: nothing's noted where it was written first", tiled ? "a tile" : "a page");
      }
    }
}

/** Zeroes where there's no memory yet, with some pages here and there that were written to. */
static void holes(void) {
  unmap();
  for (u32 w = 0; w < 2; w++) map_large(WINDOWS[w], DATA + w * WINDOW);
  copy_slowly = false;
  for (u32 i = 0; i < 200 && checks_failed < 5; i++) {
    fallocate(mem_fd(c), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, DATA, VIDEO);
    memset(by_slow, 0, VIDEO);
    for (u32 n = below(40); n > 0; n--) {
      const u32 at = below(VIDEO);
      video[at] = by_slow[at] = (u8)(1 + below(255));
    }
    const u32 at = below(WINDOW), bytes = 1 + below(WINDOW - at);
    const u32 w[7] = {0x56c00005, bytes - 1, 0, 0, AT(VA + at), 0};
    memset(by_slow + at, 0, bytes);
    check(run(w, 7, NULL) == DONE && memcmp(by_slow, video, VIDEO) == 0, "%u bytes from %x on aren't all zeroes, or others are", bytes, at);
  }
}

int main(int argc, char **argv) {
  if (argc > 1 && strcmp(argv[1], "speed") == 0) return set_up(), speed(), 0;
  mkdir("tmp", 0777);
  setenv("NO_COLOR", "1", 1);
  if (freopen("tmp/copy-card.txt", "w", stderr) == NULL) return 1;
  said_to = fopen("tmp/copy-card.txt", "r");
  set_up();
  if (argc > 2) seed = strtoull(argv[2], NULL, 10);
  by_chance(argc > 1 ? (u32)atoi(argv[1]) : 3000);
  compression();
  holes();
  return checks_failed != 0;
}

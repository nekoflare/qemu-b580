// A batch for the render engine, drawn by a card in this process: from a file
// with all the memory it may look at, whose changed bytes are given back.
// Whoever has a fake GPU that only keeps batches can have pictures by it, and
// a file that's kept is a test (render_replay.test.sh).
//
//   render_replay FILE OUT      draws it; OUT has the pieces that may be written, as they are then
//   render_replay FILE...       draws them, and compares memory with what they say it is then
//   render_replay -m FILE       draws it with mistakes in it, and looks whether they're told
//   render_replay -r FILE       draws it, and looks whether another context that's told its state, as the recorder has it, is the same then
//   render_replay -t HOW FILE   draws it again and again, and says how long that takes (speed.sh); HOW is as --shaders has it
//   render_replay -w FILE       draws it, and writes into the file what memory is then, but for pages that aren't the same each time
//
// RECORD=FOLDER has the card record what it draws there (src/record.c), as b580 --record does.
//
// A file is, in words of 64 bits: "B580draw" ("B580comp": it's for a compute
// engine), the batch's address, how many
// pieces there are, and for each its address, its size (whole pages), and
// flags: 1 if it may be written, 2 if it's all 0; then the bytes of those that
// aren't, one after the other. What there is afterwards may follow: how many
// pieces, and for each its address and size, and then their bytes.
#include "../src/engines.h"
#include "../src/gt.h"
#include "client.h"
#include "gpu/stand_in.h"
#include <linux/perf_event.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static struct card card;
static struct card *const c = &card;

/** Video memory: what the GGTT has, from 1 MiB on; and the pieces', from 64 MiB on. */
static u32 taken = 0x100000;
static u64 pieces = 64 * MIB;
static u32 take(u32 bytes) {
  const u32 at = taken;
  taken += (bytes + PAGE - 1) & ~(PAGE - 1);
  if (taken > 64 * MIB) bug("more tables than there's room for");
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

/** The engine that carries it out. */
static enum engine on = RCS0;
enum { RING = 4 * PAGE };
struct context {
  u32 ring, page;
  u64 descriptor;
};
static struct context new_context(u32 space) {
  static const u16 first[] = {0x244, 0x34, 0x30, 0x38, 0x3c, 0x168, 0x140, 0x110, 0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4, 0x120, 0x124};
  static const u16 second[] = {0x3a8, 0x3ac, 0x108, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270};
  struct context x = {.ring = take(RING), .page = take(4 * PAGE)};
  x.descriptor = x.page | 0x119;
  u32 *w = at32(x.page + PAGE);
  const u32 base = ENGINE[on].base;
  w[1] = 0x1108101d;
  for (u32 i = 0; i < COUNT(first); i++) w[2 + 2 * i] = base + first[i];
  w[0x21] = 0x11081011;
  for (u32 i = 0; i < COUNT(second); i++) w[0x22 + 2 * i] = base + second[i];
  w[0x03] = 0x00090009;
  w[0x09] = x.ring;
  w[0x0b] = RING - PAGE + 1;
  w[0x33] = space | 0x1b, w[0x2f] = 1;
  return x;
}
static void set_right(void) {
  static const u32 domains[] = {0xa188, 0xa278, 0x38a188, 0x38a540, 0x38a548, 0x38a560, 0x38a564};
  for (u32 i = 0; i < COUNT(domains); i++) mmio_write(c, domains[i], 0x00010001);
  const u64 until = now_ns(c) + 2 * MS;
  while (now_ns(c) < until) card_turn(c);
  poke(c, ENGINE[RCS0].base + 0x29c, 8);
  poke(c, ENGINE[CCS0].base + 0x29c, 8);
  poke(c, 0x14800, 3);
  gt_first_since_reset(c, RCS0);
  gt_first_since_reset(c, CCS0);
}
static double seconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

struct piece {
  u64 va, size, flags, at;
};
static struct piece *piece;
static u64 pieces_n;
static u8 *where(u64 va, u64 size) {
  for (u64 i = 0; i < pieces_n; i++)
    if (va >= piece[i].va && va + size <= piece[i].va + piece[i].size) return vram(c, piece[i].at + va - piece[i].va, size, "the test");
  return NULL;
}
/** Reads a file's pieces into video memory, and makes an address space of them. */
static u32 load(FILE *f, const char *name, u64 *batch) {
  u64 head[3];
  if (fread(head, 8, 3, f) != 3 || head[2] > 1000000) bug("%s isn't a batch with its memory", name);
  on = memcmp(head, "B580comp", 8) == 0 ? CCS0 : RCS0;
  if (on == RCS0 && memcmp(head, "B580draw", 8) != 0) bug("%s isn't a batch with its memory", name);
  *batch = head[1];
  pieces_n = head[2];
  piece = calloc(pieces_n, sizeof *piece);
  for (u64 i = 0; i < pieces_n; i++)
    if (fread(&piece[i], 8, 3, f) != 3) bug("%s is cut off", name);
  const u32 space = take(PAGE);
  for (u64 i = 0; i < pieces_n; i++) {
    piece[i].at = pieces;
    pieces += (piece[i].size + PAGE - 1) & ~(u64)(PAGE - 1);
    u8 *to = vram(c, piece[i].at, piece[i].size, "the test");
    if (piece[i].flags & 2) memset(to, 0, piece[i].size);
    else if (fread(to, 1, piece[i].size, f) != piece[i].size) bug("%s is cut off", name);
    for (u64 p = 0; p < piece[i].size; p += PAGE) map(space, piece[i].va + p, piece[i].at + p, piece[i].flags & 1);
  }
  return space;
}
/** kill: the engine is stopped by force right in it. */
static bool draw(u32 space, u64 batch, bool kill) {
  struct context x = new_context(space);
  const u32 words[] = {0x04000001, 0, 0x18800101, (u32)batch, (u32)(batch >> 32), 0};
  memcpy(at32(x.ring), words, sizeof words);
  at32(x.page + PAGE)[0x07] = sizeof words;
  const double began = seconds();
  const u32 base = ENGINE[on].base;
  mmio_write(c, base + 0x510, (u32)x.descriptor);
  mmio_write(c, base + 0x514, (u32)(x.descriptor >> 32));
  mmio_write(c, base + 0x550, 1);
  if (kill) {
    while (seconds() < began + 0.02) card_turn(c);
    if (engine_running(c, on) == 0) printf("it was done before it could be stopped\n");
    engine_kill(c, on);
    set_right();
    return true;
  }
  const char *most = getenv("SECONDS_MOST");
  const double until = began + (most != NULL ? atof(most) : 60);
  while (engine_running(c, on) != 0 && seconds() < until) {
    const i64 next = card_turn(c);
    if (next > 0) usleep(5);
  }
  const bool done = engine_running(c, on) == 0;
  if (getenv("TIMES") != NULL) fprintf(stderr, "%s in %.1f ms\n", done ? "done" : "not done", (seconds() - began) * 1000);
  if (!done) {
    fprintf(stderr, "the batch isn't through\n");
    engine_kill(c, on);
    set_right();
  }
  return done;
}
/** How many bytes a file has of what's there afterwards, how many of them are something else, and how many by more than one. */
struct off {
  u64 all, off, far;
};
/** Whether memory is as the file says it is afterwards. A byte may be off by one, and one in a thousand by more: where edges and rounding meet. */
static bool compare(FILE *f, const char *name, struct off *o) {
  u64 n, wrong = 0, all = 0;
  *o = (struct off){0};
  if (fread(&n, 8, 1, f) != 1 || n > 1000000) return true;
  u64(*there)[2] = malloc(n * sizeof *there);
  if (there == NULL || fread(there, 16, n, f) != n) bug("%s is cut off", name);
  for (u64 i = 0; i < n; i++) {
    const u8 *is = where(there[i][0], there[i][1]);
    if (is == NULL) bug("%s has something at %llx afterwards that wasn't there before", name, (unsigned long long)there[i][0]);
    for (u64 k = 0; k < there[i][1]; k++, all++) {
      const int right = getc_unlocked(f), off = right - is[k];
      o->off += off != 0;
      if ((off > 1 || off < -1) && wrong++ >= all / 1000 + 10 && wrong < all / 1000 + 14)
        fprintf(stderr, "%s: the byte at %llx is %02x, not %02x\n", name, (unsigned long long)(there[i][0] + k), is[k], right);
    }
  }
  free(there);
  o->all = all;
  o->far = wrong;
  // (When it was drawn is in there, too. And 1/x on a GPU may differ in its last place: rays that graze an edge meet something else then, which
  // a filter against noise spreads. The CPU's own, one up in the last place, has 4.9 % of doom's bytes off, a GPU 0.8.)
  const bool good = wrong * (c->o.gpu ? 100 : 1000) <= all;
  if (!good) fprintf(stderr, "%s: %llu bytes, of which %llu are something else\n", name, (unsigned long long)all, (unsigned long long)wrong);
  return good;
}

// ---------------------------------------------------------------- state

/** Where nothing of a file's is. */
#define STATE 0x5b5900000000ull
static u32 state_words(u32 *to, u32 room) {
  const u32 n = render_state_commands(c, on, to, room);
  return n + engine_reg_commands(c, state_of(c, on), to + n, room - n);
}
static int state_again(const char *name) {
  FILE *f = fopen(name, "rb");
  if (f == NULL) return fprintf(stderr, "there's no %s\n", name), 2;
  u64 batch;
  const u32 space = load(f, name, &batch);
  if (!draw(space, batch, false)) return 1;
  static u32 first[4096], second[4096];
  const u32 n = state_words(first, COUNT(first) - 2);
  const u32 at = take(5 * PAGE);
  for (u32 p = 0; p < 5 * PAGE; p += PAGE) map(space, STATE + p, at + p, false);
  memcpy(at32(at), first, n * 4);
  at32(at)[n] = 0x05000000;
  if (!draw(space, STATE, false)) return 1;
  const u32 m = state_words(second, COUNT(second));
  // (A real card waits for ever with constants for which there's no room yet: 3DSTATE_PUSH_CONSTANT_ALLOC_VS and its like come first.)
  bool constants = false;
  for (u32 i = 0; on == RCS0 && i < n;) {
    const u32 op = first[i] >> 16;
    i += op == 0 || op == 0x680b || op == 0x6904 ? 1 : (first[i] & (op == 0x7917 ? 0x1ff : 0xff)) + 2;
    constants |= op == 0x786d || (op >= 0x7815 && op <= 0x781a && op != 0x7818);
    if (constants && op >= 0x7912 && op <= 0x7916) return printf("%s: constants are told before there's room for them\n", name), 1;
  }
  if (n > 20 && n == m && memcmp(first, second, n * 4) == 0) return 0;
  for (u32 i = 0; i < n || i < m; i++)
    if (i >= n || i >= m || first[i] != second[i])
      return printf("%s: the state it leaves is %u words of commands, and another context has %u of them then; word %u is %08x, not %08x\n", name, n, m,
                    i, second[i], first[i]), 1;
  return printf("%s: it leaves only %u words of state\n", name, n), 1;
}

// ---------------------------------------------------------------- again and again

/** Copies of what may be written, as it was before. */
static u8 **copies(void) {
  u8 **all = calloc(pieces_n, sizeof *all);
  for (u64 i = 0; i < pieces_n; i++) {
    if (!(piece[i].flags & 1)) continue;
    all[i] = malloc(piece[i].size);
    if (all[i] == NULL) bug("no memory");
    memcpy(all[i], vram(c, piece[i].at, piece[i].size, "the test"), piece[i].size);
  }
  return all;
}
static void put_back(u8 **all) {
  for (u64 i = 0; i < pieces_n; i++)
    if (all[i] != NULL) memcpy(vram(c, piece[i].at, piece[i].size, "the test"), all[i], piece[i].size);
}
/** Instructions of this process, and of the threads it has from now on, are counted; -1: they can't be. */
static int count_instructions(void) {
  struct perf_event_attr a = {.type = PERF_TYPE_HARDWARE, .size = sizeof a, .config = PERF_COUNT_HW_INSTRUCTIONS};
  a.inherit = a.exclude_kernel = a.exclude_hv = 1;
  return (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
}
/**
 * Draws it for a second and a half (what takes long, three times if that's done in twenty seconds). Of all that comes after the first time, when
 * the shaders are new, the least of each number is what counts.
 */
static int times(const char *name, int counter) {
  FILE *f = fopen(name, "rb");
  if (f == NULL) return fprintf(stderr, "there's no %s\n", name), 2;
  u64 batch;
  const u32 space = load(f, name, &batch);
  u8 **was = copies();
  const u32 tables = taken;
  double wall = 1e9, cpu = 1e9, count = 1e18, first = 0;
  const double began = seconds();
  for (int i = 0; i < 3000; i++) {
    const double gone = seconds() - began;
    if (i > 0 && gone > (i < 3 ? 20 : 1.5)) break;
    if (i > 0) put_back(was);
    // (Each has a context of its own, in the same place.)
    taken = tables;
    struct timespec t0, t1;
    u64 n0 = 0, n1 = 0;
    if (counter >= 0 && read(counter, &n0, 8) != 8) counter = -1;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t0);
    const double from = seconds();
    if (!draw(space, batch, false)) return printf("0 0 0 0 WRONG: it doesn't end\n"), 1;
    const double took = seconds() - from;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t1);
    if (counter >= 0 && read(counter, &n1, 8) != 8) counter = -1;
    const double used = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    if (i == 0) first = took;
    if (getenv("GPU_TIMES") != NULL) {
      fprintf(stderr, "-- time %d: %.1f ms, %.1f of the CPU's\n", i, took * 1e3, used * 1e3);
      gpu_summary(c);
    }
    // (Only if there's no other the first is one of them.)
    if (i == 1) wall = cpu = 1e9, count = 1e18;
    if (took < wall) wall = took;
    if (used < cpu) cpu = used;
    if ((double)(n1 - n0) < count) count = (double)(n1 - n0);
  }
  if (getenv("GPU_SAYS") != NULL) gpu_summary(c);
  struct off o;
  const bool good = compare(f, name, &o);
  printf("%.3f %.3f %.3f %.3f ", first * 1e3, wall * 1e3, cpu * 1e3, counter >= 0 ? count / 1e6 : 0);
  if (!good) printf("WRONG: %llu of %llu bytes are off\n", (unsigned long long)o.off, (unsigned long long)o.all);
  else if (o.all == 0) printf("nothing to compare with\n");
  else if (o.off == 0) printf("same\n");
  else printf("right, %llu of %llu bytes off, %llu by more than 1\n", (unsigned long long)o.off, (unsigned long long)o.all, (unsigned long long)o.far);
  return good ? 0 : 1;
}

/**
 * Writes at the end of a file what memory is afterwards, as far as it was written. Pages that aren't the same each time are left out: those with the
 * time it was drawn at, and shaders' scratch memory, which goes by which of the card's threads one had.
 */
static int write_after(const char *name) {
  FILE *f = fopen(name, "r+b");
  if (f == NULL) return fprintf(stderr, "there's no %s\n", name), 2;
  u64 batch;
  const u32 space = load(f, name, &batch);
  const long end = ftell(f);
  u8 **was = copies(), **then = NULL;
  u8 **differs = calloc(pieces_n, sizeof *differs);
  for (u64 i = 0; i < pieces_n; i++) differs[i] = calloc(piece[i].size / PAGE + 1, 1);
  for (int turn = 0; turn < 8; turn++) {
    c->o.shaders = turn % 2 ? SHADERS_NONE : SHADERS_SOME;
    if (turn > 0) put_back(was);
    if (!draw(space, batch, false)) return 1;
    if (turn == 0) then = copies();
    for (u64 i = 0; i < pieces_n; i++)
      for (u64 p = 0; then[i] != NULL && p < piece[i].size; p += PAGE)
        differs[i][p / PAGE] |= memcmp(then[i] + p, vram(c, piece[i].at + p, PAGE, "the test"), PAGE) != 0;
  }
  // (A page after a page is one with it, as long as they're of one piece.)
  u64 n = 0, size = 0, left_out = 0, of = 0;
  static u64 there[1 << 16][2];
  static const u8 *bytes[1 << 16];
  for (u64 i = 0; i < pieces_n; i++) {
    for (u64 p = 0; then[i] != NULL && p < piece[i].size; p += PAGE) {
      left_out += differs[i][p / PAGE];
      if (differs[i][p / PAGE] || memcmp(was[i] + p, then[i] + p, PAGE) == 0) continue;
      size += PAGE;
      if (n > 0 && of == i && there[n - 1][0] + there[n - 1][1] == piece[i].va + p) {
        there[n - 1][1] += PAGE;
        continue;
      }
      if (n == COUNT(there)) bug("%s: there's too much of it", name);
      of = i;
      there[n][0] = piece[i].va + p, there[n][1] = PAGE, bytes[n++] = then[i] + p;
    }
  }
  fseek(f, end, SEEK_SET);
  if (ftruncate(fileno(f), end) != 0) return 2;
  fwrite(&n, 8, 1, f);
  fwrite(there, 16, n, f);
  for (u64 i = 0; i < n; i++) fwrite(bytes[i], 1, there[i][1], f);
  printf("%s: %llu KiB afterwards; %llu KiB aren't the same each time, and left out\n", name, (unsigned long long)size / 1024,
         (unsigned long long)left_out * (PAGE / 1024));
  return fclose(f) == 0 ? 0 : 2;
}

// ---------------------------------------------------------------- mistakes

/** How many words a command of a batch has. */
static u32 length(u32 w) {
  if (w >> 29 == 0) return (w >> 23 & 63) < 16 ? 1 : (w & 0xff) + 2;
  return w >> 16 == 0x680b || w >> 16 == 0x6904 ? 1 : (w & 0xff) + 2;
}
/** The nth command of that kind (its upper half); NULL: there are fewer. */
static u32 *command(u64 batch, u32 op, u32 n) {
  for (u64 at = batch;;) {
    u32 *w = (u32 *)(void *)where(at, 4);
    if (w == NULL || w[0] >> 23 == 10) return NULL;
    if (w[0] >> 16 == op && n-- == 0) return w;
    at += length(w[0]) * 4;
  }
}
static const char SAID[] = "tmp/render-replay-said.txt";
static bool was_said(const char *words, long from) {
  static char text[1 << 18];
  FILE *f = fopen(SAID, "r");
  if (f == NULL) return false;
  fseek(f, from, SEEK_SET);
  text[fread(text, 1, sizeof text - 1, f)] = 0;
  fclose(f);
  return strstr(text, words) != NULL;
}
static int mistakes(const char *name) {
  static const struct {
    /** The command, all of which or one of which is changed: a word of it, by bits that are cleared and set. word 0: it's left out. */
    u32 op, word, clear, set;
    const char *said;
  } ALL[] = {
      {0x7a00, 0, 0, 0, "is still in the render cache"},
      {0x7810, 0, 0, 0, "this context never had a 3DSTATE_VS"},
      {0x7858, 0, 0, 0, "this context never had a 3DSTATE_URB_ALLOC_VS"},
      {0x7858, 2, 0xffff, 10, "has 10 entries for vertices"},
      {0x7858, 1, 0, 1000 << 10, "and the URB has 768 KiB"},
      {0x781b, 2, 0, BIT(31), "tessellation, which isn't simulated"},
      {0x7811, 7, 0, 1, "a geometry shader, which isn't simulated"},
      {0x791e, 1, BIT(11), 0, "14019857787"},
      {0x7820, 1, 0, 0, "enables no kernel"},
      {0x780d, 1, 0, 2 << 1, "3DSTATE_MULTISAMPLE says 4"},
      {0x6101, 5, 0, 0x40, "where nothing is mapped"},
      {0x6101, 11, 0, 0x40, "a jump out of the program"},
      {0x6101, 13, 0xfffff000, 0, "STATE_BASE_ADDRESS gives that 0 bytes"},
  };
  if (freopen(SAID, "w", stderr) == NULL) return 2;
  setvbuf(stderr, NULL, _IONBF, 0);
  int bad = 0;
  for (u32 i = 0; i < COUNT(ALL); i++) {
    FILE *f = fopen(name, "rb");
    if (f == NULL) return 2;
    u64 batch;
    const u32 space = load(f, name, &batch);
    fclose(f);
    u32 *w;
    for (u32 n = 0; (w = command(batch, ALL[i].op, n)) != NULL; n++) {
      const u32 many = length(w[0]);
      if (ALL[i].word == 0) {
        // (Empty ones are in its place, so that others of the kind are still counted from the first.)
        for (u32 k = 0; k < many; k++) w[k] = 0;
        n--;
      } else if (ALL[i].op == 0x7820) w[1] &= ~1u, w[8] &= ~1u;
      else w[ALL[i].word] = (w[ALL[i].word] & ~ALL[i].clear) | ALL[i].set;
    }
    fseek(stderr, 0, SEEK_END);
    const long from = ftell(stderr);
    draw(space, batch, false);
    if (!was_said(ALL[i].said, from)) {
      printf("%s with a mistake in command %04x: it isn't told that \"%s\"\n", name, ALL[i].op, ALL[i].said);
      bad = 1;
    }
    free(piece);
  }
  return bad;
}

int main(int argc, char **argv) {
  if (argc < 2) return fprintf(stderr, "%s FILE OUT, or %s FILE...\n", argv[0], argv[0]), 2;
  // $GPU: shaders run on the host's GPU of that name, too; $GPU_STOPS: each thread only goes there and back, whatever its program (tests/gpu.c).
  c->o.gpu_name = getenv("GPU");
  c->o.gpu = c->o.gpu_name != NULL;
  if (getenv("GPU_STOPS") != NULL) gpu_translate = stops;
  if (argc == 4 && strcmp(argv[1], "-t") == 0) {
    c->o.shaders = strcmp(argv[2], "all") == 0 ? SHADERS_ALL : strcmp(argv[2], "none") == 0 ? SHADERS_NONE : SHADERS_SOME;
    const int counter = count_instructions();
    card_new(c);
    set_right();
    return times(argv[3], counter);
  }
  if (argc == 3 && strcmp(argv[1], "-r") == 0) {
    card_new(c);
    set_right();
    return state_again(argv[2]);
  }
  if (argc == 3 && strcmp(argv[1], "-w") == 0) {
    card_new(c);
    set_right();
    return write_after(argv[2]);
  }
  const bool wrong_ones = argc == 3 && strcmp(argv[1], "-m") == 0;
  if (wrong_ones) {
    setenv("SECONDS_MOST", "0.3", 1);
    card_new(c);
    set_right();
    return mistakes(argv[2]);
  }
  const bool out = argc == 3 && access(argv[2], F_OK) != 0;
  c->o.verbose = getenv("VERBOSE") != NULL;
  c->o.record = getenv("RECORD");
  card_new(c);
  set_right();
  bool good = true;
  for (int i = 1; i < (out ? 2 : argc); i++) {
    FILE *f = fopen(argv[i], "rb");
    if (f == NULL) return fprintf(stderr, "there's no %s\n", argv[i]), 2;
    u64 batch;
    const u32 space = load(f, argv[i], &batch);
    // (The first is begun and given up, as a reset by GuC would have it.)
    if (i == 1 && !out) draw(space, batch, true);
    good &= draw(space, batch, false);
    if (out) {
      FILE *o = fopen(argv[2], "wb");
      if (o == NULL) return 2;
      for (u64 k = 0; k < pieces_n; k++)
        if (piece[k].flags & 1) fwrite(vram(c, piece[k].at, piece[k].size, "the test"), 1, piece[k].size, o);
      fclose(o);
    } else
    {
      struct off o;
      good &= compare(f, argv[i], &o);
      if (getenv("TIMES") != NULL) fprintf(stderr, "%s: %llu of %llu bytes off\n", argv[i], (unsigned long long)o.off, (unsigned long long)o.all);
    }
    fclose(f);
    free(piece);
  }
  return good ? 0 : 1;
}

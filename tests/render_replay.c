// A batch for the render engine, drawn by a card in this process: from a file
// with all the memory it may look at, whose changed bytes are given back.
// Whoever has a fake GPU that only keeps batches can have pictures by it, and
// a file that's kept is a test (render_replay.test.sh).
//
//   render_replay FILE OUT      draws it; OUT has the pieces that may be written, as they are then
//   render_replay FILE...       draws them, and compares memory with what they say it is then
//   render_replay -m FILE       draws it with mistakes in it, and looks whether they're told
//
// A file is, in words of 64 bits: "B580draw", the batch's address, how many
// pieces there are, and for each its address, its size (whole pages), and
// flags: 1 if it may be written, 2 if it's all 0; then the bytes of those that
// aren't, one after the other. What there is afterwards may follow: how many
// pieces, and for each its address and size, and then their bytes.
#include "../src/engines.h"
#include "../src/gt.h"
#include "client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
  const u32 base = ENGINE[RCS0].base;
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
  poke(c, 0x14800, 3);
  gt_first_since_reset(c, RCS0);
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
  if (fread(head, 8, 3, f) != 3 || memcmp(head, "B580draw", 8) != 0 || head[2] > 1000000) bug("%s isn't a batch with its memory", name);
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
  const u32 base = ENGINE[RCS0].base;
  mmio_write(c, base + 0x510, (u32)x.descriptor);
  mmio_write(c, base + 0x514, (u32)(x.descriptor >> 32));
  mmio_write(c, base + 0x550, 1);
  if (kill) {
    while (seconds() < began + 0.02) card_turn(c);
    if (engine_running(c, RCS0) == 0) printf("it was done before it could be stopped\n");
    engine_kill(c, RCS0);
    set_right();
    return true;
  }
  const char *most = getenv("SECONDS_MOST");
  const double until = began + (most != NULL ? atof(most) : 60);
  while (engine_running(c, RCS0) != 0 && seconds() < until) {
    const i64 next = card_turn(c);
    if (next > 0) usleep(5);
  }
  const bool done = engine_running(c, RCS0) == 0;
  if (getenv("TIMES") != NULL) fprintf(stderr, "%s in %.1f ms\n", done ? "done" : "not done", (seconds() - began) * 1000);
  if (!done) {
    fprintf(stderr, "the batch isn't through\n");
    engine_kill(c, RCS0);
    set_right();
  }
  return done;
}
/** Whether memory is as the file says it is afterwards. A byte may be off by one, and one in a thousand by more: where edges and rounding meet. */
static bool compare(FILE *f, const char *name) {
  u64 n, wrong = 0, all = 0;
  if (fread(&n, 8, 1, f) != 1 || n > 1000000) return true;
  u64(*there)[2] = malloc(n * sizeof *there);
  if (there == NULL || fread(there, 16, n, f) != n) bug("%s is cut off", name);
  for (u64 i = 0; i < n; i++) {
    const u8 *is = where(there[i][0], there[i][1]);
    if (is == NULL) bug("%s has something at %llx afterwards that wasn't there before", name, (unsigned long long)there[i][0]);
    for (u64 k = 0; k < there[i][1]; k++, all++) {
      const int right = fgetc(f), off = right - is[k];
      if ((off > 1 || off < -1) && wrong++ >= all / 1000 + 10 && wrong < all / 1000 + 14)
        printf("%s: the byte at %llx is %02x, not %02x\n", name, (unsigned long long)(there[i][0] + k), is[k], right);
    }
  }
  free(there);
  // (When it was drawn is in there, too.)
  const bool good = wrong * 1000 <= all;
  if (!good) printf("%s: %llu bytes, of which %llu are something else\n", name, (unsigned long long)all, (unsigned long long)wrong);
  return good;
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
  const bool wrong_ones = argc == 3 && strcmp(argv[1], "-m") == 0;
  if (wrong_ones) {
    setenv("SECONDS_MOST", "0.3", 1);
    card_new(c);
    set_right();
    return mistakes(argv[2]);
  }
  const bool out = argc == 3 && access(argv[2], F_OK) != 0;
  c->o.verbose = getenv("VERBOSE") != NULL;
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
      good &= compare(f, argv[i]);
    fclose(f);
    free(piece);
  }
  return good ? 0 : 1;
}

// The engines by themselves: a card in this process, contexts and rings put
// into its memory as a driver would, and given to an engine by its ports. What
// they do is looked at in memory, in the contexts they save, and in what's said.
#include "../src/engines.h"
#include "../src/gt.h"
#include "client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct card card;
static struct card *const c = &card;
static char said[] = "tmp/engines-said.txt";

/** Whether that was said since the last time this was asked; what was said is forgotten. */
static bool was_said(const char *words) {
  static char text[1 << 16];
  static long from;
  fflush(stderr);
  FILE *f = fopen(said, "r");
  if (f == NULL) return false;
  fseek(f, from, SEEK_SET);
  const size_t n = fread(text, 1, sizeof text - 1, f);
  text[n] = 0;
  from += (long)n;
  fclose(f);
  const bool is = words != NULL ? strstr(text, words) != NULL : strstr(text, "WRONG") != NULL || strstr(text, "unknown") != NULL;
  if (words != NULL && !is) printf("  what was said: %s\n", text);
  if (words == NULL && is) printf("  said: %s\n", text);
  return is;
}
#define nothing_said() check(!was_said(NULL), "something was said")
#define says(words) check(was_said(words), "it isn't said: %s", words)

// ------------------------------------------------------------- its memory

/** Video memory is taken from here on; the GGTT has it all at the same addresses. */
static u32 taken = 0x100000;
static u32 take(u32 bytes) {
  const u32 at = taken;
  taken += (bytes + PAGE - 1) & ~(PAGE - 1);
  for (u32 p = at; p < taken; p += PAGE) ggtt_set(c, p / PAGE, p | 3);
  memset(vram(c, at, taken - at, "the test"), 0, taken - at);
  return at;
}
static u32 *at32(u32 at) { return (u32 *)vram(c, at, 4, "the test"); }
static u64 *at64(u32 at) { return (u64 *)vram(c, at, 8, "the test"); }

/** An address space: its top table, and a page in it. */
static u32 new_space(void) { return take(PAGE); }
static void map(u32 top, u64 va, u32 to, bool writable) {
  u32 table = top;
  for (int level = 4; level > 0; level--) {
    u64 *e = at64(table + (u32)(va >> (12 + 9 * level)) % 512 * 8);
    if (*e == 0) *e = take(PAGE) | 3;
    table = (u32)*e & ~(PAGE - 1);
  }
  *at64(table + (u32)(va >> 12) % 512 * 8) = (u64)to | 0x801 | (writable ? 2 : 0);
}

// ------------------------------------------------------------- contexts

struct context {
  enum engine on;
  u32 ring, page, tail, size;
  u64 descriptor;
};
enum { RING = 4 * PAGE };
/** As xe_lrc.c makes the first ones. space 0: none. */
static struct context new_context(enum engine on, u32 space, u32 asid) {
  static const u16 first[] = {0x244, 0x34, 0x30, 0x38, 0x3c, 0x168, 0x140, 0x110, 0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4, 0x120, 0x124};
  static const u16 second[] = {0x3a8, 0x3ac, 0x108, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270};
  struct context x = {.on = on, .ring = take(RING), .page = take(4 * PAGE)};
  x.descriptor = x.page | 0x19 | (space != 0 ? 0x100 : 0);
  u32 *w = at32(x.page + PAGE);
  const u32 base = ENGINE[on].base;
  w[1] = 0x1108101d;
  for (u32 i = 0; i < COUNT(first); i++) w[2 + 2 * i] = base + first[i];
  w[0x21] = 0x11081011;
  for (u32 i = 0; i < COUNT(second); i++) w[0x22 + 2 * i] = base + second[i];
  w[0x03] = 0x00090009;
  w[0x09] = x.ring;
  w[0x0b] = RING - PAGE + 1;
  if (space != 0) w[0x33] = space | 0x1b, w[0x2f] = asid;
  return x;
}
static u32 *image(const struct context *x) { return at32(x->page + PAGE); }
static void push(struct context *x, const u32 *w, u32 n) {
  for (u32 i = 0; i < n; i++) {
    *at32(x->ring + x->tail) = w[i];
    x->tail = (x->tail + 4) % RING;
  }
}
#define PUSH(x, ...) push(x, (const u32[]){__VA_ARGS__}, COUNT(((const u32[]){__VA_ARGS__})))
static void turns(u32 ms) {
  const u64 until = now_ns(c) + ms * MS;
  while (now_ns(c) < until) {
    const i64 next = card_turn(c);
    if (next > 0) usleep(5);
  }
}
/** Tells the engine, by its ports, what's in the ring; goes on until the context has left it. */
static void submit(struct context *x) {
  if (x->tail % 8 != 0) PUSH(x, 0);
  image(x)[0x07] = x->tail;
  const u32 base = ENGINE[x->on].base;
  mmio_write(c, base + 0x510, (u32)x->descriptor);
  mmio_write(c, base + 0x514, (u32)(x->descriptor >> 32));
  mmio_write(c, base + 0x550, 1);
}
static bool idle(enum engine on, u32 ms) {
  const u64 until = now_ns(c) + ms * MS;
  while (engine_running(c, on) != 0 && now_ns(c) < until) card_turn(c);
  return engine_running(c, on) == 0;
}
static void run(struct context *x) {
  submit(x);
  check(idle(x->on, 1000), "%s isn't through after a second", ENGINE[x->on].name);
}
/** A batch, in a context's own space or by the GGTT, and how to start it. */
static u32 batch(const u32 *w, u32 n) {
  const u32 at = take(n * 4 + 1024);
  memcpy(at32(at), w, n * 4);
  return at;
}
#define BATCH(...) batch((const u32[]){__VA_ARGS__}, COUNT(((const u32[]){__VA_ARGS__})))
#define END 0x05000000
#define SDI_GGTT 0x10400002
#define SDI 0x10000002
#define START_GGTT 0x18800001
#define START 0x18800101

int main(void) {
  if (freopen(said, "w", stderr) == NULL) return 1;
  setvbuf(stderr, NULL, _IONBF, 0);
  c->o.verbose = false;
  card_new(c);
  // (That their registers aren't set up is known, and none of this test's.)
  for (enum engine e = 0; e < ENGINES; e++) gt_first_since_reset(c, e);
  mmio_write(c, 0xa188, 0x00010001);
  mmio_write(c, 0xa278, 0x00010001);
  turns(2);
  for (enum engine e = 0; e < ENGINES; e++) poke(c, ENGINE[e].base + 0x29c, 8);
  poke(c, 0x14800, 3);
  poke(c, 0x190030, ONES), poke(c, 0x190090, 0), poke(c, 0x1900a0, 0);
  was_said("");

  // A job as Linux's and TypeScriptOS's drivers send them, twice, on each engine of the main GT.
  for (enum engine on = RCS0; on <= CCS1; on++) {
    struct context x = new_context(on, 0, 0);
    const u32 numbers = take(PAGE), out = take(PAGE);
    const bool copies = on == BCS0 || on == BCS8;
    const u32 b = BATCH(SDI_GGTT, out + 0x10, 0, 0x4a534f53, END);
    PUSH(&x, 0x04000001, 0);
    for (u32 n = 1; n <= 2; n++) {
      PUSH(&x, 0x12480002, 0x3a8, numbers + 16, 0);
      if (copies) PUSH(&x, SDI_GGTT, numbers + 8, 0, n);
      else
        PUSH(&x, 0x02800101, 0x7a000004 | (on == RCS0 ? 1 << 10 : 0), 0x20304c0c | (on == RCS0 ? 0x10 : 0), 0xd0, 0, 0, 0, 0x02800100, SDI_GGTT,
             numbers + 8, 0, n);
      PUSH(&x, START_GGTT, b, 0, 0x04000000);
      if (copies) PUSH(&x, 0x13004002, numbers | 4, 0, n);
      else PUSH(&x, 0x7a000004, 0x01104080, numbers, 0, n, 0);
      PUSH(&x, 0x01000000, 0x04000001, 0x02800000);
      run(&x);
      check(at32(numbers)[0] == n && at32(numbers)[2] == n, "%s: job %u: done %u, begun %u", ENGINE[on].name, n, at32(numbers)[0], at32(numbers)[2]);
      check(at32(out)[4] == 0x4a534f53, "%s: its batch wrote %x", ENGINE[on].name, at32(out)[4]);
      const u32 *w = image(&x);
      check(w[0x05] == x.tail && w[0x07] == x.tail, "%s: saved head %x, tail %x, not %x", ENGINE[on].name, w[0x05], w[0x07], x.tail);
      check(w[0x03] == (on == CCS0 || on == CCS1 ? 0xffff0048 : 0xffff0008), "%s: saved control %x", ENGINE[on].name, w[0x03]);
      check(w[0x01] == 0x1108101d && w[0x61] == 0x1108106d && w[0xd9] == 0x1102100b, "%s: what it saved isn't a context", ENGINE[on].name);
      check(w[0x62] == ENGINE[on].base + 0x588 && w[0xc4] == ENGINE[on].base + 0x68, "%s: its registers aren't where they belong", ENGINE[on].name);
    }
    nothing_said();
  }

  // Copies in a space of the context's own: memory at 256 GiB as it lies, and a page of the machine's side of it elsewhere.
  {
    const u32 space = new_space(), from = take(256 * KIB), to = take(256 * KIB);
    for (u32 i = 0; i < 64; i++) map(space, 0x4000000000 + from + i * PAGE, from + i * PAGE, false), map(space, 0x7ffff0000000 + i * PAGE, to + i * PAGE, true);
    for (u32 i = 0; i < 64 * KIB; i++) at32(from)[i] = i * 0x9e3779b1;
    struct context x = new_context(BCS8, space, 7);
    const u32 b = take(PAGE);
    map(space, 0x10000, b, false);
    const u32 low = (u32)(0x4000000000 + from), words[] = {
        0x56800008 | 1 << 19, 255, 0, 255, 255, low, 0x40, 0xf0000000, 0x7fff, 0x30000018, // 64 KiB by 256
        0x56820008, 99, 7, 1023, 2047, low + 64, 0x40, 0xf0020080, 0x7fff, 0x30000018,     // 8 rows of 100 bytes
        0x56c20005, PAGE - 1, 3, PAGE - 1, 0xf0030000, 0x7fff, 0xa5000018,                 // 4 pages of a5
        0x13004003, 0xf003f000, 0x7fff, 0x12345678, 0x9abcdef0, END};
    memcpy(at32(b), words, sizeof words);
    PUSH(&x, 0x04000001, 0, START, 0x10000, 0, 0x01000000);
    run(&x);
    check(memcmp(at32(from), at32(to), 64 * KIB) == 0, "64 KiB aren't copied");
    bool rows = true;
    for (u32 y = 0; y < 8; y++) rows &= memcmp((u8 *)at32(from) + 64 + y * 1024, (u8 *)at32(to) + 0x20080 + y * 2048, 100) == 0;
    check(rows && at32(to)[0x20080 / 4 + 25] == 0, "8 rows aren't copied");
    check(at32(to)[0x30000 / 4] == 0xa5a5a5a5 && at32(to)[0x34000 / 4 - 1] == 0xa5a5a5a5 && at32(to)[0x34000 / 4] == 0, "4 pages aren't filled");
    check(at32(to)[0x3f000 / 4] == 0x12345678 && at32(to)[0x3f004 / 4] == 0x9abcdef0, "the flush wrote %x %x", at32(to)[0x3f000 / 4],
          at32(to)[0x3f004 / 4]);
    nothing_said();
  }
  if (checks_failed == 0) printf("engines and copies are as they should be\n");
  return checks_failed != 0;
}

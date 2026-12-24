// The engines by themselves: a card in this process, contexts and rings put
// into its memory as a driver would, and given to an engine by its ports. What
// they do is looked at in memory, in the contexts they save, and in what's said.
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
  const bool is =
      words != NULL ? strstr(text, words) != NULL : strstr(text, "WRONG") != NULL || strstr(text, "unknown") != NULL;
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
  static const u16 first[] = {0x244, 0x34,  0x30,  0x38,  0x3c,  0x168, 0x140, 0x110,
                              0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4, 0x120, 0x124};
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
/** What this process has computed: how long a turn takes shouldn't hang on who else is busy on the computer. */
static u64 cpu_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
  return (u64)t.tv_sec * 1000000000ull + (u64)t.tv_nsec;
}
/** So long, and so many turns at the least: others may have the CPU all the while. */
static void turns(u32 ms) {
  const u64 until = now_ns(c) + ms * MS;
  for (u32 n = 0; n < 100 || now_ns(c) < until; n++)
    if (card_turn(c) > 0) usleep(5);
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
  for (u32 n = 0; engine_running(c, on) != 0 && (n < 10000 || now_ns(c) < until); n++) card_turn(c);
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

static void set_right(void) {
  // Every domain is awake.
  static const u32 domains[] = {0xa188, 0xa278, 0x38a188, 0x38a540, 0x38a548, 0x38a560, 0x38a564};
  for (u32 i = 0; i < COUNT(domains); i++) mmio_write(c, domains[i], 0x00010001);
  turns(2);
  for (enum engine e = 0; e < ENGINES; e++) poke(c, ENGINE[e].base + 0x29c, 8);
  // (What else has to be set up is tests/gt.c's.)
  poke(c, 0x14800, 3);
  for (enum engine e = 0; e < ENGINES; e++) gt_first_since_reset(c, e);
  poke(c, 0x190030, ONES), poke(c, 0x190090, 0), poke(c, 0x1900a0, 0);
  was_said("");
}
static void set_up(void) {
  if (freopen(said, "w", stderr) == NULL) exit(1);
  setvbuf(stderr, NULL, _IONBF, 0);
  c->o.verbose = false;
  card_new(c);
  set_right();
}

static void jobs(void) {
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
        PUSH(&x, 0x02800101, 0x7a000004 | (on == RCS0 ? 1 << 10 : 0), 0x20304c0c | (on == RCS0 ? 0x10 : 0), 0xd0, 0, 0,
             0, 0x02800100, SDI_GGTT, numbers + 8, 0, n);
      PUSH(&x, START_GGTT, b, 0, 0x04000000);
      if (copies) PUSH(&x, 0x13004002, numbers | 4, 0, n);
      else PUSH(&x, 0x7a000004, 0x01104080, numbers, 0, n, 0);
      PUSH(&x, 0x01000000, 0x04000001, 0x02800000);
      run(&x);
      check(at32(numbers)[0] == n && at32(numbers)[2] == n, "%s: job %u: done %u, begun %u", ENGINE[on].name, n,
            at32(numbers)[0], at32(numbers)[2]);
      check(at32(out)[4] == 0x4a534f53, "%s: its batch wrote %x", ENGINE[on].name, at32(out)[4]);
      const u32 *w = image(&x);
      check(w[0x05] == x.tail && w[0x07] == x.tail, "%s: saved head %x, tail %x, not %x", ENGINE[on].name, w[0x05],
            w[0x07], x.tail);
      check(w[0x03] == (on == CCS0 || on == CCS1 ? 0xffff0048 : 0xffff0008), "%s: saved control %x", ENGINE[on].name,
            w[0x03]);
      check(w[0x01] == 0x1108101d && w[0x61] == 0x1108106d && w[0xd9] == 0x1102100b,
            "%s: what it saved isn't a context", ENGINE[on].name);
      check(w[0x62] == ENGINE[on].base + 0x588 && w[0xc4] == ENGINE[on].base + 0x68,
            "%s: its registers aren't where they belong", ENGINE[on].name);
    }
    nothing_said();
  }
}

static void copies(void) {
  // Copies in a space of the context's own: memory at 256 GiB as it lies, and a page of the machine's side of it
  // elsewhere.
  {
    const u32 space = new_space(), from = take(256 * KIB), to = take(256 * KIB);
    for (u32 i = 0; i < 64; i++)
      map(space, 0x4000000000 + from + i * PAGE, from + i * PAGE, false),
          map(space, 0x7ffff0000000 + i * PAGE, to + i * PAGE, true);
    for (u32 i = 0; i < 64 * KIB; i++) at32(from)[i] = i * 0x9e3779b1;
    struct context x = new_context(BCS8, space, 7);
    const u32 b = take(PAGE);
    map(space, 0x10000, b, false);
    const u32
        low = (u32)(0x4000000000 + from),
        words[] = {
            0x56800008 | 1 << 19, 255,        0,          255,        255,        low,      0x40,
            0xf0000000,           0x7fff,     0x30000018, // 64 KiB by 256
            0x56820008,           99,         7,          1023,       2047,       low + 64, 0x40,
            0xf0020080,           0x7fff,     0x30000018, // 8 rows of 100 bytes
            0x56c20005,           PAGE - 1,   3,          PAGE - 1,   0xf0030000, 0x7fff,   0xa5000018, // 4 pages of a5
            0x13004003,           0xf003f000, 0x7fff,     0x12345678, 0x9abcdef0, END};
    memcpy(at32(b), words, sizeof words);
    PUSH(&x, 0x04000001, 0, START, 0x10000, 0, 0x01000000);
    run(&x);
    check(memcmp(at32(from), at32(to), 64 * KIB) == 0, "64 KiB aren't copied");
    bool rows = true;
    for (u32 y = 0; y < 8; y++)
      rows &= memcmp((u8 *)at32(from) + 64 + y * 1024, (u8 *)at32(to) + 0x20080 + y * 2048, 100) == 0;
    check(rows && at32(to)[0x20080 / 4 + 25] == 0, "8 rows aren't copied");
    check(at32(to)[0x30000 / 4] == 0xa5a5a5a5 && at32(to)[0x34000 / 4 - 1] == 0xa5a5a5a5 && at32(to)[0x34000 / 4] == 0,
          "4 pages aren't filled");
    check(at32(to)[0x3f000 / 4] == 0x12345678 && at32(to)[0x3f004 / 4] == 0x9abcdef0, "the flush wrote %x %x",
          at32(to)[0x3f000 / 4], at32(to)[0x3f004 / 4]);
    nothing_said();
  }
}

// A program's: a space of its own with 64 KiB for its batches, and 1 MiB of memory for what it does.
enum { CODE = 0x10000, DATA = 0x7ffff0000000 };
#define AT(off) (u32)(DATA + (off)), (u32)((DATA + (off)) >> 32)
struct program {
  struct context x;
  u32 space, code, data;
};
static struct program new_program(enum engine on, u32 asid) {
  struct program p = {.space = new_space(), .code = take(64 * KIB), .data = take(MIB)};
  for (u32 i = 0; i < 16; i++) map(p.space, CODE + i * PAGE, p.code + i * PAGE, false);
  for (u32 i = 0; i < 256; i++) map(p.space, DATA + i * PAGE, p.data + i * PAGE, true);
  p.x = new_context(on, p.space, asid);
  return p;
}
static void put_code(const struct program *p, u32 at, const u32 *w, u32 n) {
  memcpy((u8 *)at32(p->code) + at, w, n * 4);
}
#define CODE_AT(p, at, ...) put_code(p, at, (const u32[]){__VA_ARGS__}, COUNT(((const u32[]){__VA_ARGS__})))
/** The batch at the beginning of its code. */
static void go(struct program *p) {
  PUSH(&p->x, 0x04000001, 0, START, CODE, 0, 0);
  run(&p->x);
}
static u32 *data(const struct program *p, u32 at) { return at32(p->data + at); }
static bool stands(enum engine on) {
  turns(3);
  const bool is = engine_running(c, on) != 0;
  engine_kill(c, on);
  poke(c, ENGINE[on].base + 0x29c, 8);
  return is;
}

/** General registers' operations, stores, loads, atomics, predicates, ends. */
static void commands(void) {
  struct program p = new_program(CCS0, 3);
  u32 *const d = data(&p, 0);
  // R0 = 100000001, R1 = 5: R2 = R0 + R1, R3 = R0 - R1, R4 = R1 << 4, R5 = R1 - R0's borrow, R6 = ~(R0 & R1).
  CODE_AT(&p, 0, 0x11080007, 0x600, 1, 0x604, 1, 0x608, 5, 0x60c, 0, //
          0x0d000010, 0x08008000, 0x08008401, 0x10000000, 0x18000831, 0x10100000, 0x18000c31, 0x10200000, 0x58001831,
          0x08008001, 0x08008400, 0x10100000, 0x18001433, 0, 0, 0, 0, 0, //
          0x12080002, 0x610, AT(0), 0x12080002, 0x614, AT(4), 0x12080002, 0x618, AT(8), 0x12080002, 0x61c, AT(12),
          0x12080002, 0x628, AT(16), 0x12080002, 0x630, AT(20), END);
  go(&p);
  check(d[0] == 6 && d[1] == 1, "1:00000001 + 5 is %x:%08x", d[1], d[0]);
  check(d[2] == 0xfffffffc && d[3] == 0, "1:00000001 - 5 is %x:%08x", d[3], d[2]);
  check(d[4] == ONES, "5 - 1:00000001 borrows %x", d[4]);
  check(d[5] == 0xfffffffe, "~(1:00000001 & 5) is %x", d[5]);
  nothing_said();

  // Atomics, with their operands in them and from registers; copies of a word; loads.
  d[8] = 10, d[9] = 20, d[10] = 0x80000000, d[12] = 7, d[13] = 0, d[16] = 1234;
  CODE_AT(&p, 0, 0x17850709, AT(32), 5, 0, 0, 0, 0, 0, 0, 0,            // ADD, and gives what was there
          0x17840b09, AT(40), 1, 0, 0, 0, 0, 0, 0, 0,                   // IMIN
          0x17842e09, AT(48), 7, 0x11111111, 0, 0x22222222, 0, 0, 0, 0, // CMP_WR of 64 bits
          0x12080002, 0x620, AT(56),                                    // R4
          0x17000003, AT(68), AT(64),                                   // MI_COPY_MEM_MEM
          0x14880002, 0x650, AT(64), 0x15080001 | BIT(18), 0x650, 0x658, 0x12080002, 0x658, AT(72), END);
  go(&p);
  check(d[8] == 15 && d[9] == 20 && d[14] == 10, "10 + 5 is %u, R4 %u", d[8], d[14]);
  check(d[10] == 0x80000000, "IMIN(-2^31, 1) is %x", d[10]);
  check(d[12] == 0x11111111 && d[13] == 0x22222222, "CMP_WR left %x %x", d[12], d[13]);
  check(d[17] == 1234, "MI_COPY_MEM_MEM left %u", d[17]);
  check(d[18] == 1234, "a word by registers is %u", d[18]);
  nothing_said();

  // Predicates: MI_PREDICATE and what's stored by it; MI_SET_PREDICATE; a conditional end.
  memset(d, 0, 256);
  d[20] = 3;
  CODE_AT(&p, 0, 0x11080007, 0x400, 9, 0x404, 0, 0x408, 9, 0x40c, 0,                   //
          0x06000082, 0x12280002, 0x418, AT(0),                                        // equal: it stores
          0x060000c2, 0x12280002, 0x418, AT(4),                                        // not equal: it doesn't
          0x11080001, 0x3bc, 0, 0x00800001, SDI, AT(8), 1, 0x00800000, SDI, AT(12), 1, // passed over, and not
          0x1b204002, 3, AT(80), SDI, AT(16), 1,                                       // equal: on it goes
          0x1b204002, 4, AT(80), SDI, AT(20), 1, END);
  go(&p);
  check(d[0] == 1 && d[1] == 0, "predicated stores left %x %x", d[0], d[1]);
  check(d[2] == 0 && d[3] == 1, "MI_SET_PREDICATE left %x %x", d[2], d[3]);
  check(d[4] == 1 && d[5] == 0, "a conditional end left %x %x", d[4], d[5]);
  nothing_said();
}

/** Batches within batches, those that take others' place, and rings that wrap. */
static void nested(void) {
  struct program p = new_program(RCS0, 4);
  u32 *const d = data(&p, 0);
  PUSH(&p.x, 0x11001001, 0x209c, 0x10001000);
  CODE_AT(&p, 0x0000, SDI, AT(0), 1, START | BIT(22), CODE + 0x1000, 0, SDI, AT(4), 2, END);
  CODE_AT(&p, 0x1000, SDI, AT(8), 3, START | BIT(22), CODE + 0x2000, 0, SDI, AT(12), 4, START, CODE + 0x3000, 0);
  CODE_AT(&p, 0x2000, SDI, AT(16), 5, END);
  CODE_AT(&p, 0x3000, SDI, AT(20), 6, END);
  go(&p);
  check(d[0] == 1 && d[1] == 2 && d[2] == 3 && d[3] == 4 && d[4] == 5 && d[5] == 6,
        "batches within others: %u %u %u %u %u %u", d[0], d[1], d[2], d[3], d[4], d[5]);
  nothing_said();
  for (u32 i = 0; i < 1000; i++) {
    PUSH(&p.x, SDI_GGTT, p.data + 64, 0, i + 1);
    if (i % 7 == 0) run(&p.x);
  }
  run(&p.x);
  check(d[16] == 1000, "after 1000 jobs by a ring that wraps: %u", d[16]);
  check(image(&p.x)[0x05] >> 21 == (1000 * 16 + 48) / RING, "it wrapped %u times", image(&p.x)[0x05] >> 21);
  nothing_said();
}

/** Waits, others meanwhile, loops, and force. */
static void turns_taken(void) {
  struct program one = new_program(BCS0, 5), two = new_program(BCS0, 6);
  u32 *const d = data(&one, 0), *const o = data(&two, 0);
  CODE_AT(&one, 0, SDI, AT(0), 1, 0x0e009003, 7, AT(64), 0, SDI, AT(4), 1, END);
  CODE_AT(&two, 0, SDI, AT(0), 1, END);
  PUSH(&one.x, 0x04000001, 0, START, CODE, 0, 0);
  submit(&one.x);
  turns(3);
  check(engine_running(c, BCS0) == one.x.descriptor && d[0] == 1 && d[1] == 0, "it doesn't wait");
  PUSH(&two.x, 0x04000001, 0, START, CODE, 0, 0);
  submit(&two.x);
  check(idle(BCS0, 100) && o[0] == 1, "another doesn't run meanwhile");
  check(image(&one.x)[0x05] != one.x.tail && (image(&one.x)[0x0f] & ~3u) == CODE + 16, "it was taken off at %x",
        image(&one.x)[0x0f]);
  submit(&one.x);
  turns(1);
  d[16] = 6;
  turns(1);
  check(d[1] == 0, "it goes on by a number that's too small");
  d[16] = 7;
  check(idle(BCS0, 100) && d[1] == 1, "it doesn't go on");
  nothing_said();

  // A command that takes many turns isn't given up in its middle: it's through before another context is there.
  CODE_AT(&one, 0, 0x56c20005, 0x7feff, 99, 0, AT(0x80000), 0x11000000, SDI, AT(8), 1, END);
  d[2] = 0;
  PUSH(&one.x, START, CODE, 0, 0);
  submit(&one.x);
  card_turn(c), card_turn(c);
  o[0] = 0;
  PUSH(&two.x, START, CODE, 0, 0);
  submit(&two.x);
  check(idle(BCS0, 100) && o[0] == 1, "after a copy that's interrupted another context doesn't run");
  check((image(&one.x)[0x0f] & 1) == 0 || (image(&one.x)[0x0f] & ~3u) >= CODE + 28, "a fill was given up in its middle, at %x",
        image(&one.x)[0x0f]);
  if (image(&one.x)[0x05] != one.x.tail) submit(&one.x);
  check(idle(BCS0, 100) && d[2] == 1, "it doesn't go on after a fill");
  was_said("");

  // A loop with a point where it can be taken off, and one without.
  CODE_AT(&one, 0, 0x02800000, START, CODE, 0);
  PUSH(&one.x, START, CODE, 0, 0);
  submit(&one.x);
  turns(3);
  o[0] = 0;
  PUSH(&two.x, START, CODE, 0, 0);
  submit(&two.x);
  check(idle(BCS0, 100) && o[0] == 1, "a loop with MI_ARB_CHECK isn't taken off");
  nothing_said();
  struct program three = new_program(BCS0, 7);
  CODE_AT(&three, 0, START, CODE, 0);
  PUSH(&three.x, START, CODE, 0, 0);
  submit(&three.x);
  const u64 before = cpu_ns();
  for (u32 i = 0; i < 1000; i++) card_turn(c);
  check(cpu_ns() - before < 1000 * MS, "a loop keeps the main loop for %llu us at a time",
        (unsigned long long)(cpu_ns() - before) / 1000000);
  o[0] = 0;
  PUSH(&two.x, START, CODE, 0, 0);
  submit(&two.x);
  turns(5);
  check(engine_running(c, BCS0) == three.x.descriptor && o[0] == 0, "a loop without a point to stop at was taken off");
  check(stands(BCS0), "it isn't there any more");
  says("MI_BATCH_BUFFER_START (18800101 00010000 00000000) at 10000 of its batch is where it's stopped by force");
  submit(&two.x);
  check(idle(BCS0, 100) && o[0] == 1, "after that the engine does nothing");
  was_said("");
}

/** What goes wrong. */
static void mistakes(void) {
  struct program p = new_program(CCS1, 8);
  CODE_AT(&p, 0, 0, SDI, 0x1000, 0, 5, END);
  PUSH(&p.x, START, CODE, 0, 0);
  submit(&p.x);
  check(stands(CCS1), "a store to nowhere passes");
  says("MI_STORE_DATA_IMM (10000002 00001000 00000000 00000005) at 10004 of its batch writes 1000");
  // Nothing happens by these, and it goes on.
  p = new_program(CCS1, 9);
  u32 *const d = data(&p, 0);
  CODE_AT(&p, 0, SDI_GGTT, p.data + 8, 0, 5, 0x11001001, 0x1c600, 77, 0x11001001, 0x1c080, 5, 0x12080002, 0x600, AT(0),
          0x11001001, 0x7300, 0x50005, END);
  poke(c, 0x1c080, 0);
  go(&p);
  check(d[2] == 0, "a program writes by the GGTT");
  check(d[0] == 77, "a program can't write a general register");
  check(peek(c, 0x1c080) == 0, "a program sets the status page's address");
  says("RING_FORCE_TO_NONPRIV");
  poke(c, 0x1c4d0, 0x7300);
  CODE_AT(&p, 0, 0x11001001, 0x7300, 0x50005, END);
  go(&p);
  nothing_said();
  // Flags of PIPE_CONTROL that a compute engine has nothing for: iris sends two of them, others are mistakes.
  CODE_AT(&p, 0, 0x7a000a04, 0x00101021, 0, 0, 0, 0, END);
  go(&p);
  nothing_said();
  CODE_AT(&p, 0, 0x7a000004, BIT(20) | BIT(13) | BIT(12), 0, 0, 0, 0, END);
  go(&p);
  says("that need a 3D pipeline");
  // A masked register: a 0 is nothing (anv's first batch has that), a bit without its mask is a mistake.
  p = new_program(RCS0, 13);
  const u32 chicken = peek(c, 0x2580);
  CODE_AT(&p, 0, 0x11000001, 0x2580, 0, END);
  go(&p);
  nothing_said();
  CODE_AT(&p, 0, 0x11000001, 0x2580, 1, END);
  go(&p);
  says("its upper 16 bits say which of the lower ones change");
  check(peek(c, 0x2580) == chicken, "CS_CHICKEN1 has changed from %x to %x", chicken, peek(c, 0x2580));
  // What's no command; one that's cut off by the ring's tail.
  p = new_program(CCS1, 10);
  CODE_AT(&p, 0, 0x1f800000);
  PUSH(&p.x, START, CODE, 0, 0);
  submit(&p.x);
  check(stands(CCS1), "what's no command passes");
  says("the engine hangs there");
  p = new_program(CCS1, 11);
  PUSH(&p.x, 0, 0x7a000004);
  submit(&p.x);
  check(stands(CCS1), "half a command passes");
  says("the ring ends before that");
  p = new_program(CCS1, 12);
  image(&p.x)[0x30 / 4] = 0;
  image(&p.x)[0x09 - 1] = 0x1234;
  PUSH(&p.x, 0, 0);
  submit(&p.x);
  check(stands(CCS1), "a context that's none is loaded");
  says("it isn't loaded");
}

/** A context's first job as Linux has it, and what its image must have then; the batch that comes with it. */
static void saved(void) {
  struct context x = new_context(RCS0, 0, 0);
  const u32 was = peek(c, 0x6210), out = take(PAGE);
  // xe_gt.c, emit_wa_job(): a register is read, changed and written by R0 to R2.
  const u32 b = BATCH(0x15000001, 0x6210, 0x2600, 0x11001005, 0x2604, 0, 0x2608, 0x40, 0x260c, 0, //
                      0x0d000003, 0x08008000, 0x08008401, 0x10300000, 0x18000831, 0x15000001, 0x2610, 0x6210, END);
  const u32 with = BATCH(SDI_GGTT, out, 0, 0x77, 0x12480002, 0x3a8, out + 4, 0, END);
  image(&x)[0x13] = with | 1;
  PUSH(&x, START_GGTT, b, 0, 0);
  run(&x);
  const u32 *w = image(&x);
  bool there = false;
  for (u32 i = 0; i < 3 * 1024 - 1; i++) there |= w[i] == 0x6210 && w[i + 1] == (was | 0x40);
  check(there, "6210 (%x, with 40) isn't in the image", was);
  check(at32(out)[0] == 0x77, "what comes with a context doesn't run");
  check(w[0x10 + 0x03] == (with | 1), "BB_PER_CTX_PTR isn't saved");
  const u32 clock = w[0x23];
  poke(c, 0x6210, was);
  PUSH(&x, 0, 0);
  run(&x);
  check(peek(c, 0x6210) == (was | 0x40), "6210 isn't loaded: %x", peek(c, 0x6210));
  check(w[0x23] >= clock && w[0x23] - clock < 19200 * 50, "its clock went from %u to %u", clock, w[0x23]);
  poke(c, 0x6210, was);
  // An image as the default one is made of it (xe_lrc.c): whole, its head and tail changed.
  struct context y = new_context(RCS0, 0, 0);
  const u32 ring = y.ring;
  memcpy(image(&y), image(&x), 3 * PAGE);
  image(&y)[0x05] = image(&y)[0x07] = 0;
  image(&y)[0x09] = ring;
  image(&y)[0x13] = 0;
  PUSH(&y, SDI_GGTT, out + 8, 0, 0x78);
  run(&y);
  check(at32(out)[2] == 0x78, "a copy of a context doesn't run");
  poke(c, 0x6210, was);
  nothing_said();
}

/** Pictures: into tiles and back, by levels, colors, and compression's state. */
static void pictures(void) {
  struct program p = new_program(BCS0, 13);
  u8 *const d = (u8 *)data(&p, 0);
  for (u32 i = 0; i < 64 * KIB; i++) d[i] = (u8)(i * 7 + i / 256);
  // 128 x 64 texels of 32 bits, linear, to Tile4 at 10000, from 8,4 on.
  CODE_AT(&p, 0, 0x50500014, 511 >> 2 | 2u << 30, 4 << 16 | 8, 36 << 16 | 72, AT(0x10000), 0, 0, 511, AT(0), 0, 0, 0, 0,
          0, 1u << 29 | 127 << 14 | 63, 16 << 4, 8 | 15 << 8, 1u << 29 | 127 << 14 | 63, 16 << 4, 8 | 15 << 8, END);
  go(&p);
  const u32 *t = data(&p, 0x10000), *from = data(&p, 0);
  // Column 8 (32 bytes: U5), row 4 (V2): 80 + 100. Column 40 (160 = a tile of 128, U5), row 5 (V0): 1000 + 80 + 100
  // + 10.
  check(t[0x180 / 4] == from[0], "the first texel isn't where it belongs");
  check(t[0x1190 / 4] == from[128 + 32], "the one at 40, 5 isn't where it belongs");
  // And back.
  CODE_AT(&p, 0, 0x50500014, 511, 0, 32 << 16 | 64, AT(0x20000), 0, 4 << 16 | 8, 511 >> 2 | 2u << 30, AT(0x10000), 0, 0,
          0, 0, 0, 1u << 29 | 127 << 14 | 63, 16 << 4, 8 | 15 << 8, 1u << 29 | 127 << 14 | 63, 16 << 4, 8 | 15 << 8,
          END);
  go(&p);
  bool same = true;
  for (u32 y = 0; y < 32; y++) same &= memcmp(d + y * 512, d + 0x20000 + y * 512, 256) == 0;
  check(same, "a picture isn't what it was before Tile4");
  nothing_said();

  // Tile64, level 2, layer 1, of a picture 512 x 256 with 2 layers: tiles are 128 x 128, so level 1 is below level 0,
  // and 2 beside that.
  const u32 pitch = 512 * 4, rows = 256 + 128, size = 1u << 29 | 511 << 14 | 255, more = 1u << 21 | rows / 4 << 4 | 2,
            last = 1u << 21 | 9 << 8 | 8;
  CODE_AT(&p, 0, 0x50500014, (pitch >> 2) - 1 | 3u << 30, 0, 64 << 16 | 128, AT(0x20000), 0, 0, 511, AT(0), 0, 0, 0, 0,
          0, size, more, last, 1u << 29 | 127 << 14 | 63, 16 << 4, 8 | 15 << 8, END);
  memset(d + 0x20000, 0, 0xe0000);
  // (2 layers of 3 x 4 tiles of 64 KiB are more than the memory there is: only the second one's place is mapped, at the
  // end.)
  const u32 far = take(2 * MIB);
  for (u32 i = 0; i < 512; i++) map(p.space, DATA + 0x100000 + i * PAGE, far + i * PAGE, true);
  go(&p);
  // Layer 1 begins at row 384, level 2 at 256, 256: tile 3 * 4 + 8 + 2 of 64 KiB.
  const u32 tile = (384 + 256) / 128 * 4 + 2;
  check(*at32(p.data + 0x20000 + tile * 64 * KIB >= p.data + 0x100000 ? far + 0x20000 + tile * 64 * KIB - 0x100000
                                                                      : p.data + 0x20000 + tile * 64 * KIB) == from[0],
        "level 2 of layer 1 isn't where it belongs");
  nothing_said();

  // A color of 96 bits, linear; one of 32 in Tile4; and what's compressed isn't after it.
  memset(vram(c, VRAM_CCS + p.data / 512, 2048, "the test"), 0x33, 2048);
  CODE_AT(&p, 0, 0x5120000e, 1199, 1 << 16 | 2, 4 << 16 | 90, AT(0x40000), 0, 0x11111111, 0x22222222, 0x33333333,
          0x44444444, 0, 0, 1u << 29 | 99 << 14 | 7, 0, 8 | 15 << 8, //
          0x5110000e, 511 >> 2 | 2u << 30, 0, 32 << 16 | 32, AT(0x41000), 0, 0x55555555, 0, 0, 0, 0, 0,
          1u << 29 | 127 << 14 | 31, 0, 8 | 15 << 8, END);
  go(&p);
  const u32 *l = data(&p, 0x40000 + 1200 + 24);
  check(l[-1] == 0 && l[0] == 0x11111111 && l[1] == 0x22222222 && l[2] == 0x33333333 && l[3] == 0x11111111 &&
            l[88 * 3 - 1] == 0x33333333 && l[88 * 3] == 0,
        "a color of 96 bits is %x %x %x %x", l[0], l[1], l[2], l[3]);
  bool all = true;
  for (u32 i = 0; i < 1024; i++) all &= data(&p, 0x41000)[i] == 0x55555555;
  check(all && data(&p, 0x42000)[0] == 0, "a tile isn't filled");
  const u8 *state = vram(c, VRAM_CCS + (p.data + 0x41000) / 512, 16, "the test");
  bool none = true;
  for (u32 i = 0; i < 8; i++) none &= state[i] == 0;
  check(none && state[8] == 0x33, "what was filled is still said to be compressed");
  nothing_said();

  // A fill as xe_migrate.c's emit_clear_main_copy() has it, with nothing said of the surface: 4 pages.
  CODE_AT(&p, 0, 0x5110000e, 3u << 21 | (PAGE - 1), 0, 4 << 16 | PAGE / 4, AT(0x48000), 0, 0x12345678, 0, 0, 0, 0, 0, 0, 0, 0, END);
  go(&p);
  all = true;
  for (u32 i = 0; i < 4096; i++) all &= data(&p, 0x48000)[i] == 0x12345678;
  check(all && data(&p, 0x4c000)[0] == 0, "four pages aren't filled");
  nothing_said();

  // Compression's state to memory, and back to elsewhere: 8 bytes for 4 KiB.
  memset(vram(c, VRAM_CCS + p.data / 512, 2048, "the test"), 0x66, 64);
  CODE_AT(&p, 0, 0x52100003 | 7 << 9, AT(0), AT(0x50000), 0x52200003 | 7 << 9, AT(0x50000), AT(0x60000), END);
  go(&p);
  check(data(&p, 0x50000)[0] == 0x66666666 && data(&p, 0x50000)[15] == 0x66666666 && data(&p, 0x50000)[16] == 0,
        "the state isn't in memory");
  check(*vram(c, VRAM_CCS + (p.data + 0x67000) / 512 + 7, 1, "the test") == 0x66, "the state isn't back");
  nothing_said();

  // Much of it: 512 MiB, by the same 2 MiB again and again, takes many turns, and none is long.
  u64 longest = 0;
  CODE_AT(&p, 0, 0x56c20005, 2 * MIB - PAGE - 1, 255, 0, AT(0x100000), 0x11000000, END);
  PUSH(&p.x, START, CODE, 0, 0);
  submit(&p.x);
  u32 n = 0;
  while (engine_running(c, BCS0) != 0 && n++ < 100000) {
    const u64 t0 = cpu_ns();
    card_turn(c);
    if (cpu_ns() - t0 > longest) longest = cpu_ns() - t0;
  }
  check(engine_running(c, BCS0) == 0, "a fill of 512 MiB has no end");
  says("they overlap");
  check(longest < 20 * MS && n > 4, "%u turns, the longest %llu us", n, (unsigned long long)longest / 1000);
}

/** Commands for a throw of dice: their first word, whose they are (1 all engines', 2 render's and compute's, 4 the copy
 * engines'), and what their other words are: an address in its two halves, a batch's, a number, a register, an
 * instruction of MATH's, a stride, anything. */
static const struct {
  u32 first, whose;
  const char *words;
} THROWN[] = {
    {0x11001005, 1, "r?r?r?"},
    {0x11081003, 1, "r?r?"},
    {0x0d000005, 1, "mmmmmm"},
    {0x12080002, 1, "ra"},
    {0x14880002, 1, "ra"},
    {0x15000001, 1, "rr"},
    {0x17850709, 1, "a????????"},
    {0x17810701, 1, "a"},
    {0x17842e09, 1, "ann??????"},
    {0x0e00c003, 1, "na"},
    {0x18800101, 1, "b"},
    {0x18c00101, 1, "b"},
    {0x18808101, 1, "b"},
    {0x05000000, 1, ""},
    {0x10000006, 1, "a?????"},
    {0x10200003, 1, "a??"},
    {0x7a000004, 2, "?a??"},
    {0x7a000004, 2, "na??"},
    {0x13004003, 1, "a??"},
    {0x1b204002, 1, "na"},
    {0x06000082, 2, ""},
    {0x02800101, 1, ""},
    {0x17000003, 1, "aa"},
    {0x14000002, 2, "a?"},
    {0x00800003, 1, ""},
    {0x00800000, 1, ""},
    {0x01000000, 1, ""},
    {0x04000000, 1, ""},
    {0x56800008, 4, "nnssaan"},
    {0x56820008, 4, "nnssaan"},
    {0x56880008, 4, "nn??aan"},
    {0x56c20005, 4, "nnsa?"},
    {0x56c00005, 4, "n??a?"},
    {0x50500014, 4, "gNNanngann00000w0xw0x"},
    {0x5120000e, 4, "gNNan????000w0x"},
    {0x5110000e, 4, "gnNan????000w0x"},
    {0x50800008, 4, "gNNangna"},
    {0x52100003, 4, "aa"},
    {0x52200003, 4, "aa"},
};
static u32 thrown(void) { return (u32)random() << 1 ^ (u32)random(); }
static u32 throw_command(u32 *w, u32 whose) {
  u32 i;
  do i = thrown() % COUNT(THROWN);
  while (!(THROWN[i].whose & whose));
  static const u32 alu[] = {0x08008000,
                            0x08008401,
                            0x48008002,
                            0x10000000,
                            0x10100000,
                            0x10200000,
                            0x10500000,
                            0x10700000,
                            0x18000031,
                            0x18000432,
                            0x58000833,
                            0x08200031,
                            0x18100c00 | 0x31 << 10,
                            0};
  u32 n = 0;
  w[n++] = THROWN[i].first;
  for (const char *p = THROWN[i].words; *p != 0; p++) {
    const u32 r = thrown();
    switch (*p) {
    case 'a': {
      const u64 at = DATA + (r % 32 == 0 ? r % 0x7fffffff : r % (MIB / 2) & ~(r >> 28 & 1 ? 7u : 0xfffu));
      w[n++] = (u32)at, w[n++] = (u32)(at >> 32);
      break;
    }
    case 'b': w[n++] = CODE + r % 60 * 1024, w[n++] = 0; break;
    case 'n': w[n++] = r % 200; break;
    case 'N': w[n++] = (100 + r % 100) << 16 | (100 + (r >> 8) % 100); break;
    case 'r': w[n++] = r % 8 == 0 ? r & 0x7ffffc : 0x2600 + r % 32 * 4; break;
    case 'm': w[n++] = alu[r % COUNT(alu)]; break;
    case 's': w[n++] = r % 4 == 0 ? r % 0x40000 : 511; break;
    case 'g': w[n++] = r % 4 == 0 ? r : (r & 3) << 30 | (r & 1 ? 1023 : 255); break;
    case 'w': w[n++] = (r & 3) << 29 | (199 + r % 100) << 14 | (199 + (r >> 8) % 100); break;
    case 'x': w[n++] = (r & 1) << 21 | (r >> 1 & 15) << 8 | (r >> 5 & 0x1b); break;
    case '0': w[n++] = r % 8 == 0 ? (r >> 3) % 64 << 4 | (r >> 9) % 4 : 0; break;
    default: w[n++] = r; break;
    }
  }
  if (thrown() % 200 == 0) w[thrown() % n] ^= 1u << thrown() % 32;
  return n;
}
/** Anything at all in rings, batches and images: it only has to end, and to leave the card as it was. */
static void anything(u32 seed) {
  srandom(seed);
  u64 done = 0, longest = 0;
  for (u32 round = 0; round < 400; round++) {
    const enum engine on = (enum engine)(random() % ENGINES);
    taken = 0x4000000;
    struct program p = new_program(on, 20);
    u32 *const code = at32(p.code);
    const u32 whose = 1 | (on == RCS0 || on == CCS0 || on == CCS1 ? 2 : 0) | (on == BCS0 || on == BCS8 ? 4 : 0);
    // (Batches begin each KiB.)
    for (u32 kib = 0; kib < 62; kib++)
      for (u32 i = 0; i < 230;) i += throw_command(code + kib * 256 + i, whose);
    if (round % 4 == 0)
      for (u32 i = 0; i < 1 + round % 9; i++) image(&p.x)[thrown() % (round % 8 == 0 ? 64 : 1024)] = thrown();
    PUSH(&p.x, 0x11001001, 0x209c, 0x10001000);
    PUSH(&p.x, START ^ (thrown() % 2 << 8), round % 3 == 0 ? p.code : CODE, 0, 0);
    submit(&p.x);
    const u64 until = now_ns(c) + 3 * MS;
    while (engine_running(c, on) != 0 && now_ns(c) < until) {
      const u64 t0 = cpu_ns();
      card_turn(c);
      if (cpu_ns() - t0 > longest) longest = cpu_ns() - t0;
      if (state_of(c, on)->pause == LOOKS_AGAIN) break;
    }
    engine_take_off(c, on);
    turns(1);
    done += state_of(c, on)->idle_commands;
    engine_kill(c, on);
    memset(state_of(c, on)->next, 0, sizeof state_of(c, on)->next);
    poke(c, ENGINE[on].base + 0x29c, 8);
    // (Registers may be anything after a batch by the GGTT: the next is to begin as others do.)
    if (c->stopped) card_reset(c), set_right();
  }
  printf("anything: 400 contexts, %llu commands at the least, the longest turn %llu us\n", (unsigned long long)done,
         (unsigned long long)longest / 1000);
}

int main(int argc, char **argv) {
  set_up();
  jobs();
  copies();
  commands();
  nested();
  turns_taken();
  mistakes();
  saved();
  pictures();
  anything(argc > 1 ? (u32)atoi(argv[1]) : 1);
  if (checks_failed == 0) printf("engines and copies are as they should be\n");
  return checks_failed != 0;
}

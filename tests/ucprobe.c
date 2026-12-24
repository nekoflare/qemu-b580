// GuC by itself: a card in this process, GuC's firmware put into its memory
// and loaded as a driver loads it, then asked by registers and on its rings
// what Linux's xe and TypeScriptOS's driver ask. What it answers is looked at
// in memory, and what it says of what's wrong in what's said.
//
// The firmware is made up here (a CSS header, code, and a key that follows
// it, as in the file), which is taken on trust; or it's the real one, if a
// path to it is given (guc.test.sh unpacks /usr/lib/firmware's): its code's
// hash and its signature's are known. With --ucode behind it, its own code is run.
// (Its parts, for how WOPCM is split, which is locked for everybody else. It has an ask() of its own.)
#define ask asked_by_guc
#include "../src/guc.h"
#undef ask
#include "../src/parts.h"
#include "client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct card card;
static struct card *const c = &card;
static char said[] = "tmp/guc-said.txt";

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
  const bool is = words != NULL ? strstr(text, words) != NULL : strstr(text, "WRONG") != NULL;
  if (words != NULL && !is) printf("  what was said: %s\n", text);
  if (words == NULL && is) printf("  said: %s\n", text);
  return is;
}
#define nothing_said() check(!was_said(NULL), "something was said")
#define says(words) check(was_said(words), "it isn't said: %s", words)

// ------------------------------------------------------------- its memory

static u32 taken = 0x100000;
/** Video memory, which the GGTT has at the same addresses, zeroed. */
static u32 take(u32 bytes) {
  const u32 at = taken;
  taken += (bytes + PAGE - 1) & ~(PAGE - 1);
  for (u32 p = at; p < taken; p += PAGE) ggtt_set(c, p / PAGE, p | 3);
  memset(vram(c, at, taken - at, "the test"), 0, taken - at);
  return at;
}
static u32 *at32(u32 at) { return (u32 *)vram(c, at, 4, "the test"); }

static void turns(u32 ms) {
  const u64 until = now_ns(c) + ms * MS;
  for (u32 n = 0; n < 100 || now_ns(c) < until; n++)
    if (card_turn(c) > 0) usleep(5);
}
/** Until the word at that address is v, a second at most. */
static bool becomes(u32 at, u32 v) {
  const u64 until = now_ns(c) + 1000 * MS;
  while (*(volatile u32 *)vram(c, at, 4, "the test") != v && now_ns(c) < until)
    if (card_turn(c) > 0) usleep(5);
  return *(volatile u32 *)vram(c, at, 4, "the test") == v;
}
static bool wait_for(u32 at, u32 mask, u32 v, u32 ms) {
  const u64 until = now_ns(c) + ms * MS;
  while (now_ns(c) < until) {
    if ((mmio_read(c, at) & mask) == v) return true;
    if (card_turn(c) > 0) usleep(5);
  }
  return (mmio_read(c, at) & mask) == v;
}

// --------------------------------------------------------------- firmware

enum { GUC_STATUS = 0xc000, SCRATCH = 0xc180, RSA = 0xc200, DMA = 0xc300, DMA_CTRL = 0xc314, GDRST = 0x941c };
static u32 firmware, code_bytes, private_bytes;

/** The real file, if it's given; else one made up: header, code, key. */
static void make_firmware(const char *path) {
  u32 *file = NULL;
  u32 n = 0;
  FILE *f = path != NULL ? fopen(path, "rb") : NULL;
  if (f != NULL) {
    file = malloc(4 * MIB);
    n = (u32)fread(file, 1, 4 * MIB, f);
    fclose(f);
  }
  if (n < 4096) {
    n = 128 + 64 * KIB + 384;
    file = calloc(1, n);
    file[0] = 6, file[1] = 32 + 96 + 96 + 1, file[4] = 0x8086, file[6] = file[1] + 64 * KIB / 4, file[7] = 96;
    file[8] = 96, file[9] = 1, file[16] = 70 << 16 | 99 << 8, file[30] = 0x10000, file[31] = 0x00610100;
    srand(7);
    for (u32 i = 128; i < n; i++) ((u8 *)file)[i] = (u8)rand();
  } else
    printf("  the firmware is %s\n", path);
  code_bytes = (file[6] - file[1]) * 4;
  private_bytes = file[30];
  firmware = take(n);
  memcpy(vram(c, firmware, n, "the test"), file, n);
  free(file);
}

/** The ADS, after xe_guc_ads.c: policies, engines, what's kept through resets, first contexts, workarounds, faults' queues. */
static u32 make_ads(void) {
  enum { POLICIES = 4572, SYSTEM = 4668, FAULTS = 21692, LISTS = 21820, GOLDEN = 0xc000, KEYS = 0x18000,
         CAPTURE = 0x19000, PRIVATE = 0x1a000 };
  const u32 ads = take(PRIVATE + private_bytes);
  u32 *w = at32(ads);
  w[4100 / 4] = ads + POLICIES;
  w[(POLICIES + 64) / 4] = 500000, w[(POLICIES + 68) / 4] = 1, w[(POLICIES + 72) / 4] = 15;
  w[4104 / 4] = ads + SYSTEM;
  u8 *map = (u8 *)w + SYSTEM;
  memset(map, 32, 16 * 32);
  static const struct {
    u8 class, instance, logical;
    u32 base, state;
  } engines[] = {{0, 0, 0, 0x2000, 3 * PAGE}, {3, 0, 0, 0x22000, PAGE}, {3, 8, 1, 0x3ee000, PAGE},
                 {4, 0, 0, 0x1a000, 2 * PAGE}, {4, 1, 1, 0x1c000, 2 * PAGE}};
  u32 list = LISTS, golden = GOLDEN;
  for (u32 i = 0; i < COUNT(engines); i++) {
    map[engines[i].class * 32 + engines[i].logical] = engines[i].instance;
    w[(SYSTEM + 512 + engines[i].class * 4) / 4] |= BIT(engines[i].instance);
    const u32 header = (engines[i].class * 32 + engines[i].instance) * 8;
    w[header / 4] = ads + list, w[header / 4 + 1] = 2;
    w[list / 4] = engines[i].base + 0x98, list += 16;
    w[list / 4] = engines[i].base + 0x29c, w[list / 4 + 2] = 1, list += 16;
    if (engines[i].logical == 0) {
      w[(4116 + engines[i].class * 4) / 4] = ads + golden;
      w[(4180 + engines[i].class * 4) / 4] = engines[i].state - 384;
      golden += PAGE + engines[i].state;
    }
  }
  static const u32 keys[] = {0x9005, 0x9007, 0x9009, 0x900b};
  for (u32 i = 0; i < COUNT(keys); i++) w[KEYS / 4 + i] = keys[i] << 16;
  w[4516 / 4] = ads + KEYS, w[4524 / 4] = sizeof keys;
  for (u32 owner = 0; owner < 2; owner++) {
    for (u32 class = 0; class < 6; class++)
      w[(4252 + (owner * 16 + class) * 4) / 4] = w[(4380 + (owner * 16 + class) * 4) / 4] = ads + CAPTURE;
    w[(4508 + owner * 4) / 4] = ads + CAPTURE;
  }
  // The PF's: GUC_STATUS of all; nothing of the copy class; RING_TAIL and RING_HEAD of each of its engines.
  w[4508 / 4] = ads + CAPTURE + 0x100, w[(CAPTURE + 0x100) / 4] = 1, w[(CAPTURE + 0x104) / 4] = 0xa188;
  w[(4252 + 3 * 4) / 4] = ads + CAPTURE + 0x200, w[(CAPTURE + 0x200) / 4] = 2;
  w[(CAPTURE + 0x204) / 4] = 0x30, w[(CAPTURE + 0x214) / 4] = 0x34;
  const u32 queues = take(3 * 65536);
  w[4248 / 4] = ads + FAULTS;
  w[FAULTS / 4] = w[FAULTS / 4 + 1] = ONES;
  for (u32 i = 0; i < 3; i++) {
    w[(FAULTS + 32 + i * 32) / 4] = queues + i * 65536;
    w[(FAULTS + 40 + i * 32) / 4] = queues + i * 65536;
    w[(FAULTS + 44 + i * 32) / 4] = 65536;
  }
  w[4244 / 4] = ads + PRIVATE;
  return ads;
}

struct load {
  /** DMA_COPY_SIZE, where to in WOPCM, where the key is; the parameters. */
  u32 size, to, key;
  u32 params[14];
};
static u32 ads, log;
static struct load right(void) {
  if (ads == 0) ads = make_ads(), log = take(0x115000);
  return (struct load){128 + code_bytes, 0x2000, firmware + 128 + code_bytes,
                       {log | 0x3f7, 0x800, 0x14, 0x40, ads / PAGE << 1, 0xe20b0000}};
}
/** Loads it as xe_guc.c does; its status once it's done, or after 200 ms. */
static u32 load(struct load l) {
  mmio_write(c, GDRST, 1 << 3);
  check(wait_for(GDRST, 1 << 3, 0, 5), "GuC's reset doesn't end");
  check(mmio_read(c, GUC_STATUS) & 1, "GuC isn't in reset after its reset: %x", mmio_read(c, GUC_STATUS));
  mmio_write(c, SCRATCH, 0);
  for (u32 i = 0; i < 14; i++) mmio_write(c, SCRATCH + 4 + i * 4, l.params[i]);
  mmio_write(c, 0xc064, 0x03008602);
  mmio_write(c, 0x13816c, 1);
  mmio_write(c, 0xa168, mmio_read(c, 0xa168) & ~BIT(9));
  mmio_write(c, RSA, l.key);
  mmio_write(c, DMA, firmware);
  mmio_write(c, DMA + 4, 8 << 16);
  mmio_write(c, DMA + 8, l.to);
  mmio_write(c, DMA + 12, 7 << 16);
  mmio_write(c, DMA + 16, l.size);
  mmio_write(c, DMA_CTRL, 0x00110011);
  check(wait_for(DMA_CTRL, 1, 0, 100), "GuC's firmware isn't moved");
  mmio_write(c, DMA_CTRL, 0x00100000);
  for (u32 ms = 0; ms < 200; ms++) {
    const u32 s = mmio_read(c, GUC_STATUS);
    // Running, or the boot ROM or the kernel has given up.
    if (FIELD(s, 15, 8) == 0xf0 || (s & BIT(30)) || (s >> 31 && FIELD(s, 15, 8) >= 0x70) || FIELD(s, 7, 1) == 0x13 ||
        FIELD(s, 7, 1) == 0x2b || FIELD(s, 7, 1) == 0x74 || FIELD(s, 7, 1) == 0x75 || FIELD(s, 15, 8) == 0x02)
      return s;
    turns(1);
  }
  return mmio_read(c, GUC_STATUS);
}

static void boot_rom(bool real) {
  struct load l = right();
  u32 s = load(l);
  check(FIELD(s, 15, 8) == 0xf0, "GuC doesn't run: %08x", s);
  if (!real) says("taken on trust");
  else nothing_said();

  l = right(), l.size -= 4;
  s = load(l);
  check((s & BIT(30)) && FIELD(s, 7, 1) == 0x50, "a short copy isn't refused: %08x", s);
  says("not all of its code is there");
  l = right(), l.to = 0x4000;
  s = load(l);
  check(FIELD(s, 7, 1) == 0x75, "a wrong place in WOPCM isn't refused: %08x", s);
  says("below which is its stack");
  l = right(), l.key = firmware + 128;
  s = load(l);
  check((s & BIT(30)) && FIELD(s, 7, 1) == 0x50, "a wrong key isn't refused: %08x", s);
  says("refused (0x50)");
  l = right(), l.params[5] = 0x56a00000;
  s = load(l);
  check(FIELD(s, 15, 8) == 0x02, "another device's id isn't refused: %08x", s);
  says("it's an e20b");
  l = right(), l.params[2] |= BIT(30);
  s = load(l);
  check(FIELD(s, 15, 8) == 0x76, "an unknown feature isn't refused: %08x", s);
  says("doesn't know");

  // Its header: another GPU's, and one that isn't signed with a production key.
  u32 *h = at32(firmware);
  h[31] = 0x00600100;
  s = load(right());
  check(FIELD(s, 7, 1) == 0x13, "another GPU's firmware isn't refused: %08x", s);
  says("built for another GPU");
  h[31] = 0x00610000;
  s = load(right());
  check(FIELD(s, 7, 1) == 0x2b, "a debug key isn't refused: %08x", s);
  says("production key");
  h[31] = 0x00610100;

  s = load(right());
  check(FIELD(s, 15, 8) == 0xf0, "GuC doesn't run again: %08x", s);
  was_said("");
  mmio_write(c, DMA_CTRL, 0x00110011);
  says("loaded while it runs");
  turns(3);
}

// --------------------------------------------------------- by registers

enum { SW_FLAG = 0x190240, HOST_INTERRUPT = 0x1901f0 };
/** A request by registers: the answer's first word. */
static u32 ask(u32 w0, u32 w1, u32 w2, u32 w3) {
  const u32 w[4] = {w0, w1, w2, w3};
  for (u32 i = 0; i < 4; i++) mmio_write(c, SW_FLAG + i * 4, w[i]);
  mmio_write(c, HOST_INTERRUPT, 0);
  check(wait_for(SW_FLAG, BIT(31), BIT(31), 50), "GuC doesn't answer %x", w0);
  return mmio_read(c, SW_FLAG);
}

static u32 rings, fence;
enum { TO_WORDS = 1024, FROM_WORDS = 32768 };
static u32 *to_guc(void) { return at32(rings + 0x1000); }
static u32 *from_guc(void) { return at32(rings + 0x2000); }
static u32 *to_desc(void) { return at32(rings); }
static u32 *from_desc(void) { return at32(rings + 0x800); }

static void registers(void) {
  // The hardware's table: its size, then into memory.
  check(ask(0x4100, 0, 0, 0) == 0xf0000240, "GET_HWCONFIG's size isn't 576 bytes");
  const u32 table = take(PAGE);
  check(ask(0x4100, table, 0, 0x240) == 0xf0000240, "GET_HWCONFIG isn't done");
  check(at32(table)[0] == 1 && at32(table)[1] == 1 && at32(table)[2] == 5, "the table begins %x %x %x", at32(table)[0],
        at32(table)[1], at32(table)[2]);
  check(ask(0x4100, table, 0, 0x100) >> 28 == 0xe, "GET_HWCONFIG into too little isn't refused");
  says("into 256 bytes");
  check(ask(0x4509, 1, 0, 0) >> 28 == 0xe, "the rings are switched on without being told where they are");
  says("it wasn't told all of where they are");
  check((ask(0x1234, 0, 0, 0) & 0xf000ffff) == 0xe0000030, "an unknown action isn't refused as one");
  says("refused as unknown");

  rings = take(0x22000);
  const struct {
    u32 key, words, value;
  } config[] = {{0x903, 2, rings},          {0x902, 2, rings + 0x1000}, {0x904, 1, TO_WORDS * 4},
                {0x906, 2, rings + 0x800},  {0x905, 2, rings + 0x2000}, {0x907, 1, FROM_WORDS * 4}};
  check(ask(0x508, 0x904 << 16 | 2, 0, 0) >> 28 == 0xe, "a key of the wrong length isn't refused");
  says("it has 1");
  for (u32 i = 0; i < COUNT(config); i++)
    check(ask(0x508, config[i].key << 16 | config[i].words, config[i].value, 0) == 0xf0000001, "key %x isn't taken",
          config[i].key);
  check(ask(0x4509, 1, 0, 0) == 0xf0000000, "the rings aren't switched on");
  nothing_said();
}

// -------------------------------------------------------------- the rings

/** A message on the ring to it: a request (0) or a fast one (2); its fence. */
static u32 tell(u32 type, const u32 *w, u32 n) {
  u32 tail = to_desc()[1];
  if (tail + n + 1 > TO_WORDS) {
    while (tail < TO_WORDS) to_guc()[tail++] = 0;
    tail = 0;
  }
  fence = (fence + 1) & 0xffff;
  to_guc()[tail] = fence << 16 | n;
  to_guc()[tail + 1] = type << 28 | w[0];
  for (u32 i = 1; i < n; i++) to_guc()[tail + 1 + i] = w[i];
  to_desc()[1] = (tail + n + 1) % TO_WORDS;
  mmio_write(c, HOST_INTERRUPT, 0);
  return fence;
}
#define TELL(type, ...) tell(type, (const u32[]){__VA_ARGS__}, COUNT(((const u32[]){__VA_ARGS__})))

/** Waits for what it says of that action (an event), or to that fence (an answer); its words. */
static bool hear(u32 action, u32 fence_, u32 *to, u32 most, u32 ms) {
  const u64 until = now_ns(c) + ms * MS;
  while (now_ns(c) < until) {
    u32 *d = from_desc();
    while (d[0] != d[1]) {
      const u32 head = d[0], header = from_guc()[head], n = header & 0xff;
      u32 w[256] = {0};
      for (u32 i = 0; i < n; i++) w[i] = from_guc()[(head + 1 + i) % FROM_WORDS];
      d[0] = (head + 1 + n) % FROM_WORDS;
      const bool event = (w[0] >> 28 & 7) == 1;
      if ((action != 0 && event && (w[0] & 0xffff) == action) || (action == 0 && !event && header >> 16 == fence_)) {
        for (u32 i = 0; i < most && i < n; i++) to[i] = w[i];
        return true;
      }
      if (getenv("GUC_DEBUG")) printf("    passed by: %08x %08x %08x\n", header, w[0], w[1]);
    }
    if (card_turn(c) > 0) usleep(5);
  }
  return false;
}
/** A request, and its answer's first word. */
static u32 request(const u32 *w, u32 n) {
  const u32 f = tell(0, w, n);
  u32 answer[1] = {0};
  check(hear(0, f, answer, 1, 1000), "no answer to %x", w[0]);
  return answer[0];
}
#define REQUEST(...) request((const u32[]){__VA_ARGS__}, COUNT(((const u32[]){__VA_ARGS__})))

static void messages(void) {
  // Opt-ins: how many of them it took.
  const u32 klvs = take(PAGE);
  at32(klvs)[0] = 0x4001 << 16, at32(klvs)[1] = 0x4003 << 16;
  check(REQUEST(0x550e, klvs, 0, 2) == 0xf0000002, "opt-ins aren't taken");
  // TLBs: done with an event of its seqno; the one TypeScriptOS's first version sent is refused as unknown.
  u32 w[4];
  TELL(2, 0x7000, 77, 0x80000003);
  check(hear(0x7001, 0, w, 2, 1000) && w[1] == 77, "a TLB's invalidation isn't done");
  check((REQUEST(0x7002, 78, 0) & 0xf000ffff) == 0xe0000030, "7002 isn't refused as unknown");
  TELL(2, 0x7000, 79, 0x80000001, 0, 0x1000, 0, 0);
  check(hear(0, fence, w, 1, 1000) && (w[0] & 0xffff) == 0x60, "an invalidation of ASID 0 isn't refused: %x", w[0]);
  says("word 3 is the ASID 0");
  // Its policies of render and compute's yield.
  check(REQUEST(0x509, 0x10010002, 50, 14) == 0xf0000001, "the yield isn't taken");
  check((REQUEST(0x509, 0x10010002, 50, 140) & 0xffff) == 0x60, "a yield of 140%% is taken");
  says("at most 100");
  // RC6: GuC's.
  check(REQUEST(0x3004, 1) == 0xf0000000, "GuC isn't given RC6");
  nothing_said();
}

static void slpc(void) {
  const u32 data = take(2 * PAGE);
  at32(data)[0] = 8192;
  check(REQUEST(0x3003, 0 << 8 | 2, data, 0) == 0xf0000000, "SLPC isn't reset");
  check(becomes(data + 4, 3), "SLPC doesn't run: its state is %u", at32(data)[1]);
  check(REQUEST(0x3003, 5 << 8 | 2, data, 0) == 0xf0000000, "SLPC's state isn't queried");
  check((at32(data)[33] & 0xff) == 255 && FIELD(at32(data)[33], 15, 8) == 24, "SLPC's bounds are %08x", at32(data)[33]);
  check(REQUEST(0x3003, 6 << 8 | 2, 7, 2850) == 0xf0000000, "the most isn't set");
  check(REQUEST(0x3003, 6 << 8 | 2, 6, 1200) == 0xf0000000, "the least isn't set");
  check(REQUEST(0x3003, 5 << 8 | 2, data, 0) == 0xf0000000, "SLPC's state isn't queried");
  check((at32(data)[33] & 0xff) == 171 && FIELD(at32(data)[33], 15, 8) == 72, "SLPC's bounds are %08x", at32(data)[33]);
  check((REQUEST(0x3003, 6 << 8 | 2, 6, 100) & 0xffff) == 0x60, "a least of 100 MHz is taken");
  says("as the least");
  nothing_said();
}

// --------------------------------------------------------------- contexts

struct context {
  u32 id, ring, page, tail;
  u32 descriptor;
};
enum { RING = 4 * PAGE };
/** A copy engine's, as xe_lrc.c makes them (engines.c's test has the same). */
static struct context engine_context(u32 id, u32 base) {
  static const u16 first[] = {0x244, 0x34,  0x30,  0x38,  0x3c,  0x168, 0x140, 0x110,
                              0x1c0, 0x1c4, 0x1c8, 0x180, 0x2b4, 0x120, 0x124};
  static const u16 second[] = {0x3a8, 0x3ac, 0x108, 0x284, 0x280, 0x27c, 0x278, 0x274, 0x270};
  struct context x = {.id = id, .ring = take(RING), .page = take(5 * PAGE)};
  x.descriptor = x.page | 0x19;
  u32 *w = at32(x.page + PAGE);
  w[1] = 0x1108101d;
  for (u32 i = 0; i < COUNT(first); i++) w[2 + 2 * i] = base + first[i];
  w[0x21] = 0x11081011;
  for (u32 i = 0; i < COUNT(second); i++) w[0x22 + 2 * i] = base + second[i];
  w[0x03] = 0x00090009;
  w[0x09] = x.ring;
  w[0x0b] = RING - PAGE + 1;
  return x;
}
static struct context new_context(u32 id) { return engine_context(id, 0x22000); }
static void push(struct context *x, const u32 *w, u32 n) {
  for (u32 i = 0; i < n; i++) {
    *at32(x->ring + x->tail) = w[i];
    x->tail = (x->tail + 4) % RING;
  }
  if (x->tail % 8 != 0) push(x, (const u32[]){0}, 1);
  at32(x->page + PAGE)[0x07] = x->tail;
}
#define PUSH(x, ...) push(x, (const u32[]){__VA_ARGS__}, COUNT(((const u32[]){__VA_ARGS__})))

static void contexts(void) {
  u32 w[4];
  struct context x = new_context(5);
  const u32 out = take(PAGE);
  // Registering: what's wrong in which word.
  check((REQUEST(0x4502, 1, 70000, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) & 0xffff) == 0x61, "context 70000 is taken");
  says("word 2 is context 70000");
  check((REQUEST(0x4502, 1, 5, 3, 4, 0, 0, 0, 0, 0, x.descriptor, 0) & 0xffff) == 0x64, "logical engine 2 is taken");
  says("has none of them");
  check((REQUEST(0x4502, 1, 5, 3, 1, 0, 0, 0, 0, 0, x.descriptor & ~0x18u, 0) & 0xffff) == 0x104, "a descriptor that "
        "isn't 64-bit is taken");
  says("4:3 are 3");
  check((REQUEST(0x4502, 1, 5, 3, 1, 0, 0, 0, 0, 0, x.descriptor) & 0xffff) == 0x60, "11 words are taken");
  check(REQUEST(0x4502, 1, 5, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) == 0xf0000000, "context 5 isn't registered");
  check((REQUEST(0x4502, 1, 5, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) & 0xffff) == 0x101, "context 5 is registered twice");
  was_said("");
  check((REQUEST(0x100b, 5, 0x20030001, 2, 0x20990001, 0) & 0xffff) == 0x105, "an unknown policy is taken");
  says("word 4's key is 2099");
  check(REQUEST(0x100b, 5, 0x20030001, 2, 0x20010001, 1000, 0x20020001, 20000) == 0xf0000000, "policies aren't taken");

  // Its first work comes with its scheduling switched on, and more by SCHED_CONTEXT.
  PUSH(&x, 0x10400002, out, 0, 1);
  TELL(2, 0x1001, 5, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 5 && w[2] == 1, "it isn't switched on");
  check(becomes(out, 1), "its first work isn't done");
  PUSH(&x, 0x10400002, out, 0, 2);
  TELL(2, 0x1000, 5);
  check(becomes(out, 2), "its second work isn't done");
  check((REQUEST(0x4503, 5) & 0xffff) == 0x62, "it's deregistered while it's on");
  says("while its scheduling is on");
  TELL(2, 0x1001, 5, 0);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 5 && w[2] == 0, "it isn't switched off");
  TELL(2, 0x4503, 5);
  check(hear(0x4600, 0, w, 2, 1000) && w[1] == 5, "it isn't deregistered");
  nothing_said();
  check((REQUEST(0x1000, 5) & 0xffff) == 0x100, "work for a context that's gone is taken");
  says("which isn't registered");

  // One that doesn't let go of the engine: a batch that jumps to itself, with arbitration off; and one of a higher
  // priority that wants it. GuC resets the engine after the first's preemption's timeout, and says so.
  struct context y = new_context(6), z = new_context(7);
  const u32 loop = take(PAGE);
  at32(loop)[0] = 0x18800001, at32(loop)[1] = loop, at32(loop)[2] = 0;
  check(REQUEST(0x4502, 1, 6, 3, 1, 0, 0, 0, 0, 0, y.descriptor, 0) == 0xf0000000, "context 6 isn't registered");
  check(REQUEST(0x100b, 6, 0x20030001, 2, 0x20020001, 20000) == 0xf0000000, "context 6's policies aren't taken");
  check(REQUEST(0x4502, 1, 7, 3, 1, 0, 0, 0, 0, 0, z.descriptor, 0) == 0xf0000000, "context 7 isn't registered");
  check(REQUEST(0x100b, 7, 0x20030001, 0) == 0xf0000000, "context 7's policies aren't taken");
  PUSH(&y, 0x04000000, 0x18800001, loop, 0);
  TELL(2, 0x1001, 6, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 6, "context 6 isn't switched on");
  turns(5);
  PUSH(&z, 0x10400002, out + 4, 0, 7);
  TELL(2, 0x1001, 7, 1);
  // What it captured of bcs0 comes first: in the capture part of the log (after 4 KiB, 64 KiB of events and 16 of a
  // crash's dump), as xe_guc_capture.c reads it.
  const u32 tail = mmio_read(c, 0x22030), status = mmio_read(c, GUC_STATUS);
  check(hear(0x8002, 0, w, 2, 1000) && w[1] == 0, "there's no capture");
  const u32 *state = at32(log + 72), *g = at32(log + 0x15000);
  check(state[2] == 0 && state[3] == 8 + 60 + 48 && state[5] == state[3] && (state[7] & 1), "the capture's state is %x %x %x %x",
        state[2], state[3], state[5], state[7]);
  check(g[1] == 3 && g[3] == 0 && g[6] == 1 && g[7] == 0xc000 && g[8] == status, "its global capture is %x %x %x %x %x",
        g[1], g[3], g[6], g[7], g[8]);
  check(g[12] == (1 | 3 << 4) && g[15] == 0, "its class' capture is %x %x", g[12], g[15]);
  check(g[17] == (2 | 3 << 4) && g[18] == (y.descriptor & 0xfffff000) && g[19] == 6 && g[20] == 2, "its instance's is %x %x %x %x",
        g[17], g[18], g[19], g[20]);
  check(g[21] == 0x30 && g[22] == tail && g[25] == 0x34, "its registers are %x %x, %x", g[21], g[22], g[25]);
  check(hear(0x1008, 0, w, 2, 1000) && w[1] == 6, "context 6 isn't reset");
  check(becomes(out + 4, 7), "context 7 doesn't run after the reset");
  was_said("");
}

/** A context with an address space that has nothing in it writes there: GuC tells the host, and the host refuses. */
static void page_faults(void) {
  u32 w[8];
  struct context x = new_context(8);
  const u32 top = take(PAGE);
  x.descriptor |= 0x100;
  at32(x.page + PAGE)[0x33] = top | 0x1b, at32(x.page + PAGE)[0x2f] = 42;
  check(REQUEST(0x4502, 1, 8, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) == 0xf0000000, "context 8 isn't registered");
  // What the ADS says GuC keeps through resets (RING_MODE, masked) is as it was after the CAT error's.
  mmio_write(c, 0x2229c, BIT(3) << 16 | BIT(3));
  PUSH(&x, 0x10000002, 0x12345000, 0x7f, 1);
  TELL(2, 0x1001, 8, 1);
  check(hear(0x6002, 0, w, 5, 1000), "the page fault isn't told");
  // {engine's class 27:25 and instance 24:19, ASID 31:12, write 0 | the address}.
  check(FIELD(w[1], 27, 25) == 3 && FIELD(w[1], 24, 19) == 0 && w[2] >> 12 == 42 && w[3] == 0x12345001 && w[4] == 0x7f,
        "the page fault is %08x %08x %08x %08x", w[1], w[2], w[3], w[4]);
  check((REQUEST(0x6003, 1 | 1 << 10 | 42 << 12, 1 << 7 | 3 << 13, 0) & 0xffff) == 0x0a, "an answer for bcs8 is taken");
  says("which has none told");
  // As Linux answers for a VM that isn't in fault mode: it failed (bit 1). That's a CAT error then.
  TELL(2, 0x6003, 1 | 2 | 1 << 2 | 1 << 10 | 42 << 12, 3 << 13, 0);
  check(hear(0x6000, 0, w, 2, 1000) && w[1] == 8, "there's no CAT error");
  check(mmio_read(c, 0x2229c) & BIT(3), "RING_MODE isn't kept through the reset: %x", mmio_read(c, 0x2229c));
  was_said("");
}

/** Two contexts of the same priority on one engine, one of which never ends: they take turns, a time slice each. */
static void time_slices(void) {
  u32 w[4];
  struct context x = new_context(10), y = new_context(11);
  const u32 loop = take(PAGE), out = take(PAGE);
  at32(loop)[0] = 0x18800001, at32(loop)[1] = loop, at32(loop)[2] = 0;
  check(REQUEST(0x4502, 1, 10, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) == 0xf0000000, "context 10 isn't registered");
  check(REQUEST(0x4502, 1, 11, 3, 1, 0, 0, 0, 0, 0, y.descriptor, 0) == 0xf0000000, "context 11 isn't registered");
  for (u32 id = 10; id <= 11; id++)
    check(REQUEST(0x100b, id, 0x20030001, 2, 0x20010001, 1000, 0x20020001, 100000) == 0xf0000000, "no policies");
  // (MI_ARB_CHECK in the loop is where it may be taken off.)
  at32(loop)[0] = 0x02800000, at32(loop)[1] = 0x18800001, at32(loop)[2] = loop, at32(loop)[3] = 0;
  PUSH(&x, 0x18800001, loop, 0);
  TELL(2, 0x1001, 10, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 10, "context 10 isn't switched on");
  PUSH(&y, 0x10400002, out, 0, 11);
  TELL(2, 0x1001, 11, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 11, "context 11 isn't switched on");
  check(becomes(out, 11), "context 11 doesn't get its turn");
  check(engine_running(c, BCS0) == x.descriptor, "context 10 doesn't get the engine back: %llx",
        (unsigned long long)engine_running(c, BCS0));
  // Switched off, it's taken off: then it's done (1002 0).
  TELL(2, 0x1001, 10, 0);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 10 && w[2] == 0, "context 10 isn't switched off");
  check(engine_running(c, BCS0) == 0, "bcs0 still has a context");
  was_said("");
}

/** A parallel context of bcs0 and bcs8, given work by its work queue's items. */
static void parallel(void) {
  u32 w[4];
  struct context x = engine_context(12, 0x22000), y = engine_context(12, 0x3ee000);
  const u32 queue = take(2 * PAGE), out = take(PAGE);
  u32 *desc = at32(queue), *items = at32(queue + 1024);
  desc[3] = 1;
  check((REQUEST(0x4601, 1, 12, 3, 1, queue, 0, queue + 1024, 0, 1024, 3, x.descriptor, 0, y.descriptor, 0) & 0xffff) ==
            0x60,
        "3 LRCs in 2 of their words are taken");
  says("2 for each LRC after the first");
  check(REQUEST(0x4601, 1, 12, 3, 1, queue, 0, queue + 1024, 0, 1024, 2, x.descriptor, 0, y.descriptor, 0) ==
            0xf0000000,
        "the parallel context isn't registered");
  PUSH(&x, 0x10400002, out, 0, 1);
  PUSH(&y, 0x10400002, out + 4, 0, 2);
  // {type 5 | its length, LRC 0's descriptor, id | tail / 8, 0, the other's tail / 8}.
  items[0] = 5 | 4 << 16, items[1] = x.descriptor, items[2] = 12 | x.tail / 8 << 18, items[3] = 0, items[4] = y.tail / 8;
  at32(x.page + PAGE)[0x07] = at32(y.page + PAGE)[0x07] = 0;
  desc[1] = 20;
  TELL(2, 0x1001, 12, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 12, "the parallel context isn't switched on");
  check(becomes(out, 1) && becomes(out + 4, 2), "both of its LRCs don't run: %x %x", at32(out)[0], at32(out)[1]);
  check(desc[0] == 20, "its work queue's head is %u", desc[0]);
  // An item that goes past the queue's end is an error of the queue's.
  items[5] = 5 | 900 << 16;
  desc[1] = 24;
  TELL(2, 0x1000, 12);
  check(becomes(queue + 12, 3), "a wrong item doesn't set the queue's status");
  says("Its status is set to an error (3)");
  TELL(2, 0x1001, 12, 0);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 12 && w[2] == 0, "the parallel context isn't switched off");
  was_said("");
}

/** How long engines have been busy: SET_DEVICE_ENGINE_ACTIVITY_BUFFER. */
static void activity(void) {
  const u32 meta = take(PAGE), data = take(16 * 32 * 16);
  check(REQUEST(0x550c, meta, 0, data, 0) == 0xf0000000, "the activity buffer isn't taken");
  check(at32(meta)[0] == 19200000, "its clock is %u Hz", at32(meta)[0]);
  struct context x = new_context(13);
  const u32 out = take(PAGE);
  check(REQUEST(0x4502, 1, 13, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) == 0xf0000000, "context 13 isn't registered");
  PUSH(&x, 0x10400002, out, 0, 13);
  TELL(2, 0x1001, 13, 1);
  check(becomes(out, 13), "context 13 doesn't run");
  turns(2);
  // bcs0: class 3, instance 0.
  const u32 *a = at32(data + (3 * 32 + 0) * 16);
  check(at32(meta)[2] != 0 && (a[0] & 0xffff) != 0 && a[1] == 0 && (a[2] | a[3]) != 0,
        "bcs0's activity is %08x %08x %08x %08x, its change %u", a[0], a[1], a[2], a[3], at32(meta)[2]);
  nothing_said();
}

// ------------------------------------------------ its own code (--ucode)

/** Asks by registers; what's answered, or 0. */
static u32 asks(u32 a, u32 b, u32 d, u32 e) {
  const u32 w[4] = {a, b, d, e};
  for (u32 i = 0; i < 4; i++) mmio_write(c, 0x190240 + i * 4, w[i]);
  mmio_write(c, 0x1901f0, 1);
  return wait_for(0x190240, BIT(31), BIT(31), 200) ? mmio_read(c, 0x190240) : 0;
}
#define answers(want, ...) do { const u32 got = asks(__VA_ARGS__); check(got == (want), "%s: %08x", #__VA_ARGS__, got); } while (0)
/** As large as the boot ROM takes it: 24 KiB less than WOPCM's part, while its own memory begins 40 KiB in. */
static void too_large(void) {
  const u32 there = firmware, bytes = 0xd0000 - 0x6000;
  u32 *w;
  firmware = take(bytes + 384);
  w = at32(firmware);
  memcpy(w, at32(there), 128);
  w[16] = 70 << 16 | 99 << 8, w[6] = w[1] + (bytes - 128) / 4;
  for (u32 i = 0; i < 384; i++) ((u8 *)at32(firmware + bytes))[i] = (u8)(i * 7 + 1);
  const u32 s = load((struct load){bytes, 0x2000, firmware + bytes, {log | 0x3f7, 0x800, 0x14, 0x40, ads / PAGE << 1, 0xe20b0000}});
  check(s == 0x8002f034, "it's done as without --ucode: %08x", s);
  firmware = there;
}
static void narrow(void) {
  const u32 was = uc_of(c, 0)->wopcm_size;
  uc_of(c, 0)->wopcm_size = ((128 + code_bytes + 0x6000 + 0xfff) & 0xfffff000) | 1;
  const u32 s = load(right());
  check(s == 0x8002f034, "in a narrow WOPCM it's done as without --ucode: %08x", s);
  uc_of(c, 0)->wopcm_size = was;
}
/** The real firmware's code, run: what it says is Intel's doing, and as a real card has it. */
static void own_code(void) {
  // With a log, of which --guc-log tells. (It isn't asked for more: it says so by itself once half of it is full.)
  struct load l = right();
  l.params[3] = 3;
  was_said("");
  load(l);
  answers(0xe0000030, 0x7777, 0, 0, 0);
  check(was_said("GuC's log, at "), "--guc-log says nothing");
  const u32 s = load(right());
  check(s == 0x8002f034, "it starts with %08x: a real one has 8002f034", s);
  // The hardware's table, whose size it says first.
  answers(0xf0000240, 0x4100, 0, 0, 0);
  // Self-configuration: a key it doesn't know, a length that's wrong; an action there isn't; rings that aren't there.
  answers(0xe0000105, 0x0508, 0x0fff0001, 1, 0);
  answers(0xe0000103, 0x0508, 0x09020001, 0x200000, 0);
  answers(0xe0000030, 0x7777, 0, 0, 0);
  answers(0xe0000080, 0x4509, 1, 0, 0);
  const u32 h2g = take(PAGE), h2g_desc = take(PAGE), g2h = take(4 * PAGE), g2h_desc = take(PAGE);
  answers(0xf0000001, 0x0508, 0x09020002, h2g, 0);
  answers(0xf0000001, 0x0508, 0x09030002, h2g_desc, 0);
  answers(0xf0000001, 0x0508, 0x09040001, PAGE, 0);
  answers(0xf0000001, 0x0508, 0x09050002, g2h, 0);
  answers(0xf0000001, 0x0508, 0x09060002, g2h_desc, 0);
  answers(0xf0000001, 0x0508, 0x09070001, 4 * PAGE, 0);
  answers(0xf0000000, 0x4509, 1, 0, 0);
  // By the ring: an action there isn't, with its fence.
  for (u32 i = 0; i < 100; i++) {
    u32 *w = at32(h2g) + i * 2;
    w[0] = (0x64 + i) << 16 | 1, w[1] = 0x7777;
    at32(h2g_desc)[1] = i * 2 + 2;
    mmio_write(c, 0x1901f0, 1);
    check(becomes(g2h_desc + 4, i * 2 + 2), "message %u isn't answered: its tail is %u", i, at32(g2h_desc)[1]);
    const u32 *a = at32(g2h) + i * 2;
    check(a[0] == ((0x64 + i) << 16 | 1) && a[1] == 0xe0000030, "message %u is answered %08x %08x", i, a[0], a[1]);
    if (checks_failed != 0) return;
  }
  check(at32(h2g_desc)[0] == 200 && at32(h2g_desc)[2] == 0, "its head is %u, its status %x", at32(h2g_desc)[0], at32(h2g_desc)[2]);
  // One whose code isn't known and which only just fits, by what the boot ROM goes by: it has to fit where it's run, too.
  too_large();
  // The one that's known, in a part of WOPCM that's large enough for the boot ROM, and not for this.
  narrow();
  // Another device's id, which its own code refuses.
  l = right();
  l.params[5] = 0x56a00000;
  printf("  (told it's a 56a0, its own code has %08x)\n", load(l));
  check(load(right()) == 0x8002f034, "it doesn't start again");
}


#include "../src/xtensa.h"
struct ucode { struct uc *u; struct xt *x; u8 *wopcm; u32 wopcm_bytes; u32 *others; bool runs; u32 log, told; struct queue { u32 words[128]; u32 first, n; } from[5]; struct guc_irq irq; };
static struct ucode *K(void) { return uc_of(c, 0)->ucode; }
static void set(u32 at, u32 v) { K()->others[at / 4] = v; }
static struct context a1, a2; static u32 o;
/** Loads it and has two contexts of bcs0 registered, the first one's work done. */
static void fresh(void) {
  struct load l = right(); l.params[3] = getenv("UC_LOG") ? 3 : 0x40;
  const u32 s = load(l); if (s != 0x8002f034) printf("status %08x\n", s);
  rings = take(0x22000);
  const u32 cf[][3] = {{0x903, 2, rings}, {0x902, 2, rings + 0x1000}, {0x904, 1, TO_WORDS * 4}, {0x906, 2, rings + 0x800}, {0x905, 2, rings + 0x2000}, {0x907, 1, FROM_WORDS * 4}};
  for (u32 i = 0; i < 6; i++) if (asks(0x508, cf[i][0] << 16 | cf[i][1], cf[i][2], 0) != 0xf0000001) printf("key %x\n", cf[i][0]);
  if (asks(0x4509, 1, 0, 0) != 0xf0000000) printf("no rings\n");
  a1 = new_context(5), a2 = new_context(6), o = take(PAGE);
  TELL(1, 0x4502, 1, 5, 3, 1, 0, 0, 0, 0, 0, a1.descriptor, 0);
  TELL(1, 0x4502, 1, 6, 3, 1, 0, 0, 0, 0, 0, a2.descriptor, 0);
  PUSH(&a1, 0x10400002, o, 0, 1);
  TELL(1, 0x1001, 5, 1);
  if (!becomes(o, 1)) printf("the first didn't run\n");
}

// ---- scenarios: `ucprobe -s STEP,STEP,...`, each argument from a fresh start; see step()
static void fresh_bare(void) {
  for (enum engine e = 0; e < ENGINES; e++) engine_kill(c, e), poke(c, ENGINE[e].base + 0x29c, 8);
  poke(c, 0x2229c, 8);
  struct load l = right(); l.params[3] = getenv("UC_LOG") ? 3 : 0x40;
  const u32 s = load(l); if (s != 0x8002f034) printf("status %08x\n", s);
  rings = take(0x22000);
  const u32 cf[][3] = {{0x903, 2, rings}, {0x902, 2, rings + 0x1000}, {0x904, 1, TO_WORDS * 4}, {0x906, 2, rings + 0x800}, {0x905, 2, rings + 0x2000}, {0x907, 1, FROM_WORDS * 4}};
  for (u32 i = 0; i < 6; i++) if (asks(0x508, cf[i][0] << 16 | cf[i][1], cf[i][2], 0) != 0xf0000001) printf("key %x\n", cf[i][0]);
  if (asks(0x4509, 1, 0, 0) != 0xf0000000) printf("no rings\n");
}
/** The rings again, from their start. */
static void rings_again(bool told) {
  memset(at32(rings), 0, 0x1000);
  const u32 cf[][3] = {{0x903, 2, rings}, {0x902, 2, rings + 0x1000}, {0x904, 1, TO_WORDS * 4}, {0x906, 2, rings + 0x800}, {0x905, 2, rings + 0x2000}, {0x907, 1, FROM_WORDS * 4}};
  for (u32 i = 0; told && i < 6; i++) { const u32 a = asks(0x508, cf[i][0] << 16 | cf[i][1], cf[i][2], 0); if (a != 0xf0000001) printf("key %x: %x\n", cf[i][0], a); }
  printf("  rings: %08x\n", asks(0x4509, 1, 0, 0));
}
static struct context many[64];
static u32 out_at, wq_at;
static double at_ms(void) { return (double)now_ns(c) / 1e6; }
static void heard(void) {
  u32 *d = from_desc();
  while (d[0] != d[1]) {
    const u32 head = d[0], header = from_guc()[head], n = header & 0xff;
    printf("  %9.3f G2H", at_ms()); fprintf(stderr, "G2H %.6f", at_ms() / 1e3);
    for (u32 i = 0; i <= n; i++) { printf(" %08x", from_guc()[(head + i) % FROM_WORDS]); fprintf(stderr, " %08x", from_guc()[(head + i) % FROM_WORDS]); }
    printf("\n"); fprintf(stderr, "\n");
    d[0] = (head + 1 + n) % FROM_WORDS;
  }
}
static void spend(double ms) {
  const u64 until = now_ns(c) + (u64)(ms * 1e6);
  u64 was[ENGINES]; for (u32 i = 0; i < ENGINES; i++) was[i] = engine_running(c, i);
  do {
    if (card_turn(c) > 0) usleep(5);
    heard();
    for (u32 i = 0; i < ENGINES; i++) if (engine_running(c, i) != was[i]) {
      was[i] = engine_running(c, i);
      if (!getenv("UC_QUIET")) printf("  %9.3f %s has %llx (context %u)\n", at_ms(), ENGINE[i].name, (unsigned long long)was[i], (u32)(was[i] >> 39) & 0xffff);
    }
  } while (now_ns(c) < until);
}
static void step(const char *w) {
  u32 a = 0, b = 0, d = 0, e = 0; float ms; u32 l;
  if (sscanf(w, "reg:%u:%x", &a, &b) >= 1 && strncmp(w, "reg:", 4) == 0) {
    many[a] = engine_context(a, b == 8 ? 0x3ee000 : 0x22000);
    TELL(0, 0x4502, 1, a, 3, b == 8 ? 2 : 1, 0, 0, 0, 0, 0, many[a].descriptor, 0);
  } else if (sscanf(w, "rcs:%u", &a) == 1) {
    many[a] = engine_context(a, 0x2000);
    TELL(0, 0x4502, 1, a, 0, 1, 0, 0, 0, 0, 0, many[a].descriptor, 0);
  } else if (sscanf(w, "ccs:%u:%u", &a, &b) == 2) {
    many[a] = engine_context(a, b ? 0x1c000 : 0x1a000);
    TELL(0, 0x4502, 1, a, 4, 1 << b, 0, 0, 0, 0, 0, many[a].descriptor, 0);
  } else if (sscanf(w, "par:%u:%u:%x:%u", &a, &b, &d, &e) >= 1) { // a parallel one of class b's first two (ids a and a + 1), a store in each
    if (b == 0) b = 3;
    if (d == 0) d = 1;
    many[a] = engine_context(a, b == 3 ? 0x22000 : 0x1a000), many[a + 1] = engine_context(a, b == 3 ? 0x3ee000 : 0x1c000);
    const u32 q = take(2 * PAGE); u32 *desc = at32(q), *items = at32(q + 1024);
    desc[3] = 1;
    TELL(0, 0x4601, 1, a, b, d, q, 0, q + 1024, 0, 1024, 2, many[a].descriptor, 0, many[a + 1].descriptor, 0);
    PUSH(&many[a], 0x10400002, out_at + a * 4, 0, 1); PUSH(&many[a + 1], 0x10400002, out_at + a * 4 + 4, 0, 2);
    items[0] = 5 | 4 << 16, items[1] = many[a].descriptor, items[2] = a | many[a].tail / 8 << 18, items[3] = 0, items[4] = many[a + 1].tail / 8;
    at32(many[a].page + PAGE)[0x07] = at32(many[a + 1].page + PAGE)[0x07] = 0;
    desc[1] = e ? 0 : 20, wq_at = q;
  } else if (sscanf(w, "wq:%u", &a) == 1) { at32(wq_at)[1] = a; printf("  head %u, status %u\n", at32(wq_at)[0], at32(wq_at)[3]);
  } else if (sscanf(w, "vmr:%u", &a) == 1) { // the same on render
    const u32 top = take(PAGE); many[a] = engine_context(a, 0x2000); many[a].descriptor |= 0x100;
    at32(many[a].page + PAGE)[0x33] = top | 0x1b, at32(many[a].page + PAGE)[0x2f] = 42;
    TELL(0, 0x4502, 1, a, 0, 1, 0, 0, 0, 0, 0, many[a].descriptor, 0);
  } else if (sscanf(w, "vm:%u", &a) == 1) { // an address space with nothing in it
    const u32 top = take(PAGE); many[a] = engine_context(a, 0x22000); many[a].descriptor |= 0x100;
    at32(many[a].page + PAGE)[0x33] = top | 0x1b, at32(many[a].page + PAGE)[0x2f] = 42;
    TELL(0, 0x4502, 1, a, 3, 1, 0, 0, 0, 0, 0, many[a].descriptor, 0);
  } else if (sscanf(w, "bad:%u", &a) == 1) { PUSH(&many[a], 0x10000002, 0x12345000, 0x7f, 1); }
  else if (sscanf(w, "pol:%u:%u:%u:%u", &a, &b, &d, &e) == 4) TELL(0, 0x100b, a, 0x20030001, e, 0x20010001, b, 0x20020001, d);
  else if (sscanf(w, "loop:%u:%u", &a, &b) == 2) { // b: with a point where it may be taken off
    const u32 loop = take(PAGE); u32 *m = at32(loop);
    if (b) m[0] = 0x02800000, m[1] = 0x18800001, m[2] = loop, m[3] = 0; else m[0] = 0x18800001, m[1] = loop, m[2] = 0;
    if (b) PUSH(&many[a], 0x18800001, loop, 0); else PUSH(&many[a], 0x04000000, 0x18800001, loop, 0);
  } else if (sscanf(w, "sem:%u", &a) == 1) PUSH(&many[a], 0x0e409003, 1, out_at + 0x800 + a * 4, 0, 0); // it waits for sig:, polling
  else if (sscanf(w, "sig:%u", &a) == 1) at32(out_at)[0x200 + a] = 1;
  else if (sscanf(w, "junk:%u", &a) == 1) PUSH(&many[a], 0x7fffffff, 0);
  else if (sscanf(w, "store:%u:%x", &a, &b) == 2) PUSH(&many[a], 0x10400002, out_at + a * 4, 0, b);
  else if (sscanf(w, "on:%u", &a) == 1) TELL(2, 0x1001, a, 1);
  else if (sscanf(w, "off:%u", &a) == 1) TELL(2, 0x1001, a, 0);
  else if (sscanf(w, "go:%u", &a) == 1) TELL(2, 0x1000, a);
  else if (sscanf(w, "dereg:%u", &a) == 1) TELL(2, 0x4503, a);
  else if (sscanf(w, "say:%x:%x:%x:%x", &a, &b, &d, &e) >= 1) { const u32 m[4] = {a, b, d, e}; u32 n = 1; for (const char *p = w + 4; *p; p++) n += *p == ':'; tell(0, m, n); }
  else if (strncmp(w, "tlb:", 4) == 0) { // the words of 7000 after its number
    u32 m[8] = {0x7000, 77}, n = 2;
    for (const char *p = w + 4; n < 8 && sscanf(p, "%x", &m[n]) == 1; n++) { p = strchr(p, ':'); if (p == NULL) { n++; break; } p++; }
    tell(2, m, n);
  }
  else if (sscanf(w, "rings:%u", &a) == 1) rings_again(a);
  else if (sscanf(w, "cat:%u:%x:%x", &a, &b, &d) == 3) { // a context's error (c57c, c5d8, c578): B: how it says which, or D
    const u64 is = many[a].descriptor;
    const u32 how[] = {(u32)is, (u32)is & ~0xfffu, (u32)is >> 12, (u32)(is >> 32), a, (u32)(is >> 39), (u32)is >> 12 | a << 20, 0};
    set(0xc578, how[b] | d), set(0xc5d8, 0x12), set(0xc57c, 0x10101), set(0xc5f4, 4);
    xt_interrupt(K()->x, 30, true); spend(0.3); xt_interrupt(K()->x, 30, false);
  }
  else if (sscanf(w, "mmio:%x:%x:%x:%x", &a, &b, &d, &e) >= 1) printf("  %9.3f by registers: %08x\n", at_ms(), asks(a, b, d, e));
  else if (sscanf(w, "t:%f", &ms) == 1) spend(ms);
  else if (sscanf(w, "line%u", &l) == 1) { xt_interrupt(K()->x, l, true); spend(0.3); xt_interrupt(K()->x, l, false); }
  else if (sscanf(w, "irq:%u:%x", &a, &b) == 2) { guc_irq_raise(&K()->irq, a, b); for (u32 k = 0; k < 2; k++) xt_interrupt(K()->x, 22 + k, K()->irq.set[k] != 0); }
  else if (sscanf(w, "rep:%x:%x", &a, &b) == 2) { // a report of bcs0's, as it is
    struct queue *q = &K()->from[1]; q->words[(q->first + q->n++) % 128] = a, q->words[(q->first + q->n++) % 128] = b;
    xt_interrupt(K()->x, 17, true);
  }
  else if (sscanf(w, "qw:%x:%u:%x", &a, &b, &d) == 3) at32(K()->others[(0xcf88 + a) / 4] & 0xfffff000)[b] = d;
  else if (sscanf(w, "card:%x:%x", &a, &b) == 2) poke(c, a, b);
  else if (sscanf(w, "klv:%x", &a) == 1) { const u32 k = take(PAGE); at32(k)[0] = a << 16; TELL(0, 0x550e, k, 0, 1); }
  else if (sscanf(w, "dw:%u:%u:%x", &a, &b, &d) == 3) { // bank A's bit B, with that identity
    K()->irq.identity[a] = BIT(31) | d, K()->irq.set[a] = BIT(b);
    xt_interrupt(K()->x, 22 + a, true);
  }
  else if (sscanf(w, "fill:%x:%x:%u", &a, &b, &d) == 3) { // all lower halves of a reply's first word
    u32 *q = at32(K()->others[(0xcf88 + a) / 4] & 0xfffff000);
    for (u32 i = 0; i < 4096; i++) q[i * 2] = d << 12 | i, q[i * 2 + 1] = b;
    set(0xcf94 + a, 32768);
  }
  else if (sscanf(w, "pf:%x:%x:%x:%x", &a, &b, &d, &e) == 4) { // a page fault's four words, told as the card tells it
    u32 *q = at32(K()->others[0xcf88 / 4] & 0xfffff000) + K()->others[0xcf94 / 4] / 4;
    q[0] = a, q[1] = b, q[2] = d, q[3] = e;
    set(0xcf94, K()->others[0xcf94 / 4] + 16), set(0xcfbc, K()->others[0xcf94 / 4]), set(0xc65c, 0x400), set(0xc5f4, 0x2000);
    xt_interrupt(K()->x, 24, true); spend(0.3); xt_interrupt(K()->x, 24, false);
  }
  else if (sscanf(w, "pr:%x:%x", &a, &b) == 2) { // an entry of the queue of page faults' responses
    u32 *q = at32(K()->others[0xcfa8 / 4] & 0xfffff000) + K()->others[0xcfb4 / 4] / 4;
    q[0] = a, q[1] = b;
    set(0xcfb4, K()->others[0xcfb4 / 4] + 8), set(0xc65c, 0x800), set(0xc5f4, 0x2000);
    xt_interrupt(K()->x, 24, true); spend(0.3); xt_interrupt(K()->x, 24, false);
  }
  else if (sscanf(w, "queue:%x:%x", &a, &b) == 2) { // its fault queue (0, 10, 20: cf88 + a's) has words, and that tail
    u32 *q = at32(K()->others[(0xcf88 + a) / 4] & 0xfffff000);
    if (q[1] == 0) for (u32 i = 0; i < 64; i++) q[i] = i % 4 == 0 ? 3 << 25 : i % 4 == 1 ? (42 + i / 4) << 12 : i % 4 == 2 ? 0x12345001 + i / 4 * 0x1000 : 0x7f;
    set(0xcf94 + a, b);
  }
  else if (sscanf(w, "id:%u:%u:%x", &a, &b, &d) == 3) { // an identity as it is, whoever's
    K()->irq.identity[0] = BIT(31) | b << 20 | a << 16 | d, K()->irq.set[0] = BIT(31);
    xt_interrupt(K()->x, 22, true);
  }
  else if (sscanf(w, "%x=%x", &a, &b) == 2) { set(a, b); }
  else if (sscanf(w, "out:%u", &a) == 1) printf("  %9.3f out %u is %x\n", at_ms(), a, at32(out_at)[a]);
  else printf("what is %s?\n", w);
}
static void scenario(const char *all) {
  char copy[2000]; snprintf(copy, sizeof copy, "%s", all);
  printf("== %s\n", all);
  fresh_bare(); out_at = take(PAGE); spend(0.5);
  fprintf(stderr, "TRY %.6f %s\n", at_ms() / 1e3, all);
  for (char *w = strtok(copy, ","); w != NULL; w = strtok(NULL, ",")) {
    fprintf(stderr, "STEP %.6f %s\n", at_ms() / 1e3, w);
    if (getenv("UC_STEPS")) printf("  %9.3f - %s\n", at_ms(), w);
    step(w); spend(strncmp(w, "t:", 2) == 0 || strchr(w, '=') ? 0 : 0.3);
  }
  fprintf(stderr, "END %.6f ran 0\n", at_ms() / 1e3);
}
int main(int argc, char **argv) {
  if (getenv("UC_SAID") != NULL && freopen(getenv("UC_SAID"), "w", stderr) == NULL) return 1;
  setvbuf(stderr, NULL, _IONBF, 0); setvbuf(stdout, NULL, _IOLBF, 0);
  c->o.verbose = true; c->o.ucode = true; c->o.guc_log = getenv("UC_LOG") != NULL;
  c->o.guc_accesses = getenv("UC_ACCESSES");
  card_new(c);
  static const u32 domains[] = {0xa188, 0xa278, 0x38a188};
  for (u32 i = 0; i < COUNT(domains); i++) mmio_write(c, domains[i], 0x00010001);
  poke(c, 0x2229c, 8);
  make_firmware("tmp/bmg_guc_70.bin");
  if (argc > 1 && strcmp(argv[1], "-s") == 0) { for (int i = 2; i < argc; i++) scenario(argv[i]); return 0; }
  const u64 t = now_ns(c);
  fresh();
  printf("fresh takes %.1f ms\n", (double)(now_ns(c) - t) / 1e6);
  // Each argument is one try: REG=VALUE,REG=VALUE,...,lineN[,lineM]: from a fresh start each.
  for (int i = 1; i < argc; i++) {
    if (i > 1) fresh();
    PUSH(&a2, 0x10400002, o + 4, 0, 1);
    TELL(1, 0x1001, 6, 1);
    turns(3);
    if (at32(o)[1]) printf("(it ran before)\n");
    char copy[600]; snprintf(copy, sizeof copy, "%s", argv[i]);
    fprintf(stderr, "TRY %.6f %s\n", (double)now_ns(c) / 1e9, argv[i]);
    for (char *w = strtok(copy, ","); w != NULL; w = strtok(NULL, ",")) {
      u32 r, v, l;
      if (sscanf(w, "line%u", &l) == 1) { xt_interrupt(K()->x, l, true); turns(1); xt_interrupt(K()->x, l, false); turns(2); }
      else if (strcmp(w, "zero") == 0) { for (u32 q = 0xc5a0; q < 0xc600; q += 4) set(q, 0); for (u32 q = 0xc720; q < 0xc740; q += 4) set(q, 0); }
      else if (sscanf(w, "fifo=%x", &v) == 1) { for (u32 q = 0xc720; q < 0xc740; q += 4) set(q, v); }
      else if (sscanf(w, "%x=%x", &r, &v) == 2) set(r, v);
    }
    fprintf(stderr, "END %.6f ran %u\n", (double)now_ns(c) / 1e9, at32(o)[1]);
    if (at32(o)[1]) printf("*** RAN: %s\n", argv[i]);
  }
  return 0;
}

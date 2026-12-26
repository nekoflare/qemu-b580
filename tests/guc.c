// GuC by itself: a card in this process, GuC's firmware put into its memory
// and loaded as a driver loads it, then asked by registers and on its rings
// what Linux's xe and TypeScriptOS's driver ask. What it answers is looked at
// in memory, and what it says of what's wrong in what's said.
//
// The firmware is made up here (a CSS header, code, and a key that follows
// it, as in the file), which is taken on trust; or it's the real one, if a
// path to it is given (guc.test.sh unpacks /usr/lib/firmware's): its code's
// hash and its signature's are known. With --ucode behind it, its own code is run,
// and with HuC's file behind that, it's asked to authenticate HuC.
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
/** Its own code runs (--ucode): what it answers is Intel's doing then, and nothing is said of what's wrong. */
static bool own;
/** What's answered here, and by its own code, where that's something else. */
static u32 either(u32 here, u32 its) { return own ? its : here; }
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
#define says(words) check(was_said(own ? "" : words), "it isn't said: %s", words)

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
/** Until the engine has the context at that address of the GGTT (0: none), so many ms at most. */
static bool gets(enum engine e, u32 lrc, u32 ms) {
  const u64 until = now_ns(c) + ms * MS;
  while (((u32)engine_running(c, e) & 0xfffff000u) != lrc && now_ns(c) < until)
    if (card_turn(c) > 0) usleep(5);
  return ((u32)engine_running(c, e) & 0xfffff000u) == lrc;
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
/** Whose GuC it is: 0, the main GT's, or MEDIA_GT, whose registers are that much higher. */
static u32 gt;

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
    bool media;
    u8 class, instance, logical;
    u32 base, state;
  } engines[] = {{false, 0, 0, 0, 0x2000, 3 * PAGE},  {false, 3, 0, 0, 0x22000, PAGE},     {false, 3, 8, 1, 0x3ee000, PAGE},
                 {false, 4, 0, 0, 0x1a000, 2 * PAGE}, {false, 4, 1, 1, 0x1c000, 2 * PAGE}, {true, 1, 0, 0, 0x1c0000, PAGE},
                 {true, 1, 2, 1, 0x1d0000, PAGE},     {true, 2, 0, 0, 0x1c8000, PAGE},     {true, 2, 1, 1, 0x1d8000, PAGE}};
  u32 list = LISTS, golden = GOLDEN;
  for (u32 i = 0; i < COUNT(engines); i++) {
    if (engines[i].media != (gt != 0)) continue;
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
  // The PF's: FORCEWAKE_GT of all, as Linux has it (its own code doesn't capture GUC_STATUS); nothing of the copy class; RING_TAIL and RING_HEAD of each of its engines.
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
  mmio_write(c, gt + GDRST, 1 << 3);
  check(wait_for(gt + GDRST, 1 << 3, 0, 5), "GuC's reset doesn't end");
  check(mmio_read(c, gt + GUC_STATUS) & 1, "GuC isn't in reset after its reset: %x", mmio_read(c, gt + GUC_STATUS));
  mmio_write(c, gt + SCRATCH, 0);
  for (u32 i = 0; i < 14; i++) mmio_write(c, gt + SCRATCH + 4 + i * 4, l.params[i]);
  mmio_write(c, gt + 0xc064, 0x03008602);
  mmio_write(c, 0x13816c, 1);
  mmio_write(c, gt + 0xa168, mmio_read(c, gt + 0xa168) & ~BIT(9));
  mmio_write(c, gt + RSA, l.key);
  mmio_write(c, gt + DMA, firmware);
  mmio_write(c, gt + DMA + 4, 8 << 16);
  mmio_write(c, gt + DMA + 8, l.to);
  mmio_write(c, gt + DMA + 12, 7 << 16);
  mmio_write(c, gt + DMA + 16, l.size);
  mmio_write(c, gt + DMA_CTRL, 0x00110011);
  check(wait_for(gt + DMA_CTRL, 1, 0, 100), "GuC's firmware isn't moved");
  mmio_write(c, gt + DMA_CTRL, 0x00100000);
  for (u32 ms = 0; ms < 200; ms++) {
    const u32 s = mmio_read(c, gt + GUC_STATUS);
    // Running, or the boot ROM or the kernel has given up.
    if (FIELD(s, 15, 8) == 0xf0 || (s & BIT(30)) || (s >> 31 && FIELD(s, 15, 8) >= 0x70) || FIELD(s, 7, 1) == 0x13 ||
        FIELD(s, 7, 1) == 0x2b || FIELD(s, 7, 1) == 0x74 || FIELD(s, 7, 1) == 0x75 || FIELD(s, 15, 8) == 0x02)
      return s;
    turns(1);
  }
  return mmio_read(c, gt + GUC_STATUS);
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

/** VF_SW_FLAG(0) and GUC_HOST_INTERRUPT, and the media GT's. */
#define SW_FLAG (gt == 0 ? 0x190240u : 0x190310u)
#define HOST_INTERRUPT (gt == 0 ? 0x1901f0u : 0x190304u)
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

/** New rings, where they are told, and switched on. */
static void give_rings(void) {
  rings = take(0x22000);
  const struct {
    u32 key, words, value;
  } config[] = {{0x903, 2, rings},          {0x902, 2, rings + 0x1000}, {0x904, 1, TO_WORDS * 4},
                {0x906, 2, rings + 0x800},  {0x905, 2, rings + 0x2000}, {0x907, 1, FROM_WORDS * 4}};
  for (u32 i = 0; i < COUNT(config); i++)
    check(ask(0x508, config[i].key << 16 | config[i].words, config[i].value, 0) == 0xf0000001, "key %x isn't taken",
          config[i].key);
  check(ask(0x4509, 1, 0, 0) == 0xf0000000, "the rings aren't switched on");
}
/** GuC wakes the GSC by a request of its own, and looks until it's awake: Intel's driver for Windows has it do that. */
static void wakes_gsc(void) {
  const u32 was = peek(c, MEDIA_GT + 0xc000);
  poke(c, MEDIA_GT + 0xc000, 0xf000);
  turns(2);
  check(!(mmio_read(c, MEDIA_GT + 0xa2a0) & BIT(8)), "the GSC is awake, and nobody uses it");
  mmio_write(c, MEDIA_GT + 0xa61c, 1);
  check(mmio_read(c, MEDIA_GT + 0xa2a0) & BIT(8), "the GSC sleeps on, though GuC wants it");
  mmio_write(c, MEDIA_GT + 0xa61c, 0);
  check(!(mmio_read(c, MEDIA_GT + 0xa2a0) & BIT(8)), "the GSC is awake, though GuC doesn't want it any more");
  poke(c, MEDIA_GT + 0xc000, was);
}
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

  check(ask(0x508, 0x904 << 16 | 2, 0, 0) >> 28 == 0xe, "a key of the wrong length isn't refused");
  says("it has 1");
  give_rings();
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

/** What policies (100b) are answered: its own code says how many it took. */
static u32 took(u32 n) { return either(0xf0000000, 0xf0000000 | n); }
static void contexts(void) {
  u32 w[4];
  struct context x = new_context(5);
  const u32 out = take(PAGE);
  // Registering: what's wrong in which word.
  check((REQUEST(0x4502, 1, 70000, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) & 0xffff) == 0x61, "context 70000 is taken");
  says("word 2 is context 70000");
  check((REQUEST(0x4502, 1, 5, 3, 4, 0, 0, 0, 0, 0, x.descriptor, 0) & 0xffff) == either(0x64, 0x62), "logical engine 2 is taken");
  says("has none of them");
  // (Its own code doesn't look: the engine would have to.)
  if (!own)
    check((REQUEST(0x4502, 1, 5, 3, 1, 0, 0, 0, 0, 0, x.descriptor & ~0x18u, 0) & 0xffff) == 0x104, "a descriptor that "
          "isn't 64-bit is taken");
  says("4:3 are 3");
  // (Its own code takes 11 words, too; and it answers policies with how many it knew.)
  if (!own) check((REQUEST(0x4502, 1, 5, 3, 1, 0, 0, 0, 0, 0, x.descriptor) & 0xffff) == 0x60, "11 words are taken");
  check(REQUEST(0x4502, 1, 5, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) == 0xf0000000, "context 5 isn't registered");
  check((REQUEST(0x4502, 1, 5, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) & 0xffff) == 0x101, "context 5 is registered twice");
  was_said("");
  check((REQUEST(0x100b, 5, 0x20030001, 2, 0x20990001, 0) & 0xffff) == either(0x105, 1), "an unknown policy is taken");
  says("word 4's key is 2099");
  check(REQUEST(0x100b, 5, 0x20030001, 2, 0x20010001, 1000, 0x20020001, 20000) == took(3), "policies aren't taken");

  // Its first work comes with its scheduling switched on, and more by SCHED_CONTEXT.
  PUSH(&x, 0x10400002, out, 0, 1);
  TELL(2, 0x1001, 5, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 5 && w[2] == 1, "it isn't switched on");
  check(becomes(out, 1), "its first work isn't done");
  PUSH(&x, 0x10400002, out, 0, 2);
  TELL(2, 0x1000, 5);
  check(becomes(out, 2), "its second work isn't done");
  check((REQUEST(0x4503, 5) & 0xffff) == either(0x62, 0x104), "it's deregistered while it's on");
  says("while its scheduling is on");
  TELL(2, 0x1001, 5, 0);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 5 && w[2] == 0, "it isn't switched off");
  TELL(2, 0x4503, 5);
  check(hear(0x4600, 0, w, 2, 1000) && w[1] == 5, "it isn't deregistered");
  nothing_said();
  check((REQUEST(0x1000, 5) & 0xffff) == 0x100, "work for a context that's gone is taken");
  says("which isn't registered");
}

/** An engine that's hung is reset. */
static void hangs(void) {
  u32 w[4];
  const u32 out = take(PAGE);
  // One that doesn't let go of the engine: a batch that jumps to itself, with arbitration off; and one of a higher
  // priority that wants it. GuC resets the engine after the first's preemption's timeout, and says so.
  struct context y = new_context(6), z = new_context(7);
  const u32 loop = take(PAGE);
  at32(loop)[0] = 0x18800001, at32(loop)[1] = loop, at32(loop)[2] = 0;
  check(REQUEST(0x4502, 1, 6, 3, 1, 0, 0, 0, 0, 0, y.descriptor, 0) == 0xf0000000, "context 6 isn't registered");
  check(REQUEST(0x100b, 6, 0x20030001, 2, 0x20020001, 20000) == took(2), "context 6's policies aren't taken");
  check(REQUEST(0x4502, 1, 7, 3, 1, 0, 0, 0, 0, 0, z.descriptor, 0) == 0xf0000000, "context 7 isn't registered");
  check(REQUEST(0x100b, 7, 0x20030001, 0) == took(1), "context 7's policies aren't taken");
  PUSH(&y, 0x04000000, 0x18800001, loop, 0);
  TELL(2, 0x1001, 6, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 6, "context 6 isn't switched on");
  turns(5);
  PUSH(&z, 0x10400002, out + 4, 0, 7);
  TELL(2, 0x1001, 7, 1);
  // What it captured of bcs0 comes first: in the capture part of the log (after 4 KiB, 64 KiB of events and 16 of a
  // crash's dump), as xe_guc_capture.c reads it.
  // (Of what isn't of an engine, or not of one alone, its own code says that it's of class or instance f: 11:8, 7:4.)
  const u32 tail = mmio_read(c, 0x22030), wake = mmio_read(c, 0xa188);
  check(hear(0x8002, 0, w, 2, 1000) && w[1] == 0, "there's no capture");
  const u32 *state = at32(log + 72), *g = at32(log + 0x15000);
  check(state[2] == 0 && state[3] == 8 + 60 + 48 && state[5] == state[3] && (state[7] & 1), "the capture's state is %x %x %x %x",
        state[2], state[3], state[5], state[7]);
  check(g[1] == 3 && g[3] == either(0, 0xff0) && g[6] == 1 && g[7] == 0xa188 && g[8] == wake, "its global capture is %x %x %x %x %x",
        g[1], g[3], g[6], g[7], g[8]);
  check(g[12] == (1 | 3 << 4 | either(0, 0xf00)) && g[15] == 0, "its class' capture is %x %x", g[12], g[15]);
  check(g[17] == (2 | 3 << 4) && g[18] == (y.descriptor & 0xfffff000) && g[19] == 6 && g[20] == 2, "its instance's is %x %x %x %x",
        g[17], g[18], g[19], g[20]);
  check(g[21] == 0x30 && g[22] == tail && g[25] == 0x34, "its registers are %x %x, %x", g[21], g[22], g[25]);
  check(hear(0x1008, 0, w, 2, 1000) && w[1] == 6, "context 6 isn't reset");
  check(becomes(out + 4, 7), "context 7 doesn't run after the reset");
  was_said("");
}

/** Has a page of a space, whose top table that is, lead to video memory: 4 KiB, five levels (as tests/engines.c has it). */
static void map(u32 top, u64 va, u32 to) {
  u32 table = top;
  for (int level = 4; level > 0; level--) {
    u32 *e = at32(table + (u32)(va >> (12 + 9 * level)) % 512 * 8);
    if (e[0] == 0) e[0] = take(PAGE) | 3;
    table = e[0] & ~(PAGE - 1);
  }
  at32(table + (u32)(va >> 12) % 512 * 8)[0] = to | 0x803;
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
  // (Its own code hands any answer on to the card.)
  if (!own) check((REQUEST(0x6003, 1 | 1 << 10 | 42 << 12, 1 << 7 | 3 << 13, 0) & 0xffff) == 0x0a, "an answer for bcs8 is taken");
  says("which has none told");
  // As Linux answers for a VM that isn't in fault mode: it failed (bit 1). That's a CAT error then.
  // (As Linux has it: three words.)
  TELL(2, 0x6003, 1 | 2 | 1 << 2 | 1 << 10 | 42 << 12, 3 << 13);
  check(hear(0x6000, 0, w, 2, 1000) && w[1] == 8, "there's no CAT error");
  if (own) {
    // Its own code leaves the context there until the host has it switched off, as Linux does then, and resets the engine if it doesn't let go.
    check(REQUEST(0x100b, 8, 0x20020001, 5000) == took(1), "context 8's policy isn't taken");
    TELL(2, 0x1001, 8, 0);
    check(hear(0x1008, 0, w, 2, 1000) && w[1] == 8, "context 8 isn't reset");
    check(hear(0x1002, 0, w, 3, 1000) && w[1] == 8 && w[2] == 0, "context 8 isn't switched off");
  }
  check(mmio_read(c, 0x2229c) & BIT(3), "RING_MODE isn't kept through the reset: %x", mmio_read(c, 0x2229c));
  was_said("");
}

/** One whose page the host puts there: it goes on. (Of render, too, whose faults GuC keeps account of.) */
static void faults_mended(void) {
  static const struct {
    u32 base, class, irq_class;
  } on[] = {{0x22000, 3, 3}, {0x2000, 0, 0}};
  u32 w[8];
  for (u32 i = 0; i < COUNT(on); i++) {
    const u32 top = take(PAGE), out = take(PAGE), id = 30 + i;
    struct context x = engine_context(id, on[i].base), y = engine_context(id + 10, on[i].base);
    x.descriptor |= 0x100;
    at32(x.page + PAGE)[0x33] = top | 0x1b, at32(x.page + PAGE)[0x2f] = 43;
    check(REQUEST(0x4502, 1, id, on[i].class, 1, 0, 0, 0, 0, 0, x.descriptor, 0) == 0xf0000000, "context %u isn't registered", id);
    check(REQUEST(0x4502, 1, id + 10, on[i].class, 1, 0, 0, 0, 0, 0, y.descriptor, 0) == 0xf0000000, "context %u isn't registered", id + 10);
    PUSH(&x, 0x10000002, 0x12345010, 0x7f, 77 + i);
    TELL(2, 0x1001, id, 1);
    check(hear(0x6002, 0, w, 5, 1000) && w[1] == on[i].irq_class << 25 && w[2] >> 12 == 43 && w[3] == 0x12345001 && w[4] == 0x7f,
          "context %u's page fault is %08x %08x %08x %08x", id, w[1], w[2], w[3], w[4]);
    map(top, 0x7f12345000, out);
    TELL(2, 0x6003, 1 | 1 << 10 | 43 << 12, on[i].irq_class << 13, 0);
    check(becomes(out + 0x10, 77 + i), "context %u doesn't go on: %x", id, at32(out + 0x10)[0]);
    // The engine is free again.
    PUSH(&y, 0x10400002, out, 0, 5);
    TELL(2, 0x1001, id + 10, 1);
    check(becomes(out, 5), "context %u doesn't run after it", id + 10);
  }
  was_said("");
}

/** Two engines at once meet what the GGTT doesn't have, which is no page fault: both contexts' errors are told, with a second word, as asked for. */
static void errors(void) {
  static const u32 bases[] = {0x22000, 0x3ee000};
  struct context x[2];
  const u32 key = take(PAGE);
  at32(key)[0] = 0x4001 << 16;
  u32 w[4], told = 0;
  check((REQUEST(0x550e, key, 0, 1) >> 28) == 0xf, "the errors' type can't be asked for");
  for (u32 i = 0; i < 2; i++) {
    x[i] = engine_context(50 + i, bases[i]);
    check(REQUEST(0x4502, 1, 50 + i, 3, 1 + i, 0, 0, 0, 0, 0, x[i].descriptor, 0) == 0xf0000000, "context %u isn't registered", 50 + i);
    PUSH(&x[i], 0x10400002, 0xdead0000, 0, 1);
  }
  for (u32 i = 0; i < 2; i++) tell(2, (const u32[]){0x1001, 50 + i, 1}, 3);
  for (u32 i = 0; i < 2; i++)
    if (hear(0x6000, 0, w, 3, 1000) && w[2] == 0xdeadbeef && w[1] - 50 < 2) told |= 1 << (w[1] - 50);
  check(told == 3, "of two contexts' errors %x are told", told);
  for (u32 i = 0; i < 2; i++) {
    check(REQUEST(0x100b, 50 + i, 0x20020001, 5000) == took(1), "context %u's policy isn't taken", 50 + i);
    TELL(2, 0x1001, 50 + i, 0);
    check(hear(0x1002, 0, w, 3, 1000) && w[1] == 50 + i && w[2] == 0, "context %u isn't switched off", 50 + i);
  }
  was_said("");
}

/**
 * One that waits for a semaphore, on an engine another wants: with the driver's opt-in (4003) that one doesn't wait until its time slice is over
 * (half a second here). The first has its turns again afterwards, and goes on once the semaphore is as it wants it.
 */
static void waits(void) {
  const u32 key = take(PAGE), out = take(PAGE), semaphore = out + 0x800;
  u32 w[4];
  at32(key)[0] = 0x4003 << 16;
  check((REQUEST(0x550e, key, 0, 1) >> 28) == 0xf, "4003 can't be opted in");
  struct context x = engine_context(60, 0x22000), y = engine_context(61, 0x22000);
  check(REQUEST(0x4502, 1, 60, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) == 0xf0000000, "context 60 isn't registered");
  check(REQUEST(0x4502, 1, 61, 3, 1, 0, 0, 0, 0, 0, y.descriptor, 0) == 0xf0000000, "context 61 isn't registered");
  PUSH(&x, 0x0e409003, 1, semaphore, 0, 0);
  PUSH(&x, 0x10400002, out, 0, 60);
  PUSH(&y, 0x10400002, out + 4, 0, 61);
  TELL(2, 0x1001, 60, 1);
  check(hear(0x1002, 0, w, 3, 1000) && gets(BCS0, x.page, 60), "context 60 doesn't run");
  const u64 began = now_ns(c);
  TELL(2, 0x1001, 61, 1);
  check(becomes(out + 4, 61) && now_ns(c) - began < 250 * MS, "context 61 runs only after %u ms", (u32)((now_ns(c) - began) / MS));
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 61, "context 61 isn't switched on");
  check(at32(out)[0] == 0, "context 60 didn't wait");
  at32(semaphore)[0] = 1;
  check(becomes(out, 60), "context 60 doesn't go on");
  was_said("");
}

/** CLIENT_SOFT_RESET, by registers, as Linux gives up, and GuC goes on: an engine that hangs is reset, contexts are forgotten, and the rings. */
static void soft_reset(void) {
  u32 w[4];
  struct context x = new_context(20), y = new_context(20);
  const u32 loop = take(PAGE), out = take(PAGE);
  at32(loop)[0] = 0x18800001, at32(loop)[1] = loop, at32(loop)[2] = 0;
  check(REQUEST(0x4502, 1, 20, 3, 1, 0, 0, 0, 0, 0, x.descriptor, 0) == 0xf0000000, "context 20 isn't registered");
  PUSH(&x, 0x04000000, 0x18800001, loop, 0);
  TELL(2, 0x1001, 20, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 20 && gets(BCS0, x.page, 20), "context 20 doesn't run");
  // (By the ring it isn't known.)
  check(REQUEST(0x5507) == 0xe0000030, "a soft reset is taken by the ring");
  check(ask(0x5507, 0, 0, 0) == 0xf0000000, "the soft reset isn't done");
  check(gets(BCS0, 0, 0), "bcs0 still has a context after it");
  check(ask(0x4509, 1, 0, 0) == 0xe0000080, "its rings are still known");
  give_rings();
  check(REQUEST(0x4502, 1, 20, 3, 1, 0, 0, 0, 0, 0, y.descriptor, 0) == 0xf0000000, "context 20 isn't registered again");
  PUSH(&y, 0x10400002, out, 0, 20);
  TELL(2, 0x1001, 20, 1);
  check(becomes(out, 20), "context 20 doesn't run again");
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
    check(REQUEST(0x100b, id, 0x20030001, 2, 0x20010001, 1000, 0x20020001, 100000) == took(3), "no policies");
  // (MI_ARB_CHECK in the loop is where it may be taken off.)
  at32(loop)[0] = 0x02800000, at32(loop)[1] = 0x18800001, at32(loop)[2] = loop, at32(loop)[3] = 0;
  PUSH(&x, 0x18800001, loop, 0);
  TELL(2, 0x1001, 10, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 10, "context 10 isn't switched on");
  PUSH(&y, 0x10400002, out, 0, 11);
  TELL(2, 0x1001, 11, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 11, "context 11 isn't switched on");
  check(becomes(out, 11), "context 11 doesn't get its turn");
  check(gets(BCS0, x.page, 20), "context 10 doesn't get the engine back: %llx", (unsigned long long)engine_running(c, BCS0));
  // Switched off, it's taken off: then it's done (1002 0).
  TELL(2, 0x1001, 10, 0);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == 10 && w[2] == 0, "context 10 isn't switched off");
  check(gets(BCS0, 0, 0), "bcs0 still has a context");
  was_said("");
}

/** A parallel context of a class' first two engines, given work by its work queue's items. */
static void parallel(u32 id, u32 class, u32 first, u32 second) {
  u32 w[4];
  struct context x = engine_context(id, first), y = engine_context(id, second);
  const u32 queue = take(2 * PAGE), out = take(PAGE);
  u32 *desc = at32(queue), *items = at32(queue + 1024);
  desc[3] = 1;
  check((REQUEST(0x4601, 1, id, class, 1, queue, 0, queue + 1024, 0, 1024, 3, x.descriptor, 0, y.descriptor, 0) & 0xffff) ==
            either(0x60, 0x70),
        "3 LRCs in 2 of their words are taken");
  says("2 for each LRC after the first");
  check(REQUEST(0x4601, 1, id, class, 1, queue, 0, queue + 1024, 0, 1024, 2, x.descriptor, 0, y.descriptor, 0) ==
            0xf0000000,
        "the parallel context isn't registered");
  PUSH(&x, 0x10400002, out, 0, 1);
  PUSH(&y, 0x10400002, out + 4, 0, 2);
  // {type 5 | its length, LRC 0's descriptor, id | tail / 8, 0, the other's tail / 8}.
  items[0] = 5 | 4 << 16, items[1] = x.descriptor, items[2] = id | x.tail / 8 << 18, items[3] = 0, items[4] = y.tail / 8;
  at32(x.page + PAGE)[0x07] = at32(y.page + PAGE)[0x07] = 0;
  desc[1] = 20;
  TELL(2, 0x1001, id, 1);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == id, "the parallel context isn't switched on");
  check(becomes(out, 1) && becomes(out + 4, 2), "both of its LRCs don't run: %x %x", at32(out)[0], at32(out)[1]);
  check(desc[0] == 20, "its work queue's head is %u", desc[0]);
  // An item that goes past the queue's end is an error of the queue's.
  items[5] = 5 | 900 << 16;
  desc[1] = 24;
  TELL(2, 0x1000, id);
  check(becomes(queue + 12, 3), "a wrong item doesn't set the queue's status");
  says("Its status is set to an error (3)");
  TELL(2, 0x1001, id, 0);
  check(hear(0x1002, 0, w, 3, 1000) && w[1] == id && w[2] == 0, "the parallel context isn't switched off");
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
  for (u32 i = 0; i < 4; i++) mmio_write(c, SW_FLAG + i * 4, w[i]);
  mmio_write(c, HOST_INTERRUPT, 1);
  return wait_for(SW_FLAG, BIT(31), BIT(31), 200) ? mmio_read(c, SW_FLAG) : 0;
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
    mmio_write(c, HOST_INTERRUPT, 1);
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

static u32 huc, huc_bytes;
/** HuC's DMA, as xe_huc.c does it before GuC's. */
static void move_huc(u32 from) {
  mmio_write(c, gt + DMA, from);
  mmio_write(c, gt + DMA + 4, 8 << 16);
  mmio_write(c, gt + DMA + 8, 0);
  mmio_write(c, gt + DMA + 12, 7 << 16);
  mmio_write(c, gt + DMA + 16, huc_bytes);
  mmio_write(c, gt + DMA_CTRL, 0x02010201);
  check(wait_for(gt + DMA_CTRL, 1, 0, 100), "HuC isn't moved");
  mmio_write(c, gt + DMA_CTRL, 0x02000000);
}
/** What the media GuC answers when it's to authenticate HuC, from its start on. It looks at the signature after it has answered. */
static u32 authenticates(u32 signature) {
  check(load(right()) == 0x8002f034, "the media GuC doesn't start");
  rings = take(0x22000);
  const u32 config[][3] = {{0x902, 2, rings + 0x1000}, {0x903, 2, rings},          {0x904, 1, TO_WORDS * 4},
                           {0x905, 2, rings + 0x2000}, {0x906, 2, rings + 0x800}, {0x907, 1, FROM_WORDS * 4}};
  for (u32 i = 0; i < COUNT(config); i++) answers(0xf0000001, 0x0508, config[i][0] << 16 | config[i][1], config[i][2], 0);
  answers(0xf0000000, 0x4509, 1, 0, 0);
  const u32 answer = REQUEST(0x4000, signature);
  turns(5);
  return answer;
}
/** Its own code on the media GT, and HuC: a file with a CSS header somewhere in it, the code, the signature (xe_uc_fw.c). */
static void own_huc(const char *path) {
  enum { ROOM = 4 * MIB, GOOD = 0xc1dc, GOOD_2 = 0xd3b0 };
  u32 *file = calloc(1, ROOM + 128), at = 0;
  FILE *f = fopen(path, "rb");
  check(f != NULL, "there's no %s", path);
  if (f == NULL) return;
  const u32 n = (u32)fread(file, 1, ROOM, f) / 4;
  fclose(f);
  while (at + 32 < n && !(file[at] == 6 && file[at + 1] == 225 && file[at + 4] == 0x8086)) at++;
  huc_bytes = 128 + (file[at + 6] - file[at + 1]) * 4;
  check(at + 32 < n && at * 4 + huc_bytes + 384 <= n * 4, "%s isn't as it should be", path);
  if (checks_failed != 0) return;
  huc = take(huc_bytes + 384);
  memcpy(at32(huc), file + at, huc_bytes + 384);
  free(file);
  const u32 signature = huc + huc_bytes, wrong = take(384);
  // (An ADS and a log of its own, and no more of either GuC's log among what's said.)
  const u32 ads_was = ads, log_was = log;
  gt = MEDIA_GT, ads = 0;
  c->o.guc_log = false;
  was_said("");
#define good() (mmio_read(c, gt + GOOD) == 1 && mmio_read(c, gt + GOOD_2) == BIT(7))
#define not_good(what) check(mmio_read(c, gt + GOOD) == 0 && mmio_read(c, gt + GOOD_2) == 0, "HuC is authenticated: %s", what)

  // None was moved: that's an error (30b).
  u32 answer = authenticates(signature);
  check(answer == 0xe000030b, "with no HuC it says %08x", answer);
  not_good("none was moved");
  // Another GPU's (20); a signature where GuC can't reach (70).
  at32(huc)[31] ^= 1 << 16;
  move_huc(huc);
  answer = authenticates(signature);
  check(answer == 0xe0000020, "of another GPU's HuC it says %08x", answer);
  not_good("another GPU's");
  at32(huc)[31] ^= 1 << 16;
  move_huc(huc);
  answer = authenticates(0x1000);
  check(answer == 0xe0000070, "of a signature at 1000 it says %08x", answer);
  not_good("its signature is at 1000");
  was_said("");
  // Of what comes out only when it's checked, the answer says nothing: a signature with one bit that's wrong, one that's all
  // ones, and then the right one of code that has one bit that's wrong.
  memcpy(at32(wrong), at32(signature), 384);
  at32(wrong)[50] ^= 1 << 7;
  say_forget(c);
  answer = authenticates(wrong);
  check(answer == 0xf0000000, "of a wrong signature it says %08x", answer);
  not_good("its signature is wrong");
  says("isn't what was moved to WOPCM signed with Intel's key");
  memset(at32(wrong), 0xff, 384);
  say_forget(c);
  authenticates(wrong);
  not_good("its signature is all ones");
  says("isn't what was moved to WOPCM signed with Intel's key");
  at32(huc)[70000] ^= 1;
  move_huc(huc);
  say_forget(c);
  authenticates(signature);
  not_good("its code isn't what was signed");
  says("isn't what was moved to WOPCM signed with Intel's key");
  at32(huc)[70000] ^= 1;
  // As it should be; and it stays so when GuC is reset.
  move_huc(huc);
  answer = authenticates(signature);
  check(answer == 0xf0000000 && good(), "HuC isn't authenticated: %08x, %x, %x", answer, mmio_read(c, gt + GOOD), mmio_read(c, gt + GOOD_2));
  nothing_said();
  answer = authenticates(signature);
  check(answer == 0xf0000000 && good(), "HuC isn't authenticated after a reset: %08x", answer);
  gt = 0, ads = ads_was, log = log_was;
}
/** SHA-384 of "abc" and of 112 bytes, FIPS 180's examples; HuC's signature is checked with it. */
static void hashes(void) {
  static const struct { const char *of; u8 is[8]; } known[] = {
      {"abc", {0xcb, 0x00, 0x75, 0x3f, 0x45, 0xa3, 0x5e, 0x8b}},
      {"abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmnoijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu",
       {0x09, 0x33, 0x0c, 0x33, 0xf7, 0x11, 0x47, 0xe8}}};
  u8 d[48];
  for (u32 i = 0; i < COUNT(known); i++) {
    sha384(known[i].of, strlen(known[i].of), d);
    check(memcmp(d, known[i].is, 8) == 0, "SHA-384 of %s begins %02x%02x%02x%02x", known[i].of, d[0], d[1], d[2], d[3]);
  }
}

/** The media GuC, by its own code: two video engines at once, and the two that enhance. */
static void media(void) {
  const u32 ads_was = ads, log_was = log;
  gt = MEDIA_GT, ads = 0;
  const u32 status = load(right());
  check(status == 0x8002f034, "the media GuC doesn't run: %08x", status);
  give_rings();
  parallel(12, 1, 0x1c0000, 0x1d0000);
  parallel(14, 2, 0x1c8000, 0x1d8000);
  gt = 0, ads = ads_was, log = log_was;
}

int main(int argc, char **argv) {
  if (freopen(said, "w", stderr) == NULL) return 1;
  setvbuf(stderr, NULL, _IONBF, 0);
  c->o.verbose = true;
  const bool code = argc > 2 && strcmp(argv[2], "--ucode") == 0;
  c->o.ucode = c->o.guc_log = code;
  card_new(c);
  // Forcewake: all of it, for the registers GuC has once it runs.
  static const u32 domains[] = {0xa188, 0xa278, 0x38a188};
  for (u32 i = 0; i < COUNT(domains); i++) mmio_write(c, domains[i], 0x00010001);
  turns(2);
  // Engines as Linux has them before GuC: a copy engine's RING_MODE.
  poke(c, 0x2229c, 8);
  make_firmware(argc > 1 ? argv[1] : NULL);
  hashes();
  if (code) {
    own_code();
    if (argc > 3 && checks_failed == 0) own_huc(argv[3]);
    own = true;
    c->o.guc_log = false;
    registers();
    contexts();
    hangs();
    page_faults();
    faults_mended();
    errors();
    waits();
    time_slices();
    // (Not parallel(): of two copy or two compute engines it takes the context and reads its queue, but loads no ports. The same runs on media
    // engines, media() below, and it's the same with bcs1 for bcs8. A driver has one of each on this card.)
    activity();
    soft_reset();
    media();
    if (checks_failed == 0) printf("GuC's own code runs as it should\n");
    return checks_failed != 0;
  }
  boot_rom(argc > 1 && access(argv[1], R_OK) == 0);
  registers();
  wakes_gsc();
  messages();
  slpc();
  contexts();
  hangs();
  page_faults();
  time_slices();
  parallel(12, 3, 0x22000, 0x3ee000);
  activity();
  if (checks_failed == 0) printf("GuC is as it should be\n");
  return checks_failed != 0;
}

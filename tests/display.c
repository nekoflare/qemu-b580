// The display: time, vblanks, flips, the flip queue, pointers, what's shown of
// each format, the monitor's EDID by both ways, wells, a port's PLL, lists of
// DSB's, and what's said of mistakes. The card is in this process.
#include "../src/display.h"
#include "client.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static struct card card;
static struct card *const c = &card;

static u32 r32(u32 at) { return mmio_read(c, at); }
static void w32(u32 at, u32 v) { mmio_write(c, at, v); }
/** Lets the card go on for so long. */
static void pass(u32 ms) {
  const u64 end = now_ns(c) + ms * MS;
  while (now_ns(c) < end) {
    const i64 next = card_turn(c);
    usleep(next < 0 || next > 200000 ? 200 : (u32)(next / 1000) + 1);
  }
}
static bool until(u32 at, u32 mask, u32 v, u32 ms) {
  const u64 end = now_ns(c) + ms * MS;
  while ((r32(at) & mask) != v) {
    if (now_ns(c) > end) return false;
    card_turn(c);
    usleep(20);
  }
  return true;
}
/** What was said since the last time this was asked, from a file that's stderr. */
static FILE *said_to;
static bool said(const char *words) {
  static char text[1 << 20];
  static long from;
  fflush(stderr);
  fseek(said_to, 0, SEEK_END);
  const long end = ftell(said_to);
  fseek(said_to, from, SEEK_SET);
  const size_t n = fread(text, 1, (size_t)(end - from) < sizeof text - 1 ? (size_t)(end - from) : sizeof text - 1, said_to);
  text[n] = 0;
  from = end;
  return words == NULL ? n > 0 : strstr(text, words) != NULL;
}
static const u32 *picture(void) {
  u32 w = 0, h = 0;
  const u32 *p = display_picture(c, &w, &h);
  return p != NULL && w == 1920 && h == 1080 ? p : NULL;
}

// Pipe A's.
enum { CTL1 = 0x70180, STRIDE1 = 0x70188, POS1 = 0x7018c, SIZE1 = 0x70190, SURF1 = 0x7019c, OFFSET1 = 0x701a4, LIVE1 = 0x701ac, COLOR1 = 0x701cc };
enum { IMR = 0x44404, IIR = 0x44408, IER = 0x4440c };
/** A piece of the GGTT for pictures of ours, at video memory 64 MiB. */
enum { OURS = 0x10000000, OURS_AT = 64 << 20 };
static u8 *mine(u32 at) { return vram(c, OURS_AT + at, 1, "the test"); }

static void test_time(void) {
  const u32 first = r32(0x70040);
  const u64 began = now_ns(c);
  pass(200);
  const double hz = (double)(r32(0x70040) - first) * 1e9 / (double)(now_ns(c) - began);
  check(hz > 54 && hz < 66, "frames come at %.1f Hz", hz);
  u32 seen = 0, last = 0;
  for (int i = 0; i < 200; i++) {
    const u32 line = r32(0x70000);
    check(line < 1125, "it's at line %u of 1125", line);
    seen += line != last;
    last = line;
    usleep(50);
  }
  check(seen > 100, "its line changes %u times in 200 looks", seen);
  w32(IIR, ONES);
  check((r32(IIR) & 1) == 0, "a vblank can't be cleared");
  check(until(IIR, 1, 1, 40), "no vblank comes in 40 ms");
}

static void test_flip(void) {
  for (u32 i = 0; i < 0x4000; i++) ggtt_set(c, OURS / PAGE + i, (u64)(OURS_AT + i * PAGE) | 3);
  u32 *p = (u32 *)(void *)mine(0);
  for (u32 i = 0; i < 1920 * 1080; i++) p[i] = 0x123456 + i;
  w32(IMR, ~(1u << 3 | 1));
  w32(CTL1, 0x84000000);
  w32(IIR, ONES);
  // Not before it's armed.
  pass(20);
  check(r32(LIVE1) == 0xfc000000, "it flipped without PLANE_SURF being written");
  // Just after a vblank, so that the next is far.
  until(0x70000, ONES, 5, 40);
  w32(SURF1, OURS);
  check(r32(LIVE1) == 0xfc000000, "it doesn't wait for the vblank");
  check(until(LIVE1, ONES, OURS, 40), "it doesn't flip");
  check(r32(IIR) & 1 << 3, "a flip isn't told in IIR (%08x)", r32(IIR));
  const u32 *now = picture();
  check(now != NULL && (now[0] & 0xffffff) == 0x123456 && (now[1920 * 1080 - 1] & 0xffffff) == 0x123456 + 1920 * 1080 - 1, "the picture isn't what was flipped to");
  check(display_uses(c, OURS / PAGE + 2024) != NULL && display_uses(c, OURS / PAGE + 2025) == NULL && display_uses(c, 0xfc000) == NULL,
        "the display's pages aren't known");
  check(!said("WRONG"), "a right flip is called wrong");

  // Turned off, it has the address it was turned off with.
  w32(CTL1, 0x04000000);
  w32(SURF1, 0xfffff000);
  check(until(LIVE1, ONES, 0xfffff000, 40), "PLANE_SURFLIVE of a plane that's off is %08x", r32(LIVE1));
  w32(CTL1, 0x84000000);
  w32(SURF1, OURS);
  check(until(LIVE1, ONES, OURS, 40), "it isn't on again");
  said(NULL);
}

/** The pipe's flip queue, as Intel's driver for Windows has it: a picture at once, and one when it's due. */
static void test_queue(void) {
  enum { RING = 0x90008, FQ_CTRL = 0x5f078, LOWER = 0x5f120, UPPER = 0x5f124, HEAD = 0x5f128, TAIL = 0x5f12c, CLOCK = 0x5f134 };
  enum { ONE = OURS + 0x1000000, OTHER = OURS + 0x2000000 };
  const u32 before = r32(CLOCK);
  const u64 began = now_ns(c);
  pass(20);
  const double us = (double)(now_ns(c) - began) / 1000, counted = r32(CLOCK) - before;
  check(fabs(counted - us) < 1000, "the queue's clock counts %.0f in %.0f us", counted, us);

  w32(HEAD, 0);
  w32(TAIL, 0);
  w32(UPPER, 1105);
  w32(LOWER, 1u << 31 | 1090);
  w32(FQ_CTRL, 1u << 31);
  // (A little later than a frame's end, or it would be shown in time by accident.)
  const u32 due = r32(CLOCK) + 70000;
  const u64 at = now_ns(c) + 70 * MS;
  const u32 entries[2][5] = {{0, SURF1, ONE, SURF1, ONE}, {due, SURF1, OTHER, SURF1, OTHER}};
  for (u32 i = 0; i < 10; i++) w32(RING + i * 4, entries[i / 5][i % 5]);
  w32(TAIL, 2);
  check(until(LIVE1, ONES, ONE, 40), "a picture in the queue for at once isn't shown");
  check(r32(HEAD) == 1, "the queue's head is %u after one of two pictures", r32(HEAD));
  bool early = false;
  while (now_ns(c) < at) {
    if (r32(LIVE1) == OTHER || r32(HEAD) == 2) early |= now_ns(c) < at;
    card_turn(c);
    usleep(100);
  }
  check(!early, "a picture is taken from the queue before it's due");
  check(until(LIVE1, ONES, OTHER, 40), "a picture in the queue isn't shown when it's due");
  check(r32(HEAD) == 2, "the queue's head is %u after both pictures", r32(HEAD));
  w32(FQ_CTRL, 0);
  w32(SURF1, OURS);
  check(until(LIVE1, ONES, OURS, 40), "it doesn't flip without the queue any more");
  check(!said("WRONG"), "a right use of the flip queue is called wrong");
}

enum { TABLE = 48 << 20 };
/** Plane 1 as `width` by `height` of a format, and what's shown of it at x, y. */
static u32 shows(u32 ctl, u32 stride, u32 color, u32 x, u32 y) {
  w32(STRIDE1, stride);
  w32(COLOR1, color);
  w32(CTL1, 1u << 31 | ctl);
  // One in tiles has its pages by a table; each two are the other way round there.
  const bool tiled = (ctl >> 10 & 7) != 0;
  u64 *const table = (u64 *)(void *)mine(TABLE);
  for (u32 i = 0; tiled && i < 4096; i++) table[i] = (u64)(OURS_AT + (i ^ 1) * PAGE) | 3;
  w32(SURF1, tiled ? OURS + TABLE : OURS);
  pass(20);
  const u32 *p = picture();
  return p == NULL ? 0xdead0000 : p[y * 1920 + x] & 0xffffff;
}
static void test_formats(void) {
  memset(mine(0), 0, 32 << 20);
  u16 *half = (u16 *)(void *)mine(0);
  u32 *word = (u32 *)(void *)mine(0);
  half[7] = 0xf81f;
  u32 v = shows(28u << 23, 1920 * 2 / 64, 0x2000, 7, 0);
  check(v == 0xff00ff, "RGB565 is %06x", v);
  word[1920 + 3] = 0x3ff << 20 | 0x200 << 10 | 1 << 2;
  v = shows(4u << 23, 1920 * 4 / 64, 0x2000, 3, 1);
  check(v == 0xff8001, "XRGB2101010 is %06x", v);
  v = shows(4u << 23 | 1 << 20, 1920 * 4 / 64, 0x2000, 3, 1);
  check(v == 0x0180ff, "XBGR2101010 is %06x", v);
  // 1.0, 0.5 and 0.25, as halves of a float: R, G, B with the order turned round.
  const u16 f[4] = {0x3c00, 0x3800, 0x3400, 0x3c00};
  memcpy(mine(5 * 8), f, 8);
  v = shows(12u << 23 | 1 << 20, 1920 * 8 / 64, 0x2000, 5, 0);
  check(v == 0xff8040, "XBGR16161616F is %06x", v);
  // White, TV's range, in YUYV.
  memset(mine(0), 0x80, 1920 * 2);
  for (u32 i = 0; i < 1920; i++) mine(0)[i * 2] = 235;
  v = shows(0, 1920 * 2 / 64, 0x2000 | 2 << 17, 9, 0);
  check(v == 0xffffff, "YUYV's white is %06x", v);
  // Tile4: byte x, y of a tile as Mesa's picture of it has it: cell 13 (the second of the right half's second row) is at 832.
  memset(mine(0), 0, 32 << 20);
  // (The table's rows have 64 entries for 60 tiles.)
  const u32 stride = 1920 * 4 / 128, row = 64;
  word[((1 ^ 1) * 4096 + 13 * 64 + 2 * 16 + 4) / 4] = 0xabcdef;
  v = shows(8u << 23 | 5 << 10, stride, 0x2000, 32 + (64 + 16 + 4) / 4, 4 + 2);
  check(v == 0xabcdef, "Tile4 is %06x", v);
  word[(((row + 3) ^ 1) * 4096 + 63 * 64 + 3 * 16 + 12) / 4] = 0x13579b;
  v = shows(8u << 23 | 5 << 10, stride, 0x2000, 3 * 32 + 31, 32 + 31);
  check(v == 0x13579b, "Tile4's last pixel is %06x", v);
  check(!said("WRONG"), "a format is called wrong");

  // What's wrong with a table is said of the entry it is: in the list's first page and later ones, up to its last entry; not of what's past the width.
  u64 *const table = (u64 *)(void *)mine(TABLE);
  static const struct { u32 entry; u64 is; const char *told; } wrong[] = {
      {20 * 64 + 60, 0, NULL},
      {33 * 64 + 63, 0, NULL},
      {5, 0, "entry 5 of that (0000000000000000) isn't there"},
      {511 - 4, 0, "entry 507 of that (0000000000000000) isn't there"},
      {512, 0x4000001, "entry 512 of that (0000000004000001) is the machine's memory"},
      {33 * 64 + 59, 0xffffffffff003, "entry 2171 of that (000ffffffffff003) is past video memory's end"},
  };
  for (u32 i = 0; i < sizeof wrong / sizeof *wrong; i++) {
    const u64 was = table[wrong[i].entry];
    table[wrong[i].entry] = wrong[i].is;
    w32(SURF1, OURS + TABLE);
    pass(20);
    check(said(wrong[i].told != NULL ? wrong[i].told : "WRONG") == (wrong[i].told != NULL), "a table whose entry %u is %llx %s", wrong[i].entry,
          (unsigned long long)wrong[i].is, wrong[i].told != NULL ? "isn't told" : "is called wrong, though that's past the picture's width");
    table[wrong[i].entry] = was;
  }
  // A page of the list that the GGTT doesn't have is a page of entries that aren't there.
  const u32 page = (OURS + TABLE) / PAGE + 2;
  const u64 was = ggtt_peek(c, page);
  ggtt_set(c, page, 0);
  w32(SURF1, OURS + TABLE);
  pass(20);
  check(said("entry 1024 of that (0000000000000000) isn't there"), "a table without its third page isn't told");
  ggtt_set(c, page, was);
  w32(SURF1, OURS + TABLE);
  pass(20);
  check(!said("WRONG"), "a table that's right again is called wrong");
}

static void test_scaler(void) {
  enum { PS_WIN_POS = 0x68170, PS_WIN_SZ = 0x68174, PS_CTRL = 0x68180 };
  // Upside down, and mirrored with it: the first pixel is the last.
  u32 *word = (u32 *)(void *)mine(0);
  memset(word, 0, 1920 * 1080 * 4);
  word[0] = 0x112233;
  const u32 v = shows(8u << 23 | 2, 1920 * 4 / 64, 0x2000, 1919, 1079);
  check(v == 0x112233, "turned by 180 degrees, the last pixel is %06x", v);
  // A quarter of a picture, for all of the screen, by the pipe's first scaler.
  for (u32 y = 0; y < 540; y++) for (u32 x = 0; x < 960; x++) word[y * 1920 + x] = y << 12 | x;
  w32(SIZE1, 539u << 16 | 959);
  w32(PS_CTRL, 1u << 31 | 1 << 25);
  w32(PS_WIN_POS, 0);
  w32(PS_WIN_SZ, 1920u << 16 | 1080);
  shows(8u << 23, 1920 * 4 / 64, 0x2000, 0, 0);
  const u32 *p = picture();
  bool ok = p != NULL;
  for (u32 y = 40; ok && y < 1080; y += 97) for (u32 x = 40; x < 1920; x += 101) {
    const u32 got = p[y * 1920 + x] & 0xffffff, gx = got & 0xfff, gy = got >> 12;
    if (gx + 2 < x / 2 || gx > x / 2 + 2 || gy + 2 < y / 2 || gy > y / 2 + 2) {
      check(false, "scaled to twice its size, %u, %u is %u, %u of the picture", x, y, gx, gy);
      ok = false;
      break;
    }
  }
  check(p != NULL, "with a scaler there's no picture: %s", display_status(c));
  w32(PS_CTRL, 0);
  w32(PS_WIN_SZ, 0);
  w32(SIZE1, 1079u << 16 | 1919);
  memset(word, 0, 1920 * 1080 * 4);
  shows(8u << 23, 1920 * 4 / 64, 0x2000, 0, 0);
  check(!said("WRONG"), "a right scaler is called wrong");
}

static void test_pointer(void) {
  shows(8u << 23, 1920 * 4 / 64, 0x2000, 0, 0);
  u32 *image = (u32 *)(void *)mine(48 << 20);
  for (u32 i = 0; i < 64 * 64; i++) image[i] = 0x80400000;
  // The plane gives some of its blocks, and both change at the same vblank.
  w32(0x7027c, 0x02000000);
  w32(SURF1, OURS);
  w32(0x7017c, 0x02a90201);
  w32(0x70140, 0x8003c02e);
  w32(0x70080, 0x27);
  w32(0x70088, 100 << 16 | 0x8000 | 10);
  w32(0x70084, OURS + (48 << 20));
  pass(20);
  const u32 *p = picture();
  check(p != NULL && (p[100 * 1920] & 0xffffff) == 0x400000 && (p[100 * 1920 + 53] & 0xffffff) == 0x400000 && (p[100 * 1920 + 54] & 0xffffff) == 0,
        "a pointer half off the left edge isn't right");
  check(!said("WRONG"), "a right pointer is called wrong");
  // What's written after CURBASE takes it back.
  w32(0x70084, OURS + (48 << 20));
  w32(0x70088, 200 << 16 | 200);
  pass(20);
  p = picture();
  check(p != NULL && (p[100 * 1920] & 0xffffff) == 0x400000, "CURPOS alone moves it");
  w32(0x70080, 0);
  w32(0x70084, 0);
  pass(20);
}

static void test_colors(void) {
  for (u32 i = 0; i < 1920; i++) ((u32 *)(void *)mine(0))[i] = 0x204080;
  for (u32 i = 0; i < 256; i++) w32(0x4a000 + i * 4, (255 - i) * 0x010101);
  w32(0x4a480, 1 << 30);
  u32 v = shows(8u << 23, 1920 * 4 / 64, 0x2000, 1, 0);
  check(v == 0xdfbf7f, "a table of 256 that inverts gives %06x", v);
  // 1024 entries through one register, and red from blue by the matrix.
  w32(0x4a400, 1 << 15);
  for (u32 i = 0; i < 1024; i++) w32(0x4a404, i << 20 | i << 10 | i);
  w32(0x4a480, 1 << 30 | 1);
  static const u32 matrix[6] = {0, 0x7800u << 16, 0x7800, 0, 0x7800u << 16, 0};
  // (1.0 is a half with twice its weight: 7 and 256 of 512.)
  for (u32 i = 0; i < 6; i++) w32(0x49010 + i * 4, matrix[i]);
  w32(0x49028, 1u << 31);
  v = shows(8u << 23, 1920 * 4 / 64, 0x2000, 1, 0);
  check(v == 0x804020, "a matrix that has blue as red, green as it is and red as blue gives %06x", v);
  w32(0x49028, 0);
  w32(0x4a480, 0);
}

/** The monitor's EDID, by GMBUS. */
static bool read_edid(u8 e[256]) {
  bool ok = true;
  for (u32 b = 0; b < 2 && ok; b++) {
    w32(0xc5100, 11);
    // Index and wait; 128 bytes; from 50, reading.
    w32(0xc5104, 1 << 30 | 3 << 25 | 128 << 16 | b * 128 << 8 | 0xa1);
    for (u32 i = 0; i < 128 && ok; i += 4) {
      ok = until(0xc5108, 1 << 11, 1 << 11, 50);
      const u32 v = ok ? r32(0xc510c) : 0;
      memcpy(e + b * 128 + i, &v, 4);
    }
    until(0xc5108, 1 << 14, 1 << 14, 50);
    w32(0xc5104, 1 << 30 | 4 << 25);
    until(0xc5108, 1 << 9, 0, 50);
    w32(0xc5100, 0);
  }
  return ok;
}
static void test_ddc(void) {
  u8 e[256];
  check(read_edid(e), "GMBUS gives no EDID");
  for (u32 b = 0; b < 2; b++) {
    u8 sum = 0;
    for (u32 i = 0; i < 128; i++) sum = (u8)(sum + e[b * 128 + i]);
    check(sum == 0, "block %u of the EDID doesn't add up", b);
  }
  check(e[0] == 0 && e[1] == 255 && e[54] == (14850 & 255), "the EDID makes no sense");
  // Nobody's on TC1.
  w32(0xc5100, 9);
  w32(0xc5104, 1 << 30 | 1 << 25 | 4 << 16 | 0xa1);
  check(until(0xc5108, 1 << 10, 1 << 10, 10), "somebody answers on a port without a monitor");
  w32(0xc5104, 1u << 31);
  w32(0xc5104, 0);
  w32(0xc5100, 0);
  check(!said("WRONG"), "a right transfer is called wrong");
}

/** The same by hand: SCL and SDA of TC3's, each let go or pulled down. */
enum { WIRES = 0xc5010 + 11 * 4 };
static void wires(int clock, int data) { w32(WIRES, 1 | (clock ? 0 : 2 | 4) | 0x100 | (data ? 0 : 0x200 | 0x400)); }
static bool put_byte(u8 v) {
  for (int i = 7; i >= 0; i--) wires(0, v >> i & 1), wires(1, v >> i & 1), wires(0, v >> i & 1);
  wires(0, 1), wires(1, 1);
  const bool ok = !(r32(WIRES) >> 12 & 1);
  wires(0, 1);
  return ok;
}
static u8 get_byte(bool more) {
  u8 v = 0;
  for (int i = 0; i < 8; i++) wires(0, 1), wires(1, 1), v = (u8)(v << 1 | (r32(WIRES) >> 12 & 1)), wires(0, 1);
  wires(0, !more), wires(1, !more), wires(0, !more), wires(0, 1);
  return v;
}
static void test_by_hand(void) {
  wires(1, 1), wires(1, 0), wires(0, 0);
  check(put_byte(0xa0) && put_byte(0x08), "by hand nobody answers");
  wires(0, 1), wires(1, 1), wires(1, 0), wires(0, 0);
  check(put_byte(0xa1), "by hand nobody lets itself be read");
  const u8 a = get_byte(true), b = get_byte(false);
  check(a == 0x45 && b == 0xb5, "by hand the maker is %02x %02x", a, b);
  wires(0, 0), wires(1, 0), wires(1, 1);
}

/** Something passes before each access now and then, as with a guest that hasn't its turn. */
static u64 pause_at_most;
static u32 pauses_in_1000, chance = 1;
static void maybe_wait(void) {
  chance ^= chance << 13, chance ^= chance >> 17, chance ^= chance << 5;
  if (chance % 1000 < pauses_in_1000) {
    const u64 end = now_ns(c) + (chance >> 10) % pause_at_most;
    while (now_ns(c) < end) {}
  }
  card_turn(c);
}
static u32 r32_late(u32 at) { return maybe_wait(), r32(at); }
static void w32_late(u32 at, u32 v) { maybe_wait(), w32(at, v); }
/** A message to TC3's PHY as Linux and TypeScriptOS send it (__intel_cx0_read_once, __intel_cx0_write_once): its answer, or -1. */
static int phy(u32 kind, u32 at, u32 v) {
  enum { M2P = 0x16f640, P2M = 0x16f648, TRIES = 100000 };
  int left = TRIES;
  while (r32_late(M2P) >> 31 && --left > 0) {}
  w32_late(P2M, r32_late(P2M) | 1u << 31 | 1 << 15);
  w32_late(M2P, 1u << 31 | kind << 27 | v << 16 | at);
  u32 answer = 0;
  if (kind == 1) while (r32_late(M2P) >> 31 && --left > 0) {}
  else while (!((answer = r32_late(P2M)) >> 31) && --left > 0) {}
  if (left <= 0 || answer >> 15 & 1 || (kind > 1 && FIELD(answer, 30, 27) != (kind == 3 ? 4u : 5u))) return -1;
  w32_late(P2M, r32_late(P2M) | 1u << 31 | 1 << 15);
  w32_late(M2P, 1 << 15);
  while (r32_late(M2P) >> 15 & 1 && --left > 0) {}
  w32_late(P2M, r32_late(P2M) | 1u << 31 | 1 << 15);
  return FIELD(answer, 23, 16);
}
/** The PLL's words, read as a driver does at its start: the same, however long it takes between two accesses. */
static void test_phy_late(void) {
  static const u16 mpllb[11] = {0x409a, 0x7d20, 0xca06, 0xbe40, 0, 0, 0x2200, 1, 0x5800, 0, 1};
  static const struct {
    u64 most;
    u32 in_1000, rounds;
  } how[] = {{1, 0, 20}, {2 * US, 500, 20}, {20 * US, 300, 10}, {300 * US, 30, 5}, {3 * MS, 5, 5}};
  for (u32 k = 0; k < COUNT(how); k++) {
    pause_at_most = how[k].most;
    pauses_in_1000 = how[k].in_1000;
    for (u32 n = 0; n < how[k].rounds; n++) {
      check(phy(3, 0xd00, 0) == 1, "the PHY's context isn't B, with pauses of %u us", (u32)(how[k].most / US));
      for (u32 i = 0; i < 11; i++) {
        const u32 at = 0xccb6 - i;
        phy(1, 0xc07, at >> 8);
        phy(2, 0xc06, at & 255);
        const int high = phy(3, 0xc09, 0), low = phy(3, 0xc08, 0);
        check(high >= 0 && low >= 0 && (high << 8 | low) == mpllb[i], "word %u of the PLL is %x %x, with pauses of %u us", i, high, low, (u32)(how[k].most / US));
      }
    }
  }
  check(!said("WRONG"), "a driver that's slow is called wrong");
}

static void test_dsb(void) {
  // Flips plane 1 back to the firmware's picture, at a vblank, and tells it.
  static const u32 list[] = {
      0, 5u << 24,                                          // (somewhere in lines 0 to 0: at the frame's second line)
      1920 * 4 / 64, 1u << 24 | 15 << 20 | STRIDE1,         // a register
      0x84000000, 1u << 24 | 15 << 20 | CTL1,
      2, 9u << 24 | 0x4a000, 0x112233, 0x445566,            // two words to one
      0xaa, 1u << 24 | 1 << 20 | 0x4a004,                   // the lowest byte of one
      0xfc000000, 1u << 24 | 15 << 20 | SURF1,
      1, 4u << 24,                                          // a vblank
      0, 7u << 24,                                          // tell it
      0, 0,
  };
  memset(mine(56 << 20), 0, 128);
  memcpy(mine(56 << 20), list, sizeof list);
  w32(IMR, ~(1u << 13));
  w32(IIR, ONES);
  w32(0x70b28, 1 << 16 | 1);
  w32(0x70b08, 1u << 31);
  w32(0x70b00, OURS + (56 << 20));
  w32(0x70b04, OURS + (56 << 20) + 128);
  check(r32(0x70b08) & 1, "a list that waits isn't busy");
  check(until(IIR, 1 << 13, 1 << 13, 60), "DSB doesn't tell that it's done");
  check(until(0x70b08, 1, 0, 5), "DSB stays busy");
  check(r32(LIVE1) == 0xfc000000, "DSB's flip isn't there");
  check(r32(0x4a000) == 0x445566 && r32(0x4a004) == 0xfefeaa, "DSB's words are %x and %x", r32(0x4a000), r32(0x4a004));
  w32(0x70b28, 0x1f);
  check(!said("WRONG"), "a right list is called wrong");
}

/** Time this thread computed, which other programs don't add to. */
static u64 worked(void) {
  struct timespec t;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
  return (u64)t.tv_sec * 1000000000 + (u64)t.tv_nsec;
}
/** Lists that somebody made to keep the card busy: its one thread has others to serve. */
static void test_long_lists(void) {
  // One page, all over the GGTT from 0x40000000 on, 256 MiB: writes of 65535 words each to one register.
  u32 *page = (u32 *)(void *)mine(60 << 20);
  for (u32 i = 0; i < PAGE / 4; i += 2) page[i] = 0xffff, page[i + 1] = 9u << 24 | 0x4a404;
  for (u32 i = 0; i < 0x10000; i++) ggtt_set(c, 0x40000000 / PAGE + i, (u64)(OURS_AT + (60 << 20)) | 3);
  w32(0x70b08, 1u << 31);
  w32(0x70b00, 0x40000000);
  w32(0x70b04, 0x50000000);
  u64 most = 0;
  for (int i = 0; i < 50; i++) {
    usleep(10);
    const u64 began = worked();
    card_turn(c);
    const u64 took = worked() - began;
    if (took > most) most = took;
  }
  check(r32(0x70b08) & 1, "a list of 256 MiB is over at once");
  check(most < 50 * MS, "a long list keeps the card for %u ms", (u32)(most / MS));
  w32(0x70b08, 0);
  check(!(r32(0x70b08) & 1), "a list can't be stopped");
  w32(0x70b28, 0x1f);
  // One that ends where addresses do isn't begun again from 0.
  for (u32 i = 0; i < 2; i++) ggtt_set(c, 0xffffe000 / PAGE + i, (u64)(OURS_AT + (61 << 20)) | 3);
  memset(mine(61 << 20), 0, PAGE);
  w32(0x70b08, 1u << 31);
  w32(0x70b00, 0xffffffc0);
  w32(0x70b04, 0xffffffff);
  pass(5);
  check(!(r32(0x70b08) & 1) && !(r32(0x70b28) & 8), "a list goes on from the GGTT's end at its beginning (%08x)", r32(0x70b28));
  w32(0x70b08, 0);
  w32(0x70b28, 0x1f);
  said(NULL);
}

static void test_mistakes(void) {
  // A pipe without power.
  check(r32(0x73008) == 0 && said("pipe D's"), "pipe D without its well isn't told");
  w32(0x45404, r32(0x45404) | 1 << 17);
  check(until(0x45404, 1 << 16, 1 << 16, 5) && (r32(0x42000) >> 18 & 1), "pipe D's well doesn't come");
  w32(0x73030, 0x55);
  check(r32(0x73030) == 0x55, "a register in it isn't kept");
  w32(0x45404, r32(0x45404) & ~(1u << 17));
  pass(2);
  w32(0x45404, r32(0x45404) | 1 << 17);
  until(0x45404, 1 << 16, 1 << 16, 5);
  check(r32(0x73030) == 0, "a register outlives its power");
  said(NULL);

  // A picture that isn't there.
  w32(SURF1, 0x30000000);
  pass(40);
  check(said("nothing's there"), "a picture without memory isn't told");
  check(picture() != NULL && picture()[0] == 0, "it's not black");
  w32(SURF1, 0xfc000000);
  // No part of the buffer.
  w32(0x7027c, 0);
  w32(SURF1, 0xfc000000);
  w32(IMR, 0x7fffffff);
  pass(40);
  check(said("no part of the display's buffer") && r32(IIR) >> 31, "a plane without blocks isn't told");
  w32(0x7027c, 0x02a90000);
  w32(SURF1, 0xfc000000);
  pass(20);
  // The transcoder off under a plane; its PLL off under it.
  said(NULL);
  w32(0x70008, 0);
  check(said("planes go first"), "a transcoder that goes off under a plane isn't told");
  check(until(0x70008, 1 << 30, 0, 40), "a transcoder doesn't stop");
  // But one whose plane goes with that frame is as it should be.
  const u32 plane = r32(CTL1);
  w32(0x70008, 1u << 31);
  pass(40);
  said(NULL);
  w32(CTL1, 0);
  w32(SURF1, 0);
  w32(0x70008, 0);
  check(!said("planes go first"), "a plane that goes off with the transcoder's last frame is told");
  check(until(0x70008, 1 << 30, 0, 40), "a transcoder doesn't stop after its plane");
  w32(CTL1, plane);
  w32(SURF1, 0xfc000000);
  check(picture() == NULL && strncmp(display_status(c), "dark: ", 6) == 0, "without a transcoder it's not dark: %s", display_status(c));
  w32(0x16f660, 0);
  check(said("buffer drives the cable"), "a PLL that goes off under its buffer isn't told");
  pass(1);
  w32(0x70008, 1u << 31);
  pass(5);
  check(said("PLL isn't locked") && !(r32(0x70008) >> 30 & 1), "a transcoder starts without a clock");
  display_reset(c);
  check(strcmp(display_status(c), "1920x1080 at 60 Hz on TC3") == 0, "after a reset it's %s", display_status(c));
}

static void test_plug(void) {
  // TC3's detector is on, and its interrupt let through.
  enum { SDE_ISR = 0xc4000, SDE_IMR = 0xc4004, SDE_IIR = 0xc4008, DETECTOR = 0xc4034, TC3_BIT = 1 << 26 };
  check(r32(SDE_ISR) & TC3_BIT, "the monitor on TC3 isn't seen (SDEISR %08x)", r32(SDE_ISR));
  w32(DETECTOR, 0x800);
  w32(SDE_IMR, ~(u32)TC3_BIT);
  w32(SDE_IIR, ONES);
  w32(SDE_IIR, ONES);
  display_plug(c, false);
  check(r32(SDE_IIR) & TC3_BIT, "a pulled cable isn't told (SDEIIR %08x)", r32(SDE_IIR));
  check((r32(DETECTOR) & 0xf00) == 0xa00, "a pulled cable is no long pulse (%08x)", r32(DETECTOR));
  check(!(r32(SDE_ISR) & TC3_BIT) && picture() == NULL, "the monitor's still there: %s", display_status(c));
  w32(DETECTOR, 0xa00);
  check((r32(DETECTOR) & 0xf00) == 0x800, "what was detected doesn't go (%08x)", r32(DETECTOR));
  w32(SDE_IIR, ONES);
  check(!(r32(SDE_IIR) & TC3_BIT), "its interrupt doesn't go");
  display_plug(c, true);
  check(r32(SDE_IIR) & TC3_BIT && r32(SDE_ISR) & TC3_BIT && picture() != NULL, "a cable that's put in again: %s", display_status(c));
  display_reset(c);
}

/** A request on TC1's AUX channel, and its answer's length; -1: it timed out. */
static int aux(const u8 *ask, u32 n, u8 *answer) {
  enum { AUX = 0x16f210 };
  for (u32 i = 0; i < n; i += 4) {
    u32 v = 0;
    for (u32 k = 0; k < 4; k++) v = v << 8 | (i + k < n ? ask[i + k] : 0);
    w32(AUX + 4 + i, v);
  }
  w32(AUX, 0xd2000000 | 3 << 26 | 1 << 19 | n << 20);
  if (!until(AUX, 1u << 31, 0, 50)) return -2;
  const u32 v = r32(AUX), got = v >> 20 & 31;
  w32(AUX, 0x52000000 | 1 << 19);
  if (v >> 28 & 1) return -1;
  for (u32 i = 0; i < got && i < 20; i++) answer[i] = (u8)(r32(AUX + 4 + i / 4 * 4) >> (24 - i % 4 * 8));
  return (int)got;
}
static void aux_edid(u8 from, u8 *to, u32 size) {
  u8 a[20];
  int n = aux((u8[]){0x40, 0, 0x50}, 3, a);
  check(n == 1 && a[0] == 0, "nobody's at 50 over AUX (%d, %02x)", n, a[0]);
  n = aux((u8[]){0x40, 0, 0x50, 0, from}, 5, a);
  check(n == 1 && a[0] == 0, "an offset isn't taken over AUX (%d, %02x)", n, a[0]);
  aux((u8[]){0x50, 0, 0x50}, 3, a);
  for (u32 i = 0; i < size; i += 16) {
    const u32 part = size - i < 16 ? size - i : 16;
    n = aux((u8[]){0x50, 0, 0x50, (u8)(part - 1)}, 4, a);
    check(n == (int)part + 1 && a[0] == 0, "the EDID's bytes from %u don't come (%d, %02x)", from + i, n, a[0]);
    memcpy(to + i, a + 1, part);
  }
  aux((u8[]){0x10, 0, 0x50}, 3, a);
}
static void dpcd_put(u32 at, u8 v) {
  u8 a[20];
  const int n = aux((u8[]){(u8)(0x80 | at >> 16), (u8)(at >> 8), (u8)at, 0, v}, 5, a);
  check(n == 1 && a[0] == 0, "DPCD %x can't be written (%d)", at, n);
}
static u32 dpcd_status(void) {
  u8 a[20] = {0};
  const int n = aux((u8[]){0x90, 2, 2, 2}, 4, a);
  check(n == 4 && a[0] == 0, "the link's status can't be read (%d)", n);
  return (u32)a[1] | (u32)a[2] << 8 | (u32)a[3] << 16;
}
static void test_displayport(void) {
  check(strncmp(display_status(c), "dark: ", 6) == 0, "a DisplayPort monitor is lit by the firmware: %s", display_status(c));
  check(r32(0xc4000) & 1 << 24 && !(r32(0xc4000) & 1 << 26), "it isn't on TC1 (SDEISR %08x)", r32(0xc4000));
  u8 a[20] = {0};
  // Not without the channel's power; and that's told.
  w32(0x16f210, 0xd2000000 | 4 << 20);
  check(r32(0x16f210) >> 28 & 1 && said("without power"), "AUX goes without power");
  w32(0x16f210, 0x52000000 | 1 << 19);
  check(r32(0x16f210) >> 18 & 1, "AUX's power doesn't come");
  int n = aux((u8[]){0x90, 0, 0, 15}, 4, a);
  check(n == 17 && a[0] == 0 && a[1] == 0x12 && a[2] == 0x14 && (a[3] & 31) == 4, "what it can is %d: %02x %02x %02x %02x", n, a[0], a[1], a[2], a[3]);
  // Its EDID as Linux asks for it (drm_dp_i2c_xfer): a byte first, to see whether it's there; then each block, from an offset of its own.
  u8 e[256] = {0};
  aux_edid(0, e, 1);
  aux_edid(0, e, 128);
  aux_edid(128, e + 128, 128);
  for (u32 b = 0; b < 2; b++) {
    u8 sum = 0;
    for (u32 i = 0; i < 128; i++) sum = (u8)(sum + e[b * 128 + i]);
    check(sum == 0, "block %u of the EDID over AUX doesn't add up", b);
  }
  check(e[0] == 0 && e[1] == 255 && e[19] == 4 && e[20] >> 7 && e[126] == 1 && e[128] == 2, "the EDID over AUX isn't one");
  // Without a new address, it goes on where it was.
  aux((u8[]){0x40, 0, 0x50}, 3, a), aux((u8[]){0x40, 0, 0x50, 0, 18}, 5, a);
  n = aux((u8[]){0x50, 0, 0x50, 0}, 4, a);
  check(n == 2 && a[1] == e[18], "byte 18 is %02x", a[1]);
  n = aux((u8[]){0x10, 0, 0x50, 0}, 4, a);
  check(n == 2 && a[1] == e[19], "byte 19 is %02x", a[1]);
  n = aux((u8[]){0x10, 0, 0x33, 0}, 4, a);
  check(n == 1 && a[0] >> 4 == 4, "somebody answers at 33 (%d, %02x)", n, a[0]);
  // HDMI's wires aren't there: nobody answers on them.
  w32(0xc5100, 9);
  w32(0xc5104, 1 << 30 | 1 << 25 | 4 << 16 | 0xa1);
  check(until(0xc5108, 1 << 10, 1 << 10, 10), "a DisplayPort monitor answers on HDMI's wires");
  w32(0xc5104, 1u << 31);
  w32(0xc5104, 0);
  w32(0xc5100, 0);
  check(!said("WRONG"), "a right request is called wrong");

  // A link: nothing's recovered without a signal, nor at another rate; then the clock, then all.
  struct port *q = &c->display->port[TC1];
  dpcd_put(0x100, 10), dpcd_put(0x101, 0x84), dpcd_put(0x102, 0x21);
  check(dpcd_status() == 0, "a link is trained without a signal");
  poke(c, 0x60400, 1u << 31 | q->select << 27 | 2 << 24);
  poke(c, q->ddi, 1u << 31 | 3 << 1);
  poke(c, 0x60540, 1u << 31);
  q->on = true;
  q->clock = 540000;
  check(dpcd_status() == 0 && said("can't be trained"), "a link at twice its rate is trained");
  q->clock = 270000;
  check(dpcd_status() == 0x1111, "pattern 1 gives %06x", dpcd_status());
  dpcd_put(0x102, 0x22);
  check(dpcd_status() == 0, "pattern 2 is found in pattern 1");
  poke(c, 0x60540, 1u << 31);
  dpcd_put(0x102, 0x21);
  poke(c, 0x60540, 1u << 31 | 1 << 8);
  dpcd_put(0x102, 0x22);
  check(dpcd_status() == 0x017777, "pattern 2 gives %06x", dpcd_status());
  dpcd_put(0x100, 20);
  check(dpcd_status() == 0, "it stays trained at another rate");
  display_reset(c);
}

/** A monitor of 1920x1080: nothing larger is in its EDID, nor shown, and 100 Hz are there. */
static void test_small(void) {
  u8 e[256];
  check(read_edid(e), "GMBUS gives no EDID");
  FILE *f = fopen("tmp/display-1080.edid", "wb");
  if (f != NULL) fwrite(e, 1, sizeof e, f), fclose(f);
  u32 most = 0, modes = 0;
  double fastest = 0;
  // Detailed ones: 54 and 72 in the first block, and in the second from where it says to where there's none.
  for (u32 at = 54; at + 18 < 256; at = at == 72 ? 128u + e[130] : at + 18) {
    const u8 *d = e + at;
    const u32 clock = d[0] | (u32)d[1] << 8, width = d[2] | (u32)(d[4] >> 4) << 8, height = d[5] | (u32)(d[7] >> 4) << 8;
    if (clock == 0) break;
    const u32 across = width + (d[3] | (d[4] & 15u) << 8), down = height + (d[6] | (d[7] & 15u) << 8);
    const double hz = clock * 1e4 / across / down;
    modes++;
    if (width > most) most = width;
    if (width == 1920 && height == 1080 && hz > fastest) fastest = hz;
  }
  check(modes == 4 && most == 1920, "it has %u modes, up to %u wide", modes, most);
  check(fastest > 99.5 && fastest < 100.5, "1920x1080 goes up to %.2f Hz", fastest);
  const struct timing ours = {.width = 1920, .height = 1080, .clock = 235500, .htotal = 2080, .vtotal = 1133};
  const struct timing large = {.width = 2560, .height = 1440, .clock = 241500, .htotal = 2720, .vtotal = 1481};
  check(monitor_refuses(c, &ours) == NULL, "1920x1080 at 100 Hz is dark: %s", monitor_refuses(c, &ours));
  check(monitor_refuses(c, &large) != NULL, "2560x1440 is shown on a monitor of 1920x1080");
}

static int finish(void) {
  if (checks_failed == 0) return 0;
  fflush(stderr);
  rewind(said_to);
  for (char line[1000]; fgets(line, sizeof line, said_to) != NULL;)
    if (strncmp(line, "tests/", 6) == 0) fputs(line, stdout);
  printf("%d of the display's checks failed (tmp/display-said.txt has what the card said)\n", checks_failed);
  return 1;
}

int main(int n, char **args) {
  const bool dp = n > 1 && strcmp(args[1], "dp") == 0;
  const bool small = n > 1 && strcmp(args[1], "1080") == 0;
  card.o.monitor = dp ? MONITOR_DP : MONITOR_HDMI;
  card.o.monitor_1080 = small;
  said_to = freopen("tmp/display-said.txt", "w+", stderr);
  card_new(c);
  config_write(c, 4, &(u16){6}, 2);
  if (dp) {
    test_displayport();
    return finish();
  }
  if (small) {
    test_small();
    return finish();
  }
  check(strcmp(display_status(c), "1920x1080 at 60 Hz on TC3") == 0, "it begins with %s", display_status(c));
  check(!said("WRONG"), "the firmware's own state is called wrong");
  test_time();
  test_flip();
  test_queue();
  test_formats();
  test_scaler();
  test_pointer();
  test_colors();
  test_ddc();
  test_by_hand();
  test_phy_late();
  test_dsb();
  test_long_lists();
  test_mistakes();
  test_plug();
  return finish();
}

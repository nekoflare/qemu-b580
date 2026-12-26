// The GGTT and address spaces, with drivers' mistakes: entries nobody made
// sure of, TLBs nobody told, and what the display doesn't see. (The card is
// in this process.)
#include "../src/gt.h"
#include "client.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static struct card *c;
static u64 heard;
/** Whether something with these words was said since the last time. */
static bool said(const char *words) {
  static char all[1 << 16];
  fflush(stderr);
  FILE *f = fopen("tmp/tables-card.txt", "r");
  if (f == NULL) return false;
  fseek(f, (long)heard, SEEK_SET);
  const size_t n = fread(all, 1, sizeof all - 1, f);
  all[n] = 0;
  heard += n;
  fclose(f);
  return words == NULL ? n != 0 : strstr(all, words) != NULL;
}
static u32 word(u64 at) {
  u32 v;
  memcpy(&v, vram(c, at, 4, "the test"), 4);
  return v;
}
static void put(u64 at, u64 v) { memcpy(vram(c, at, 8, "the test"), &v, 8); }

enum { ROOT = 0x100000, L3 = 0x101000, L2 = 0x102000, L1 = 0x103000, L0 = 0x104000 };

static void ggtt(void) {
  put(0x200000, 0x11);
  put(0x201000, 0x22);
  u32 v = 0;
  ggtt_entry_write(c, 0x1000, 0x200000 | 3);
  check(!ggtt_read(c, 0x1000000, &v, 4, "GuC") && said("makes sure it's there"), "an entry is used before it's there");
  mmio_read(c, 0x1901f8);
  check(ggtt_read(c, 0x1000000, &v, 4, "GuC") && v == 0x11, "it's %x", v);
  check(!said(NULL), "something's said of what's right");

  // Changed, and the TLB not told: the old page. Then told.
  ggtt_entry_write(c, 0x1000, 0x201000 | 3);
  mmio_write(c, 0x1901f8, 0);
  check(ggtt_read(c, 0x1000000, &v, 4, "GuC") && v == 0x11 && said("the TLB still has"), "a new entry is used at once: %x", v);
  mmio_write(c, 0xa188, 0x10001);
  while (mmio_read(c, 0xdfc) != 1) timers_run(c);
  mmio_write(c, 0xcf80, 0x40);
  mmio_write(c, 0xcf7c, 1);
  check(ggtt_read(c, 0x1000000, &v, 4, "GuC") && v == 0x22 && !said(NULL), "the TLB still has it: %x", v);

  // More entries than it can take in one go.
  mmio_write(c, 0xd8c, 0);
  for (u32 i = 0; i < 1100; i++) ggtt_entry_write(c, 0x2000 + i, 0x200000 | 3);
  mmio_write(c, 0xd8c, 0);
  check(!said("1100"), "1100 are too many");
  for (u32 i = 0; i < 1101; i++) ggtt_entry_write(c, 0x2000 + i, 0x201000 | 3);
  check(said("Wa_22019338487"), "1101 aren't too many");
  mmio_write(c, 0xd8c, 0);

  // The display doesn't look into the L2.
  mmio_read(c, 0x1901f8);
  v = 0x33;
  check(ggtt_write(c, 0x1000000, &v, 4, "bcs0"), "bcs0 can't write");
  check(ggtt_shown(c, 0x1000000, "a plane") != NULL && said("still in the L2"), "nothing's said of what's in the L2");
  mmio_write(c, 0xb404, 1);
  while (peek(c, 0xb404) != 0) timers_run(c);
  check(ggtt_shown(c, 0x1000000, "a plane") != NULL && !said("L2"), "it's flushed, and still in the L2");
}

static void spaces(void) {
  const struct space s = {ROOT, 7}, other = {ROOT, 8};
  put(ROOT, L3 | 3);
  put(L3, L2 | 3);
  put(L2 + 8, L1 | 3);
  put(L1 + 16, L0 | 3);
  const u64 va = 1ull << 30 | 2ull << 21;
  put(L0, 0x200000 | 0x803);
  put(L0 + 8, 0x201000 | 0x801);
  put(L0 + 16, 0x203);
  // 2 MiB at once.
  put(L1 + 24, 0x400000 | 0x883);
  put(0x400000 + 0x123458, 0x5555);
  u64 fault = 0;
  u32 v = 0;
  check(space_read(c, &s, va, &v, 4, "rcs0", &fault) && v == 0x11, "4 KiB: %x", v);
  check(space_read(c, &s, va + 0x123458, &v, 4, "rcs0", &fault) == false, "there's something where nothing is");
  check(fault == va + 0x123458, "the fault is at %llx", (unsigned long long)fault);
  check(space_read(c, &s, va + (1 << 21) + 0x123458, &v, 4, "rcs0", &fault) && v == 0x5555, "2 MiB: %x", v);
  check(space_read(c, &s, va + 0x2000, &v, 4, "rcs0", &fault) && v == 0, "a null page has %x", v);
  u64 left;
  check(((uintptr_t)space_at(c, &s, va + 0x2000, &left, NULL, true, "rcs0") & 63) == 0, "what a null page has isn't aligned as a page");
  check(!space_write(c, &s, va + 0x1000, &v, 4, "rcs0", &fault) && fault == va + 0x1000, "a page that's only read is written");
  check(!said("TLB"), "a TLB is wrong");

  // The same address as a CPU has it, with bit 47 repeated.
  const u64 high = 0x800000000000ull | va;
  put(ROOT, L3 | 3);
  put(L3 + 256 * 8, L2 | 3);
  check(space_read(c, &s, 0xffff800000000000ull | va, &v, 4, "rcs0", NULL) && v == 0x11, "a canonical address isn't there");
  check(space_read(c, &s, high, &v, 4, "rcs0", NULL) && v == 0x11, "nor a plain one");

  // Bound otherwise.
  put(L0, 0x201000 | 0x803);
  check(space_read(c, &other, va, &v, 4, "rcs0", NULL) && v == 0x33, "another space's: %x", v);
  check(space_read(c, &s, va, &v, 4, "rcs0", NULL) && v == 0x11 && said("the TLB wasn't told"), "the TLB forgot by itself: %x", v);
  tlb_forget(c, 7, va + 0x1000, 0x1000);
  check(space_read(c, &s, va, &v, 4, "rcs0", NULL) && v == 0x11, "another page's is forgotten");
  tlb_forget(c, 8, va, 0x1000);
  check(space_read(c, &s, va, &v, 4, "rcs0", NULL) && v == 0x11, "another space's is forgotten");
  tlb_forget(c, 7, va, 0x1000);
  check(space_read(c, &s, va, &v, 4, "rcs0", NULL) && v == 0x33, "it isn't forgotten: %x", v);
  // Taken away, by a table above it.
  put(L2 + 8, 0);
  check(space_read(c, &s, va, &v, 4, "rcs0", NULL) && said("gone"), "what's taken away is gone at once");
  tlb_forget(c, ONES, 0, ~0ull);
  check(!space_read(c, &s, va, &v, 4, "rcs0", NULL), "it's still there");
  put(L2 + 8, L1 | 3);

  // Odd entries.
  put(L0 + 24, 0x300000 | 3);
  space_read(c, &s, va + 0x3000, &v, 4, "rcs0", NULL);
  check(said("isn't coherent"), "nothing's said of the machine's memory that isn't coherent");
  put(L0 + 160, 0x301000 | 3);
  space_read(c, &s, va + 0x14000, &v, 4, "rcs0", NULL);
  check(!said("isn't coherent"), "it's said again of another page, by the same entry of the PAT");
  put(L0 + 32, VRAM_CCS | 0x803);
  space_read(c, &s, va + 0x4000, &v, 4, "rcs0", NULL);
  check(said("compression's state"), "nothing's said of compression's state");
  put(L1 + 32, 0x500000 | 0x883);
  space_read(c, &s, va + (2 << 21), &v, 4, "rcs0", NULL);
  check(said("multiple of its size"), "nothing's said of a page that isn't aligned");

  // Compressed: by index 9, and read by index 0.
  poke(c, 0x484c, 0x20c);
  put(L0 + 40, 0x202000 | 0x80b | 1ull << 62);
  check(space_write(c, &s, va + 0x5000, &v, 4, "rcs0", NULL) && vram_is_compressed(c, 0x202000), "it isn't compressed");
  put(L0 + 48, 0x202000 | 0x803);
  check(space_read(c, &s, va + 0x6100, &v, 4, "rcs0", NULL) && !said(NULL), "256 bytes on it's compressed, too");
  check(space_read(c, &s, va + 0x6000, &v, 4, "rcs0", NULL) && said("compress"), "nothing's said of what's compressed");
  check(space_write(c, &s, va + 0x60f0, &v, 4, "rcs0", NULL) && !vram_is_compressed(c, 0x202000), "written otherwise it's still compressed");
  vram_compressed(c, 0x201f00, 0x1200, true);
  check(!vram_is_compressed(c, 0x201eff) && vram_is_compressed(c, 0x201f00) && vram_is_compressed(c, 0x2030ff) && !vram_is_compressed(c, 0x203100),
        "where it begins and ends");
}

int main(void) {
  static struct card card;
  c = &card;
  if (freopen("tmp/tables-card.txt", "w", stderr) == NULL) return 1;
  VRAM = 1 * GIB;
  card_new(c);
  ggtt();
  check(word(0x201000) == 0x33, "bcs0 wrote elsewhere");
  spaces();
  fflush(stderr);
  if (checks_failed == 0) return 0;
  printf("see tmp/tables-card.txt\n");
  return 1;
}

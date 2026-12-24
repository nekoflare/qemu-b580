// A card, and an address space of it to put things into: for tests that need no
// driver.
#pragma once
#include "../../src/render.h"
#include <stdlib.h>
#include <string.h>

static struct card card;
static struct card *const c = &card;

static u64 taken = 16 * MIB;
static u64 take(u64 bytes, u64 align) {
  taken = (taken + align - 1) / align * align;
  const u64 at = taken;
  taken += (bytes + PAGE - 1) / PAGE * PAGE;
  return at;
}
static u64 *at64(u64 at) { return (u64 *)(void *)vram(c, at, 8, "the test"); }
/** An entry; what leads to it is made. `large`: of 2 MiB. */
static u64 *entry(u64 root, u64 va, bool large) {
  u64 table = root;
  for (int level = 4; level > (large ? 1 : 0); level--) {
    u64 *const e = at64(table + (va >> (12 + 9 * level)) % 512 * 8);
    if (*e == 0) *e = take(PAGE, PAGE) | 3;
    table = *e & ~(u64)(PAGE - 1);
  }
  return at64(table + (va >> (large ? 21 : 12)) % 512 * 8);
}
/** In video memory (0x800), readable (1) and writable (2). Bits 4:3 are the PAT entry's number. */
enum { NEAR = 0x801, WRITABLE = 2 };
static void map(u64 root, u64 va, u64 to, u64 bytes, u64 flags) {
  for (u64 n = 0; n < bytes; n += PAGE) *entry(root, va + n, false) = (to + n) | flags;
}

static void put(u32 *w, u32 field, u64 v) {
  const u32 at = field & 0x1fff, bits = (field >> 13 & 63) + 1, kind = field >> 19 & 7;
  if (kind == 3) v >>= at % 32;
  for (u32 n = 0; n < bits; n++)
    if (v >> n & 1) w[(at + n) / 32] |= BIT((at + n) % 32);
}

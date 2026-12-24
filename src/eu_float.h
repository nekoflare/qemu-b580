// Floats of 16 bits, and floats as their bits.
#pragma once
#include "b580.h"
#include <string.h>

static inline float from_bits(u32 b) {
  float f;
  memcpy(&f, &b, 4);
  return f;
}
static inline u32 to_bits(float f) {
  u32 b;
  memcpy(&b, &f, 4);
  return b;
}
/** Its denormals are ordinary floats: nothing's flushed here. */
static inline float from_half(u32 h) {
  const u32 sign = (h & 0x8000) << 16, e = h >> 10 & 31, m = h & 1023;
  if (e == 31) return from_bits(sign | 0x7f800000 | (m != 0 ? 0x400000 : 0) | m << 13);
  if (e != 0) return from_bits(sign | (e + 112) << 23 | m << 13);
  if (m == 0) return from_bits(sign);
  const u32 up = (u32)__builtin_clz(m) - 21;
  return from_bits(sign | (113 - up) << 23 | (m << up & 1023) << 13);
}
/** round: as cr0 has it: nearest, up, down, to zero. */
static inline u32 to_half(float f, u32 round) {
  const u32 b = to_bits(f), sign = b >> 16 & 0x8000, a = b & 0x7fffffff;
  if (a > 0x7f800000) return sign | 0x7e00 | (a >> 13 & 0x3ff);
  if (a == 0x7f800000) return sign | 0x7c00;
  const bool away = round == 1 ? sign == 0 : round == 2 ? sign != 0 : false;
  if (a >= 0x47800000) return sign | (round == 0 || away ? 0x7c00 : 0x7bff);
  // How many bits go: 13, or more for what's small.
  const u32 e = a >> 23, m = e == 0 ? 0 : (a & 0x7fffff) | 0x800000;
  const u32 go = e >= 113 ? 13 : 126 - e;
  if (go > 25) return sign | (away && a != 0);
  const u32 rest = m & (BIT(go) - 1), half = BIT(go - 1);
  // (The one above the fraction counts as one more exponent.)
  u32 h = (e >= 113 ? (e - 113) << 10 : 0) + (m >> go);
  if (round == 0 ? rest > half || (rest == half && (h & 1)) : away && rest != 0) h++;
  return sign | h;
}
static inline u32 to_brain(float f, u32 round) {
  const u32 b = to_bits(f), a = b & 0x7fffffff;
  if (a > 0x7f800000) return b >> 16 | 0x40;
  const bool away = round == 1 ? !(b >> 31) : round == 2 ? b >> 31 : false;
  const u32 rest = b & 0xffff;
  return (b >> 16) + (round == 0 ? rest > 0x8000 || (rest == 0x8000 && (b >> 16 & 1)) : away && rest != 0);
}

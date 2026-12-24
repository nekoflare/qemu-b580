// Shaders that stand in for what the translator makes, for tests of the
// runtime alone: tests/gpu/*.comp, made words by tests/gpu/make.sh.
#pragma once
#include "../../src/gpu.h"
#include <stdlib.h>
#include <string.h>

/** Sets a shader's constants (OpSpecConstant), which OpDecorate SpecId numbers, as common.glsl has them. */
static inline bool stand_in(const struct gpu_ask *a, struct gpu_made *m, const u32 *words, u32 n) {
  // (There's no going on with these.)
  if (a->from != 0) return false;
  m->invocations = a->group != 0 ? a->group : 64;
  m->of_thread = 1;
  const u32 v[7] = {m->invocations, a->given[0].count, a->given[1].count, a->given[2].count, a->given[0].per, a->given[1].per, a->given[2].per};
  m->words = malloc(n * 4);
  memcpy(m->words, words, n * 4);
  m->count = n;
  for (u32 at = 5; at < n; at += words[at] >> 16) {
    if ((words[at] & 0xffff) != 71 || words[at + 2] != 1) continue;
    for (u32 k = 5; k < n; k += words[k] >> 16)
      if ((words[k] & 0xffff) == 50 && words[k + 2] == words[at + 1]) m->words[k + 3] = v[words[at + 3] % 7];
  }
  for (u32 i = 0; i < v[1] + v[2] + v[3]; i++) m->kept[i / 64] |= BIT64(i % 64);
  return true;
}
/** Any program: each thread stops before its first instruction. */
static inline bool stops(const struct gpu_ask *a, struct gpu_made *m) {
  static const u32 STOP[] = {
#include "stop.spv.h"
  };
  return stand_in(a, m, STOP, COUNT(STOP));
}

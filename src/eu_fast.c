// Sixteen lanes at once, for any CPU, and which of the two is taken.
#define THIS_FAST eu_fast_any
#include "eu.h"
#include "eu_lanes.h"

bool eu_fast(struct step *s, u32 grfs) {
#ifdef __x86_64__
  static int newer = -1;
  if (newer < 0) newer = __builtin_cpu_supports("x86-64-v3") != 0;
  if (newer) return eu_fast_v3(s, grfs);
#endif
  return eu_fast_any(s, grfs);
}

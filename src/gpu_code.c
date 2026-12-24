// The EU's code made SPIR-V. (Not there yet: nothing's translated, and the CPU
// does all shaders.)
#include "gpu.h"
#include <stdio.h>

bool gpu_code(const struct gpu_ask *a, struct gpu_made *m) {
  snprintf(m->why, sizeof m->why, "there's no translator");
  return false;
}

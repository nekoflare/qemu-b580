// Makes tests/render_blocks.txt: compressed blocks at random, and what Mesa's
// decoders make of some of their texels. Not a part of `make test`; built as
// isl.c is.
//
// The format's number, the block's bytes, and for four of its texels: which, and four floats.
#include "util/format/u_format_bptc.h"
#include "util/format/u_format_rgtc.h"
#include "util/format/u_format_s3tc.h"
#include "util/format/u_format.h"
#include <stdio.h>

static uint32_t seed = 7;
static uint32_t any(uint32_t n) {
  seed = seed * 1103515245 + 12345;
  return (seed >> 8) % n;
}
typedef void unpack(void *restrict to, unsigned to_stride, const uint8_t *restrict from, unsigned from_stride, unsigned w, unsigned h);
int main(void) {
  static const struct {
    int number, bytes, turns;
    unpack *f;
  } all[] = {
      {390, 8, 30, util_format_dxt1_rgba_unpack_rgba_float},   {391, 16, 10, util_format_dxt3_rgba_unpack_rgba_float},
      {392, 16, 20, util_format_dxt5_rgba_unpack_rgba_float},  {393, 8, 20, util_format_rgtc1_unorm_unpack_rgba_float},
      {409, 8, 20, util_format_rgtc1_snorm_unpack_rgba_float}, {394, 16, 10, util_format_rgtc2_unorm_unpack_rgba_float},
      {418, 16, 160, util_format_bptc_rgba_unorm_unpack_rgba_float}, {417, 16, 160, util_format_bptc_rgb_float_unpack_rgba_float},
      {420, 16, 160, util_format_bptc_rgb_ufloat_unpack_rgba_float},
  };
  static const int modes6[] = {0, 1, 2, 6, 10, 14, 18, 22, 26, 30, 3, 7, 11, 15};
  for (unsigned i = 0; i < sizeof all / sizeof all[0]; i++)
    for (int t = 0; t < all[i].turns; t++) {
      uint8_t b[16];
      for (int k = 0; k < 16; k++) b[k] = any(256);
      // (Every mode there is.)
      if (all[i].number == 418) b[0] = b[0] >> (t % 8 + 1) << (t % 8 + 1) | 1 << t % 8;
      if (all[i].number == 417 || all[i].number == 420) b[0] = modes6[t % 14] < 2 ? (b[0] & ~3) | modes6[t % 14] : (b[0] & ~31) | modes6[t % 14];
      float out[4][4][4];
      all[i].f(out, 64, b, 16, 4, 4);
      printf("%d ", all[i].number);
      for (int k = 0; k < all[i].bytes; k++) printf("%02x", b[k]);
      for (int k = 0; k < 4; k++) {
        const int n = any(16);
        const float *p = out[n / 4][n % 4];
        printf(" %d %g %g %g %g", n, p[0], p[1], p[2], p[3]);
      }
      printf("\n");
    }
  return 0;
}

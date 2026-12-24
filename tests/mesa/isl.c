// Makes tests/render_tiles.txt: surfaces of all kinds as Mesa's isl lays them
// out for a B580, and where it has some of their texels. Not a part of `make
// test`: it needs Mesa's isl, built. With MESA the folder of its sources and
// BUILD the one it was built in:
//
//   cc -D_GNU_SOURCE -DHAVE_ENDIAN_H -DHAVE_PTHREAD -DHAVE_STRUCT_TIMESPEC -DHAVE_FUNC_ATTRIBUTE_PACKED -DUSE_GCC_ATOMIC_BUILTINS \
//     -I$MESA/include -I$MESA/src -I$MESA/src/intel -I$BUILD/src -I$BUILD/src/intel -o isl tests/mesa/isl.c \
//     -Wl,--start-group $(find $BUILD/src/intel/isl $BUILD/src/intel/dev $BUILD/src/util $BUILD/src/c11 -name '*.a') -Wl,--end-group \
//     -lm -lz -lzstd -lpthread
//   ./isl > tests/render_tiles.txt
//
// S and a state's 16 words; then for texels of it: level, layer or slice, x, y
// (blocks), sample, and the offset in bytes.
#include "isl/isl.h"
#include "dev/intel_device_info.h"
#include "util/u_math.h"
#include <stdio.h>
#include <stdlib.h>

static uint32_t seed = 1;
static uint32_t any(uint32_t n) {
  seed = seed * 1103515245 + 12345;
  return (seed >> 8) % n;
}
static uint64_t place(const struct isl_surf *s, uint32_t level, uint32_t layer, uint32_t z, uint32_t x, uint32_t y, uint32_t sample) {
  const struct isl_format_layout *f = isl_format_get_layout(s->format);
  uint32_t ox, oy, oz, oa;
  isl_surf_get_image_offset_el(s, level, layer, z, &ox, &oy, &oz, &oa);
  if (s->msaa_layout == ISL_MSAA_LAYOUT_ARRAY) oa += sample;
  if (s->msaa_layout == ISL_MSAA_LAYOUT_INTERLEAVED) {
    const uint32_t n = s->samples, S = sample, X = x, Y = y;
    x = n >= 8 ? (X & ~1) << 2 | (S & 4) | (S & 1) << 1 | (X & 1) : (X & ~1) << 1 | (S & 1) << 1 | (X & 1);
    y = n >= 4 ? (Y & ~1) << 1 | (S & 2) | (Y & 1) : Y;
  }
  if (s->tiling == ISL_TILING_LINEAR) {
    if (s->dim_layout == ISL_DIM_LAYOUT_GFX9_1D) return ((uint64_t)oy * 0 + ox + x) * f->bpb / 8;
    return (uint64_t)(oy + y) * s->row_pitch_B + (uint64_t)(ox + x) * f->bpb / 8;
  }
  uint64_t tile;
  isl_tiling_get_intratile_offset_el(s->tiling, s->dim, s->msaa_layout, f->bpb, s->samples, s->row_pitch_B,
                                     isl_surf_get_array_pitch_el_rows(s), ox + x, oy + y, oz, oa, &tile, &x, &y, &oz, &oa);
  struct isl_tile_info t;
  isl_surf_get_tile_info(s, &t);
  // (Three times as wide a tile, for texels of 12 bytes and the like.)
  uint32_t u = x * (f->bpb / 8);
  const uint32_t wide = t.phys_extent_B.w * 0 + (t.logical_extent_el.w * t.format_bpb / 8);
  tile += (uint64_t)(u / wide) << t.swiz_count;
  u %= wide;
  const uint32_t c[4] = {u, y, oz, oa};
  uint32_t in = 0;
  for (uint32_t i = 0; i < t.swiz_count; i++)
    in |= (c[ISL_ADDR_SWIZ_COMPONENT(t.swiz[i])] >> ISL_ADDR_SWIZ_INDEX(t.swiz[i]) & 1) << i;
  return tile + in;
}
int main(void) {
  struct intel_device_info info;
  if (!intel_get_device_info_from_pci_id(0xe20b, &info)) return 1;
  struct isl_device dev;
  isl_device_init(&dev, &info);
  static const enum isl_format formats[] = {
      ISL_FORMAT_R8_UNORM,      ISL_FORMAT_R16_FLOAT,         ISL_FORMAT_B8G8R8A8_UNORM, ISL_FORMAT_R16G16B16A16_FLOAT,
      ISL_FORMAT_R32G32B32A32_FLOAT, ISL_FORMAT_BC1_UNORM,    ISL_FORMAT_BC7_UNORM,      ISL_FORMAT_R32G32B32_FLOAT,
      ISL_FORMAT_R8G8B8_UNORM,  ISL_FORMAT_R16G16B16_FLOAT,
  };
  int made = 0;
  for (int turn = 0; turn < 4000 && made < 260; turn++) {
    const uint32_t kind = any(10);
    struct isl_surf_init_info i = {0};
    i.dim = kind < 6 ? ISL_SURF_DIM_2D : kind < 8 ? ISL_SURF_DIM_3D : kind < 9 ? ISL_SURF_DIM_1D : ISL_SURF_DIM_2D;
    i.format = formats[any(10)];
    i.width = 1 + any(any(2) ? 40 : 700);
    i.height = i.dim == ISL_SURF_DIM_1D ? 1 : 1 + any(any(2) ? 40 : 500);
    i.depth = i.dim == ISL_SURF_DIM_3D ? 1 + any(40) : 1;
    i.array_len = i.dim == ISL_SURF_DIM_3D ? 1 : 1 + any(5);
    i.samples = 1;
    i.usage = ISL_SURF_USAGE_TEXTURE_BIT;
    static const isl_tiling_flags_t tilings[] = {ISL_TILING_LINEAR_BIT, ISL_TILING_X_BIT, ISL_TILING_4_BIT, ISL_TILING_4_BIT,
                                                 ISL_TILING_64_XE2_BIT, ISL_TILING_64_XE2_BIT};
    i.tiling_flags = tilings[any(6)];
    if (kind == 9) {
      i.samples = 2u << any(3);
      i.tiling_flags = ISL_TILING_64_XE2_BIT;
      i.usage |= ISL_SURF_USAGE_RENDER_TARGET_BIT;
    } else if (kind == 5) {
      // Depth, or stencil.
      i.format = (enum isl_format[]){ISL_FORMAT_R32_FLOAT, ISL_FORMAT_R16_UNORM, ISL_FORMAT_R8_UINT}[any(3)];
      i.usage |= i.format == ISL_FORMAT_R8_UINT ? ISL_SURF_USAGE_STENCIL_BIT : ISL_SURF_USAGE_DEPTH_BIT;
      i.tiling_flags = any(2) ? ISL_TILING_4_BIT : ISL_TILING_64_XE2_BIT;
      if (any(2)) {
        i.samples = 2u << any(3);
        i.tiling_flags = ISL_TILING_64_XE2_BIT;
      }
    }
    if (isl_format_is_compressed(i.format) && i.dim == ISL_SURF_DIM_1D) continue;
    if (isl_format_is_compressed(i.format) && i.samples > 1) continue;
    uint32_t largest = i.width > i.height ? i.width : i.height;
    if (i.depth > largest) largest = i.depth;
    uint32_t levels = 1;
    while (largest >> levels) levels++;
    i.levels = i.samples > 1 ? 1 : 1 + any(levels);
    if (i.samples > 1 && !isl_format_supports_multisampling(&info, i.format)) continue;
    if (!isl_format_supports_sampling(&info, i.format)) continue;
    struct isl_surf s;
    if (!isl_surf_init_s(&dev, &s, &i)) continue;
    const struct isl_view view = {.format = i.format, .levels = i.levels, .array_len = i.array_len > i.depth ? i.array_len : i.depth,
                                  .usage = ISL_SURF_USAGE_TEXTURE_BIT, .swizzle = ISL_SWIZZLE_IDENTITY};
    uint32_t state[16];
    isl_surf_fill_state(&dev, state, .surf = &s, .view = &view, .address = 0x100000000ull, .mocs = 2);
    printf("S");
    for (int k = 0; k < 16; k++) printf(" %x", state[k]);
    printf("\n");
    const struct isl_format_layout *f = isl_format_get_layout(i.format);
    for (int k = 0; k < 9; k++) {
      const uint32_t l = any(i.levels);
      const uint32_t w = (u_minify(i.width, l) + f->bw - 1) / f->bw, h = (u_minify(i.height, l) + f->bh - 1) / f->bh;
      const uint32_t z = i.dim == ISL_SURF_DIM_3D ? any(u_minify(i.depth, l)) : any(i.array_len);
      const uint32_t x = k == 0 ? w - 1 : any(w), y = k == 0 ? h - 1 : any(h), n = any(i.samples);
      if (s.dim_layout == ISL_DIM_LAYOUT_GFX9_1D && z > 0) continue;
      printf("%u %u %u %u %u %llx\n", l, z, x, y, n,
             (unsigned long long)place(&s, l, i.dim == ISL_SURF_DIM_3D ? 0 : z, i.dim == ISL_SURF_DIM_3D ? z : 0, x, y, n));
    }
    made++;
  }
  return 0;
}

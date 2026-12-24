// What a pipe does to the colors of what its planes made: a table before its
// matrix, the matrix, and a table after it (intel_color.c, for display 13 and
// later). What comes after those, the output's matrix, makes Y'CbCr or TV's
// range of it, which the monitor undoes: that isn't done here.
#include "display.h"

enum { BEFORE = 1u << 31, AFTER = 1 << 30, MATRIX = 1u << 31 };
enum { FIRST = 129, THEN = 1024, LEGACY = 256 };
/** The tables that are written through one register, with an index that goes on by itself. */
static struct tables {
  u32 before[FIRST], after[THEN];
  u32 before_at, after_at;
} all[PIPES];

static u32 at_of(const struct pipe *p, u32 a) { return a + (u32)p->i * 0x800; }

static u32 after_index(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct pipe *p = whose(r);
  all[p->i].after_at = (now & 0x3ff) % THEN;
  return now;
}
static u32 after_data(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct pipe *p = whose(r);
  struct tables *t = &all[p->i];
  t->after[t->after_at] = now;
  if (peek(c, at_of(p, 0x4a400)) >> 15 & 1) t->after_at = (t->after_at + 1) % THEN;
  return now;
}
static u32 after_read(struct card *c, struct reg *r) {
  const struct pipe *p = whose(r);
  struct tables *t = &all[p->i];
  const u32 v = t->after[t->after_at];
  if (peek(c, at_of(p, 0x4a400)) >> 15 & 1) t->after_at = (t->after_at + 1) % THEN;
  return v;
}
static u32 before_index(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct pipe *p = whose(r);
  all[p->i].before_at = (now & 0xff) % FIRST;
  return now;
}
static u32 before_data(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct pipe *p = whose(r);
  struct tables *t = &all[p->i];
  t->before[t->before_at] = now;
  if (peek(c, at_of(p, 0x4a484)) >> 10 & 1) t->before_at = (t->before_at + 1) % FIRST;
  return now;
}
static u32 before_read(struct card *c, struct reg *r) {
  const struct pipe *p = whose(r);
  struct tables *t = &all[p->i];
  const u32 v = t->before[t->before_at];
  if (peek(c, at_of(p, 0x4a484)) >> 10 & 1) t->before_at = (t->before_at + 1) % FIRST;
  return v;
}

/** A number as the matrix's registers have it: a sign, a power of two, nine bits (ilk_csc_coeff_fp). */
static float coefficient(u32 v) {
  static const float scale[] = {1, 0.5f, 0.25f, 0.125f, 1, 1, 4, 2};
  const float f = (float)FIELD(v, 11, 3) / 512 * scale[FIELD(v, 14, 12)];
  return v >> 15 & 1 ? -f : f;
}
/** Twelve bits after the point, and a sign. */
static float offset(u32 v) { return (float)((i32)(v << 19) >> 19) / 4096; }

void color_out(struct card *c, const struct pipe *p, u32 *pixels, size_t n) {
  const u32 mode = peek(c, at_of(p, 0x4a480));
  const u32 csc = 0x49000 + (u32)p->i * 0x100;
  const bool matrix = peek(c, csc + 0x28) & MATRIX;
  if (!(mode & (BEFORE | AFTER)) && !matrix) return;
  const struct tables *t = &all[p->i];

  // Each color on its way in, and on its way out, by 1024 steps of the way.
  static float in[3][256];
  static u8 out[3][THEN];
  for (u32 k = 0; k < 3; k++) {
    for (u32 i = 0; i < 256; i++) {
      in[k][i] = (float)i / 255;
      if (!(mode & BEFORE)) continue;
      // 128 steps, of 24 bits (mtl_degamma_lut_pack).
      const u32 at = i * 128 / 255, left = i * 128 % 255;
      const float a = (float)(t->before[at] & 0x1ffffff), b = (float)(t->before[at < 128 ? at + 1 : 128] & 0x1ffffff);
      in[k][i] = (a + (b - a) * (float)left / 255) / 0x1000000;
    }
    const u32 shift = 20 - k * 10, legacy = 16 - k * 8;
    for (u32 i = 0; i < THEN; i++) {
      u32 v = i >> 2;
      if (mode & AFTER) switch (mode & 3) {
        case 0: v = peek(c, at_of(p, 0x4a000) + (i >> 2) * 4) >> legacy & 0xff; break;
        case 1: v = t->after[i] >> shift >> 2 & 0xff; break;
        default: break;
        }
      out[k][i] = (u8)v;
    }
  }
  if ((mode & AFTER) && (mode & 3) > 1)
    say(c, UNKNOWN, "GAMMA_MODE_%c is %08x: its table is of 12 bits, which isn't shown here", p->name, mode);
  float m[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1}, pre[3] = {0}, post[3] = {0};
  if (matrix)
    for (u32 k = 0; k < 3; k++) {
      const u32 two = peek(c, csc + 0x10 + k * 8), one = peek(c, csc + 0x14 + k * 8);
      m[k * 3] = coefficient(two >> 16);
      m[k * 3 + 1] = coefficient(two & 0xffff);
      m[k * 3 + 2] = coefficient(one >> 16);
      pre[k] = offset(peek(c, csc + 0x30 + k * 4));
      post[k] = offset(peek(c, csc + 0x40 + k * 4));
    }
  u32 last = 0, was = 0;
  bool any = false;
  for (size_t i = 0; i < n; i++) {
    const u32 v = pixels[i] & 0xffffff;
    // (Neighbours are often the same.)
    if (any && v == last) {
      pixels[i] = was;
      continue;
    }
    const float r = in[0][v >> 16] + pre[0], g = in[1][v >> 8 & 0xff] + pre[1], b = in[2][v & 0xff] + pre[2];
    u32 to = 0;
    for (u32 k = 0; k < 3; k++) {
      const float f = m[k * 3] * r + m[k * 3 + 1] * g + m[k * 3 + 2] * b + post[k];
      const int step = (int)(f * (THEN - 1) + 0.5f);
      to = to << 8 | out[k][step < 0 ? 0 : step >= THEN ? THEN - 1 : step];
    }
    last = v;
    pixels[i] = was = to;
    any = true;
  }
}

void color_new(struct card *c, struct pipe *p) {
  const u32 well = PWA << p->i, at = (u32)p->i * 0x800, csc = 0x49000 + (u32)p->i * 0x100;
  const char n = p->name;
  dregs(c, 0x4a000 + at, LEGACY, named("PAL_LGC_%c", n), 0, well);
  dreg(c, 0x4a480 + at, named("GAMMA_MODE_%c", n), 0, ONES, well);
  does(dreg(c, 0x4a400 + at, named("PREC_PAL_INDEX_%c", n), 0, ONES, well), NULL, after_index, p);
  does(dreg(c, 0x4a404 + at, named("PREC_PAL_DATA_%c", n), 0, ONES, well), after_read, after_data, p);
  dreg(c, 0x4a408 + at, named("PREC_PAL_MULTI_SEG_INDEX_%c", n), 0, ONES, well);
  dreg(c, 0x4a40c + at, named("PREC_PAL_MULTI_SEG_DATA_%c", n), 0, ONES, well);
  dregs(c, 0x4a410 + at, 3, named("PREC_PAL_GC_MAX_%c", n), 0, well);
  dregs(c, 0x4a420 + at, 3, named("PREC_PAL_EXT_GC_MAX_%c", n), 0, well);
  dregs(c, 0x4a430 + at, 3, named("PREC_PAL_EXT2_GC_MAX_%c", n), 0, well);
  does(dreg(c, 0x4a484 + at, named("PRE_CSC_GAMC_INDEX_%c", n), 0, ONES, well), NULL, before_index, p);
  does(dreg(c, 0x4a488 + at, named("PRE_CSC_GAMC_DATA_%c", n), 0, ONES, well), before_read, before_data, p);
  dregs(c, csc + 0x10, 6, named("PIPE_CSC_COEFF_%c", n), 0, well);
  dreg(c, csc + 0x28, named("PIPE_CSC_MODE_%c", n), 0, ONES, well);
  dregs(c, csc + 0x30, 3, named("PIPE_CSC_PREOFF_%c", n), 0, well);
  dregs(c, csc + 0x40, 3, named("PIPE_CSC_POSTOFF_%c", n), 0, well);
  dregs(c, csc + 0x50, 12, named("PIPE_CSC_OUTPUT_%c", n), 0, well);
  dreg(c, csc + 0xa4, named("LUT_3D_CTL_%c", n), 0, 0xbfffffff, well);
  dreg(c, csc + 0xa8, named("LUT_3D_INDEX_%c", n), 0, ONES, well);
  dreg(c, csc + 0xac, named("LUT_3D_DATA_%c", n), 0, ONES, well);
}

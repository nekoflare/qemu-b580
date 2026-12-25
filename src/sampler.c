// The sampler: messages that ask for texels, filtered or as they are, and for
// what a surface is. Their parameters, by Mesa's brw_sampler.c (for Xe2), are
// a register for each sixteen lanes, one after the other.
#include "sampler.h"
#include <math.h>

const struct message_kind KINDS[64] = {
    [0] = {"sample", SAMPLE, true, false, {U, V, R, AI, MLOD}},
    [1] = {"sample_b", SAMPLE, true, false, {BIAS, U, V, R, MLOD}},
    [2] = {"sample_l", SAMPLE, false, false, {LOD, U, V, R}},
    [3] = {"sample_c", SAMPLE, true, true, {REF, U, V, R, AI, MLOD}},
    [4] = {"sample_d", SAMPLE, false, false, {U, DUDX, DUDY, V, DVDX, DVDY, R, MLOD}},
    [5] = {"sample_b_c", SAMPLE, true, true, {REF, BIAS, U, V, R, AI}},
    [6] = {"sample_l_c", SAMPLE, false, true, {REF, LOD, U, V, R, AI}},
    [7] = {"ld", FETCH, false, false, {U, V, LOD, R}},
    [8] = {"gather4", GATHER, false, false, {U, V, R, AI}},
    [9] = {"lod", ASK_LOD, true, false, {U, V, R, AI}},
    [10] = {"resinfo", ASK_SIZE, false, false, {LOD}},
    [11] = {"sampleinfo", ASK_SAMPLES, false, false, {END}},
    [13] = {"gather4_l", GATHER, false, false, {LOD, U, V, R, AI}},
    [14] = {"gather4_b", GATHER, true, false, {BIAS, U, V, R, AI}},
    [15] = {"gather4_i", GATHER, true, false, {U, V, R, AI}},
    [16] = {"gather4_c", GATHER, false, true, {REF, U, V, R, AI}},
    [17] = {"gather4_po", GATHER, false, false, {U, V, OFFUV6, R}},
    [18] = {"gather4_po_c", GATHER, false, true, {REF, U, V, OFFUVR6}},
    [20] = {"sample_d_c", SAMPLE, false, true, {REF, U, DUDX, DUDY, V, DVDX, DVDY, R, DRDX, DRDY, AI}},
    [21] = {"gather4_i_c", GATHER, true, true, {REF, U, V, R, AI}},
    [23] = {"gather4_l_c", GATHER, false, true, {REF, LOD, U, V, R, AI}},
    [24] = {"sample_lz", SAMPLE, false, false, {U, V, R, AI}},
    [25] = {"sample_c_lz", SAMPLE, false, true, {REF, U, V, R, AI}},
    [26] = {"ld_lz", FETCH, false, false, {U, V, R}},
    // (Known from Intel's compiler by its name alone, and from shaders of its driver for Windows, which give it a buffer's u and nothing else.)
    [27] = {"ld_l", FETCH, false, false, {U}},
    [28] = {"ld2dms_w", FETCH, false, false, {SI, MCS, MCS, MCS, MCS, U, V, R, LOD}},
    [29] = {"ld_mcs", ASK_MCS, false, false, {U, V, R, LOD}},
    [30] = {"ld2dms", FETCH, false, false, {SI, MCS, U, V, R, LOD}},
    [31] = {"ld2dss", FETCH, false, false, {SI, U, V, R, LOD}},
    [32] = {"sample_po", SAMPLE, true, false, {U, V, R, OFFUVR4, MLOD}},
    [33] = {"sample_po_b", SAMPLE, true, false, {BIAS_OFF4, U, V, R, MLOD}},
    [34] = {"sample_po_l", SAMPLE, false, false, {LOD_OFF4, U, V, R}},
    [35] = {"sample_po_c", SAMPLE, true, true, {REF, U, V, OFF4_R, MLOD}},
    [36] = {"sample_po_d", SAMPLE, false, false, {U, DUDX, DUDY, V, DVDX, DVDY, OFF4_R, MLOD}},
    [38] = {"sample_po_l_c", SAMPLE, false, true, {REF, LOD_OFF4, U, V, R}},
    [40] = {"gather4_po", GATHER, false, false, {U, V, OFFUV6, R}},
    [45] = {"gather4_po_l", GATHER, false, false, {LOD_OFF6, U, V, R}},
    [46] = {"gather4_po_b", GATHER, true, false, {BIAS_OFF6, U, V, R}},
    [47] = {"gather4_po_i", GATHER, true, false, {REF, U, V, R, OFFUV6}},
    [48] = {"gather4_po_c", GATHER, false, true, {REF, U, V, OFFUVR6}},
    [53] = {"gather4_po_i_c", GATHER, true, true, {REF, U, V, OFF6_R}},
    [55] = {"gather4_po_l_c", GATHER, false, true, {REF, LOD_OFF6, U, V, R}},
    [56] = {"sample_po_lz", SAMPLE, false, false, {U, V, R, OFFUVR4}},
    [57] = {"sample_po_c_lz", SAMPLE, false, true, {REF, U, V, OFF4_R}},
};

bool sampler_of(struct worker *w, const struct shader *s, u64 at, struct sampler *to) {
  u32 p[4];
  if (!reach_read(&w->reach, at, p, sizeof p)) return false;
  to->min = (u8)get(p, SAM_MinModeFilter);
  to->mag = (u8)get(p, SAM_MagModeFilter);
  to->mip = (u8)get(p, SAM_MipModeFilter);
  to->wrap[0] = (u8)get(p, SAM_TCXAddressControlMode);
  to->wrap[1] = (u8)get(p, SAM_TCYAddressControlMode);
  to->wrap[2] = (u8)get(p, SAM_TCZAddressControlMode);
  to->shadow = (u8)get(p, SAM_ShadowFunction);
  to->reduces = on(p, SAM_ReductionTypeEnable);
  to->reduction = (u8)get(p, SAM_ReductionType);
  to->texels = on(p, SAM_NonNormalizedCoordinateEnable);
  to->skips_srgb = on(p, SAM_SRGBDECODE);
  to->bias = real(p, SAM_TextureLODBias);
  to->low = real(p, SAM_MinLOD);
  to->high = real(p, SAM_MaxLOD);
  to->most_probes = ((u32)get(p, SAM_MaximumAnisotropy) + 1) * 2;
  memset(&to->border, 0, sizeof to->border);
  bool bordered = false;
  for (int i = 0; i < 3; i++) bordered |= to->wrap[i] == 4 || to->wrap[i] == 6;
  if (on(p, SAM_SamplerDisable))
    say(w->x->c, WRONG, "%s: a %s samples with a sampler that's disabled (at %llx)", w->x->job.who, s->kind, (unsigned long long)at);
  return !bordered || reach_read(&w->reach, s->dynamic + get(p, SAM_BorderColorPointer), &to->border, 16);
}

/** One message's work. */
struct ask {
  struct worker *w;
  const struct surface *s;
  struct sampler how;
  const struct message_kind *kind;
  /** Nothing about it is out of the ordinary: a flat picture of whole texels, that's neither compared nor reduced. */
  bool quick;
  /** Its texels are of four bytes, normalized: 1, or 2 if red and blue are exchanged. */
  u8 eights;
  /** sRGB as it is, not made linear. */
  struct format raw;
  const struct format *format;
};

/** A texel; what isn't there is the border's color, or 0. */
static bool texel(struct ask *a, i32 x, i32 y, i32 z, u32 level, u32 sample, union texel *t) {
  const struct surface *s = a->s;
  const u32 w = minified(s->width, level), h = minified(s->height, level), d = s->type == TYPE_3D ? minified(s->depth, level) : s->layers;
  if ((u32)x >= w || (u32)y >= h || (u32)z >= d) {
    *t = a->how.border;
    return true;
  }
  const u32 layer = (u32)z + (s->type == TYPE_3D ? 0 : s->first_layer);
  u8 bytes[32] = {0};
  const struct format *f = a->format;
  if (f->codec != PLAIN) {
    if (!surface_read(&a->w->reach, s, (u32)x / f->across, (u32)y / f->down, layer, level, sample, bytes)) return false;
    block_decode(f, bytes, (u32)x % f->across, (u32)y % f->down, t);
    return true;
  }
  if (!surface_read(&a->w->reach, s, (u32)x, (u32)y, layer, level, sample, bytes)) return false;
  texel_decode(f, bytes, t);
  return true;
}
i32 sampler_wrapped(u32 mode, i32 x, i32 n) {
  switch (mode) {
  case 0:
    x %= n;
    return x < 0 ? x + n : x;
  case 1: {
    i32 m = x % (2 * n);
    if (m < 0) m += 2 * n;
    return m < n ? m : 2 * n - 1 - m;
  }
  case 4:
  case 6: return -1;
  case 5:
    if (x < 0) x = -1 - x;
    return x < n ? x : n - 1;
  case 7: {
    if (n == 1) return 0;
    i32 m = x % (2 * n - 2);
    if (m < 0) m += 2 * n - 2;
    return m < n ? m : 2 * n - 2 - m;
  }
  default: return x < 0 ? 0 : n - 1;
  }
}

static inline i32 wrapped(u32 mode, i32 x, i32 n) { return x >= 0 && x < n ? x : sampler_wrapped(mode, x, n); }

/** Which face of a cube a direction goes through (+x, -x, +y, -y, +z, -z), and where: 0 to 1. */
static u32 face_of(const float *p, float *u, float *v) {
  const float x = fabsf(p[0]), y = fabsf(p[1]), z = fabsf(p[2]);
  float s, t, m;
  u32 face;
  if (x >= y && x >= z) face = p[0] < 0, m = x, s = p[0] < 0 ? p[2] : -p[2], t = -p[1];
  else if (y >= z) face = 2 + (p[1] < 0), m = y, s = p[0], t = p[1] < 0 ? -p[2] : p[2];
  else face = 4 + (p[2] < 0), m = z, s = p[2] < 0 ? -p[0] : p[0], t = -p[1];
  if (m == 0) m = 1;
  *u = (s / m + 1) / 2;
  *v = (t / m + 1) / 2;
  return face;
}
/** The direction a place on a face is in; it may be beyond the face's edges. */
static void direction(u32 face, float u, float v, float *p) {
  const float s = 2 * u - 1, t = 2 * v - 1;
  switch (face) {
  case 0: p[0] = 1, p[1] = -t, p[2] = -s; break;
  case 1: p[0] = -1, p[1] = -t, p[2] = s; break;
  case 2: p[0] = s, p[1] = 1, p[2] = t; break;
  case 3: p[0] = s, p[1] = -1, p[2] = -t; break;
  case 4: p[0] = s, p[1] = -t, p[2] = 1; break;
  default: p[0] = -s, p[1] = -t, p[2] = -1; break;
  }
}
void sampler_around(i32 n, i32 *x, i32 *y, i32 *layer) {
  float p[3], u, v;
  direction((u32)*layer % 6, ((float)*x + 0.5f) / (float)n, ((float)*y + 0.5f) / (float)n, p);
  const u32 face = face_of(p, &u, &v);
  *x = (i32)floorf(u * (float)n);
  *y = (i32)floorf(v * (float)n);
  *x = *x < 0 ? 0 : *x >= n ? n - 1 : *x;
  *y = *y < 0 ? 0 : *y >= n ? n - 1 : *y;
  *layer = *layer / 6 * 6 + (i32)face;
}
/** A texel of a cube's face, or of the one beside it. */
static bool cube_texel(struct ask *a, i32 x, i32 y, i32 layer, u32 level, union texel *t) {
  const i32 n = (i32)minified(a->s->width, level);
  if (x < 0 || y < 0 || x >= n || y >= n) sampler_around(n, &x, &y, &layer);
  return texel(a, x, y, layer, level, 0, t);
}

/** Texel OP reference: then it's 0, else 1 (so Mesa has it: iris_translate_shadow_func() exchanges them). */
static float compared(u32 function, float t, float ref) {
  bool is;
  switch (function) {
  case 0: is = true; break;
  case 1: is = false; break;
  case 2: is = t < ref; break;
  case 3: is = t == ref; break;
  case 4: is = t <= ref; break;
  case 5: is = t > ref; break;
  case 6: is = t != ref; break;
  default: is = t >= ref;
  }
  return is ? 0 : 1;
}
static void put_together(const struct sampler *how, const union texel *t, const float *weight, u32 n, float *out) {
  for (int k = 0; k < 4; k++) {
    if (how->reduces && how->reduction >= 2) {
      // The least or the largest of those that count.
      bool any = false;
      for (u32 i = 0; i < n; i++) {
        if (weight[i] == 0) continue;
        const float x = t[i].f[k];
        out[k] = !any || (how->reduction == 2 ? x < out[k] : x > out[k]) ? x : out[k];
        any = true;
      }
      continue;
    }
    float sum = 0;
    for (u32 i = 0; i < n; i++)
      if (weight[i] != 0) sum += t[i].f[k] * weight[i];
    out[k] = sum;
  }
}

/** Where a sample is: coordinates from 0 to 1 (or texels), a layer, and what it's moved by. */
struct spot {
  float u, v, r, ref;
  i32 layer;
  i32 move[3];
};
typedef float four __attribute__((vector_size(16)));
typedef u8 bytes4 __attribute__((vector_size(4)));
/** What a texel's column adds to an address, and what its row does: they're apart from each other in every tiling. */
static inline u64 column(const struct surface *s, u32 x) {
  const u32 at = x * s->bytes;
  const struct tiling *t = s->tiling;
  return t == NULL ? at : ((u64)(at >> t->u) << (t->u + t->v + t->r + t->s)) + t->across[at & ((1u << t->u) - 1)];
}
static inline u64 row_of(const struct surface *s, u32 y, u32 z) {
  const struct tiling *t = s->tiling;
  const u64 row = (u64)z * s->layer + y;
  return t == NULL ? row * s->pitch : (row >> t->v) * ((u64)s->pitch << (t->v + t->r + t->s)) + t->down[row & ((1u << t->v) - 1)];
}
static inline four decoded(const struct ask *a, const u8 *p) {
  four t;
  if (a->eights) {
    bytes4 k;
    memcpy(&k, p, 4);
    if (a->eights == 2) k = __builtin_shufflevector(k, k, 2, 1, 0, 3);
    return __builtin_convertvector(k, four) / 255.0f;
  }
  texel_decode(a->format, p, (union texel *)&t);
  return t;
}
/** Texels that are all there. What it gives is what level_at() does, only sooner. false: it can't. */
static bool quick_at(struct ask *a, const struct spot *p, u32 level, bool linear, union texel *out) {
  const struct surface *s = a->s;
  const i32 w = (i32)minified(s->width, level), h = (i32)minified(s->height, level);
  const float u = a->how.texels ? p->u : p->u * (float)w, v = a->how.texels ? p->v : p->v * (float)h;
  if (!(u >= -100000 && v >= -100000 && u < 100000 && v < 100000)) return false;
  const u32 z = (u32)p->layer + s->first_layer;
  const u64 base = s->base + (s->tiling != NULL && s->tiling->s > 0 ? s->tiling->deep[0] : 0);
  if (!linear) {
    const i32 x = wrapped(a->how.wrap[0], (i32)floorf(u) + p->move[0], w), y = wrapped(a->how.wrap[1], (i32)floorf(v) + p->move[1], h);
    if (x < 0 || y < 0) return false;
    const u8 *from = reach_at(&a->w->reach, base + column(s, (u32)x + s->at[level].x) + row_of(s, (u32)y + s->at[level].y, z), false);
    if (from == NULL) return false;
    const four t = decoded(a, from);
    memcpy(out, &t, 16);
    return true;
  }
  // (In 1/256 of a texel; moved up, so that nothing's rounded towards 0 from below.)
  enum { UP = 200000 };
  const i32 fu = (i32)(((double)u - 0.5 + UP) * 256 + 0.5) - UP * 256, fv = (i32)(((double)v - 0.5 + UP) * 256 + 0.5) - UP * 256;
  const i32 x = wrapped(a->how.wrap[0], (fu >> 8) + p->move[0], w), y = wrapped(a->how.wrap[1], (fv >> 8) + p->move[1], h),
            x1 = wrapped(a->how.wrap[0], (fu >> 8) + p->move[0] + 1, w), y1 = wrapped(a->how.wrap[1], (fv >> 8) + p->move[1] + 1, h);
  if (x < 0 || y < 0 || x1 < 0 || y1 < 0) return false;
  const float px = (float)(fu & 255) / 256, py = (float)(fv & 255) / 256;
  const u64 c0 = column(s, (u32)x + s->at[level].x), c1 = column(s, (u32)x1 + s->at[level].x), r0 = base + row_of(s, (u32)y + s->at[level].y, z),
            r1 = base + row_of(s, (u32)y1 + s->at[level].y, z);
  const u8 *from[4];
  if (((r0 + c0) ^ (r1 + c1)) / PAGE == 0 && ((r0 + c1) ^ (r1 + c0)) / PAGE == 0 && ((r0 + c0) ^ (r0 + c1)) / PAGE == 0) {
    // (All in one page, as is usual.)
    from[0] = reach_at(&a->w->reach, r0 + c0, false);
    if (from[0] == NULL) return false;
    const u8 *page = from[0] - (r0 + c0) % PAGE;
    from[1] = page + (r0 + c1) % PAGE;
    from[2] = page + (r1 + c0) % PAGE;
    from[3] = page + (r1 + c1) % PAGE;
  } else {
    from[0] = reach_at(&a->w->reach, r0 + c0, false);
    from[1] = reach_at(&a->w->reach, r0 + c1, false);
    from[2] = reach_at(&a->w->reach, r1 + c0, false);
    from[3] = reach_at(&a->w->reach, r1 + c1, false);
    if (from[0] == NULL || from[1] == NULL || from[2] == NULL || from[3] == NULL) return false;
  }
  const four sum = (decoded(a, from[0]) * (1 - px) + decoded(a, from[1]) * px) * (1 - py) + (decoded(a, from[2]) * (1 - px) + decoded(a, from[3]) * px) * py;
  memcpy(out, &sum, 16);
  return true;
}
/** One level at a place, by a filter: 0 the nearest texel, else those around it. */
static bool level_at(struct ask *a, const struct spot *p, u32 level, bool linear, union texel *out) {
  if (a->quick && quick_at(a, p, level, linear, out)) return true;
  const struct surface *s = a->s;
  const struct sampler *how = &a->how;
  const bool deep = s->type == TYPE_3D, cube = s->type == TYPE_CUBE;
  const float c[3] = {p->u, p->v, p->r};
  const i32 n[3] = {(i32)minified(s->width, level), (i32)minified(s->height, level), (i32)minified(s->depth, level)};
  i32 at[3];
  float part[3] = {0};
  const u32 axes = s->type == TYPE_1D ? 1 : deep ? 3 : 2;
  for (u32 i = 0; i < 3; i++) {
    at[i] = 0;
    if (i >= axes) continue;
    float x = how->texels ? c[i] : c[i] * (float)n[i];
    // (Beyond that no picture goes on; and what isn't a number is 0.)
    x = x > -1e9f ? (x < 1e9f ? x : 1e9f) : -1e9f;
    if (linear) {
      // Between texels the hardware has 8 bits.
      const double fixed = floor(((double)x - 0.5) * 256 + 0.5);
      const double low = floor(fixed / 256);
      at[i] = (i32)low;
      part[i] = (float)(fixed / 256 - low);
    } else
      at[i] = (i32)floorf(x);
    at[i] += p->move[i];
  }
  union texel t[8];
  float weight[8];
  const u32 corners = linear ? 1u << axes : 1;
  for (u32 i = 0; i < corners; i++) {
    weight[i] = 1;
    i32 q[3];
    for (u32 k = 0; k < 3; k++) {
      const u32 next = i >> k & 1;
      q[k] = at[k] + (i32)next;
      if (linear && k < axes) weight[i] *= next ? part[k] : 1 - part[k];
      if (k < axes && !cube) q[k] = wrapped(how->wrap[k], q[k], n[k]);
    }
    if (weight[i] == 0) {
      memset(&t[i], 0, sizeof t[i]);
      continue;
    }
    if (cube ? !cube_texel(a, q[0], q[1], p->layer, level, &t[i]) : !texel(a, q[0], q[1], deep ? q[2] : p->layer, level, 0, &t[i])) return false;
    if (a->kind->compares) t[i].f[0] = compared(how->shadow, t[i].f[0], p->ref);
  }
  if (corners == 1) *out = t[0];
  else put_together(how, t, weight, corners, out->f);
  if (a->kind->compares) out->f[1] = out->f[2] = out->f[3] = out->f[0];
  return true;
}
/** Between levels, by a level that may be between two. */
static bool sampled(struct ask *a, const struct spot *p, float lod, union texel *out) {
  const struct surface *s = a->s;
  const struct sampler *how = &a->how;
  const bool larger = lod <= 0;
  const u32 filter = larger ? how->mag : how->min;
  const bool linear = filter != 0 && s->floats;
  const float last = (float)(s->levels - 1);
  float l = how->mip == 0 ? 0 : lod > 0 ? (lod < last ? lod : last) : 0;
  if (how->mip == 1) l = floorf(l + 0.5f);
  const u32 first = (u32)l + s->first_level;
  const float part = floorf((l - floorf(l)) * 256) / 256;
  if (first >= LEVELS) return true;
  if (!level_at(a, p, first, linear, out)) return false;
  if (how->mip != 3 || part == 0 || first + 1 >= LEVELS) return true;
  union texel two[2] = {*out};
  if (!level_at(a, p, first + 1, linear, &two[1])) return false;
  put_together(how, two, (float[]){1 - part, part}, 2, out->f);
  return true;
}

/** A layer by a coordinate: to the nearest, and one that's there. */
static i32 layer_of(const struct surface *s, float r) {
  const float x = rintf(r);
  const i32 last = (i32)(s->type == TYPE_CUBE ? s->layers / 6 : s->layers) - 1;
  return !(x > 0) ? 0 : x > (float)last ? last : (i32)x;
}

/** Of the two texels a place is between the first, for gather4: in 1/256 of a texel. (One that no whole number is near to is the least there is.) */
static i32 lower_left(double x, i32 move) {
  const double at = floor(floor((x - 0.5) * 256 + 0.5) / 256);
  return (i32)((u32)(at >= -2147483648.0 && at < 2147483648.0 ? (i32)at : INT32_MIN) + (u32)move);
}
static i32 bits_with_sign(u32 v, u32 at, u32 n) { return (i32)(v << (32 - n - at)) >> (32 - n); }

void sampler_look_stale(struct worker *w, const struct thread *t, const struct surface *s, const char *what) {
  const char *stale = written_stale(w->x, s, s->type == TYPE_3D ? 0 : s->first_layer, s->first_level);
  if (stale != NULL)
    say(w->x->c, WRONG, "%s: a %s reads a texture at %llx that was drawn to, and what was drawn %s: the card gives what's there by chance", t->job->who,
        t->kind, (unsigned long long)s->base, stale);
}

/** What a message is for: false if there's no such message, or its surface's state isn't there. */
static bool surface_asked(struct card *c, struct thread *t, const struct message *m, const struct surface **s) {
  const struct user *user = t->of;
  const u32 desc = m->descriptor, type = SAMPLER_TYPE(desc), mode = SAMPLER_MODE(desc);
  if (KINDS[type].name == NULL || (mode != 1 && mode != 2 && mode != 5 && mode != 6)) {
    say(c, UNKNOWN, "%s: a %s sends the sampler message %u in mode %u (descriptor %08x), which isn't known", t->job->who, t->kind, type, mode, desc);
    return false;
  }
  *s = surface_by(user->w, user->shader, m, desc & 255, KINDS[type].name);
  return *s != NULL || !user->w->reach.faulted;
}
bool sampler_one_by_one(struct card *c, struct thread *t, const struct message *m, const struct surface *s) {
  const struct user *user = t->of;
  struct worker *w = user->w;
  const char *who = t->job->who;
  const u32 desc = m->descriptor, which = FIELD(desc, 11, 8), type = SAMPLER_TYPE(desc), mode = SAMPLER_MODE(desc);
  const bool header = desc >> 19 & 1, small_back = desc >> 30 & 1, small = mode >= 5, wide = mode == 2 || mode == 6;
  const struct message_kind *k = &KINDS[type];
  const u32 lanes = wide ? 32 : 16;
  const u32 grfs = small ? 1 : wide ? 2 : 1;
  const u32 *head = (const u32 *)(const void *)m->from[0];

  // Parameters: a register each (or two), those that were left out are 0.
  static const u8 nothing[2 * GRF_BYTES];
  const u8 *at[12] = {0};
  u8 names[12] = {0};
  u32 given = (m->from_grfs[0] + m->from_grfs[1] - header) / grfs, n = 0;
  const bool cube_layers = s != NULL && s->type == TYPE_CUBE && s->array;
  for (; k->parameters[n] != END && n < COUNT(at); n++) {
    names[n] = k->parameters[n];
    const u32 reg = header + n * grfs;
    if (n >= given) at[n] = nothing;
    else if (reg < m->from_grfs[0]) at[n] = m->from[0] + reg * GRF_BYTES;
    else at[n] = m->from[1] + (reg - m->from_grfs[0]) * GRF_BYTES;
  }
  if (given > n && type == 27)
    say(c, UNKNOWN, "%s: a %s's %s message has %u parameters, and only the first is known here, u: the others are left out", who, t->kind, k->name, given);
  else if (given > n)
    say(c, WRONG, "%s: a %s's %s message has %u parameters, and there are %u at most: the card hangs", who, t->kind, k->name, given, n);
  if (given == 0 && n > 0) {
    say(c, WRONG, "%s: a %s's %s message has no parameters: the card hangs", who, t->kind, k->name);
    return false;
  }

  // What comes back: components that the header doesn't leave out, a register each (or two).
  const u32 h2 = header ? head[2] : 0;
  const u32 back = small_back ? 1 : wide ? 2 : 1;
  u8 wanted[4];
  u32 wanted_n = 0;
  for (u32 i = 0; i < 4; i++)
    if (k->kind == GATHER || !(h2 >> (12 + i) & 1)) wanted[wanted_n++] = (u8)i;
  if (m->to_grfs / back < wanted_n) wanted_n = m->to_grfs / back;

  const bool uses = k->kind == SAMPLE || k->kind == GATHER || k->kind == ASK_LOD;
  struct ask a = {.w = w, .s = s, .kind = k};
  if (uses) {
    const u64 table = header ? user->shader->dynamic + (head[3] & ~31u) : user->shader->samplers;
    if (!sampler_of(w, user->shader, table + which * 16, &a.how)) return false;
  }
  const bool there = s != NULL && s->type != TYPE_NULL && s->type != TYPE_SCRATCH && (s->type != TYPE_BUFFER || k->kind != SAMPLE) &&
                     (s->format != NULL || k->kind == ASK_SIZE);
  if (s != NULL && s->type == TYPE_BUFFER && uses)
    say(c, WRONG, "%s: a %s samples (%s) from a buffer, which can only be read as it is (ld)", who, t->kind, k->name);
  if (there && s->format != NULL) {
    a.format = s->format;
    if (uses && a.how.skips_srgb && s->format->srgb) {
      a.raw = *s->format;
      a.raw.srgb = 0;
      // (One that isn't known by its number, or it would be taken for the other.)
      a.raw.number = 999;
      a.format = &a.raw;
    }
    if (s->type != TYPE_BUFFER && s->format->codec > BC6_7) {
      say(c, WRONG, "%s: a texture of format %s, which this card can't read", who, s->format->name);
      return false;
    }
    if (s->samples > 1 && uses) say(c, WRONG, "%s: a %s samples (%s) from a texture of %u samples, which can only be read as it is", who, t->kind, k->name, s->samples);
    if (s->type != TYPE_BUFFER && k->kind != ASK_SIZE && k->kind != ASK_MCS) sampler_stale(w, t, s, k->name);
  }

  a.quick = there && uses && s->type == TYPE_2D && a.format->codec == PLAIN && s->samples == 1 && s->floats && (s->bytes & (s->bytes - 1)) == 0 && s->bytes <= 16 &&
            !k->compares && !(a.how.reduces && a.how.reduction >= 2) && s->first_level + s->levels <= LEVELS &&
            surface_in_step(s);
  if (a.quick) a.eights = a.format->number == 199 ? 1 : a.format->number == 192 ? 2 : 0;

  // Each lane's parameters, as words: also those of lanes that don't run, for how things change from pixel to pixel.
  u32 p[PARAMETERS][LANES];
  memset(p, 0, sizeof p);
  for (u32 i = 0; i < n; i++) {
    u32 name = names[i];
    if (cube_layers && (name == LOD || name == BIAS) && k->kind == SAMPLE) {
      // (With a cube's number in the lowest 9 bits: pack_lod_and_array_index().)
      for (u32 l = 0; l < lanes; l++) {
        const u32 v = small ? 0 : ((const u32 *)(const void *)at[i])[l];
        p[AI][l] = as_bits((float)(v & 511));
        p[name][l] = v & ~511u;
      }
      continue;
    }
    if (k->kind == SAMPLE && type == 20 && s != NULL && s->array && s->type == TYPE_2D && name == R) name = MLOD_R;
    if (!small && name < OFFUVR4) {
      memcpy(p[name], at[i], lanes * 4);
      continue;
    }
    for (u32 l = 0; l < lanes; l++) {
      u32 v;
      if (small) {
        const u16 x = ((const u16 *)(const void *)at[i])[l];
        const bool number = k->kind == FETCH || k->kind == ASK_SIZE || k->kind == ASK_MCS;
        v = number ? (u32)(i32)(int16_t)x : as_bits(half_to_float(x));
      } else
        v = ((const u32 *)(const void *)at[i])[l];
      switch (name) {
      case BIAS_OFF4:
      case LOD_OFF4: p[name == BIAS_OFF4 ? BIAS : LOD][l] = v & ~0xfffu, p[OFFUVR4][l] = v & 0xfff; break;
      case BIAS_OFF6:
      case LOD_OFF6: p[name == BIAS_OFF6 ? BIAS : LOD][l] = v & ~0xfffu, p[OFFUV6][l] = v & 0xfff; break;
      case OFF4_R: p[OFFUVR4][l] = v >> 12, p[R][l] = as_bits((float)(v & 0xfff)); break;
      case OFF6_R: p[OFFUV6][l] = v >> 12, p[R][l] = as_bits((float)(v & 0xfff)); break;
      case MLOD_R: p[R][l] = as_bits((float)(v & 0x1ff)); break;
      default: p[name][l] = v;
      }
    }
  }

  // One level, and one filter whether it's made larger or smaller: how large it's drawn doesn't matter.
  bool flat = a.quick && k->kind == SAMPLE && s->levels == 1 && a.how.min == a.how.mag && a.how.min <= 1;
  for (u32 i = 0; i < n; i++) flat &= names[i] < OFFUVR4;
  for (u32 l = 0; l < lanes && l < m->width; l++) {
    if (!(m->lanes >> l & 1)) continue;
    union texel out = {.u = {0, 0, 0, 0}};
    bool selects = true;
    const u32 alone = there && s->floats ? as_bits(1) : 1;
    if (there) switch (k->kind) {
      case FETCH: {
        const i32 x = (i32)p[U][l], y = (i32)p[V][l], z = (i32)p[R][l];
        const u32 level = p[LOD][l] + s->first_level, sample = p[SI][l];
        if (s->type == TYPE_BUFFER) {
          u8 bytes[32] = {0};
          if ((u32)x < s->width && s->bytes <= 32) {
            if (!reach_read(&w->reach, s->base + (u64)(u32)x * s->pitch, bytes, s->bytes)) return false;
            texel_decode(s->format, bytes, &out);
          }
        } else if (p[LOD][l] < s->levels && level < LEVELS && sample < s->samples) {
          // (Added as numbers without a sign: they may be anything.)
          const i32 mx = (i32)((u32)x + (u32)bits_with_sign(h2, 8, 4)), my = (i32)((u32)y + (u32)bits_with_sign(h2, 4, 4)),
                    mz = s->type == TYPE_3D ? (i32)((u32)z + (u32)bits_with_sign(h2, 0, 4)) : z;
          if (s->type == TYPE_1D ? !texel(&a, mx, 0, s->array ? (n > 1 && names[1] == V ? y : z) : 0, level, 0, &out) : !texel(&a, mx, my, mz, level, sample, &out))
            return false;
        }
        break;
      }
      case SAMPLE:
      case GATHER:
      case ASK_LOD: {
        struct spot q = {.u = as_float(p[U][l]), .v = as_float(p[V][l]), .r = as_float(p[R][l]), .ref = as_float(p[REF][l])};
        q.move[0] = bits_with_sign(h2, 8, 4);
        q.move[1] = bits_with_sign(h2, 4, 4);
        q.move[2] = bits_with_sign(h2, 0, 4);
        if (flat) {
          q.layer = s->array ? layer_of(s, q.r) : 0;
          if (!level_at(&a, &q, s->first_level, a.how.min == 1, &out)) return false;
          break;
        }
        for (u32 i = 0; i < n; i++) {
          const u32 name = names[i];
          if (name == OFFUVR4 || name == BIAS_OFF4 || name == LOD_OFF4 || name == OFF4_R)
            for (u32 e = 0; e < 3; e++) q.move[e] = bits_with_sign(p[OFFUVR4][l], e * 4, 4);
          if (name == OFFUV6 || name == BIAS_OFF6 || name == LOD_OFF6 || name == OFF6_R)
            for (u32 e = 0; e < 2; e++) q.move[e] = bits_with_sign(p[OFFUV6][l], e * 6, 6);
          if (name == OFFUVR6)
            for (u32 e = 0; e < 3; e++) q.move[e] = bits_with_sign(p[OFFUVR6][l], e * 6, 6);
        }
        float lod = as_float(p[LOD][l]);
        // How much a texel's place changes from one pixel to the next, across and down.
        float grow[2][3] = {{0}};
        bool grows = false;
        const float size[3] = {a.how.texels ? 1 : (float)s->width, a.how.texels ? 1 : (float)s->height, a.how.texels ? 1 : (float)s->depth};
        const u32 axes = s->type == TYPE_1D ? 1 : s->type == TYPE_3D || s->type == TYPE_CUBE ? 3 : 2;
        if (k->implicit) {
          const u32 q0 = l & ~3u;
          static const u8 coordinates[3] = {U, V, R};
          for (u32 i = 0; i < axes; i++) {
            const float o = as_float(p[coordinates[i]][q0]);
            grow[0][i] = as_float(p[coordinates[i]][q0 + 1]) - o;
            grow[1][i] = as_float(p[coordinates[i]][q0 + 2]) - o;
          }
          grows = true;
        } else if (type == 4 || type == 20 || type == 36) {
          static const u8 by[2][3] = {{DUDX, DVDX, DRDX}, {DUDY, DVDY, DRDY}};
          for (u32 e = 0; e < 2; e++)
            for (u32 i = 0; i < axes; i++) grow[e][i] = as_float(p[by[e][i]][l]);
          grows = true;
        }
        if (s->type == TYPE_CUBE) {
          const float d[3] = {q.u, q.v, q.r};
          const u32 face = face_of(d, &q.u, &q.v);
          q.layer = (s->array ? layer_of(s, as_float(p[AI][l])) * 6 : 0) + (i32)face;
          for (u32 e = 0; e < 2 && grows; e++) {
            // (Where the next pixel's direction goes through the same face's plane.)
            const u32 axis = face / 2;
            const float next[3] = {d[0] + grow[e][0], d[1] + grow[e][1], d[2] + grow[e][2]};
            float u = 0, v = 0, m1 = fabsf(next[axis]);
            if (m1 == 0) m1 = 1;
            const float x = next[0] / m1, y = next[1] / m1, z = next[2] / m1;
            u = ((face == 0 ? -z : face == 1 ? z : face == 5 ? -x : x) + 1) / 2;
            v = ((face == 2 ? z : face == 3 ? -z : -y) + 1) / 2;
            grow[e][0] = u - q.u;
            grow[e][1] = v - q.v;
            grow[e][2] = 0;
          }
        } else if (s->type == TYPE_2D)
          q.layer = s->array ? layer_of(s, q.r) : 0;
        else if (s->type == TYPE_1D) {
          q.layer = s->array ? layer_of(s, q.v) : 0;
          q.v = 0;
        }
        u32 probes = 1;
        float along[2] = {0};
        if (grows) {
          float length[2];
          for (u32 e = 0; e < 2; e++) {
            const float x = grow[e][0] * size[0], y = grow[e][1] * size[1], z = s->type == TYPE_3D ? grow[e][2] * size[2] : 0;
            length[e] = x * x + y * y + z * z;
          }
          const u32 major = length[1] > length[0];
          float longest = length[major];
          if (a.how.min == 2 && s->type != TYPE_3D) {
            // Several samples along the longer way, and a level by the shorter one.
            const float ratio = sqrtf(length[major] / (length[!major] > 1e-12f ? length[!major] : 1e-12f));
            const float many = ceilf(ratio < (float)a.how.most_probes ? ratio : (float)a.how.most_probes);
            if (many > 1 && longest > 1) {
              probes = (u32)many;
              longest /= many * many;
              along[0] = grow[major][0];
              along[1] = grow[major][1];
            }
          }
          lod = longest > 0 ? 0.5f * log2f(longest) : -100;
          if (lod != lod) lod = 0;
          for (u32 i = 0; i < n; i++)
            if (names[i] == BIAS || names[i] == BIAS_OFF4 || names[i] == BIAS_OFF6) lod += as_float(p[BIAS][l]);
        }
        const float free = lod + a.how.bias;
        float held = free < a.how.low ? a.how.low : free > a.how.high ? a.how.high : free;
        if (free != free) held = a.how.low;
        if (held < s->least_level) held = s->least_level;
        for (u32 i = 0; i < n; i++)
          if (names[i] == MLOD && held < as_float(p[MLOD][l])) held = as_float(p[MLOD][l]);
        if (k->kind == ASK_LOD) {
          const float last = (float)(s->levels - 1);
          out.f[0] = a.how.mip == 0 ? 0 : held < 0 ? 0 : held > last ? last : held;
          if (a.how.mip == 1) out.f[0] = rintf(out.f[0]);
          out.f[1] = free;
          selects = false;
          break;
        }
        if (k->kind == GATHER) {
          // One component of the four texels that would be between, the lower left one first, against the clock.
          const float last = (float)(s->levels - 1);
          const u32 level = (u32)(k->implicit || names[0] == LOD || names[0] == LOD_OFF6 || names[1] == LOD || names[1] == LOD_OFF6
                                      ? held > 0 ? (held < last ? rintf(held) : last) : 0
                                      : 0) +
                            s->first_level;
          const u32 one = s->select[k->compares ? 0 : FIELD(h2, 17, 16)];
          static const i32 around[4][2] = {{0, 1}, {1, 1}, {1, 0}, {0, 0}};
          const i32 wx = (i32)minified(s->width, level), wy = (i32)minified(s->height, level);
          const i32 bx = lower_left((double)q.u * (a.how.texels ? 1 : wx), q.move[0]), by = lower_left((double)q.v * (a.how.texels ? 1 : wy), q.move[1]);
          for (u32 i = 0; i < 4; i++) {
            union texel e;
            const i32 x = (i32)((u32)bx + (u32)around[i][0]), y = (i32)((u32)by + (u32)around[i][1]);
            if (s->type == TYPE_CUBE ? !cube_texel(&a, x, y, q.layer, level, &e)
                                     : !texel(&a, wrapped(a.how.wrap[0], x, wx), wrapped(a.how.wrap[1], y, wy), q.layer, level, 0, &e))
              return false;
            out.u[i] = one >= 4 ? e.u[one - 4] : one == 1 ? alone : 0;
            if (k->compares) out.f[i] = compared(a.how.shadow, e.f[0], q.ref);
          }
          selects = false;
          break;
        }
        if (probes == 1) {
          if (!sampled(&a, &q, held, &out)) return false;
        } else {
          float sum[4] = {0};
          for (u32 i = 0; i < probes; i++) {
            const float part = ((float)i + 0.5f) / (float)probes - 0.5f;
            struct spot e = q;
            e.u += along[0] * part;
            e.v += along[1] * part;
            union texel one;
            if (!sampled(&a, &e, held, &one)) return false;
            for (int x = 0; x < 4; x++) sum[x] += one.f[x] / (float)probes;
          }
          memcpy(&out, sum, 16);
        }
        break;
      }
      case ASK_SIZE: {
        const u32 level = p[LOD][l] + s->first_level;
        selects = false;
        out.u[3] = s->type == TYPE_BUFFER ? 1 : s->levels;
        if (p[LOD][l] >= s->levels && s->type != TYPE_BUFFER) break;
        out.u[0] = s->type == TYPE_BUFFER ? s->width : minified(s->width, level);
        out.u[1] = s->type == TYPE_BUFFER ? 0 : s->type == TYPE_1D ? (s->array ? s->layers : 0) : minified(s->height, level);
        out.u[2] = s->type == TYPE_3D ? minified(s->depth, level) : s->array && s->type != TYPE_1D ? s->layers : 0;
        break;
      }
      case ASK_SAMPLES:
        selects = false;
        out.u[0] = s->samples;
        break;
      case ASK_MCS: {
        // Which plane each sample's color is in: all in their own. (Where that isn't kept there's nothing to be read.)
        selects = false;
        if (s->aux != 2) break;
        out.u[0] = s->samples == 2 ? 2 : s->samples == 4 ? 0xe4 : s->samples == 8 ? 0xfac688 : 0x76543210;
        out.u[1] = s->samples == 16 ? 0xfedcba98 : 0;
        break;
      }
      }
    if (selects && there && !s->plain) {
      const union texel was = out;
      for (u32 i = 0; i < 4; i++) out.u[i] = s->select[i] >= 4 ? was.u[s->select[i] - 4] : s->select[i] == 1 ? alone : 0;
      if (k->compares) out = was;
    }
    for (u32 i = 0; i < wanted_n; i++) {
      const u32 v = out.u[wanted[i]];
      if (small_back) {
        const bool number = there && !s->floats;
        ((u16 *)(void *)(m->to + i * GRF_BYTES))[l] = number ? (u16)v : float_to_half(as_float(v));
      } else
        ((u32 *)(void *)(m->to + i * back * GRF_BYTES))[l] = v;
    }
  }
  // (The mask of texels that aren't there, of sparse textures: all are.)
  if (h2 >> 23 & 1 && m->to_grfs > wanted_n * back) memset(m->to + (m->to_grfs - 1) * GRF_BYTES, 0xff, 4);
  return !w->reach.faulted;
}

bool sampler_slow(struct card *c, struct thread *t, const struct message *m) {
  const struct surface *s;
  return surface_asked(c, t, m, &s) && sampler_one_by_one(c, t, m, s);
}
bool sampler_message(struct card *c, struct thread *t, const struct message *m) {
  const struct surface *s;
#ifdef __x86_64__
  static int newer = -1;
  if (newer < 0) newer = __builtin_cpu_supports("x86-64-v3") != 0;
  bool good;
  if (newer) {
    const struct user *user = t->of;
    // (Most often it's one that's known.)
    s = surface_seen(user->w, user->shader, m, m->descriptor & 255);
    if (s != NULL && sampler_lanes(c, t, m, s, &good)) return good;
    if (s == NULL) {
      if (!surface_asked(c, t, m, &s)) return false;
      if (s != NULL && sampler_lanes(c, t, m, s, &good)) return good;
      return sampler_one_by_one(c, t, m, s);
    }
  }
#endif
  return surface_asked(c, t, m, &s) && sampler_one_by_one(c, t, m, s);
}

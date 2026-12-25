// Primitives to pixels: clipped, set up, and gone through a tile of the screen
// at a time, by several of the host's threads: each tile is one's alone, and
// has the primitives in their order, so what's blended comes out right.
#include "render_draw.h"
#include <math.h>
#include <stdlib.h>

/** Places are in 1/256 of a pixel. */
enum { SUB = 256 };
static const u32 HEADER_LAYER = 1, HEADER_VIEWPORT = 2, HEADER_SIZE = 3, POSITION = 4, DISTANCES = 8;

static const u32 *corner_words(const struct draw *d, u32 v) { return (const u32 *)(void *)(d->urb + d->urb_at + v * d->urb_entry); }

void raster_state(struct draw *d) {
  const u32 *sbe = d->sbe;
  const bool swizzles = on(sbe, SBE_AttributeSwizzleEnable);
  const u32 flat = (u32)get(sbe, SBE_ConstantInterpolationEnable);
  const u32 number_at = (u32)get(sbe, SBE_PrimitiveIDOverrideAttributeSelect), number_of = FIELD(sbe[1], 19, 16);
  for (u32 back = 0; back < 2; back++)
    for (u32 i = 0; i < d->attributes; i++) {
      u32 slot = i, constant = 0, overridden = 0;
      if (swizzles && i < 16) {
        const u32 a = d->swizzle[1 + i / 2] >> i % 2 * 16 & 0xffff;
        slot = (u32)get(&a, ATT_SourceAttribute);
        const u32 how = (u32)get(&a, ATT_SwizzleSelect);
        // (Two colors, one after the other, for the front and the back.)
        if ((how & 1) && back) slot++;
        overridden = FIELD(a, 15, 12);
        constant = (u32)get(&a, ATT_ConstantSource);
      }
      if (i == number_at && number_of != 0) {
        overridden = number_of;
        constant = 3;
      }
      const u32 word = (d->first_slot + slot) * 4;
      d->origins[back][i] = (struct origin){.word = (u16)word, .there = (word + 4) * 4 <= d->urb_entry, .flat = flat >> i & 1, .overridden = (u8)overridden,
                                            .constant = (u8)constant};
    }
}
/** The values pixels get between corners: for each component one at the first corner, and what two shares add to it. */
static void attributes(struct draw *d, const u32 *const *v, u32 corners, u32 provoking, const struct prim *p, bool point, float (*to)[16]) {
  const u32 *sbe = d->sbe;
  const u32 sprites = point ? (u32)get(sbe, SBE_PointSpriteTextureCoordinateEnable) : 0;
  // (Five components in each register, of three numbers.)
  float *three = to[0];
  u32 in_register = 0;
  for (u32 i = 0; i < d->attributes; i++) {
    const struct origin *const s = &d->origins[p->back][i];
    const float *const a = (const float *)(const void *)(v[0] + s->word), *const b = corners < 2 ? a : (const float *)(const void *)(v[1] + s->word),
                *const c = corners < 3 ? a : (const float *)(const void *)(v[2] + s->word);
    // Most are of three corners, and nothing else.
    const bool usual = corners == 3 && s->there && !s->flat && s->overridden == 0 && !(sprites >> i & 1);
    for (u32 k = 0; k < d->parts[i]; k++) {
      if (usual) {
        three[0] = a[k];
        three[1] = b[k] - a[k];
        three[2] = c[k] - a[k];
      } else {
        three[0] = three[1] = three[2] = 0;
        if (s->overridden >> k & 1) three[0] = s->constant == 3 ? as_float(p->id) : s->constant == 2 || (s->constant == 1 && k == 3) ? 1 : 0;
        else if (sprites >> i & 1) {
          const bool upwards = on(sbe, SBE_PointSpriteTextureCoordinateOrigin);
          three[0] = k == 3 || (k == 1 && upwards) ? 1 : 0;
          if (k == 0) three[1] = 1;
          if (k == 1) three[2] = upwards ? -1 : 1;
        } else if (!s->there) three[0] = 0;
        else if (s->flat || corners == 1) memcpy(&three[0], &v[provoking][s->word + k], 4);
        else {
          three[0] = a[k];
          three[1] = b[k] - a[k];
          if (corners == 3) three[2] = c[k] - a[k];
        }
      }
      three += 3;
      if (++in_register == 5) {
        in_register = 0;
        three++;
      }
    }
  }
}

/** The same for a point at a triangle's corner, of which it has these parts: its attributes don't change over it, but for a sprite's. */
static void attributes_at(const struct draw *d, const double *part, float (*setup)[16]) {
  const u32 sprites = (u32)get(d->sbe, SBE_PointSpriteTextureCoordinateEnable);
  float *three = setup[0];
  u32 in_register = 0;
  for (u32 i = 0; i < d->attributes; i++)
    for (u32 k = 0; k < d->parts[i]; k++, three += 3) {
      if (!(sprites >> i & 1) && (three[1] != 0 || three[2] != 0)) {
        three[0] = (float)(three[0] + three[1] * part[1] + three[2] * part[2]);
        three[1] = three[2] = 0;
      }
      if (++in_register < 5) continue;
      in_register = 0;
      three++;
    }
}

/** Makes edges of a polygon's corners, which go either way round. false: it has no inside. */
static bool polygon(struct prim *p, const i64 (*at)[2], u32 n) {
  i64 area = 0;
  for (u32 i = 0; i < n; i++) {
    const u32 k = (i + 1) % n;
    area += (at[i][0] - at[0][0]) * (at[k][1] - at[0][1]) - (at[k][0] - at[0][0]) * (at[i][1] - at[0][1]);
  }
  if (area == 0) return false;
  i64 low[2] = {at[0][0], at[0][1]}, high[2] = {at[0][0], at[0][1]};
  p->edges = 0;
  for (u32 i = 0; i < n; i++) {
    const i64 *from = at[i], *to = at[(i + 1) % n];
    for (int k = 0; k < 2; k++) {
      if (from[k] < low[k]) low[k] = from[k];
      if (from[k] > high[k]) high[k] = from[k];
    }
    i64 a = -(to[1] - from[1]), b = to[0] - from[0];
    if (a == 0 && b == 0) continue;
    if (area < 0) a = -a, b = -b;
    // An edge's own points are inside if it's a left one, or a top one that's level: each belongs to one of two neighbours.
    const bool takes = a > 0 || (a == 0 && b > 0);
    p->edge[p->edges].a = a;
    p->edge[p->edges].b = b;
    p->edge[p->edges++].c = -(a * from[0] + b * from[1]) - (takes ? 0 : 1);
  }
  // (Pixels whose any place may be inside.)
  p->x0 = (i32)(low[0] >> 8);
  p->y0 = (i32)(low[1] >> 8);
  p->x1 = (i32)(high[0] >> 8) + 1;
  p->y1 = (i32)(high[1] >> 8) + 1;
  return true;
}
/** What can be seen of it, by the viewport, the scissor and the drawing rectangle. false: nothing. */
static bool cut(const struct draw *d, struct prim *p) {
  const float *vp = d->viewports[p->viewport];
  const i32 *s = d->scissors[p->viewport], *r = d->rectangle;
  // (The viewport's ends are pixels that are in it: so the state has them.)
  const float ends[4] = {vp[12], vp[14], vp[13], vp[15]};
  i32 box[4];
  // (One that's no number is as one that's far to the left.)
  for (int i = 0; i < 4; i++) box[i] = ends[i] > 32768 ? 32768 : ends[i] >= -32768 ? (i32)floorf(ends[i]) + (i >= 2) : -32768;
  if (!d->transforms) box[0] = box[1] = 0, box[2] = box[3] = 32768;
  const i32 x0 = s[0] > r[0] ? s[0] : r[0], y0 = s[1] > r[1] ? s[1] : r[1], x1 = s[2] < r[2] ? s[2] : r[2], y1 = s[3] < r[3] ? s[3] : r[3];
  if (box[0] < x0) box[0] = x0;
  if (box[1] < y0) box[1] = y0;
  if (box[2] > x1) box[2] = x1;
  if (box[3] > y1) box[3] = y1;
  if (p->x0 < box[0]) p->x0 = box[0];
  if (p->y0 < box[1]) p->y0 = box[1];
  if (p->x1 > box[2]) p->x1 = box[2];
  if (p->y1 > box[3]) p->y1 = box[3];
  return p->x0 < p->x1 && p->y0 < p->y1;
}

/** A corner in space, once it's transformed but not divided: x, y and w in pixels. */
struct place {
  double x, y, z, w;
};
/** Each corner's share over the screen (b / w), by three corners' places: Olano and Greer's way, which needs no clipping. */
static bool shares(struct prim *p, const struct place *v) {
  const double det = v[0].x * (v[1].y * v[2].w - v[2].y * v[1].w) - v[0].y * (v[1].x * v[2].w - v[2].x * v[1].w) +
                     v[0].w * (v[1].x * v[2].y - v[2].x * v[1].y);
  if (det == 0 || det != det) return false;
  for (u32 i = 0; i < 3; i++) {
    const struct place *a = &v[(i + 1) % 3], *b = &v[(i + 2) % 3];
    p->share[i].a = (a->y * b->w - a->w * b->y) / det;
    p->share[i].b = (a->w * b->x - a->x * b->w) / det;
    p->share[i].c = (a->x * b->y - a->y * b->x) / det;
    p->w[i] = v[i].w;
  }
  p->z.a = p->z.b = p->z.c = 0;
  for (u32 i = 0; i < 3; i++) {
    p->z.a += p->share[i].a * v[i].z;
    p->z.b += p->share[i].b * v[i].z;
    p->z.c += p->share[i].c * v[i].z;
  }
  return true;
}
/** In 1/256 of a pixel; the rasterizer has room for that much (PRM, "Vertex XY Clamping and Quantization"). */
static i64 fixed(double x) { return (i64)llrint((x < 32767 ? x >= -32768 ? x : -32768 : 32767) * SUB); }

/** What a triangle's depth is moved by (Direct3D's depth bias, by 3DSTATE_RASTER). */
static double depth_offset(const struct draw *d, const struct prim *p, bool enabled, const struct place *v) {
  if (!enabled) return 0;
  const float constant = real(d->raster, RAS_GlobalDepthOffsetConstant), scale = real(d->raster, RAS_GlobalDepthOffsetScale),
              clamp = real(d->raster, RAS_GlobalDepthOffsetClamp);
  const double slope = fmax(fabs(p->z.a), fabs(p->z.b));
  double unit = 0x1p-24;
  if (d->depth.there && d->depth.s.format->number == 266) unit = 0x1p-16;
  else if (!d->depth.there || d->depth.s.format->number == 216) {
    // Floats' smallest step where the depth is largest.
    double most_z = 0;
    for (u32 i = 0; i < 3; i++) most_z = fmax(most_z, fabs(v[i].z / v[i].w));
    int e;
    frexp(most_z, &e);
    unit = ldexp(1, e - 24);
  }
  const double by = constant * unit + scale * slope;
  return (clamp > 0 && by > clamp) || (clamp < 0 && by < clamp) ? clamp : by;
}

/** Whether a place, in 1/256, is in some pixel's diamond, which is what's nearer to its middle than half a pixel, across and down together. */
static bool in_diamond(const i64 *at, u32 along, i64 *middle) {
  // (The two lower edges belong to it, with the lowest corner, and for steep lines the right one: that one's in the next pixel's square.)
  for (u32 k = 0; k < 3; k++) {
    const i64 x = ((at[0] >> 8) - (k == 1)) * SUB + SUB / 2, y = ((at[1] >> 8) - (k == 2)) * SUB + SUB / 2;
    const i64 right = at[0] - x, down = at[1] - y, far = llabs(right) + llabs(down);
    if (far > SUB / 2 || (far == SUB / 2 && down <= 0 && !(down == 0 && right > 0 && along == 1))) continue;
    *middle = along == 0 ? x : y;
    return true;
  }
  return false;
}
/**
 * Edges of the thinnest line there is: of pixels whose diamonds it leaves (PRM, "Zero-Width (Cosmetic) Line Rasterization"). In each column of
 * pixels, or row if it's steep, that's the one whose middle is nearest to it. Only where it begins and ends the diamonds matter: a pixel is drawn
 * if the line begins in its diamond, though past its middle, and isn't if it ends in there, but for the last one of all, if that's asked for.
 */
static bool thin(struct prim *p, const i64 (*at)[2], bool last) {
  const i64 across = at[1][0] - at[0][0], down = at[1][1] - at[0][1];
  const u32 m = llabs(across) >= llabs(down) ? 0 : 1;
  const bool up = at[1][m] > at[0][m];
  i64 from = at[0][m], to = at[1][m], middle;
  if (in_diamond(at[0], m, &middle) && (from < middle) != up) from = middle;
  if (in_diamond(at[1], m, &middle)) {
    if (last) middle += up ? 1 : -1;
    if (last ? (to < middle) == up : (to > middle) == up) to = middle;
  }
  // (Middles from `low` up to but without `high`.)
  const i64 low = up ? from : to + 1, high = up ? to : from + 1;
  if (low >= high) return false;
  const i64 whole = llabs(m == 0 ? across : down), turn = m == 0 ? down : across, by = up ? turn : -turn;
  const i64 c = by * at[0][m] - whole * at[0][1 - m];
  // Its ends, and what's half a pixel beside it: the upper or left one of two pixels it's between.
  const i64 edge[4][3] = {{1, 0, -low}, {-1, 0, high - 1}, {-by, whole, whole * (SUB / 2) + c}, {by, -whole, whole * (SUB / 2) - c - 1}};
  for (u32 i = 0; i < 4; i++) p->edge[i].a = edge[i][m], p->edge[i].b = edge[i][1 - m], p->edge[i].c = edge[i][2];
  p->edges = 4;
  // (Moved by half a pixel at most to a middle, and as wide.)
  i32 box[2][2];
  box[0][m] = (i32)(low >> 8), box[1][m] = (i32)((high - 1) >> 8) + 1;
  const i64 a = at[0][1 - m], b = at[1][1 - m];
  box[0][1 - m] = (i32)(((a < b ? a : b) - SUB) >> 8), box[1][1 - m] = (i32)(((a > b ? a : b) + SUB) >> 8) + 1;
  p->x0 = box[0][0], p->y0 = box[0][1], p->x1 = box[1][0], p->y1 = box[1][1];
  return true;
}
static bool line(struct draw *d, struct prim *p, const struct place *v, bool last) {
  double x0 = v[0].x / v[0].w, y0 = v[0].y / v[0].w, x1 = v[1].x / v[1].w, y1 = v[1].y / v[1].w;
  double width = real(d->sf, SF_LineWidth);
  const double dx = x1 - x0, dy = y1 - y0, length = hypot(dx, dy);
  if (!(length > 0)) return false;
  if (d->lines_wide && width == 0) {
    say(d->x->c, WRONG, "%s: a line of width 0, which there isn't with multisample rasterization (3DSTATE_SF): it's drawn as one of width 1",
        d->x->job.who);
    width = 1;
  }
  if (width == 0) {
    if (!thin(p, (const i64[2][2]){{fixed(x0), fixed(y0)}, {fixed(x1), fixed(y1)}}, last && on(d->sf, SF_LastPixelEnable))) return false;
  } else {
    // By multisampling's rules it's a rectangle; else it's as wide as that along the axis it's nearer to being across.
    double sx, sy;
    if (d->lines_wide) sx = -dy / length * width / 2, sy = dx / length * width / 2;
    else if (fabs(dx) >= fabs(dy)) sx = 0, sy = width / 2;
    else sx = width / 2, sy = 0;
    const i64 at[4][2] = {{fixed(x0 + sx), fixed(y0 + sy)}, {fixed(x1 + sx), fixed(y1 + sy)}, {fixed(x1 - sx), fixed(y1 - sy)},
                          {fixed(x0 - sx), fixed(y0 - sy)}};
    if (!polygon(p, at, 4)) return false;
  }
  // How far along it a place is.
  const struct plane t = {dx / (length * length), dy / (length * length), -(x0 * dx + y0 * dy) / (length * length)};
  p->share[1] = (struct plane){t.a / v[1].w, t.b / v[1].w, t.c / v[1].w};
  p->share[0] = (struct plane){-t.a / v[0].w, -t.b / v[0].w, (1 - t.c) / v[0].w};
  p->share[2] = (struct plane){0, 0, 0};
  p->w[0] = v[0].w;
  p->w[1] = v[1].w;
  p->w[2] = 1;
  const double z0 = v[0].z / v[0].w, z1 = v[1].z / v[1].w;
  p->z = (struct plane){t.a * (z1 - z0), t.b * (z1 - z0), t.c * (z1 - z0) + z0};
  return true;
}
/** Makes the shares of a line's two ends those of the corners that each end is so much of. */
static void shares_of_ends(struct prim *p, const double *first, const double *second, const struct place *v, u32 corners) {
  const struct plane a = p->share[0], b = p->share[1];
  for (u32 c = 0; c < corners; c++) {
    p->share[c] = (struct plane){a.a * first[c] + b.a * second[c], a.b * first[c] + b.b * second[c], a.c * first[c] + b.c * second[c]};
    p->w[c] = v[c].w;
  }
}
static bool point(struct draw *d, struct prim *p, const struct place *v, double size) {
  if (on(d->sf, SF_PointWidthSource)) size = real(d->sf, SF_PointWidth);
  else {
    const double low = real(d->clip, CLIP_MinimumPointWidth), high = real(d->clip, CLIP_MaximumPointWidth);
    if (!(size >= low)) size = low;
    if (size > high) size = high;
  }
  if (!(size > 0)) return false;
  const double x = v[0].x / v[0].w, y = v[0].y / v[0].w, h = size / 2, w = v[0].w;
  // (By OpenGL's rule the right edge's own places are in it, and not the left one's: as if both were a little further.)
  const i64 on_by = on(d->wm, WM_PointRasterizationRule), left = fixed(x - h) + on_by, right = fixed(x + h) + on_by, top = fixed(y - h), bottom = fixed(y + h);
  const i64 at[4][2] = {{left, top}, {right, top}, {right, bottom}, {left, bottom}};
  if (!polygon(p, at, 4)) return false;
  // (The second and third corner's shares are how far across and down it a place is.)
  p->share[1] = (struct plane){1 / size / w, 0, (h - x) / size / w};
  p->share[2] = (struct plane){0, 1 / size / w, (h - y) / size / w};
  p->share[0] = (struct plane){-p->share[1].a, -p->share[2].b, 1 / w - p->share[1].c - p->share[2].c};
  p->w[0] = p->w[1] = p->w[2] = w;
  p->z = (struct plane){0, 0, v[0].z / w};
  return true;
}

u32 raster_set_up(struct worker *w, struct draw *d, u32 which, u32 slot) {
  const u32 corners = d->batch.one[which].corners, provoking = d->batch.one[which].provoking;
  const bool rectangle = d->batch.one[which].rectangle;
  const u32 *v[3] = {0};
  float at[3][4];
  for (u32 i = 0; i < corners; i++) {
    v[i] = corner_words(d, d->batch.one[which].v[i]);
    memcpy(at[i], &v[i][POSITION], 16);
    // What isn't a number is nowhere.
    for (int k = 0; k < 4; k++)
      if (at[i][k] != at[i][k]) return 0;
  }
  struct prim *p = &d->batch.prims[slot];
  p->back = false;
  p->setup = d->batch.setup[slot];
  p->id = d->batch.one[which].id;
  // (By the first vertex, whichever has what's flat: PRM, "VPIndex/RTAIndex Selection".)
  p->layer = on(d->clip, CLIP_ForceZeroRTAIndexEnable) ? 0 : v[0][HEADER_LAYER] & 0x7ff;
  p->viewport = v[0][HEADER_VIEWPORT];
  if (p->viewport > get(d->clip, CLIP_MaximumVPIndex)) p->viewport = 0;
  const float *vp = d->viewports[p->viewport];
  p->z_low = d->depths[p->viewport][0];
  p->z_high = d->depths[p->viewport][1];
  w->count.clipped_in++;

  // Clipping: by how far inside of each plane each corner is.
  const bool clips = on(d->clip, CLIP_ClipEnable) && !rectangle && get(d->clip, CLIP_ClipMode) != 4;
  if (on(d->clip, CLIP_ClipEnable) && get(d->clip, CLIP_ClipMode) == 3) return 0;
  float inside[16][3];
  u32 planes = 0, needed = 0;
  if (clips) {
    const bool gl = !on(d->clip, CLIP_APIMode);
    // (How far from the middle the rasterizer can count; what's drawn ends at the viewport's edges all the same.)
    const bool guard = on(d->clip, CLIP_GuardbandClipTestEnable);
    const float gx0 = guard ? vp[8] : -1, gx1 = guard ? vp[9] : 1, gy0 = guard ? vp[10] : -1, gy1 = guard ? vp[11] : 1;
    // Most are inside of all of them, which is asked at once.
    const bool near = on(d->raster, RAS_ViewportZNearClipTestEnable), away = on(d->raster, RAS_ViewportZFarClipTestEnable),
               sides = guard || on(d->clip, CLIP_ViewportXYClipTestEnable);
    bool good = d->fast && corners == 3 && (d->clip_planes | d->cull_planes) == 0;
    for (u32 i = 0; good && i < 3; i++) {
      const float x = at[i][0], y = at[i][1], z = at[i][2], far = at[i][3];
      good = (far - 1e-7f >= 0) & (!near | ((gl ? z + far : z) >= 0)) & (!away | (far - z >= 0)) &
             (!sides | ((x - gx0 * far >= 0) & (gx1 * far - x >= 0) & (y - gy0 * far >= 0) & (gy1 * far - y >= 0)));
    }
    for (u32 k = 0; k < 7 && !good; k++) {
      if (k == 1 && !near) continue;
      if (k == 2 && !away) continue;
      if (k > 2 && (corners == 1 || !sides)) continue;
      for (u32 i = 0; i < corners; i++) {
        const float x = at[i][0], y = at[i][1], z = at[i][2], far = at[i][3];
        inside[planes][i] = k == 0   ? far - 1e-7f
                            : k == 1 ? (gl ? z + far : z)
                            : k == 2 ? far - z
                            : k == 3 ? x - gx0 * far
                            : k == 4 ? gx1 * far - x
                            : k == 5 ? y - gy0 * far
                                     : gy1 * far - y;
      }
      planes++;
    }
    for (u32 k = 0; k < 8 && !good; k++) {
      if (!((d->clip_planes | d->cull_planes) >> k & 1)) continue;
      u32 out = 0;
      for (u32 i = 0; i < corners; i++) {
        inside[planes][i] = as_float(v[i][DISTANCES + k]);
        out += !(inside[planes][i] >= 0);
      }
      if ((d->cull_planes >> k & 1) && out == corners) return 0;
      if (d->clip_planes >> k & 1) planes++;
    }
    for (u32 k = 0; k < planes; k++) {
      u32 out = 0;
      for (u32 i = 0; i < corners; i++) out += !(inside[k][i] >= 0);
      if (out == corners) return 0;
      if (out > 0) needed |= 1u << k;
    }
  }
  if (corners == 1 && needed != 0) return 0;

  // To the screen, but not divided by w yet.
  struct place place[3];
  for (u32 i = 0; i < corners; i++) {
    const double far = d->divides ? at[i][3] : 1;
    place[i].w = far;
    place[i].x = d->transforms ? (double)at[i][0] * vp[0] + vp[3] * far : at[i][0];
    place[i].y = d->transforms ? (double)at[i][1] * vp[1] + vp[4] * far : at[i][1];
    place[i].z = d->transforms ? (double)at[i][2] * vp[2] + vp[5] * far : at[i][2];
    if (far == 0 && !clips) return 0;
  }
  if (corners == 1) {
    if (!point(d, p, place, as_float(v[0][HEADER_SIZE]))) return 0;
  } else if (corners == 2) {
    // (Its ends are moved in to where it's cut.)
    double t0 = 0, t1 = 1;
    for (u32 k = 0; k < planes; k++) {
      if (!(needed >> k & 1)) continue;
      const double a = inside[k][0], b = inside[k][1], t = a / (a - b);
      if (a < 0) t0 = fmax(t0, t);
      else t1 = fmin(t1, t);
    }
    if (t0 >= t1) return 0;
    const struct place ends[2] = {place[0], place[1]};
    for (int i = 0; i < 2; i++) {
      const double t = i == 0 ? t0 : t1;
      if (t == i) continue;
      place[i] = (struct place){ends[0].x + (ends[1].x - ends[0].x) * t, ends[0].y + (ends[1].y - ends[0].y) * t,
                                ends[0].z + (ends[1].z - ends[0].z) * t, ends[0].w + (ends[1].w - ends[0].w) * t};
    }
    if (!line(d, p, place, d->batch.one[which].last)) return 0;
    // (Attributes are the whole one's.)
    if (t0 > 0 || t1 < 1) shares_of_ends(p, (const double[2]){1 - t0, t0}, (const double[2]){1 - t1, t1}, ends, 2);
  } else {
    // One that isn't cut, whose corners are somewhere: whether it's seen is known before anything is made of it.
    const u32 cull = (u32)get(d->raster, RAS_CullMode);
    const u32 fills[2] = {(u32)get(d->raster, RAS_FrontFaceFillMode), (u32)get(d->raster, RAS_BackFaceFillMode)};
    i64 grid[EDGES + 2][2];
    bool somewhere = d->fast && needed == 0 && !rectangle && (fills[0] | fills[1]) == 0;
    if (somewhere) {
      double x[3], y[3];
      for (u32 i = 0; i < 3; i++) {
        somewhere &= place[i].x - place[i].x == 0 && place[i].y - place[i].y == 0 && place[i].w - place[i].w == 0;
        grid[i][0] = fixed(place[i].x / place[i].w), grid[i][1] = fixed(place[i].y / place[i].w);
        x[i] = (double)grid[i][0], y[i] = (double)grid[i][1];
      }
      const double area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
      const bool back = ((area > 0) != d->batch.one[which].odd) == on(d->raster, RAS_FrontWinding);
      if (somewhere && (area == 0 || cull == 0 || (cull == 2 && !back) || (cull == 3 && back))) return 0;
    }
    // (One without an inside has an outline all the same.)
    const bool has_plane = shares(p, place);
    if (!has_plane) {
      if (rectangle || fills[1] == 0) return 0;
      p->z = (struct plane){0, 0, 0};
    }
    // Its corners, by the shares they have of the three it's of; and which edges from there on are only between it and others of its polygon.
    u32 n = rectangle ? 4 : 3;
    double shape[EDGES + 2][3];
    bool inner[EDGES + 2];
    for (u32 i = 0; i < 4; i++) inner[i] = d->batch.one[which].inner >> i & 1;
    if (!somewhere) memcpy(shape, (const double[4][3]){{1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, -1, 1}}, 12 * sizeof(double));
    for (u32 k = 0; k < planes && n > 0; k++) {
      if (!(needed >> k & 1)) continue;
      double next[EDGES + 2][3];
      bool next_inner[EDGES + 2];
      u32 m = 0;
      for (u32 i = 0; i < n && m + 2 <= EDGES; i++) {
        const double *a = shape[i], *b = shape[(i + 1) % n];
        const double fa = a[0] * inside[k][0] + a[1] * inside[k][1] + a[2] * inside[k][2];
        const double fb = b[0] * inside[k][0] + b[1] * inside[k][1] + b[2] * inside[k][2];
        if (fa >= 0) {
          next_inner[m] = inner[i];
          memcpy(next[m++], a, sizeof next[0]);
        }
        if ((fa >= 0) != (fb >= 0)) {
          // (From the inner one on, so that the triangle on the other side has the same.)
          const double *in = fa >= 0 ? a : b, *out = fa >= 0 ? b : a;
          const double fi = fa >= 0 ? fa : fb, fo = fa >= 0 ? fb : fa, t = fi / (fi - fo);
          for (int c = 0; c < 3; c++) next[m][c] = in[c] + (out[c] - in[c]) * t;
          // (From where it's cut on it's an edge as others are.)
          next_inner[m++] = fa < 0 && inner[i];
        }
      }
      n = m;
      memcpy(shape, next, n * sizeof shape[0]);
      memcpy(inner, next_inner, n * sizeof inner[0]);
    }
    if (n < 3) return 0;
    for (u32 i = 0; i < n && !somewhere; i++) {
      double x = 0, y = 0, far = 0;
      for (int c = 0; c < 3; c++) {
        x += shape[i][c] * place[c].x;
        y += shape[i][c] * place[c].y;
        far += shape[i][c] * place[c].w;
      }
      // (Cut by a distance that's infinite, say: such a corner is nowhere, as one is that begins so.)
      x /= far, y /= far;
      if (x != x || y != y) return 0;
      grid[i][0] = fixed(x);
      grid[i][1] = fixed(y);
    }
    // Which side is seen: by the way round its corners go on the screen, where y goes down.
    double area = 0;
    for (u32 i = 0; i < n; i++) {
      const u32 k = (i + 1) % n;
      area += (double)(grid[i][0] - grid[0][0]) * (double)(grid[k][1] - grid[0][1]) - (double)(grid[k][0] - grid[0][0]) * (double)(grid[i][1] - grid[0][1]);
    }
    // (Without an inside it's seen from behind.)
    if (area == 0 && (rectangle || fills[1] == 0)) return 0;
    const bool clockwise = (area > 0) != d->batch.one[which].odd;
    p->back = !rectangle && (area == 0 || clockwise == on(d->raster, RAS_FrontWinding));
    if (!rectangle && (cull == 0 || (cull == 2 && !p->back) || (cull == 3 && p->back))) return 0;
    const u32 fill = rectangle ? 0 : fills[p->back];
    if (fill == 0) {
      if (!has_plane || !polygon(p, (const i64(*)[2])grid, n)) return 0;
      p->z.c += depth_offset(d, p, on(d->raster, RAS_GlobalDepthOffsetEnableSolid), place);
    } else {
      // Its outline or its corners: lines and points as any others, but that what's flat, its number and its side are the triangle's.
      const double by = depth_offset(d, p, on(d->raster, fill == 1 ? RAS_GlobalDepthOffsetEnableWireframe : RAS_GlobalDepthOffsetEnablePoint), place);
      const struct prim whole_one = *p;
      float setup[SETUP][16];
      attributes(d, v, corners, provoking, p, fill == 2, setup);
      u32 out = 0;
      for (u32 i = 0; i < n; i++) {
        if (inner[i]) continue;
        const double *const parts[2] = {shape[i], shape[(i + 1) % n]};
        struct place ends[2] = {{0}};
        double size = 0;
        for (u32 c = 0; c < 3; c++) {
          for (u32 e = 0; e < 2; e++) {
            ends[e].x += parts[e][c] * place[c].x, ends[e].y += parts[e][c] * place[c].y;
            ends[e].z += parts[e][c] * place[c].z, ends[e].w += parts[e][c] * place[c].w;
          }
          size += parts[0][c] * as_float(v[c][HEADER_SIZE]);
        }
        struct prim *const q = &d->batch.prims[slot + out];
        *q = whole_one;
        q->setup = d->batch.setup[slot + out];
        if (fill == 1 ? !line(d, q, ends, false) : !point(d, q, ends, size)) continue;
        q->z.c += by;
        if (!cut(d, q)) continue;
        memcpy(q->setup, setup, sizeof setup);
        if (fill == 1) shares_of_ends(q, parts[0], parts[1], place, 3);
        else attributes_at(d, parts[0], q->setup);
        out++;
      }
      w->count.clipped_out++;
      return out;
    }
  }
  if (!cut(d, p)) return 0;
  w->count.clipped_out++;
  attributes(d, v, corners, provoking, p, corners == 1, p->setup);
  return 1;
}

// ---------------------------------------------------------------- tiles

/** What a tile has of a primitive: whole squares of four pixels, some at a time. */
static void tile_of(struct worker *w, struct draw *d, const struct prim *p, i32 tx, i32 ty, i32 size) {
  const i32 x0 = p->x0 > tx ? p->x0 : tx, y0 = p->y0 > ty ? p->y0 : ty, x1 = p->x1 < tx + size ? p->x1 : tx + size,
            y1 = p->y1 < ty + size ? p->y1 : ty + size;
  if (x0 >= x1 || y0 >= y1) return;
  // Edges the tile is wholly inside of needn't be looked at; if it's outside of one, there's nothing.
  struct {
    i64 a, b, c;
  } edge[EDGES];
  u32 edges = 0;
  const i64 left = (i64)x0 * SUB, right = (i64)x1 * SUB, top = (i64)y0 * SUB, bottom = (i64)y1 * SUB;
  for (u32 i = 0; i < p->edges; i++) {
    const i64 a = p->edge[i].a, b = p->edge[i].b, c = p->edge[i].c;
    const i64 highest = a * (a > 0 ? right : left) + b * (b > 0 ? bottom : top) + c, lowest = a * (a > 0 ? left : right) + b * (b > 0 ? top : bottom) + c;
    if (highest < 0) return;
    if (lowest >= 0) continue;
    edge[edges].a = a;
    edge[edges].b = b;
    edge[edges++].c = c;
  }
  const u32 samples = d->several ? d->samples : 1, all = (1u << d->samples) - 1;
  struct square squares[32];
  u32 n = 0;
  for (i32 y = y0 & ~1; y < y1; y += 2)
    for (i32 x = x0 & ~1; x < x1; x += 2) {
      struct square q = {.x = x, .y = y};
      u32 any = 0;
      for (int k = 0; k < 4; k++) {
        const i32 px = x + (k & 1), py = y + (k >> 1);
        if (px < x0 || px >= x1 || py < y0 || py >= y1) continue;
        u32 cover = 0;
        if (edges == 0) cover = all;
        else {
          for (u32 s = 0; s < samples; s++) {
            const i64 sx = (i64)px * SUB + d->spots[s][0] * (SUB / 16), sy = (i64)py * SUB + d->spots[s][1] * (SUB / 16);
            bool in = true;
            for (u32 i = 0; i < edges && in; i++) in = edge[i].a * sx + edge[i].b * sy + edge[i].c >= 0;
            cover |= (u32)in << s;
          }
          if (!d->several && cover) cover = all;
        }
        cover &= d->sample_mask;
        q.cover[k] = (u16)cover;
        any |= cover;
      }
      if (any == 0) continue;
      if (d->per_sample) {
        // (Each sample that some pixel has is a square of its own.)
        for (u32 s = 0; s < d->samples; s++) {
          if (!(any >> s & 1)) continue;
          struct square one = {.x = x, .y = y, .sample = (u8)s};
          for (int k = 0; k < 4; k++) one.cover[k] = q.cover[k] & (1u << s);
          squares[n++] = one;
          if (n == COUNT(squares)) {
            pixel_shade(w, d, p, squares, n);
            n = 0;
          }
        }
        continue;
      }
      squares[n++] = q;
      if (n == COUNT(squares)) {
        pixel_shade(w, d, p, squares, n);
        n = 0;
        if (!pool_goes_on(w)) return;
      }
    }
  if (n > 0) pixel_shade(w, d, p, squares, n);
}
/** The same at once, if it can be. */
static void tile_at_once(struct worker *w, struct draw *d, const struct prim *p, i32 tx, i32 ty, i32 size) {
  struct cover cover;
  const i32 some = fast_cover(d, p, tx, ty, size, &cover);
  if (some < 0) tile_of(w, d, p, tx, ty, size);
  else if (some > 0) pixel_shade_all(w, d, p, &cover);
}
void raster_count(struct worker *w, struct draw *d) {
  if (w->count.passed != 0) atomic_fetch_add(&d->passed, w->count.passed);
  if (w->count.shaded != 0) atomic_fetch_add(&d->shaded, w->count.shaded);
  w->count.passed = w->count.shaded = 0;
}
u32 raster_tile(struct worker *w, struct draw *d, u32 n, u32 from) {
  if (!d->fast) {
    // The plain way: each tile looks at all primitives.
    const u32 across = (u32)(d->tiles[2] - d->tiles[0]);
    const i32 x = (d->tiles[0] + (i32)(n % across)) * TILE, y = (d->tiles[1] + (i32)(n / across)) * TILE;
    for (u32 i = from; i < d->batch.ready && !w->reach.faulted; i++) {
      const struct prim *p = &d->batch.prims[i];
      if (!d->batch.there[i] || p->x0 >= x + TILE || p->x1 <= x || p->y0 >= y + TILE || p->y1 <= y) continue;
      if (d->gathers != NULL && !pixels_room(w, d)) return i;
      tile_of(w, d, p, x, y, TILE);
    }
    return d->batch.ready;
  }
  const struct bins *const b = &d->batch.bins;
  const u32 tile = b->some[n];
  const i32 size = 1 << b->size, x = (b->x + (i32)(tile % b->across)) * size, y = (b->y + (i32)(tile / b->across)) * size;
  for (u32 which = b->which[tile] & ~0u << from / 64; which != 0; which &= which - 1) {
    const u32 word = (u32)__builtin_ctz(which);
    u64 m = b->words[tile][word];
    if (word == from / 64) m &= ~0ull << from % 64;
    for (; m != 0 && !w->reach.faulted; m &= m - 1) {
      const u32 i = word * 64 + (u32)__builtin_ctzll(m);
      if (d->gathers != NULL && !pixels_room(w, d)) return i;
      tile_at_once(w, d, &d->batch.prims[i], x, y, size);
    }
  }
  return d->batch.ready;
}
static u32 all_tiles(const struct draw *d) { return d->fast ? d->batch.bins.n : (u32)(d->tiles[2] - d->tiles[0]) * (u32)(d->tiles[3] - d->tiles[1]); }
static void tiles(struct worker *w, void *arg) {
  struct draw *d = arg;
  const u32 all = all_tiles(d);
  const u64 began = pool_clock();
  for (u32 n; (n = atomic_fetch_add(&d->next, 1)) < all;) {
    if (!pool_goes_on(w)) break;
    raster_tile(w, d, n, 0);
  }
  atomic_fetch_add(&d->spent, pool_clock() - began);
  raster_count(w, d);
  pool_goes_on(w);
}
/** The widest and highest a target is, in tiles (cut() has pixels up to 32768, and one). */
enum { TILES_MOST = 32768 / TILE + 2 };
static void bin(struct draw *d, const i32 *box, u32 workers) {
  struct bins *const b = &d->batch.bins;
  // (Of few tiles one may be most of the work, for which all others wait.)
  b->size = (u32)(d->tiles[2] - d->tiles[0]) * (u32)(d->tiles[3] - d->tiles[1]) <= 8 * workers && workers > 1 ? 4 : 5;
  const i32 more = (1 << b->size) - 1;
  b->x = box[0] >> b->size;
  b->y = box[1] >> b->size;
  b->across = (u32)(((box[2] + more) >> b->size) - b->x);
  b->down = (u32)(((box[3] + more) >> b->size) - b->y);
  b->n = 0;
  if (b->which == NULL) {
    // (All but what's used is never there: it's the largest there can be.)
    const size_t most_tiles = (size_t)TILES_MOST * TILES_MOST;
    b->which = calloc(most_tiles, sizeof *b->which);
    b->words = malloc(most_tiles * sizeof *b->words);
    b->some = malloc(most_tiles * sizeof *b->some);
    if (b->which == NULL || b->words == NULL || b->some == NULL) bug("no memory for a screen's tiles");
  }
  for (u32 i = 0; i < d->batch.ready; i++) {
    if (!d->batch.there[i]) continue;
    const struct prim *const p = &d->batch.prims[i];
    const u32 x0 = (u32)((p->x0 >> b->size) - b->x), x1 = (u32)(((p->x1 - 1) >> b->size) - b->x), y0 = (u32)((p->y0 >> b->size) - b->y),
              y1 = (u32)(((p->y1 - 1) >> b->size) - b->y);
    const u32 word = i / 64;
    for (u32 y = y0; y <= y1; y++)
      for (u32 x = x0; x <= x1; x++) {
        const u32 tile = y * b->across + x;
        if (b->which[tile] == 0) b->some[b->n++] = tile;
        if (!(b->which[tile] >> word & 1)) b->words[tile][word] = 0;
        b->which[tile] |= 1u << word;
        b->words[tile][word] |= 1ull << i % 64;
      }
  }
}
void raster_draw(struct worker *w, struct draw *d) {
  i32 box[4] = {INT32_MAX, INT32_MAX, INT32_MIN, INT32_MIN};
  i64 area = 0;
  for (u32 i = 0; i < d->batch.ready; i++) {
    if (!d->batch.there[i]) continue;
    const struct prim *p = &d->batch.prims[i];
    if (p->x0 < box[0]) box[0] = p->x0;
    if (p->y0 < box[1]) box[1] = p->y0;
    if (p->x1 > box[2]) box[2] = p->x1;
    if (p->y1 > box[3]) box[3] = p->y1;
    area += (i64)(p->x1 - p->x0) * (p->y1 - p->y0);
  }
  if (area == 0) return;
  d->tiles[0] = box[0] >> 5;
  d->tiles[1] = box[1] >> 5;
  d->tiles[2] = (box[2] + TILE - 1) >> 5;
  d->tiles[3] = (box[3] + TILE - 1) >> 5;
  atomic_store(&d->next, 0);
  if (!d->fast) {
    // (For a few pixels it isn't worth it to wake the others.)
    if (area <= 256) tiles(w, d);
    else if (!pixels_draw(w, d, area, all_tiles(d), 0)) pool_all(w, tiles, d);
    return;
  }
  struct bins *const b = &d->batch.bins;
  // Others come if there's enough for each of them: a few us, by what pixels of that shader took before. (Sooner than that it's done already.)
  const u64 shader = d->shades ? d->ps[d->ps_there[0] ? 0 : 1].instructions + 1 : 0;
  const u32 place = (u32)(shader >> 6 ^ shader >> 14) % COUNT(d->costs);
  if (d->costs[place].shader != shader) d->costs[place].shader = shader, d->costs[place].ns = 20, d->costs[place].known = false;
  const double took = (double)area * (double)d->costs[place].ns;
  const u32 most = 1 + (u32)(took < 1e6 ? took / 4000 : 250), workers = least(most, (u32)pool_workers(w->pool));
  bin(d, box, workers);
  if (!pixels_draw(w, d, area, b->n, d->costs[place].known ? d->costs[place].ns : 0)) {
    atomic_store(&d->spent, 0);
    pool_some(w, tiles, d, least(workers, b->n));
    d->costs[place].ns += ((float)atomic_load(&d->spent) / (float)area - d->costs[place].ns) / 4;
    d->costs[place].known = true;
  }
  for (u32 i = 0; i < b->n; i++) b->which[b->some[i]] = 0;
}

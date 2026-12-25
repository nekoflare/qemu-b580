// Pixels: tests of depth and stencil, the threads that shade them, and what's
// written to targets, with blending. Also clears of depth and stencil, which
// are a command of their own (3DSTATE_WM_HZ_OP).
#include "render_draw.h"
#include <math.h>
#include <stdlib.h>

// ---------------------------------------------------------------- the state

/** Where samples are, by their number: 3DSTATE_SAMPLE_PATTERN's fields, the first sample's. The next ones' are each in the next byte. */
static void spots(struct draw *d) {
  const u32 *p = packet(d->state, OP_PAT);
  static const u32 firsts[5][2] = {{PAT_1xSample0XOffset, PAT_1xSample0YOffset},
                                   {PAT_2xSample0XOffset, PAT_2xSample0YOffset},
                                   {PAT_4xSample0XOffset, PAT_4xSample0YOffset},
                                   {PAT_8xSample0XOffset, PAT_8xSample0YOffset},
                                   {PAT_16xSample0XOffset, PAT_16xSample0YOffset}};
  for (u32 s = 0; s < d->samples; s++) {
    // (Of eight samples the second four come in the word before the first four's.)
    const i32 on_by = (i32)s * 8 - (d->samples == 8 && s >= 4 ? 64 : 0);
    for (int k = 0; k < 2; k++) d->spots[s][k] = (u8)get(p, firsts[d->samples_log2][k] + (u32)on_by);
  }
  if (!d->several) d->spots[0][0] = d->spots[0][1] = 8;
}

void depth_state(struct draw *d) {
  struct card *c = d->x->c;
  const char *who = d->x->job.who;
  const u32 *db = packet(d->state, OP_DB), *sb = packet(d->state, OP_SB);
  const u32 samples = 1u << get(packet(d->state, OP_MS), MS_NumberOfMultisamples);
  d->depth.there = get(db, DB_SurfaceType) != TYPE_NULL && was_sent(d->state, OP_DB);
  if (d->depth.there) {
    struct surface *s = &d->depth.s;
    memset(s, 0, sizeof *s);
    const u32 format = (u32)get(db, DB_SurfaceFormat);
    s->format = format_of(format == 1 ? 216 : format == 3 ? 217 : 266);
    if (format != 1 && format != 3 && format != 5) say(c, WRONG, "%s: a depth buffer of format %u, which is none (1, 3 and 5 are)", who, format);
    s->type = TYPE_2D;
    s->tile = get(db, DB_TiledMode) == 1 ? TILE64 : TILE4;
    s->width = (u32)get(db, DB_Width) + 1;
    s->height = (u32)get(db, DB_Height) + 1;
    s->pitch = (u32)get(db, DB_SurfacePitch) + 1;
    s->layer = (u32)get(db, DB_SurfaceQPitch) * 4;
    s->tail = (u32)get(db, DB_MipTailStartLOD);
    s->first_layer = (u32)get(db, DB_MinimumArrayElement);
    s->first_level = (u32)get(db, DB_LOD);
    s->base = get(db, DB_SurfaceBaseAddress) & 0xffffffffffffull;
    s->samples = samples;
    s->interleaved = samples > 1;
    s->floats = true;
    d->depth.layers = (u32)get(db, DB_RenderTargetViewExtent) + 1;
    const u32 mode = (u32)get(db, DB_TiledMode);
    if (mode != 1 && mode != 3) say(c, WRONG, "%s: a depth buffer has to be in tiles of 4 or 64 KiB, and its tiled mode is %u", who, mode);
    if (samples > 1 && s->tile != TILE64) say(c, WRONG, "%s: a depth buffer with %u samples has to be in tiles of 64 KiB", who, samples);
    if (s->base % 4096 != 0) say(c, WRONG, "%s: the depth buffer is at %llx, which isn't a multiple of 4 KiB", who, (unsigned long long)s->base);
    // (Texels of 32 bits are 8 to 32 bytes; D16's levels are aligned to 8 rows: isl_gfx20_choose_image_alignment_el().)
    surface_lay(s, s->format->bits == 16 ? 16 : 32, s->format->bits == 16 ? 8 : 4);
    if (s->first_level >= LEVELS) d->depth.there = false;
  }
  d->stencil.there = get(sb, SB_SurfaceType) != TYPE_NULL && was_sent(d->state, OP_SB);
  if (d->stencil.there) {
    struct surface *s = &d->stencil.s;
    memset(s, 0, sizeof *s);
    s->format = format_of(323);
    s->type = TYPE_2D;
    s->tile = get(sb, SB_TiledMode) == 1 ? TILE64 : TILE4;
    s->width = (u32)get(sb, SB_Width) + 1;
    s->height = (u32)get(sb, SB_Height) + 1;
    s->pitch = (u32)get(sb, SB_SurfacePitch) + 1;
    s->layer = (u32)get(sb, SB_SurfaceQPitch) * 4;
    s->tail = (u32)get(sb, SB_MipTailStartLOD);
    s->first_layer = (u32)get(sb, SB_MinimumArrayElement);
    s->first_level = (u32)get(sb, SB_SurfLOD);
    s->base = get(sb, SB_SurfaceBaseAddress) & 0xffffffffffffull;
    s->samples = samples;
    s->interleaved = samples > 1;
    d->stencil.layers = (u32)get(sb, SB_RenderTargetViewExtent) + 1;
    if (s->base % 4096 != 0) say(c, WRONG, "%s: the stencil buffer is at %llx, which isn't a multiple of 4 KiB", who, (unsigned long long)s->base);
    surface_lay(s, 16, 8);
    if (s->first_level >= LEVELS) d->stencil.there = false;
  }
}

static void blend_of(struct blend *b, const u32 *e) {
  b->blends = on(e, BE_ColorBufferBlendEnable);
  b->logic = on(e, BE_LogicOpEnable);
  b->logic_op = (u8)get(e, BE_LogicOpFunction);
  b->clamp_before = on(e, BE_PreBlendColorClampEnable);
  b->clamp_source = on(e, BE_PreBlendSourceOnlyClampEnable);
  b->clamp_after = on(e, BE_PostBlendColorClampEnable);
  b->range = (u8)get(e, BE_ColorClampRange);
  b->function = (u8)get(e, BE_ColorBlendFunction);
  b->alpha_function = (u8)get(e, BE_AlphaBlendFunction);
  b->source = (u8)get(e, BE_SourceBlendFactor);
  b->target = (u8)get(e, BE_DestinationBlendFactor);
  b->source_alpha = (u8)get(e, BE_SourceAlphaBlendFactor);
  b->target_alpha = (u8)get(e, BE_DestinationAlphaBlendFactor);
  b->mask = (u8)((on(e, BE_WriteDisableRed) ? 0 : 1) | (on(e, BE_WriteDisableGreen) ? 0 : 2) | (on(e, BE_WriteDisableBlue) ? 0 : 4) |
                 (on(e, BE_WriteDisableAlpha) ? 0 : 8));
}

bool pixel_state(struct worker *w, struct draw *d) {
  const struct state *s = d->state;
  struct card *c = d->x->c;
  const char *who = d->x->job.who;
  const u32 *ps = packet(s, OP_PS), *extra = packet(s, OP_PSX), *ms = packet(s, OP_MS), *dst = packet(s, OP_DST), *psb = packet(s, OP_PSB);
  const u64 dynamic = get(packet(s, OP_SBA), SBA_DynamicStateBaseAddress);
  d->extra = extra;
  d->samples_log2 = least((u32)get(ms, MS_NumberOfMultisamples), 4);
  d->samples = 1u << d->samples_log2;
  d->sample_mask = (u32)get(packet(s, OP_SM), SM_SampleMask) & ((1u << d->samples) - 1);
  d->several = d->samples > 1 && on(d->raster, RAS_DXMultisampleRasterizationEnable);
  // (With one sample it's by the API that's said: PRM, "Multisample Modes/State", table 1.)
  d->lines_wide = d->several || (on(d->raster, RAS_DXMultisampleRasterizationEnable) && get(d->raster, RAS_APIMode) != 0);
  if (get(d->raster, RAS_ForcedSampleCount) > 1)
    say(c, UNKNOWN, "%s: 3DSTATE_RASTER forces %u samples: they're drawn as the target has them", who,
        1u << (get(d->raster, RAS_ForcedSampleCount) - 1));
  if (on(d->raster, RAS_ConservativeRasterizationEnable)) say(c, UNKNOWN, "%s: conservative rasterization isn't there: pixels are what's covered", who);
  if (on(ms, MS_PixelLocation)) say(c, UNKNOWN, "%s: pixels' places are their upper left corners (3DSTATE_MULTISAMPLE): the middle is taken", who);
  spots(d);

  // The shader.
  d->shades = on(extra, PSX_PixelShaderValid);
  d->ps_there[0] = d->ps_there[1] = false;
  if (d->shades) {
    if (!shader_of(w, &d->ps[0], RCS0, PIXEL)) return false;
    u8 *const push = d->ps[1].push;
    memcpy(push, d->ps[0].push, d->ps[0].push_grfs * GRF_BYTES);
    d->ps[1] = d->ps[0];
    d->ps[1].push = push;
    d->ps[1].instructions = get(packet(s, OP_SBA), SBA_InstructionBaseAddress) + get(ps, PS_KernelStartPointer1);
    d->ps[1].start = (u32)get(ps, PS_DispatchGRFStartRegisterForConstantSetupData1);
    d->ps_there[0] = on(ps, PS_Kernel0Enable);
    d->ps_there[1] = on(ps, PS_Kernel1Enable);
    d->ps_wide[0] = on(ps, PS_Kernel0SIMDWidth);
    d->ps_wide[1] = on(ps, PS_Kernel1SIMDWidth);
    d->polygons[0] = (u32)get(ps, PS_Kernel0MaximumPolysPerThread) + 1;
    d->polygons[1] = 1;
    if (!d->ps_there[0] && !d->ps_there[1]) {
      say(c, WRONG, "%s: 3DSTATE_PS_EXTRA has a valid pixel shader, and 3DSTATE_PS enables no kernel: the card hangs", who);
      d->shades = false;
    }
  }
  d->barycentrics = (u32)get(d->wm, WM_BarycentricInterpolationMode);
  d->per_sample = d->shades && on(extra, PSX_PixelShaderIsPerSample) && d->samples > 1;
  d->computes_depth = d->shades && get(extra, PSX_PixelShaderComputedDepthMode) != 0;
  d->computes_stencil = d->shades && on(extra, PSX_PixelShaderComputesStencil);
  d->fast_clear = d->shades && on(ps, PS_RenderTargetFastClearEnable);
  // (1 and 3; 2 goes with a fast clear. Its shader's color is nobody's.)
  const u32 resolve = (u32)get(ps, PS_RenderTargetResolveType);
  d->resolves = d->shades && !d->fast_clear && (resolve == 1 || resolve == 3);
  // A shader may be ready for coarse pixels without there being any: anv's all are. How large they are is in memory (3DSTATE_CPS_POINTERS).
  d->coarse = d->shades && on(extra, PSX_PixelShaderIsPerCoarsePixel);
  enum { OP_CPS = 0x7822 };
  if (d->coarse && was_sent(s, OP_CPS)) {
    u32 cps;
    if (!reach_read(&w->reach, dynamic + (packet(s, OP_CPS)[1] & ~31u), &cps, 4)) return false;
    if (FIELD(cps, 13, 12) != 0) say(c, UNKNOWN, "%s: coarse pixels (CPS_STATE) aren't there: each pixel is shaded for itself", who);
  }
  // (What shaders do to memory at once is atomic, so several may write; who comes first is as open as on the card.)
  d->side_effects = d->shades && on(extra, PSX_PixelShaderHasUAV);

  // Blending: a word for all targets, and two for each.
  u32 words[17] = {0};
  const u32 *bsp = packet(s, OP_BSP);
  if (!reach_read(&w->reach, dynamic + get(bsp, BSP_BlendStatePointer), words, sizeof words)) return false;
  d->independent_alpha = on(words, BLEND_IndependentAlphaBlendEnable);
  d->alpha_to_coverage = on(words, BLEND_AlphaToCoverageEnable) && d->samples > 1 && !on(extra, PSX_PixelShaderDisablesAlphaToCoverage);
  d->alpha_dithers = on(words, BLEND_AlphaToCoverageDitherEnable);
  d->alpha_to_one = on(words, BLEND_AlphaToOneEnable);
  d->alpha_test = on(words, BLEND_AlphaTestEnable);
  d->alpha_function = (u32)get(words, BLEND_AlphaTestFunction);
  d->writes_targets = false;
  for (u32 i = 0; i < 8; i++) {
    blend_of(&d->blend[i], &words[1 + i * 2]);
    d->writes_targets |= d->blend[i].mask != 0;
  }
  if (d->shades && on(psb, PSB_HasWriteableRT) && d->blend[0].blends != on(psb, PSB_ColorBufferBlendEnable))
    say(c, WRONG, "%s: BLEND_STATE says target 0 is %sblended, and 3DSTATE_PS_BLEND says it %s: they have to agree", who,
        d->blend[0].blends ? "" : "not ", d->blend[0].blends ? "isn't" : "is");
  u32 cc[6];
  if (!reach_read(&w->reach, dynamic + get(packet(s, OP_CCP), CCP_ColorCalcStatePointer), cc, sizeof cc)) return false;
  memcpy(d->constant, &cc[2], 16);
  d->alpha_reference = on(cc, CC_AlphaTestFormat) ? real(cc, CC_AlphaReferenceValueAsFLOAT32) : (float)(cc[1] & 255) / 255;

  // Depth and stencil.
  depth_state(d);
  d->depth.test = on(dst, DST_DepthTestEnable) && d->depth.there;
  d->depth.write = on(dst, DST_DepthBufferWriteEnable) && d->depth.there && on(packet(s, OP_DB), DB_DepthWriteEnable);
  d->depth.function = (u32)get(dst, DST_DepthTestFunction);
  // (Without a test it's written all the same: blorp clears depth so, blorp_emit_depth_stencil_state().)
  d->stencil.test = on(dst, DST_StencilTestEnable) && d->stencil.there;
  d->stencil.write = on(dst, DST_StencilBufferWriteEnable) && d->stencil.there && on(packet(s, OP_SB), SB_StencilWriteEnable);
  struct stencil *front = &d->stencil.side[0], *back = &d->stencil.side[1];
  *front = (struct stencil){(u8)get(dst, DST_StencilTestFunction), (u8)get(dst, DST_StencilFailOp), (u8)get(dst, DST_StencilPassDepthFailOp),
                            (u8)get(dst, DST_StencilPassDepthPassOp), (u8)get(dst, DST_StencilTestMask), (u8)get(dst, DST_StencilWriteMask),
                            (u8)get(dst, DST_StencilReferenceValue)};
  *back = (struct stencil){(u8)get(dst, DST_BackfaceStencilTestFunction), (u8)get(dst, DST_BackfaceStencilFailOp),
                           (u8)get(dst, DST_BackfaceStencilPassDepthFailOp), (u8)get(dst, DST_BackfaceStencilPassDepthPassOp),
                           (u8)get(dst, DST_BackfaceStencilTestMask), (u8)get(dst, DST_BackfaceStencilWriteMask),
                           (u8)get(dst, DST_BackfaceStencilReferenceValue)};
  if (!on(dst, DST_DoubleSidedStencilEnable)) *back = *front;
  const u32 *dbt = packet(s, OP_DBT);
  d->bounds = on(dbt, DBT_DepthBoundsTestEnable) && d->depth.there;
  d->bounds_low = real(dbt, DBT_DepthBoundsTestMinValue);
  d->bounds_high = real(dbt, DBT_DepthBoundsTestMaxValue);
  if (d->depth.write) written_to(d->x, &d->depth.s, d->depth.s.first_layer, d->depth.s.first_level, false);

  // Tests are done before the shader where nothing it does changes them, or where the state has it so.
  d->kills = d->shades && (on(extra, PSX_PixelShaderKillsPixel) || on(extra, PSX_OMaskPresentToRenderTarget) || d->alpha_to_coverage || d->alpha_test ||
                           get(d->wm, WM_ForceKillPixelEnable) == 2);
  d->tests_first = get(d->wm, WM_EarlyDepthStencilControl) == 2 || !d->shades || (!d->kills && !d->computes_depth && !d->computes_stencil);
  if (d->shades && !d->kills && !d->computes_depth && !d->computes_stencil && !d->side_effects && get(d->wm, WM_ForceThreadDispatchEnable) != 2 &&
      !(on(psb, PSB_HasWriteableRT) && d->writes_targets))
    d->shades = false;
  if (on(packet(s, OP_WMC), WMC_ChromaKeyKillEnable)) say(c, UNKNOWN, "%s: a chroma key isn't looked for", who);
  if (on(d->wm, WM_PolygonStippleEnable) || on(d->wm, WM_LineStippleEnable)) say(c, UNKNOWN, "%s: stippling isn't there: all of it is drawn", who);
  if (on(d->raster, RAS_AntialiasingEnable) || on(d->raster, RAS_SmoothPointEnable))
    say(c, UNKNOWN, "%s: smooth lines and points aren't there: alpha isn't less at their edges (3DSTATE_RASTER)", who);
  return true;
}

// ---------------------------------------------------------------- tests

static bool compare(u32 function, double a, double b) {
  switch (function) {
  case 0: return true;
  case 1: return false;
  case 2: return a < b;
  case 3: return a == b;
  case 4: return a <= b;
  case 5: return a > b;
  case 6: return a != b;
  default: return a >= b;
  }
}
static u32 stencil_op(u32 op, u32 was, u32 reference) {
  switch (op) {
  case 1: return 0;
  case 2: return reference;
  case 3: return was == 255 ? 255 : was + 1;
  case 4: return was == 0 ? 0 : was - 1;
  case 5: return was + 1 & 255;
  case 6: return was - 1 & 255;
  case 7: return ~was & 255;
  default: return was;
  }
}
static double at_plane(const struct plane *p, double x, double y) { return p->a * x + p->b * y + p->c; }
static float held_depth(const struct prim *p, double z) {
  const float f = (float)z;
  return f > p->z_low ? (f < p->z_high ? f : p->z_high) : p->z_low;
}

u32 pixel_test(struct worker *w, struct draw *d, const struct prim *p, i32 x, i32 y, u32 cover, const float *z, const u8 *reference, bool writes) {
  if (cover == 0 || (!d->depth.test && !d->depth.write && !d->stencil.test && !d->bounds)) return cover;
  const struct surface *ds = &d->depth.s, *ss = &d->stencil.s;
  const bool has_depth = d->depth.there && (d->depth.test || d->depth.write || d->bounds) && (u32)x < minified(ds->width, ds->first_level) &&
                         (u32)y < minified(ds->height, ds->first_level);
  const bool has_stencil = d->stencil.test && (u32)x < minified(ss->width, ss->first_level) && (u32)y < minified(ss->height, ss->first_level);
  u32 left = 0;
  for (u32 s = 0; s < d->samples; s++) {
    if (!(cover >> s & 1)) continue;
    // (Depth as the format has it: compared so, and written so.)
    u8 now[4] = {0};
    union texel is, was = {.f = {0}};
    bool passes_z = true;
    u8 bytes[4] = {0};
    if (has_depth) {
      const u8 *spot = d->spots[d->several ? s : 0];
      is.f[0] = z != NULL ? (*z > p->z_low ? (*z < p->z_high ? *z : p->z_high) : p->z_low)
                          : held_depth(p, at_plane(&p->z, x + spot[0] / 16.0, y + spot[1] / 16.0));
      if (!surface_read(&w->reach, ds, (u32)x, (u32)y, ds->first_layer + layer_of(p, d->depth.layers), ds->first_level, s, now)) return 0;
      memcpy(bytes, now, 4);
      if (ds->format->number == 216) memcpy(&was.f[0], now, 4);
      else {
        texel_decode(ds->format, now, &was);
        texel_encode(ds->format, &is, bytes, 1);
        texel_decode(ds->format, bytes, &is);
      }
      if (d->bounds && !(was.f[0] >= d->bounds_low && was.f[0] <= d->bounds_high)) continue;
      if (d->depth.test) passes_z = compare(d->depth.function, is.f[0], was.f[0]);
    }
    if (has_stencil) {
      const struct stencil *side = &d->stencil.side[p->back];
      u8 v;
      if (!surface_read(&w->reach, ss, (u32)x, (u32)y, ss->first_layer + layer_of(p, d->stencil.layers), ss->first_level, s, &v)) return 0;
      const u32 r = reference != NULL ? *reference : side->reference;
      const bool passes = compare(side->function, r & side->test_mask, v & side->test_mask);
      const u32 op = !passes ? side->fails : !passes_z ? side->passes_not_z : side->passes;
      const u8 next = (u8)((v & ~side->write_mask) | (stencil_op(op, v, r) & side->write_mask));
      if (writes && d->stencil.write && next != v &&
          !surface_write(&w->reach, ss, (u32)x, (u32)y, ss->first_layer + layer_of(p, d->stencil.layers), ss->first_level, s, &next))
        return 0;
      if (!passes) continue;
    }
    if (!passes_z) continue;
    if (writes && has_depth && d->depth.write) {
      if (ds->format->number == 216) memcpy(bytes, &is.f[0], 4);
      if (!surface_write(&w->reach, ds, (u32)x, (u32)y, ds->first_layer + layer_of(p, d->depth.layers), ds->first_level, s, bytes)) return 0;
    }
    left |= 1u << s;
  }
  return left;
}

/**
 * Samples a pixel keeps by its alpha: none at 0, all at 1, and never fewer for more. Which go first is as Mesa has it in the shaders it does this in
 * by itself (brw_nir_lower_alpha_to_coverage()), of sixteen steps. By the PRM it may change from pixel to pixel ("Dither"), but not how: here it's by
 * the four thresholds of every ordered dithering.
 */
static u32 alpha_covers(const struct draw *d, float alpha, i32 x, i32 y) {
  static const u16 covers[17] = {0,      0x0100, 0x1010, 0x1110, 0x8888, 0x8988, 0x9898, 0x9998, 0xaaaa,
                                 0xabaa, 0xbaba, 0xbbba, 0xeeee, 0xefee, 0xfefe, 0xfffe, 0xffff};
  static const u8 more[2][2] = {{14, 6}, {2, 10}};
  // (What isn't a number is nothing.)
  const float held = alpha > 0 ? (alpha < 1 ? alpha : 1) : 0;
  return covers[least((u32)(held * 16 + (d->alpha_dithers ? (float)more[y & 1][x & 1] / (float)d->samples : 0)), 16)];
}

// ---------------------------------------------------------------- blending

static void factor(u32 f, const float *s, const float *s1, const float *t, const float *k, float out[4]) {
  // (1 to 10 are values; 17 to 26 what's left of them to 1.)
  const bool inverse = f >= 16;
  const float *v = NULL;
  float one = 0;
  switch (f & 15) {
  case 1: one = 1; break;
  case 2: v = s; break;
  case 3: one = s[3]; break;
  case 4: one = t[3]; break;
  case 5: v = t; break;
  case 6: {
    const float left = 1 - t[3], x = s[3] < left ? s[3] : left;
    out[0] = out[1] = out[2] = x;
    out[3] = 1;
    return;
  }
  case 7: v = k; break;
  case 8: one = k[3]; break;
  case 9: v = s1; break;
  case 10: one = s1[3]; break;
  default: break;
  }
  for (int i = 0; i < 4; i++) {
    const float x = v != NULL ? v[i] : one;
    out[i] = inverse ? 1 - x : x;
  }
}
static float combined(u32 function, float s, float sf, float t, float tf) {
  switch (function) {
  case 0: return s * sf + t * tf;
  case 1: return s * sf - t * tf;
  case 2: return t * tf - s * sf;
  case 3: return s < t ? s : t;
  default: return s > t ? s : t;
  }
}
static void clamp_to(const struct surface *t, u32 range, float *v) {
  float low = 0, high = 1;
  if (range == 1) low = -1;
  if (range == 2) {
    const u32 type = t->format->c[0].type != CH_NONE ? t->format->c[0].type : t->format->c[3].type;
    if (type == CH_SN) low = -1;
    else if (type != CH_UN) return;
  }
  for (int i = 0; i < 4; i++) v[i] = v[i] > low ? (v[i] < high ? v[i] : high) : low;
}
static u32 logic(u32 op, u32 s, u32 d) {
  switch (op) {
  case 0: return 0;
  case 1: return ~(s | d);
  case 2: return ~s & d;
  case 3: return ~s;
  case 4: return s & ~d;
  case 5: return ~d;
  case 6: return s ^ d;
  case 7: return ~(s & d);
  case 8: return s & d;
  case 9: return ~(s ^ d);
  case 10: return d;
  case 11: return ~s | d;
  case 12: return s;
  case 13: return s | ~d;
  case 14: return s | d;
  default: return ~0u;
  }
}

/** One pixel's color to the samples of `mask`. */
static bool target_write(struct worker *w, const struct draw *d, const struct surface *t, const struct blend *b, u32 x, u32 y, u32 z, u32 mask,
                         const union texel *color, const union texel *second) {
  const u32 level = t->levels - 1;
  u8 bytes[16];
  const bool plain = !b->blends && !b->logic && b->mask == 15;
  union texel c = *color;
  if (!t->plain && !(t->select[0] == 4 && t->select[1] == 5 && t->select[2] == 6)) {
    // (A target's channels can be exchanged: what the shader has for one goes to another.)
    for (int i = 0; i < 4; i++)
      if (t->select[i] >= 4) c.u[t->select[i] - 4] = color->u[i];
  }
  const bool floats = t->floats;
  if (floats && d->alpha_to_one) c.f[3] = 1;
  if (plain) {
    memset(bytes, 0, sizeof bytes);
    texel_encode(t->format, &c, bytes, 15);
  }
  for (u32 s = 0; s < t->samples; s++) {
    if (!(mask >> s & 1)) continue;
    if (!plain) {
      if (!surface_read(&w->reach, t, x, y, z, level, s, bytes)) return false;
      union texel out = c;
      if (b->logic) {
        u32 now[4] = {0}, was[4] = {0};
        memcpy(was, bytes, t->bytes);
        texel_encode(t->format, &c, (u8 *)now, 15);
        for (int i = 0; i < 4; i++) now[i] = logic(b->logic_op, now[i], was[i]);
        texel_decode(t->format, (u8 *)now, &out);
      } else if (b->blends && floats) {
        union texel old;
        float src[4], dst[4], sf[4], tf[4];
        texel_decode(t->format, bytes, &old);
        memcpy(src, c.f, 16);
        memcpy(dst, old.f, 16);
        if (b->clamp_before || b->clamp_source) clamp_to(t, b->range, src);
        factor(b->source, src, second->f, dst, d->constant, sf);
        factor(b->target, src, second->f, dst, d->constant, tf);
        if (d->independent_alpha) {
          float sa[4], ta[4];
          factor(b->source_alpha, src, second->f, dst, d->constant, sa);
          factor(b->target_alpha, src, second->f, dst, d->constant, ta);
          sf[3] = sa[3];
          tf[3] = ta[3];
        }
        for (int i = 0; i < 4; i++)
          out.f[i] = combined(i == 3 && d->independent_alpha ? b->alpha_function : b->function, src[i], sf[i], dst[i], tf[i]);
        if (b->clamp_after) clamp_to(t, b->range, out.f);
      }
      texel_encode(t->format, &out, bytes, b->mask);
    }
    if (!surface_write(&w->reach, t, x, y, z, level, s, bytes)) return false;
  }
  return true;
}

// ---------------------------------------------------------------- threads

/** Gives all samples of a rectangle one texel. false: a fault. */
static bool fill_texels(struct worker *w, const struct surface *s, u32 z, u32 level, u32 x0, u32 y0, u32 x1, u32 y1, const u8 *texel) {
  for (u32 y = y0; y < y1; y++)
    for (u32 x = x0; x < x1; x++)
      for (u32 n = 0; n < s->samples; n++)
        if (!surface_write(&w->reach, s, x, y, z, level, n, texel)) return false;
  return true;
}
static bool fill(struct worker *w, const struct surface *s, u32 z, u32 level, u32 x0, u32 y0, u32 x1, u32 y1, const u8 *texel) {
  if (pool_slowly(w->pool) || !fast_there()) return fill_texels(w, s, z, level, x0, y0, x1, y1, texel);
  // (Whole squares are filled at once, and what's beside them alone.)
  const u32 l = s->interleaved ? least(round_up(x0, 2), x1) : x0, t = s->interleaved ? least(round_up(y0, 2), y1) : y0;
  const u32 r = s->interleaved ? most(x1 & ~1u, l) : x1, b = s->interleaved ? most(y1 & ~1u, t) : y1;
  if (!fast_fill(w, s, z, level, l, t, r, b, texel) && !fill_texels(w, s, z, level, l, t, r, b, texel)) return false;
  return !w->reach.faulted && fill_texels(w, s, z, level, x0, y0, x1, t, texel) && fill_texels(w, s, z, level, x0, b, x1, y1, texel) &&
         fill_texels(w, s, z, level, x0, t, l, b, texel) && fill_texels(w, s, z, level, r, t, x1, b, texel);
}
/** A target that's cleared at once: each pixel stands for a rectangle of them, as get_fast_clear_rect() (blorp_clear.c) has it. */
static bool clear_block(struct worker *w, const struct surface *t, u32 x, u32 y, u32 z, const union texel *color) {
  const u32 level = t->levels - 1, wide = t->samples == 1 ? 64 / t->bytes : t->samples <= 4 ? 64 : t->samples == 8 ? 16 : 8;
  const u32 width = minified(t->width, level), height = minified(t->height, level);
  u8 bytes[16] = {0};
  texel_encode(t->format, color, bytes, 15);
  return fill(w, t, z, level, least(x * wide, width), least(y * 4, height), least((x + 1) * wide, width), least(y * 4 + 4, height), bytes);
}

static const u8 *payload_at(const struct message *m, u32 n) {
  static const u8 nothing[GRF_BYTES];
  if (n < m->from_grfs[0]) return m->from[0] + n * GRF_BYTES;
  n -= m->from_grfs[0];
  return n < m->from_grfs[1] ? m->from[1] + n * GRF_BYTES : nothing;
}
static bool pixel_message(struct card *c, struct thread *t, const struct message *m) {
  struct shading *s = t->of;
  struct draw *d = s->d;
  struct worker *w = s->user.w;
  const char *who = t->job->who;
  const u32 desc = m->descriptor, ex = m->extended, type = FIELD(desc, 17, 14);
  if (m->sfid != 5) {
    say(c, WRONG, "%s: a pixel shader sends a message to the pixel interpolator, which this card doesn't have", who);
    return false;
  }
  if (type != 12) {
    say(c, UNKNOWN, "%s: a pixel shader's message %u to the render cache (descriptor %08x) isn't known", who, type, desc);
    return false;
  }
  const u32 slot = desc & 255, target = ex >> 21, how = FIELD(desc, 10, 8);
  const bool wide = how == 1, two = how == 2, nobody = ex >> 20 & 1, has_alpha = ex >> 15 & 1, has_stencil = ex >> 14 & 1, has_z = ex >> 13 & 1,
             has_mask = ex >> 12 & 1, last = desc >> 12 & 1;
  if (how > 2) {
    say(c, WRONG, "%s: a render target write of kind %u, which this card doesn't have", who, how);
    return false;
  }
  // (The other way round is usual: of two halves of 32 pixels only the second ends the thread.)
  if (m->ends && !last)
    say(c, WRONG, "%s: a render target write is its thread's last message, and doesn't say so (Last Render Target Select): the card hangs", who);
  if (has_mask && d->samples == 1)
    say(c, WRONG, "%s: a render target write has a sample mask, and there's one sample: the card hangs (jay_emit_fb_write())", who);
  if (d->samples == 16 && wide) say(c, WRONG, "%s: threads of 32 pixels can't be with 16 samples", who);
  const u32 lanes = wide ? 32 : 16, first = wide ? 0 : FIELD(desc, 11, 11) * 16, grfs = wide ? 2 : 1;
  const u32 need = has_alpha * grfs + has_mask + 4 * grfs * (two ? 2 : 1) + has_z * grfs + has_stencil;
  if (m->from_grfs[0] + m->from_grfs[1] != need) {
    say(c, WRONG, "%s: a render target write has %u registers, and %u by its descriptors (%08x, %08x): the card hangs", who,
        m->from_grfs[0] + m->from_grfs[1], need, desc, ex);
    if (m->from_grfs[0] + m->from_grfs[1] < need) return false;
  }
  u32 at = 0;
  const u32 alpha_at = at;
  at += has_alpha * grfs;
  const u32 mask_at = at;
  at += has_mask;
  const u32 color_at = at;
  at += 4 * grfs;
  const u32 second_at = at;
  at += two ? 4 * grfs : 0;
  const u32 z_at = at;
  at += has_z * grfs;
  const u32 stencil_at = at;
#define WORD(n, lane) (((const u32 *)(const void *)payload_at(m, (n) + (lane) / 16))[(lane) % 16])

  // Which samples are left of each pixel: once, by the first message, whatever its target.
  const u32 halves = wide ? 3 : 1u << first / 16;
  if ((s->tested & halves) != halves) {
    s->tested |= halves;
    u64 passed = 0;
    // (Mostly nothing's left to be asked: they were tested, and the shader has no say in it.)
    const bool as_covered = d->fast && !d->alpha_test && !d->alpha_to_coverage;
    const bool tested = d->tests_first || (!d->depth.test && !d->depth.write && !d->stencil.test && !d->bounds);
    u32 done = 0;
    for (u32 h = 0; as_covered && h < lanes; h += 16) {
      const u16 *cover = &s->cover[first + h];
      u16 *const left = &s->left[first + h];
      u16 asked[16];
      if (has_mask) {
        const u16 *const samples = (const u16 *)(const void *)payload_at(m, mask_at) + (first + h) % 32;
        for (u32 n = 0; n < 16; n++) asked[n] = cover[n] & samples[n];
        cover = asked;
      }
      const u32 in = m->lanes >> h & 0xffff;
      if (tested) passed += fast_left(cover, in, left);
      else {
        if (has_stencil || first + h >= s->squares_n * 4) continue;
        u16 these[16];
        fast_left(cover, in, these);
        const u32 from = (first + h) / 4, n = least(s->squares_n - from, 4);
        struct square four[4];
        memcpy(four, &s->squares[from], n * sizeof four[0]);
        for (u32 q = 0; q < n; q++) memcpy(four[q].cover, &these[q * 4], 8);
        if (!fast_test(w, d, s->p, four, n, has_z ? (const float *)(const void *)payload_at(m, z_at + h / 16) : NULL, true, left)) continue;
        passed += fast_left(left, 0xffff, left);
      }
      done |= 0xffffu << h;
    }
    for (u32 i = 0; i < lanes && first + i < LANES; i++) {
      if (i % 16 == 0 && (done >> i & 1)) {
        i += 15;
        continue;
      }
      const u32 lane = first + i;
      s->left[lane] = 0;
      if (!(m->lanes >> i & 1) || s->cover[lane] == 0) continue;
      const struct square *q = &s->squares[lane / 4];
      u32 mask = s->cover[lane];
      if (has_mask) mask &= ((const u16 *)(const void *)payload_at(m, mask_at))[lane % 32];
      const float alpha = as_float(has_alpha ? WORD(alpha_at, i) : WORD(color_at + 3 * grfs, i));
      if (d->alpha_test && !compare(d->alpha_function, alpha, d->alpha_reference)) mask = 0;
      // (Not if the shader has a mask of its own: PRM, "Alpha Coverage".)
      if (d->alpha_to_coverage && !has_mask) mask &= alpha_covers(d, alpha, q->x + (i32)(lane & 1), q->y + (i32)(lane >> 1 & 1));
      if (!d->tests_first) {
        const float z = has_z ? as_float(WORD(z_at, i)) : 0;
        const u8 *reference = has_stencil ? payload_at(m, stencil_at) + lane % 32 : NULL;
        mask = pixel_test(w, d, s->p, q->x + (i32)(lane & 1), q->y + (i32)(lane >> 1 & 1), mask, has_z ? &z : NULL, reference, true);
      }
      s->left[lane] = (u16)mask;
      passed += (u32)__builtin_popcount(mask);
    }
    w->count.passed += passed;
  }
  if (nobody || w->reach.faulted) return !w->reach.faulted;
  const struct surface *surface = surface_by(w, s->user.shader, m, slot, "render target");
  if (surface == NULL) return !w->reach.faulted;
  if (surface->type == TYPE_NULL) return true;
  if (surface->type == TYPE_BUFFER || surface->type == TYPE_SCRATCH || surface->bytes > 16 || surface->format->codec != PLAIN) {
    say(c, WRONG, "%s: render target %u is a buffer, or of a format that isn't drawn to (%s)", who, target,
        surface->format == NULL ? "none" : surface->format->name);
    return true;
  }
  if (surface->samples != d->samples) {
    say(c, WRONG, "%s: render target %u has %u samples, and 3DSTATE_MULTISAMPLE says %u", who, target, surface->samples, d->samples);
    return true;
  }
  if (target > 7) {
    say(c, WRONG, "%s: a render target write is to target %u, and there are 8", who, target);
    return true;
  }
  const struct blend *b = &d->blend[target];
  const u32 level = surface->levels - 1, width = minified(surface->width, level), height = minified(surface->height, level),
            z = surface->first_layer + layer_of(s->p, surface->type == TYPE_3D ? minified(surface->depth, level) : surface->layers);
  if (!d->fast_clear && b->mask == 0) return true;
  if (d->resolves) {
    if (read_once(w, surface, z, level)) surface_resolved(w, surface, z, level);
    return !w->reach.faulted;
  }
  written_to_once(w, surface, z, level, false);
  u32 written = 0;
  if (d->fast && !d->fast_clear) {
    struct paint paint = {.lanes = m->lanes, .halves = grfs, .q = &s->squares[first / 4], .left = &s->left[first]};
    for (u32 h = 0; h < grfs; h++)
      for (u32 k = 0; k < 4; k++) {
        paint.color[h][k] = payload_at(m, color_at + k * grfs + h);
        paint.second[h][k] = two ? payload_at(m, second_at + k * grfs + h) : NULL;
      }
    written = fast_target(w, d, surface, b, z, &paint);
    if (written == (wide ? ~0u : 0xffffu)) return !w->reach.faulted;
  }
  for (u32 i = 0; i < lanes && first + i < LANES; i++) {
    if (i % 16 == 0 && (written >> i & 1)) {
      i += 15;
      continue;
    }
    const u32 lane = first + i, mask = s->left[lane];
    if (!(m->lanes >> i & 1) || mask == 0) continue;
    const struct square *q = &s->squares[lane / 4];
    const u32 x = (u32)q->x + (lane & 1), y = (u32)q->y + (lane >> 1 & 1);
    union texel color, second = {.u = {0}};
    for (u32 k = 0; k < 4; k++) color.u[k] = WORD(color_at + k * grfs, i);
    if (two)
      for (u32 k = 0; k < 4; k++) second.u[k] = WORD(second_at + k * grfs, i);
    if (d->fast_clear) {
      if (!clear_block(w, surface, x, y, z, &color)) return false;
      continue;
    }
    if (x >= width || y >= height) continue;
    if (!target_write(w, d, surface, b, x, y, z, mask, &color, &second)) return false;
  }
#undef WORD
  return !w->reach.faulted;
}

/** Where in its pixel a thread's value is for: its middle, a sample, or the first sample that's covered if not all are. */
enum at { MIDDLE, CENTROID, SAMPLE };
static const u8 *spot_of(const struct draw *d, enum at how, u32 cover, u32 sample) {
  static const u8 middle[2] = {8, 8};
  if (how == SAMPLE) return d->spots[d->several ? sample : 0];
  if (how == CENTROID && d->several && cover != 0 && cover != (1u << d->samples) - 1) return d->spots[__builtin_ctz(cover)];
  return middle;
}

struct thread *shade_new(struct worker *w, struct draw *d, const struct prim *p, const struct square *q, u32 n, u32 kernel, struct shading *s) {
  const struct shader *ps = &d->ps[kernel];
  s->user = (struct user){w, ps};
  s->d = d;
  s->p = p;
  s->squares = q;
  s->squares_n = n;
  s->kernel = kernel;
  s->tested = s->given = s->pixels = 0;
  memset(s->left, 0, sizeof s->left);
  if (d->fast) s->pixels = fast_lanes(q, n, s->cover);
  else {
    memset(s->cover, 0, sizeof s->cover);
    for (u32 i = 0; i < n * 4; i++) {
      s->cover[i] = q[i / 4].cover[i % 4];
      if (s->cover[i] != 0) s->pixels |= 1u << i;
    }
  }
  const u32 pairs = s->pixels | s->pixels >> 1;
  s->whole = ((pairs | pairs >> 2) & 0x11111111) * 15;
  struct thread *t = thread_begin(w, w->thread, ps, (u32)w->n, ps->vector_mask ? s->whole : s->pixels);
  t->pixel = pixel_message;
  t->of = s;
  t->sr0[2] = s->pixels;
  t->sr0[3] = s->whole;
  return t;
}
void shade_given(struct worker *w, struct thread *t, struct shading *s) {
  struct draw *const d = s->d;
  const struct prim *const p = s->p;
  const struct square *const q = s->squares;
  const struct shader *const ps = s->user.shader;
  const u32 n = s->squares_n, pixels = s->pixels, halves = d->ps_wide[s->kernel] ? 2 : 1, polygons = d->polygons[s->kernel];
  const u32 facing = p->back ? 0x800 : 0;
  const u32 info = (p->layer & 0x7ff) | facing | p->viewport << 12;
  for (u32 h = 0; h < halves; h++) {
    u32 *r = grf_words(t, h);
    if (h > 0) {
      memset(r, 0, GRF_BYTES);
      grf_given(t, h, 1);
    }
    for (u32 i = 0; i < 4; i++) {
      const struct square *one = &q[least(h * 4 + i, n - 1)];
      r[8] |= (u32)one->sample << i * 4;
      r[10 + i] = ((u32)one->x & 0xffff) | (u32)one->y << 16;
    }
    // (Where samples' numbers would be, a coarse pixel's size is: one by one.)
    if (d->coarse && h == 0) r[8] = 0x0101;
    r[9] = info | info << 16;
    r[15] = pixels >> h * 16 & 0xffff;
  }
  // What lanes are given, 16 of them in a register, in the order the state has it (setup_fs_payload_gfx20()).
  u32 at = halves;
  for (u32 h = 0; h < halves; h++) {
    for (u32 mode = 0; mode < 6; mode++) {
      if (!(d->barycentrics >> mode & 1)) continue;
      float *one = (float *)(void *)t->grf[at], *two = (float *)(void *)t->grf[at + 1];
      grf_given(t, at, 2);
      at += 2;
      if (d->fast) {
        const struct square *four[4];
        for (u32 k = 0; k < 4; k++) four[k] = &q[least(h * 4 + k, n - 1)];
        u8 spots_[16][2];
        const bool middle = mode % 3 == MIDDLE || (mode % 3 == CENTROID && !d->several);
        for (u32 i = 0; i < 16 && !middle; i++) memcpy(spots_[i], spot_of(d, mode % 3, four[i / 4]->cover[i % 4], four[i / 4]->sample), 2);
        fast_shares(p, four, middle ? NULL : spots_, mode < 3, one, two);
        continue;
      }
      for (u32 i = 0; i < 16; i++) {
        const u32 lane = h * 16 + i;
        const struct square *sq = &q[least(lane / 4, n - 1)];
        const u8 *spot = spot_of(d, mode % 3, sq->cover[lane % 4], sq->sample);
        const double x = sq->x + (i32)(lane & 1) + spot[0] / 16.0, y = sq->y + (i32)(lane >> 1 & 1) + spot[1] / 16.0;
        const double b = at_plane(&p->share[1], x, y), e = at_plane(&p->share[2], x, y);
        if (mode < 3) {
          const double all = at_plane(&p->share[0], x, y) + b + e;
          one[i] = (float)(b / all);
          two[i] = (float)(e / all);
        } else {
          one[i] = (float)(b * p->w[1]);
          two[i] = (float)(e * p->w[2]);
        }
      }
    }
    const u32 *x = d->extra;
    const u32 zw = (u32)get(d->wm, WM_PositionZWInterpolationMode);
    const bool gives[3] = {on(x, PSX_PixelShaderUsesSourceDepth), on(x, PSX_PixelShaderUsesSourceW), get(x, PSX_InputCoverageMaskState) != 0};
    for (u32 k = 0; k < 3; k++) {
      if (!gives[k]) continue;
      u32 *r = grf_words(t, at);
      grf_given(t, at, 1);
      at++;
      for (u32 i = 0; i < 16; i++) {
        const u32 lane = h * 16 + i;
        const struct square *sq = &q[least(lane / 4, n - 1)];
        const u8 *spot = spot_of(d, zw == 3 ? SAMPLE : zw == 2 ? CENTROID : MIDDLE, sq->cover[lane % 4], sq->sample);
        const double px = sq->x + (i32)(lane & 1) + spot[0] / 16.0, py = sq->y + (i32)(lane >> 1 & 1) + spot[1] / 16.0;
        if (k == 0) r[i] = as_bits(held_depth(p, at_plane(&p->z, px, py)));
        else if (k == 1)
          r[i] = as_bits((float)(1 / (at_plane(&p->share[0], px, py) + at_plane(&p->share[1], px, py) + at_plane(&p->share[2], px, py))));
        else r[i] = sq->cover[lane % 4];
      }
    }
    if (h > 0) continue;
    const u32 offsets = (u32)get(packet(d->state, OP_PS), PS_PositionXYOffsetSelect);
    if (offsets != 0) {
      // (All 32 lanes' in one register: a byte across, a byte down.)
      grf_given(t, at, 1);
      for (u32 lane = 0; lane < 32; lane++) {
        const struct square *sq = &q[least(lane / 4, n - 1)];
        const u8 *spot = spot_of(d, offsets == 3 ? SAMPLE : CENTROID, sq->cover[lane % 4], sq->sample);
        memcpy(&t->grf[at][lane * 2], spot, 2);
      }
      at++;
    }
    if (on(x, PSX_PixelShaderRequiresSubpixelSampleOffsets)) {
      grf_given(t, at, 1);
      memset(t->grf[at], 0, GRF_BYTES);
      for (u32 k = 0; k < d->samples; k++) t->grf[at][k] = d->spots[k][0], t->grf[at][16 + k] = d->spots[k][1];
      at++;
    }
  }
  const u32 *x = d->extra;
  const bool perspective = on(x, PSX_PixelShaderRequiresPerspectiveBaryPlaneCoefficients) ||
                           on(x, PSX_PixelShaderRequiresSourceDepthAndOrWPlaneCoefficients);
  for (int k = 0; k < 2; k++) {
    if (k == 0 ? !perspective : !on(x, PSX_PixelShaderRequiresNonPerspectiveBaryPlaneCoefficients)) continue;
    for (u32 poly = 0; poly < polygons; poly++, at++) {
      float *r = (float *)(void *)t->grf[at];
      grf_given(t, at, 1);
      memset(r, 0, GRF_BYTES);
      const double x0 = p->x0, y0 = p->y0;
      for (int v = 1; v < 3; v++) {
        const double by = k == 0 ? 1 : p->w[v];
        r[v * 3 - 3] = (float)(p->share[v].b * by);
        r[v * 3 - 2] = (float)(p->share[v].a * by);
        r[v * 3 - 1] = (float)(at_plane(&p->share[v], x0, y0) * by);
      }
      r[6] = (float)x0;
      r[7] = (float)y0;
      if (k == 1) continue;
      r[8] = (float)p->z.b;
      r[9] = (float)p->z.a;
      r[10] = (float)at_plane(&p->z, x0, y0);
      for (int v = 0; v < 3; v++) {
        r[11] += (float)p->share[v].b;
        r[12] += (float)p->share[v].a;
        r[13] += (float)at_plane(&p->share[v], x0, y0);
      }
    }
  }
  s->given = at;
  // (Registers may be left out: blorp's shaders have barycentrics in mind that its state doesn't ask for, and don't look at them.)
  s->given = at;
  if (at > ps->start && ps->start > 0)
    say(d->x->c, WRONG, "%s: 3DSTATE_PS has a pixel shader's constants begin at register %u, and by the state (barycentrics, depth, w, coverage) "
                        "it's %u that's the first free one: they overwrite the last of what pixels are given",
        d->x->job.who, ps->start, at);
  // Then what attributes are and grow by, once for each polygon a thread may be of: all of them are this one.
  at = ps->start + ps->push_grfs;
  const u32 grfs = (d->attributes * 4 + 4) / 5;
  if (at + grfs * polygons <= GRFS) {
    for (u32 i = 0; i < grfs; i++)
      for (u32 poly = 0; poly < polygons; poly++) memcpy(t->grf[at + i * polygons + poly], p->setup[i], GRF_BYTES);
    grf_given(t, at, grfs * polygons);
  }
}
void shade_run(struct worker *w, struct thread *t, struct shading *s) {
  w->count.shaded += (u32)__builtin_popcount(s->pixels);
  if (!thread_run(w, t, NULL)) return;
  if (!s->tested)
    say(w->x->c, WRONG, "%s: a pixel shader ends without a render target write: the card hangs, as its pixels stay in the scoreboard",
        w->x->job.who);
}
/** One thread's worth of squares: 4, or 8 of them. */
static void shade(struct worker *w, struct draw *d, const struct prim *p, const struct square *q, u32 n, u32 kernel) {
  if (d->gathers != NULL) {
    pixels_add(w, d, p, q, n, kernel);
    return;
  }
  struct shading s;
  struct thread *const t = shade_new(w, d, p, q, n, kernel, &s);
  shade_given(w, t, &s);
  shade_run(w, t, &s);
}

static void shade_squares(struct worker *w, struct draw *d, const struct prim *p, const struct square *q, u32 n) {
  for (u32 i = 0; i < n && !w->reach.faulted;) {
    // The wide kernel, if there's enough for it; else the other.
    const u32 rest = n - i;
    const u32 k = d->ps_there[0] && d->ps_there[1] ? ((rest > 4) == d->ps_wide[1]) : d->ps_there[1];
    const u32 take = least(rest, d->ps_wide[k] ? 8 : 4);
    shade(w, d, p, &q[i], take, k);
    if (!pool_goes_on(w)) return;
    i += take;
  }
}
void pixel_shade(struct worker *w, struct draw *d, const struct prim *p, const struct square *squares, u32 n) {
  struct square left[32];
  u32 m = 0;
  for (u32 i = 0; i < n; i++) {
    struct square q = squares[i];
    u32 any = 0;
    for (u32 k = 0; k < 4; k++) {
      if (q.cover[k] == 0) continue;
      const i32 x = q.x + (i32)(k & 1), y = q.y + (i32)(k >> 1);
      // (If the shader has a say in it, that's only to see which needn't be shaded at all.)
      if (d->tests_first) q.cover[k] = (u16)pixel_test(w, d, p, x, y, q.cover[k], NULL, NULL, true);
      else if (!d->computes_depth && !d->computes_stencil && !d->stencil.write && !d->side_effects)
        q.cover[k] = pixel_test(w, d, p, x, y, q.cover[k], NULL, NULL, false) != 0 ? q.cover[k] : 0;
      any |= q.cover[k];
      if (!d->shades) w->count.passed += (u32)__builtin_popcount(q.cover[k]);
    }
    if (any != 0) left[m++] = q;
  }
  if (d->shades) shade_squares(w, d, p, left, m);
}
/** Tests a few squares; those of which something's left are moved to the front: how many. `looks`: it's only to see which needn't be shaded. */
static u32 test_squares(struct worker *w, struct draw *d, const struct prim *p, struct square *q, u32 n, bool looks) {
  u32 m = 0;
  for (u32 i = 0; i < n; i += 4) {
    const u32 some = least(n - i, 4);
    u16 left[16];
    if (!fast_test(w, d, p, &q[i], some, NULL, !looks, left))
      for (u32 k = 0; k < some * 4; k++) {
        const struct square *one = &q[i + k / 4];
        left[k] = (u16)pixel_test(w, d, p, one->x + (i32)(k & 1), one->y + (i32)(k >> 1 & 1), one->cover[k & 3], NULL, NULL, !looks);
      }
    for (u32 k = 0; k < some; k++) {
      u64 any;
      memcpy(&any, &left[k * 4], 8);
      if (any == 0) continue;
      struct square one = q[i + k];
      for (u32 c = 0; c < 4; c++) one.cover[c] = !looks || d->per_sample ? left[k * 4 + c] : left[k * 4 + c] != 0 ? one.cover[c] : 0;
      q[m++] = one;
    }
  }
  return m;
}
void pixel_shade_all(struct worker *w, struct draw *d, const struct prim *p, struct cover *c) {
  const bool tests = d->depth.test || d->depth.write || d->stencil.test || d->bounds;
  // (If the shader has a say in it, that's only to see which needn't be shaded at all.)
  const bool looks = !d->tests_first && !d->computes_depth && !d->computes_stencil && !d->stencil.write && !d->side_effects;
  bool tested = !tests || (!d->tests_first && !looks);
  // Of a pixel that's shaded all samples are, whichever of them were found to be hidden so early.
  struct cover before;
  const bool whole_pixels = !tested && looks && !d->per_sample && d->samples > 1;
  if (whole_pixels)
    for (u32 s = 0; s < d->samples; s++) memcpy(&before.rows[s][c->from], &c->rows[s][c->from], (c->end - c->from) * 4);
  if (!tested && fast_test_all(w, d, p, c, d->tests_first)) {
    tested = true;
    for (u32 y = c->from; whole_pixels && y < c->end; y++) {
      u32 any = 0;
      for (u32 s = 0; s < d->samples; s++) any |= c->rows[s][y];
      for (u32 s = 0; s < d->samples; s++) c->rows[s][y] = before.rows[s][y] & any;
    }
  }
  struct square q[TILE / 2 * TILE / 2];
  u32 n = fast_squares(c, d->samples, q);
  if (!tested) n = test_squares(w, d, p, q, n, looks);
  if (!d->shades) {
    for (u32 i = 0; i < n; i++) {
      u64 all;
      memcpy(&all, q[i].cover, 8);
      w->count.passed += (u32)__builtin_popcountll(all);
    }
    return;
  }
  if (!d->per_sample) {
    shade_squares(w, d, p, q, n);
    return;
  }
  // Each sample that some pixel has is a square of its own.
  struct square some[32];
  u32 m = 0;
  for (u32 i = 0; i < n; i++)
    for (u32 any = q[i].cover[0] | q[i].cover[1] | q[i].cover[2] | q[i].cover[3]; any != 0; any &= any - 1) {
      struct square one = q[i];
      one.sample = (u8)__builtin_ctz(any);
      for (int k = 0; k < 4; k++) one.cover[k] &= 1u << one.sample;
      some[m++] = one;
      if (m < COUNT(some)) continue;
      shade_squares(w, d, p, some, m);
      if (!pool_goes_on(w)) return;
      m = 0;
    }
  shade_squares(w, d, p, some, m);
}

// ---------------------------------------------------------------- clears

/** A rectangle of depth or stencil, which the workers share out by rows of tiles. */
struct clearing {
  const struct surface *s;
  u32 x0, y0, x1, y1;
  u8 texel[4];
  _Atomic u32 next;
};
static void clear_rows(struct worker *w, void *arg) {
  struct clearing *const c = arg;
  for (;;) {
    const u32 row = atomic_fetch_add(&c->next, 1), top = (c->y0 / TILE + row) * TILE;
    if (top >= c->y1 || !pool_goes_on(w)) break;
    fill(w, c->s, c->s->first_layer, c->s->first_level, c->x0, most(top, c->y0), c->x1, least(top + TILE, c->y1), c->texel);
  }
  pool_goes_on(w);
}
void clear_run(struct worker *w, void *arg) {
  struct context *x = w->x;
  const u32 *p = packet(&x->state, OP_WMHZ);
  struct draw *d = calloc(1, sizeof *d);
  if (d == NULL) return;
  d->x = x;
  d->state = &x->state;
  depth_state(d);
  if (d->depth.there && (on(p, WMHZ_DepthBufferResolveEnable) || on(p, WMHZ_DepthBufferPartialResolveEnable)))
    surface_resolved(w, &d->depth.s, d->depth.s.first_layer, d->depth.s.first_level);
  if (d->stencil.there && on(p, WMHZ_StencilBufferResolveEnable))
    surface_resolved(w, &d->stencil.s, d->stencil.s.first_layer, d->stencil.s.first_level);
  const u32 x0 = (u32)get(p, WMHZ_ClearRectangleXMin), y0 = (u32)get(p, WMHZ_ClearRectangleYMin), x1 = (u32)get(p, WMHZ_ClearRectangleXMax),
            y1 = (u32)get(p, WMHZ_ClearRectangleYMax);
  if ((1u << get(p, WMHZ_NumberOfMultisamples)) != (1u << get(packet(&x->state, OP_MS), MS_NumberOfMultisamples)))
    say(x->c, WRONG, "%s: 3DSTATE_WM_HZ_OP has another number of samples than 3DSTATE_MULTISAMPLE", x->job.who);
  for (int k = 0; k < 2; k++) {
    if (k == 0 ? !on(p, WMHZ_DepthBufferClearEnable) : !on(p, WMHZ_StencilBufferClearEnable)) continue;
    if (k == 0 ? !d->depth.there : !d->stencil.there) {
      say(x->c, WRONG, "%s: 3DSTATE_WM_HZ_OP clears %s, and there's no such buffer", x->job.who, k == 0 ? "depth" : "stencil");
      continue;
    }
    const struct surface *s = k == 0 ? &d->depth.s : &d->stencil.s;
    struct clearing c = {.s = s, .x0 = x0, .y0 = y0, .x1 = least(x1, minified(s->width, s->first_level)), .y1 = least(y1, minified(s->height, s->first_level)),
                         .texel = {(u8)get(p, WMHZ_StencilClearValue)}};
    if (k == 0) texel_encode(s->format, &(union texel){{real(p, WMHZ_DepthClearValue), 0, 0, 0}}, c.texel, 1);
    written_to(x, s, s->first_layer, s->first_level, false);
    if (c.x0 >= c.x1 || c.y0 >= c.y1) continue;
    // (A few pages aren't worth it to wake the others.)
    if ((u64)(c.x1 - c.x0) * (c.y1 - c.y0) * s->samples <= 64 * 64) clear_rows(w, &c);
    else pool_all(w, clear_rows, &c);
  }
  pool_goes_on(w);
  free(d);
}

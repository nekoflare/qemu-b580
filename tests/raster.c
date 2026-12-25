// Drawing around the shaders, the fast ways against the plain one: cards in
// this process are given the same draws, of random triangles, lines and points
// with random states, and what's in memory afterwards, what was counted and
// what was said has to be the same: of one that does everything a pixel at a
// time by one of the host's threads (B580_DRAW=slow), and others. And that one
// is held against what Intel's manual says of lines, outlines, layers and
// alpha's masks, each worked out here in another way.
//
//   raster [MILLISECONDS [SEED]]   RASTER_MS, RASTER_SEED do the same; ROUND=N does only that round,
//                                  and with HOLES every one has pages that aren't there
//   raster speed [NAME]            how long some usual things take: B580_THREADS, B580_DRAW, --shaders none
//
// The shaders are in tests/raster_code.txt.
#include "../src/render.h"
#include <linux/perf_event.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static u64 seed;
static u64 any(void) {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return seed * 0x2545f4914f6cdd1dull;
}
static u32 below(u32 n) { return (u32)((any() >> 20) % n); }
static bool one_in(u32 n) { return below(n) == 0; }
/** From a to b. */
static float between(float a, float b) { return a + (b - a) * (float)below(1 << 20) / (1 << 20); }
#define ONE_OF(...) ((const u32[]){__VA_ARGS__}[below(COUNT(((const u32[]){__VA_ARGS__})))])
static double seconds(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

// ----------------------------------------------------------------- cards

/** Where things are in the address space, which is one piece of video memory. */
enum { CODE = 0, DYNAMIC = 0x10000, STATES = 0x20000, VERTICES_AT = 0x100000, INDICES_AT = 0x700000, BUFFERS = 0x800000, BUFFER = 0x1000000, BUFFERS_N = 4 };
enum { SPACE_BYTES = BUFFERS + BUFFERS_N * BUFFER };
/** (The same memory is there twice: by a PAT entry that says it may be compressed, too.) */
static const u64 FROM = 0x100000000, FROM_PACKED = 0x200000000, IN_VRAM = 64 * MIB;
struct one_card {
  struct card c;
  struct job job;
  u8 *memory;
  const char *name;
  /** Where in video memory the next table goes, and the first is. */
  u32 taken, top;
  /** What it's drawing met a page that isn't there. */
  bool faulted;
  u64 fault;
};
static struct one_card *cards[8];
static u32 cards_n;

static u32 take(struct one_card *o) {
  const u32 at = o->taken;
  o->taken += PAGE;
  memset(vram(&o->c, at, PAGE, "the test"), 0, PAGE);
  return at;
}
static void map(struct one_card *o, u32 top, u64 va, u64 to) {
  u32 table = top;
  for (int level = 4; level > 0; level--) {
    u64 *e = (u64 *)(void *)vram(&o->c, table + (u32)(va >> (12 + 9 * level)) % 512 * 8, 8, "the test");
    if (*e == 0) *e = take(o) | 3;
    table = (u32)*e & ~(PAGE - 1);
  }
  *(u64 *)(void *)vram(&o->c, table + (u32)(va >> 12) % 512 * 8, 8, "the test") = to == 0 ? 0 : to | 0x801 | 2 | (va >= FROM_PACKED ? 1 << 3 : 0);
}
static struct one_card *card_with(const char *name, const char *threads, const char *how, int shaders) {
  struct one_card *o = calloc(1, sizeof *o);
  if (threads != NULL) setenv("B580_THREADS", threads, 1);
  if (how != NULL) setenv("B580_DRAW", how, 1);
  o->name = name;
  if (shaders >= 0) o->c.o.shaders = shaders;
  card_new(&o->c);
  o->taken = 0x100000;
  const u32 top = take(o);
  o->top = top;
  for (u64 p = 0; p < SPACE_BYTES; p += PAGE) map(o, top, FROM + p, IN_VRAM + p), map(o, top, FROM_PACKED + p, IN_VRAM + p);
  poke(&o->c, 0x4800 + 4, BIT(9));
  o->job = (struct job){.engine = RCS0, .who = "rcs0", .space = {top | 0x1b, 1}};
  o->memory = vram(&o->c, IN_VRAM, SPACE_BYTES, "the test");
  return cards[cards_n++] = o;
}
static void command(struct one_card *o, const u32 *w, u32 n) {
  while (!o->faulted) {
    const enum result r = render_command(&o->c, &o->job, w, n);
    if (r == MORE) continue;
    if (r == FAULTED) {
      o->faulted = true;
      o->fault = render_faulted(&o->c);
      render_fresh(&o->c, RCS0);
    }
    return;
  }
}

// --------------------------------------------------------------- shaders

static const char *const SHADERS[] = {"plain16", "plain32", "two16",   "two32",  "halves32", "kill16",
                                      "kill32",  "depth16", "depth32", "dual16", "whole16",  "mask16", "mask32"};
enum { PLAIN16, PLAIN32, TWO16, TWO32, HALVES32, KILL16, KILL32, DEPTH16, DEPTH32, DUAL16, WHOLE16, MASK16, MASK32, SHADERS_N };
static bool wide(u32 shader) { return shader == PLAIN32 || shader == TWO32 || shader == HALVES32 || shader == KILL32 || shader == DEPTH32 || shader == MASK32; }
/** Each gets a KiB. */
static void load_shaders(void) {
  FILE *f = fopen("tests/raster_code.txt", "r");
  if (f == NULL) printf("no tests/raster_code.txt\n"), exit(1);
  char line[400];
  u32 which = 0, at = 0;
  while (fgets(line, sizeof line, f) != NULL) {
    if (line[0] == '=') {
      for (which = 0, at = 0; which < SHADERS_N; which++)
        if (strncmp(line + 3, SHADERS[which], strlen(SHADERS[which])) == 0 && line[3 + strlen(SHADERS[which])] == ':') break;
      if (which == SHADERS_N) printf("an unknown shader: %s", line), exit(1);
    }
    if (strncmp(line, ".code", 5) != 0) continue;
    char *p = line + 5;
    for (;;) {
      char *end;
      const u32 w = (u32)strtoul(p, &end, 16);
      if (end == p) break;
      p = end;
      for (u32 i = 0; i < cards_n; i++) memcpy(cards[i]->memory + CODE + which * 1024 + at, &w, 4);
      at += 4;
    }
  }
  fclose(f);
}

// --------------------------------------------------------------- what's drawn

struct target {
  u32 format, tile, pitch, bytes, align;
  /** It's a 3D one, whose slices are the layers; and which channels of the shader's its own are (as the state has them; 0: as they come). */
  bool deep;
  u8 select[4];
};
struct corner {
  u32 header[4];
  float at[4], color[2][4];
};
struct scene {
  u32 width, height, layers, level, samples_log2;
  /** Rows from a layer to the next: of colors, and of depth and stencil. */
  u32 layer, deep_layer;
  struct target target[2], depth, stencil;
  /** Hardware's: 1, 3 or 5; 0: none. */
  u32 depth_format;
  bool has_stencil;
  u32 blend[17], cc[6], dst[4];
  float viewport[2][16], limits[2][2];
  u32 scissor[2][2];
  u32 shader, other;
  bool both;
  u32 raster1, clip1, clip2, clip3, wm1, psx1, topology, sample_mask;
  float line, point, bias, slope, bias_clamp;
  bool last, transforms, scissors, bounds, indexed, statistics;
  float bounds_low, bounds_high;
  u32 rectangle[4];
  u32 dbt;
  /** Draws, each of so many vertices from there on. */
  struct {
    u32 first, count, instances, shader, other;
    bool both;
  } draw[600];
  u32 draws, vertices;
  /** To depth, before: by a command of its own. */
  bool clears;
  float clear_to;
  /** Of the attributes in memory: 0, or others. */
  u32 attribute[2];
  /** What's more in 3DSTATE_SBE and _SWIZ: attributes that come from elsewhere, points' own, the primitive's number. */
  u32 more1, sprites, swizzle[9];
  /** An attribute more, the so manieth (from 1 on; 0: none), of which the shader is to get no component: what it gets is the same. */
  u32 gap;
  /** Pixels are blocks of a target that's cleared. */
  bool fast_clear;
  /** Pages of the buffers that aren't there. */
  u32 holes, hole[4];
  /** A mistake of a driver's; 0: none. */
  u32 mistake;
  /** Everything that's touched is changed, and memory may be compressed. */
  bool exact, packed;
  /** Bytes of each buffer that are looked at. */
  u32 used[BUFFERS_N];
};
static struct corner corners[60000];

/** Sets a field of a packet's or a state's words. */
static void put(u32 *w, u32 field, u64 v) {
  const u32 at = field & 0x1fff, bits = (field >> 13 & 63) + 1, kind = field >> 19 & 7;
  if (kind == 3) v >>= at % 32;
  for (u32 i = 0; i < bits; i++) {
    const u32 b = at + i;
    w[b / 32] = (w[b / 32] & ~BIT(b % 32)) | (u32)(v >> i & 1) << b % 32;
  }
}
static u32 words_of(u32 op) {
  for (u32 i = 0; i < PACKETS_COUNT; i++)
    if (PACKETS[i].opcode == op) return op == OP_PRIM ? 7 : PACKETS[i].words;
  printf("no command %04x\n", op);
  exit(1);
}
struct packed {
  u32 w[48], n;
};
static struct packed begin(u32 op) {
  struct packed p = {.n = words_of(op)};
  p.w[0] = op << 16 | (p.n > 1 ? p.n - 2 : 0);
  return p;
}
#define SEND(op, ...)               \
  do {                              \
    struct packed p_ = begin(op);   \
    u32 *const w = p_.w;            \
    (void)w;                        \
    __VA_ARGS__;                    \
    command(o, p_.w, p_.n);         \
  } while (0)

/** A surface's state, with levels and layers as the scene has them. */
static void surface_put(u32 *w, const struct scene *s, const struct target *t, u64 at) {
  memset(w, 0, 64);
  put(w, SS_SurfaceType, t->deep ? TYPE_3D : TYPE_2D);
  put(w, SS_SurfaceFormat, t->format);
  put(w, SS_TileMode, t->tile);
  put(w, SS_SurfaceHorizontalAlignment, t->align);
  put(w, SS_SurfaceVerticalAlignment, 1);
  put(w, SS_SurfaceArray, s->layers > 1 && !t->deep);
  put(w, SS_SurfaceQPitch, s->layer / 4);
  put(w, SS_Width, s->width - 1);
  put(w, SS_Height, s->height - 1);
  put(w, SS_SurfacePitch, t->pitch - 1);
  put(w, SS_Depth, s->layers - 1);
  put(w, SS_RenderTargetViewExtent, s->layers - 1);
  put(w, SS_NumberOfMultisamples, s->samples_log2);
  put(w, SS_MIPCountLOD, s->level);
  put(w, SS_MipTailStartLOD, 14);
  const bool plain = t->select[0] == 0;
  put(w, SS_ShaderChannelSelectRed, plain ? 4 : t->select[0]);
  put(w, SS_ShaderChannelSelectGreen, plain ? 5 : t->select[1]);
  put(w, SS_ShaderChannelSelectBlue, plain ? 6 : t->select[2]);
  put(w, SS_ShaderChannelSelectAlpha, plain ? 7 : t->select[3]);
  put(w, SS_SurfaceBaseAddress, at);
}

#define BUFFERS_FROM ((s->packed ? FROM_PACKED : FROM) + BUFFERS)
enum { SAMPLES_DIFFER = 1, NO_SURFACE, ODD_PITCH, BLENDING_DIFFERS, NO_VERTICES, ODD_DEPTH, ODD_TABLE, LINEAR_DEPTH, ODD_REGISTER, NOT_DRAWN_TO, MISTAKES };
static void draw_scene(struct one_card *o, const struct scene *s) {
  u8 *const m = o->memory;
  // States in memory: the binding table, surfaces; blending, viewports.
  u32 *const table = (u32 *)(void *)(m + STATES), *const dynamic = (u32 *)(void *)(m + DYNAMIC);
  for (u32 i = 0; i < 2; i++) {
    table[i] = 0x1000 + i * 64;
    surface_put(&table[0x400 + i * 16], s, &s->target[i], BUFFERS_FROM + i * BUFFER);
  }
  if (s->mistake == NO_SURFACE) memset(&table[0x400], 0, 64);
  if (s->mistake == ODD_PITCH) put(&table[0x400], SS_SurfacePitch, s->target[0].pitch + 64 - 1);
  if (s->mistake == ODD_TABLE) table[0] += 4;
  if (s->mistake == NOT_DRAWN_TO) put(&table[0x400], SS_SurfaceFormat, 0x186);
  memcpy(&dynamic[0], s->blend, sizeof s->blend);
  memcpy(&dynamic[0x40], s->cc, sizeof s->cc);
  memcpy(&dynamic[0x80], s->viewport, sizeof s->viewport);
  memcpy(&dynamic[0x100], s->limits, sizeof s->limits);
  memcpy(&dynamic[0x140], s->scissor, sizeof s->scissor);
  memcpy(m + VERTICES_AT, corners, s->vertices * sizeof corners[0]);
  if (s->indexed)
    for (u32 i = 0; i < s->vertices; i++) ((u32 *)(void *)(m + INDICES_AT))[i] = i;

  SEND(OP_SBA, put(w, SBA_SurfaceStateBaseAddressModifyEnable, 1), put(w, SBA_SurfaceStateBaseAddress, FROM + STATES),
       put(w, SBA_DynamicStateBaseAddressModifyEnable, 1), put(w, SBA_DynamicStateBaseAddress, FROM + DYNAMIC),
       put(w, SBA_InstructionBaseAddressModifyEnable, 1), put(w, SBA_InstructionBaseAddress, FROM + CODE),
       put(w, SBA_DynamicStateBufferSizeModifyEnable, 1), put(w, SBA_DynamicStateBufferSize, 16));
  SEND(OP_POOL, put(w, POOL_BindingTablePoolBaseAddress, FROM + STATES));
  for (u32 i = 0; i < 4; i++) SEND(OP_URB + i, if (i == 0) put(w, URB_VSURBStartingAddressSlice0, 4), put(w, URB_VSNumberOfURBEntriesSlice0, 2000));
  static const u16 nothing[] = {OP_VS, OP_HS, OP_TE, OP_DS, OP_GS, OP_SO, OP_SGVS, OP_SGVS2, OP_HZ, OP_WMHZ, OP_AAL, OP_WMC, OP_PSO, OP_MESH, OP_TASK, OP_VF, OP_VFC, OP_REP};
  for (u32 i = 0; i < COUNT(nothing); i++) SEND(nothing[i], );
  SEND(OP_MODE, put(w, MODE_EnableOOOReadsInRCPB, 1), put(w, MODE_EnableOOOReadsInRCPBMask, 1));
  SEND(OP_VFS, put(w, VFS_StatisticsEnable, 1));
  SEND(OP_BSP, put(w, BSP_BlendStatePointer, 0), put(w, BSP_BlendStatePointerValid, 1));
  SEND(OP_CCP, put(w, CCP_ColorCalcStatePointer, 0x100), put(w, CCP_ColorCalcStatePointerValid, 1));
  SEND(OP_VSF, put(w, VSF_SFClipViewportPointer, 0x200));
  SEND(OP_VCC, put(w, VCC_CCViewportPointer, 0x400));
  SEND(OP_SCP, put(w, SCP_ScissorRectPointer, 0x500));
  SEND(OP_BTP + 4, );
  SEND(OP_CLIP, w[1] = s->clip1; w[2] = s->clip2; w[3] = s->clip3);
  SEND(OP_RAS, w[1] = s->raster1; w[2] = as_bits(s->bias); w[3] = as_bits(s->slope); w[4] = as_bits(s->bias_clamp));
  SEND(OP_SF, put(w, SF_ViewportTransformEnable, s->transforms), put(w, SF_LineWidth, (u64)(s->line * 128)),
       put(w, SF_PointWidth, (u64)(s->point * 8)), put(w, SF_PointWidthSource, 1), put(w, SF_TriangleFanProvokingVertexSelect, 2),
       put(w, SF_TriangleStripListProvokingVertexSelect, 2), put(w, SF_LineStripListProvokingVertexSelect, 1),
       put(w, SF_LastPixelEnable, s->last));
  SEND(OP_WM, w[1] = s->wm1);
  // (The first card has none, or all four would agree on what's wrong.)
  const u32 gap = o == cards[0] ? 0 : s->gap;
  u32 sources[2] = {0, 0};
  for (u32 i = 0, from = 0; i < 3 && gap != 0; i++) sources[i / 2] |= (i == gap - 1 ? 0 : from++) << i % 2 * 16;
  SEND(OP_SBE, put(w, SBE_NumberOfSFOutputAttributes, gap != 0 ? 3 : 2), put(w, SBE_VertexURBEntryReadOffset, 1), put(w, SBE_VertexURBEntryReadLength, 1),
       put(w, SBE_ForceVertexURBEntryReadOffset, 1), put(w, SBE_ForceVertexURBEntryReadLength, 1),
       put(w, SBE_ConstantInterpolationEnable, s->shader == WHOLE16 ? 7 : 0), put(w, SBE_PointSpriteTextureCoordinateEnable, s->sprites), w[1] |= s->more1,
       w[4] = w[5] = ONES; if (gap != 0) put(w, SBE_AttributeSwizzleEnable, 1), w[4] &= ~(3u << (gap - 1) * 2));
  SEND(OP_SWIZ, for (u32 i = 1; i < COUNT(s->swizzle); i++) w[i] = s->swizzle[i]; if (gap != 0) w[1] = sources[0], w[2] = sources[1]);
  SEND(OP_MS, put(w, MS_NumberOfMultisamples, s->samples_log2 ^ (s->mistake == SAMPLES_DIFFER)));
  SEND(OP_SM, put(w, SM_SampleMask, s->sample_mask));
  // (Any places do, so long as each is another: a sample's bits, mixed.)
  SEND(OP_PAT, for (u32 i = 1; i < p_.n; i++) w[i] = 0x9b2e67d1u * i ^ 0x35ac0f48u);
  SEND(OP_DR, put(w, DR_ClippedDrawingRectangleXMin, s->rectangle[0]), put(w, DR_ClippedDrawingRectangleYMin, s->rectangle[1]),
       put(w, DR_ClippedDrawingRectangleXMax, s->rectangle[2]), put(w, DR_ClippedDrawingRectangleYMax, s->rectangle[3]));
  SEND(OP_DB, put(w, DB_SurfaceType, s->depth_format != 0 ? TYPE_2D : TYPE_NULL); put(w, DB_SurfaceFormat, s->depth_format != 0 ? s->depth_format : 1);
       put(w, DB_TiledMode, s->mistake == LINEAR_DEPTH ? 0 : s->depth.tile); put(w, DB_Width, s->width - 1); put(w, DB_Height, s->height - 1); put(w, DB_SurfacePitch, s->depth.pitch - 1);
       put(w, DB_SurfaceQPitch, s->deep_layer / 4); put(w, DB_MipTailStartLOD, 14); put(w, DB_LOD, s->level); put(w, DB_Depth, s->layers - 1);
       put(w, DB_RenderTargetViewExtent, s->layers - 1); put(w, DB_SurfaceBaseAddress, BUFFERS_FROM + 2 * BUFFER + (s->mistake == ODD_DEPTH ? 256 : 0)); put(w, DB_DepthWriteEnable, 1));
  SEND(OP_SB, put(w, SB_SurfaceType, s->has_stencil ? TYPE_2D : TYPE_NULL); put(w, SB_TiledMode, s->stencil.tile); put(w, SB_Width, s->width - 1);
       put(w, SB_Height, s->height - 1); put(w, SB_SurfacePitch, s->stencil.pitch - 1); put(w, SB_SurfaceQPitch, s->deep_layer / 4); put(w, SB_MipTailStartLOD, 14);
       put(w, SB_SurfLOD, s->level); put(w, SB_Depth, s->layers - 1); put(w, SB_RenderTargetViewExtent, s->layers - 1);
       put(w, SB_SurfaceBaseAddress, BUFFERS_FROM + 3 * BUFFER); put(w, SB_StencilWriteEnable, 1));
  SEND(OP_DST, w[1] = s->dst[1]; w[2] = s->dst[2]; w[3] = s->dst[3]);
  SEND(OP_DBT, put(w, DBT_DepthBoundsTestEnable, s->bounds), w[2] = as_bits(s->bounds_low), w[3] = as_bits(s->bounds_high));
  SEND(OP_PSB, put(w, PSB_HasWriteableRT, 1), put(w, PSB_ColorBufferBlendEnable, on(&s->blend[1], BE_ColorBufferBlendEnable) != (s->mistake == BLENDING_DIFFERS)));
  SEND(OP_VFT, put(w, VFT_PrimitiveTopologyType, s->topology));
  // Four elements of four words each; one buffer.
  u32 ve[9] = {OP_VES << 16 | 7}, vb[5] = {OP_VBS << 16 | 3}, ib[5] = {OP_IB << 16 | 3};
  for (u32 i = 0; i < 4; i++) {
    u32 *const e = &ve[1 + i * 2];
    put(e, VE_Valid, 1);
    put(e, VE_SourceElementFormat, i == 0 ? 2 : i == 1 ? 0 : s->attribute[i - 2]);
    put(e, VE_SourceElementOffset, i * 16);
    put(e, VE_Component0Control, 1), put(e, VE_Component1Control, 1), put(e, VE_Component2Control, 1), put(e, VE_Component3Control, 1);
  }
  command(o, ve, 9);
  put(&vb[1], VB_AddressModifyEnable, 1);
  put(&vb[1], VB_BufferPitch, sizeof corners[0]);
  put(&vb[1], VB_BufferStartingAddress, FROM + VERTICES_AT);
  put(&vb[1], VB_BufferSize, s->mistake == NO_VERTICES ? 0 : INDICES_AT - VERTICES_AT);
  command(o, vb, 5);
  put(ib, IB_IndexFormat, 2);
  put(ib, IB_BufferStartingAddress, FROM + INDICES_AT);
  put(ib, IB_BufferSize, BUFFERS - INDICES_AT);
  command(o, ib, 5);
  for (u32 i = 0; i < 4; i++) SEND(OP_VFI, put(w, VFI_VertexElementIndex, i));

  if (s->clears && (s->depth_format != 0 || s->has_stencil)) {
    SEND(OP_WMHZ, put(w, WMHZ_DepthBufferClearEnable, s->depth_format != 0), put(w, WMHZ_StencilBufferClearEnable, s->has_stencil),
         put(w, WMHZ_NumberOfMultisamples, s->samples_log2), put(w, WMHZ_StencilClearValue, 0x35), put(w, WMHZ_ClearRectangleXMin, s->rectangle[0]),
         put(w, WMHZ_ClearRectangleYMin, s->rectangle[1]), put(w, WMHZ_ClearRectangleXMax, s->rectangle[2] + 1),
         put(w, WMHZ_ClearRectangleYMax, s->rectangle[3] + 1), w[5] = as_bits(s->clear_to));
    SEND(OP_WMHZ, );
  }
  for (u32 i = 0; i < s->draws; i++) {
    const u32 one = s->draw[i].shader, two = s->draw[i].other;
    if (i == 0 || one != s->draw[i - 1].shader || two != s->draw[i - 1].other || s->draw[i].both != s->draw[i - 1].both) {
      SEND(OP_PS, put(w, PS_Kernel0Enable, 1), put(w, PS_Kernel0SIMDWidth, wide(one)), put(w, PS_KernelStartPointer0, one * 1024),
           put(w, PS_DispatchGRFStartRegisterForConstantSetupData0, (wide(one) ? 6 : 3) + (s->mistake == ODD_REGISTER)), put(w, PS_BindingTableEntryCount, 2),
           put(w, PS_SinglePrecisionDenormalMode, 1), put(w, PS_MaximumNumberOfThreadsPerPSD, 63), put(w, PS_RenderTargetFastClearEnable, s->fast_clear);
           if (s->draw[i].both) put(w, PS_Kernel1Enable, 1), put(w, PS_Kernel1SIMDWidth, wide(two)), put(w, PS_KernelStartPointer1, two * 1024),
           put(w, PS_DispatchGRFStartRegisterForConstantSetupData1, wide(two) ? 6 : 3));
      const u32 kills = one == KILL16 || one == KILL32, z = one == DEPTH16 || one == DEPTH32;
      SEND(OP_PSX, w[1] = s->psx1, put(w, PSX_PixelShaderValid, 1), put(w, PSX_PixelShaderKillsPixel, kills),
           put(w, PSX_PixelShaderComputedDepthMode, z), put(w, PSX_OMaskPresentToRenderTarget, one == MASK16 || one == MASK32));
    }
    SEND(OP_PRIM, put(w, PRIM_VertexCountPerInstance, s->draw[i].count), put(w, PRIM_StartVertexLocation, s->draw[i].first),
         put(w, PRIM_InstanceCount, s->draw[i].instances), put(w, PRIM_VertexAccessType, s->indexed));
  }
  const u32 flush[6] = {0x7a000004, BIT(12) | BIT(0) | BIT(10) | BIT(20)};
  render_flush(&o->c, &o->job, flush[0], flush[1]);
}

// ----------------------------------------------------------------- chance

/** Formats that are drawn to: the usual ones, more often; and the bytes of a texel. */
static u32 bytes_of(u32 format) { return format_of(format)->bits / 8; }
static u32 some_format(bool whole) {
  if (whole) return ONE_OF(2, 131, 135, 196, 203, 207, 215, 1, 202, 209);
  if (one_in(3)) return ONE_OF(192, 199);
  if (one_in(3)) return ONE_OF(193, 200, 132, 0, 194, 211, 216, 320, 133, 209, 233, 234, 238);
  for (;;) {
    const u32 n = below(FORMATS_COUNT);
    const struct format *f = &FORMATS[n];
    if (f->codec != PLAIN || f->bits > 128 || f->bits % 8 != 0 || (f->bits / 8 & (f->bits / 8 - 1)) != 0 || !format_is_float(f)) continue;
    if (f->c[0].type == CH_NONE || f->c[0].type == CH_RAW || f->spread != SPREAD_NONE) continue;
    return f->number;
  }
}
static u32 tile_width(u32 tile, u32 bytes, u32 samples) {
  // (For tiles of 64 KiB the widest there are.)
  return tile == LINEAR ? 64 : tile == TILE_X ? 512 : tile == TILE4 ? 128 : bytes >= 4 || samples > 1 ? 1024 : 512;
}
static void pitch_of(const struct scene *s, struct target *t, u32 across) {
  const u32 w = tile_width(t->tile, t->bytes, 1u << s->samples_log2);
  t->pitch = round_up((s->width + 64) * across * t->bytes, w);
}
static bool random_scene(struct scene *s) {
  memset(s, 0, sizeof *s);
  const u32 size = below(4);
  s->width = size == 0 ? 1 + below(20) : 40 + below(260);
  s->height = size == 0 ? 1 + below(20) : 20 + below(200);
  s->samples_log2 = one_in(3) ? 1 + below(4) : 0;
  s->layers = one_in(5) ? 1 + below(3) : 1;
  s->level = s->samples_log2 == 0 && one_in(5) ? below(3) : 0;
  const u32 w = most(1, s->width >> s->level), h = most(1, s->height >> s->level), samples = 1u << s->samples_log2;
  s->shader = one_in(2) ? below(2) : one_in(6) ? WHOLE16 : below(SHADERS_N);
  // (A mask is only there with several samples; whole numbers aren't blended.)
  if (samples != 1 && one_in(5)) s->shader = one_in(2) ? MASK16 : MASK32;
  if ((s->shader == MASK16 || s->shader == MASK32) && samples == 1) s->shader = PLAIN16;
  if (samples == 16 && wide(s->shader)) s->shader = PLAIN16;
  const bool whole = s->shader == WHOLE16, two = s->shader == TWO16 || s->shader == TWO32;
  for (u32 i = 0; i < 2; i++) {
    struct target *t = &s->target[i];
    t->format = some_format(whole);
    t->bytes = bytes_of(t->format);
    t->tile = samples > 1 ? TILE64 : one_in(2) ? TILE4 : below(4);
    t->align = ONE_OF(1, 2, 3);
    t->deep = samples == 1 && t->tile != TILE_X && one_in(6);
    if (one_in(8))
      for (int k = 0; k < 4; k++) t->select[k] = (u8)(4 + (k < 3 && one_in(2) ? 2 - k : k));
    pitch_of(s, t, 2);
  }
  s->depth_format = one_in(3) ? 0 : ONE_OF(1, 1, 1, 3, 5);
  s->depth.bytes = s->depth_format == 5 ? 2 : 4;
  s->depth.tile = samples > 1 || one_in(3) ? 1 : 3;
  s->has_stencil = one_in(3);
  s->stencil.bytes = 1;
  s->stencil.tile = samples > 1 || one_in(3) ? 1 : 3;
  const u32 across = samples >= 8 ? 4 : samples >= 2 ? 2 : 1;
  pitch_of(s, &s->depth, across * 2);
  pitch_of(s, &s->stencil, across * 2);

  // Blending.
  put(&s->blend[0], BLEND_IndependentAlphaBlendEnable, one_in(2));
  put(&s->blend[0], BLEND_AlphaToCoverageEnable, one_in(8));
  put(&s->blend[0], BLEND_AlphaToCoverageDitherEnable, one_in(2));
  put(&s->blend[0], BLEND_AlphaToOneEnable, one_in(8));
  put(&s->blend[0], BLEND_AlphaTestEnable, one_in(8));
  put(&s->blend[0], BLEND_AlphaTestFunction, below(8));
  for (u32 i = 0; i < 8; i++) {
    u32 *const e = &s->blend[1 + 2 * i];
    const bool usual = one_in(2), blends = one_in(2);
    static const u8 factors[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 17, 18, 19, 20, 21, 23, 24, 25, 26};
    put(e, BE_ColorBufferBlendEnable, blends && !whole);
    put(e, BE_SourceBlendFactor, usual ? ONE_OF(1, 3) : factors[below(COUNT(factors))]);
    put(e, BE_DestinationBlendFactor, usual ? ONE_OF(1, 19, 17) : factors[below(COUNT(factors))]);
    put(e, BE_SourceAlphaBlendFactor, usual ? ONE_OF(1, 3) : factors[below(COUNT(factors))]);
    put(e, BE_DestinationAlphaBlendFactor, usual ? ONE_OF(1, 19, 17) : factors[below(COUNT(factors))]);
    put(e, BE_ColorBlendFunction, usual ? 0 : below(5));
    put(e, BE_AlphaBlendFunction, usual ? 0 : below(5));
    put(e, BE_PreBlendColorClampEnable, !one_in(4));
    put(e, BE_PostBlendColorClampEnable, !one_in(4));
    put(e, BE_PreBlendSourceOnlyClampEnable, one_in(6));
    put(e, BE_ColorClampRange, usual ? 2 : below(3));
    put(e, BE_LogicOpEnable, !blends && one_in(8));
    put(e, BE_LogicOpFunction, below(16));
    if (one_in(4)) e[0] |= below(16);
  }
  for (u32 i = 0; i < 4; i++) s->cc[2 + i] = as_bits(between(-0.2f, 1.2f));
  s->cc[0] = below(2);
  s->cc[1] = s->cc[0] ? as_bits(between(0, 1)) : below(256);

  // Depth and stencil.
  put(s->dst, DST_DepthTestEnable, !one_in(4));
  put(s->dst, DST_DepthBufferWriteEnable, !one_in(4));
  put(s->dst, DST_DepthTestFunction, one_in(2) ? ONE_OF(2, 4, 7) : below(8));
  put(s->dst, DST_StencilTestEnable, s->has_stencil);
  put(s->dst, DST_StencilBufferWriteEnable, !one_in(4));
  put(s->dst, DST_DoubleSidedStencilEnable, one_in(2));
  static const u32 threes[] = {DST_StencilTestFunction, DST_BackfaceStencilTestFunction, DST_StencilFailOp, DST_StencilPassDepthFailOp,
                               DST_StencilPassDepthPassOp, DST_BackfaceStencilFailOp, DST_BackfaceStencilPassDepthFailOp, DST_BackfaceStencilPassDepthPassOp};
  for (u32 i = 0; i < COUNT(threes); i++) put(s->dst, threes[i], below(8));
  s->dst[2] = one_in(2) ? 0xffffffff : (u32)any();
  s->dst[3] = (u32)any() & 0xffff0000;
  s->bounds = one_in(10);
  s->bounds_low = between(0, 0.5f);
  s->bounds_high = between(0.5f, 1);
  s->clears = one_in(3);
  s->clear_to = between(0, 1);

  // Primitives.
  s->topology = one_in(2) ? 4 : ONE_OF(1, 2, 3, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 5, 5);
  s->transforms = !one_in(4);
  const bool clips = s->transforms && !one_in(4);
  u32 clip[4] = {0};
  put(clip, CLIP_StatisticsEnable, 1);
  put(clip, CLIP_ClipEnable, clips);
  put(clip, CLIP_ViewportXYClipTestEnable, 1);
  put(clip, CLIP_GuardbandClipTestEnable, one_in(2));
  put(clip, CLIP_APIMode, one_in(2));
  put(clip, CLIP_PerspectiveDivideDisable, one_in(6));
  put(clip, CLIP_MaximumVPIndex, one_in(3));
  put(clip, CLIP_ForceZeroRTAIndexEnable, one_in(3));
  put(clip, CLIP_MinimumPointWidth, 1);
  put(clip, CLIP_MaximumPointWidth, 0x7ff);
  put(clip, CLIP_UserClipDistanceClipTestEnableBitmask, one_in(6) ? below(16) : 0);
  put(clip, CLIP_ForceUserClipDistanceClipTestEnableBitmask, 1);
  s->clip1 = clip[1], s->clip2 = clip[2], s->clip3 = clip[3];
  u32 raster[5] = {0};
  put(raster, RAS_CullMode, one_in(2) ? 1 : 1 + below(3));
  put(raster, RAS_FrontWinding, below(2));
  put(raster, RAS_FrontFaceFillMode, one_in(8) ? below(3) : 0);
  put(raster, RAS_BackFaceFillMode, one_in(8) ? below(3) : 0);
  put(raster, RAS_DXMultisampleRasterizationEnable, samples > 1 ? !one_in(4) : one_in(4));
  put(raster, RAS_APIMode, below(3));
  put(raster, RAS_ViewportZNearClipTestEnable, below(2));
  put(raster, RAS_ViewportZFarClipTestEnable, below(2));
  put(raster, RAS_ScissorRectangleEnable, one_in(2));
  put(raster, RAS_GlobalDepthOffsetEnableSolid, one_in(4));
  put(raster, RAS_GlobalDepthOffsetEnableWireframe, one_in(2));
  put(raster, RAS_GlobalDepthOffsetEnablePoint, one_in(2));
  s->raster1 = raster[1];
  s->bias = between(-4, 4), s->slope = between(-2, 2), s->bias_clamp = one_in(2) ? 0 : between(-0.1f, 0.1f);
  s->line = one_in(3) ? 0 : one_in(2) ? 1 : between(0, 7);
  s->last = one_in(4);
  s->point = one_in(2) ? 1 : between(0.2f, 40);
  s->indexed = one_in(4);
  u32 wm[2] = {0};
  put(wm, WM_BarycentricInterpolationMode, 1u << (samples > 1 ? below(3) : 0) << (one_in(4) ? 3 : 0));
  put(wm, WM_StatisticsEnable, 1);
  put(wm, WM_PointRasterizationRule, one_in(2));
  put(wm, WM_EarlyDepthStencilControl, one_in(6) ? 2 : 0);
  s->wm1 = wm[1];
  u32 psx[2] = {0};
  put(psx, PSX_PixelShaderIsPerSample, samples > 1 && one_in(4));
  s->psx1 = psx[1];
  s->sample_mask = one_in(4) ? (u32)any() & 0xffff : 0xffff;
  for (u32 v = 0; v < 2; v++) {
    const float vw = v == 0 ? (float)w : between(1, (float)w), vh = v == 0 ? (float)h : between(1, (float)h);
    const float vp[16] = {vw / 2, one_in(2) ? -vh / 2 : vh / 2, between(0.2f, 1), vw / 2, vh / 2, between(0, 0.3f), 0, 0, -4, 4, -4, 4, 0, vw - 1, 0, vh - 1};
    memcpy(s->viewport[v], vp, sizeof vp);
    s->limits[v][0] = one_in(2) ? 0 : between(0, 0.4f);
    s->limits[v][1] = one_in(2) ? 1 : between(0.5f, 1);
    const u32 x0 = below(w), y0 = below(h), x1 = x0 + below(w), y1 = y0 + below(h);
    s->scissor[v][0] = x0 | y0 << 16;
    s->scissor[v][1] = x1 | y1 << 16;
  }
  s->rectangle[2] = one_in(4) ? below(w) : w - 1 + 4 * below(2);
  s->rectangle[3] = one_in(4) ? below(h) : h - 1 + 4 * below(2);
  if (one_in(4)) s->rectangle[0] = below(s->rectangle[2] + 1), s->rectangle[1] = below(s->rectangle[3] + 1);

  if (one_in(5))
    for (u32 i = 0; i < 2; i++) s->attribute[i] = whole ? ONE_OF(2, 1, 66, 134, 135, 215) : ONE_OF(64, 133, 216, 132, 199, 128);
  // Vertices: large ones, small ones, thin ones, on whole pixels or halves, behind the eye.
  const u32 all = 3 + below(one_in(3) ? 900 : 120);
  s->vertices = all;
  const float spread = one_in(3) ? 2.6f : one_in(2) ? 0.3f : 0.05f;
  const bool deep = one_in(3), colorful = one_in(5);
  const u32 round = below(3);
  float cx = 0, cy = 0;
  for (u32 i = 0; i < all; i++) {
    struct corner *v = &corners[i];
    memset(v, 0, sizeof *v);
    if (i % 3 == 0 || one_in(8)) cx = between(-1.1f, 1.1f), cy = between(-1.1f, 1.1f);
    float x = cx + between(-spread, spread) / 2, y = cy + between(-spread, spread) / 2;
    if (!s->transforms || round != 0) {
      // To pixels, and to whole or half ones of them.
      const float by = round == 1 ? 1 : round == 2 ? 2 : 256;
      x = (x + 1) / 2 * (float)w, y = (y + 1) / 2 * (float)h;
      x = rintf(x * by) / by, y = rintf(y * by) / by;
      if (s->transforms) x = x / (float)w * 2 - 1, y = y / (float)h * 2 - 1;
    }
    const float z = one_in(6) ? between(-0.5f, 1.5f) : between(0, 1), depth = deep ? between(one_in(20) ? -1 : 0.2f, 3) : 1;
    v->at[0] = x * depth, v->at[1] = y * depth, v->at[2] = z * depth, v->at[3] = depth;
    v->header[1] = below(4);
    v->header[2] = below(2);
    for (u32 k = 0; k < 8; k++) v->color[k / 4][k % 4] = whole ? as_float((u32)any()) : colorful ? between(-2, 3) : between(0, 1);
  }
  u32 at = 0;
  while (at + 3 <= all && s->draws < 40) {
    const u32 n = one_in(2) ? all - at : 3 + below(all - at - 2);
    s->draw[s->draws].first = at;
    s->draw[s->draws].count = n;
    s->draw[s->draws].instances = one_in(10) ? 2 : 1;
    const u32 now = whole || two || s->shader == DUAL16 || samples == 16 ? s->shader : one_in(3) ? ONE_OF(PLAIN16, PLAIN32, HALVES32) : s->shader;
    s->draw[s->draws].shader = now;
    s->draw[s->draws].both = (now == PLAIN16 || now == KILL16 || now == DEPTH16) && samples != 16 && one_in(2);
    s->draw[s->draws].other = now == PLAIN16 ? PLAIN32 : now == KILL16 ? KILL32 : DEPTH32;
    s->draws++;
    at += n;
  }
  // (Sources are the header, too, the position, and what's past the vertex's end.)
  if (one_in(5)) {
    u32 more[2] = {0};
    put(more, SBE_AttributeSwizzleEnable, !one_in(4));
    put(more, SBE_PointSpriteTextureCoordinateOrigin, below(2));
    if (one_in(3)) put(more, SBE_PrimitiveIDOverrideAttributeSelect, below(3)), more[1] |= below(16) << 16;
    s->more1 = more[1];
    s->sprites = below(4);
    for (u32 i = 0; i < 2; i++) {
      u32 a = 0;
      put(&a, ATT_SourceAttribute, one_in(10) ? below(32) : below(3));
      put(&a, ATT_SwizzleSelect, below(4));
      put(&a, ATT_ConstantSource, below(4));
      if (one_in(3)) a |= below(16) << 12;
      s->swizzle[1] |= a << i * 16;
    }
  }
  else if (one_in(4)) s->gap = 1 + below(3);
  s->fast_clear = one_in(20);
  s->packed = one_in(3);
  const bool holes = getenv("HOLES") != NULL;
  if (!holes && one_in(8)) s->mistake = 1 + below(MISTAKES - 1);
  else if (holes || one_in(8)) s->holes = 1 + below(4);
  else if (one_in(2) && s->target[0].bytes >= 4 && s->target[1].bytes >= 4 && s->depth.bytes == 4) {
    // Nothing of what was there is left where something is drawn, though it's looked at. (One in 256 bytes would be the same by chance.)
    s->exact = true;
    for (u32 i = 0; i < 8; i++) {
      u32 *const e = &s->blend[1 + 2 * i];
      e[0] = e[1] = 0;
      put(e, BE_ColorBufferBlendEnable, !whole);
      put(e, BE_SourceBlendFactor, 1), put(e, BE_SourceAlphaBlendFactor, 1);
      put(e, BE_DestinationBlendFactor, 17), put(e, BE_DestinationAlphaBlendFactor, 17);
    }
  }
  // (Levels are below each other; tiles of 64 KiB have 256 rows at the most.)
  s->layer = round_up(s->height * 2, 256);
  s->deep_layer = round_up(s->height * 2 * (samples == 16 ? 4 : samples >= 4 ? 2 : 1), 256);
  for (u32 i = 0; i < BUFFERS_N; i++) {
    const struct target *t = i < 2 ? &s->target[i] : i == 2 ? &s->depth : &s->stencil;
    if ((i == 1 && !two) || (i == 2 && s->depth_format == 0) || (i == 3 && !s->has_stencil)) continue;
    const u64 bytes = (u64)(i < 2 ? s->layer : s->deep_layer) * (s->layers + 1) * t->pitch * (i < 2 ? samples : 1);
    if (bytes > BUFFER) return false;
    s->used[i] = (u32)bytes;
  }
  for (u32 i = 0; i < s->holes; i++) {
    const u32 b = below(BUFFERS_N);
    // (Near the beginning, where most of what's drawn is.)
    s->hole[i] = b * BUFFER + (s->used[b] == 0 ? 0 : below(1 + (s->used[b] - 1) / (one_in(2) ? 8 : 1) / PAGE) * PAGE);
  }
  return true;
}

/** What's there before it's drawn: colors and depths that are some. */
static void fill(struct scene *s) {
  for (u32 b = 0; b < BUFFERS_N; b++) {
    u32 *const first = (u32 *)(void *)(cards[0]->memory + BUFFERS + b * BUFFER);
    const u32 bytes = b < 2 ? s->target[b].bytes : 4;
    const bool floats = b < 2 && s->target[b].format < 192 && format_is_float(format_of(s->target[b].format));
    for (u32 i = 0; i < s->used[b] / 4; i++) {
      const u32 r = (u32)(any() >> 16);
      first[i] = b == 2 && s->depth_format == 1 ? as_bits((float)(r >> 8) / (1 << 24)) : floats && bytes >= 4 ? as_bits((float)(r >> 8) / (1 << 23)) : r;
      if (floats && format_of(s->target[b].format)->c[0].bits == 16) first[i] = (0x3c003c00u ^ (r & 0x07ff07ff)) - 0x04000400;
    }
    for (u32 c = 1; c < cards_n; c++) memcpy(cards[c]->memory + BUFFERS + b * BUFFER, first, s->used[b]);
  }
}

static const u32 COUNTS[] = {0x2310, 0x2318, 0x2338, 0x2340, 0x2348, 0x2350};
static char told[2][1 << 16];
/** Lines of what was said, without when, in an order of their own; but what's told of shaders' instructions, which only one of the cards looks at closely. */
static int by_words(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }
static void sort_lines(char *text) {
  static char out[1 << 16];
  char *line[400];
  u32 n = 0;
  for (char *p = strtok(text, "\n"); p != NULL && n < COUNT(line); p = strtok(NULL, "\n"))
    if (strstr(p, "WRONG pixel shader 0x") == NULL) line[n++] = strlen(p) > 13 ? p + 13 : p;
  qsort(line, n, sizeof line[0], by_words);
  u32 at = 0;
  for (u32 i = 0; i < n; i++) at += (u32)snprintf(out + at, sizeof out - at, "%s\n", line[i]);
  out[at] = 0;
  memcpy(text, out, sizeof out);
}
/** Whether two texels are the same: any two that aren't numbers are. */
static bool same(const struct scene *s, u32 b, const u8 *x, const u8 *y) {
  if (b > 2) return *x == *y;
  if (b == 2) return memcmp(x, y, s->depth.bytes) == 0;
  const struct format *const f = format_of(s->target[b].format);
  if (memcmp(x, y, f->bits / 8) == 0) return true;
  union texel t, u;
  texel_decode(f, x, &t);
  texel_decode(f, y, &u);
  for (int i = 0; i < 4; i++)
    if (t.u[i] != u.u[i] && !(format_is_float(f) && t.f[i] != t.f[i] && u.f[i] != u.f[i])) return false;
  return true;
}
static void describe(const struct scene *s) {
  printf("  mistake %u, %u holes, exact %d, packed %d, fast clear %d\n", s->mistake, s->holes, s->exact, s->packed, s->fast_clear);
  printf("  %ux%u level %u, %u layers, %u samples; target %s tile %u pitch %u, depth %u tile %u, stencil %d; %s, topology %u, %u draws, %u vertices, blend %08x %08x, "
         "dst %08x, raster %08x, clip %08x, wm %08x\n",
         s->width, s->height, s->level, s->layers, 1u << s->samples_log2, format_of(s->target[0].format)->name, s->target[0].tile, s->target[0].pitch,
         s->depth_format, s->depth.tile, s->has_stencil, SHADERS[s->shader], s->topology, s->draws, s->vertices, s->blend[1], s->blend[2], s->dst[1], s->raster1,
         s->clip2, s->wm1);
}
/** Faults that were met, and those elsewhere than the plain way's: which page is the first is as the work is shared out. */
static u64 faults, other_faults, sayings;
/** Draws it by all cards. Whether they agree. */
static bool round_of(struct scene *s, u64 round, u64 *pixels, FILE *said) {
  fill(s);
  u64 count[COUNT(COUNTS)] = {0};
  bool good = true;
  static u8 *before;
  if (before == NULL) before = malloc(BUFFERS_N * BUFFER);
  for (u32 b = 0; b < BUFFERS_N; b++) memcpy(before + b * BUFFER, cards[0]->memory + BUFFERS + b * BUFFER, s->used[b]);
  for (u32 i = 0; i < cards_n; i++) {
    struct one_card *const o = cards[i];
    for (u32 k = 0; k < COUNT(COUNTS); k++) poke(&o->c, COUNTS[k], 0), poke(&o->c, COUNTS[k] + 4, 0);
    say_forget(&o->c);
    fflush(stderr);
    if (ftruncate(fileno(said), 0) != 0) return false;
    rewind(said);
    lseek(2, 0, SEEK_SET);
    o->faulted = false;
    vram_compressed(&o->c, IN_VRAM, SPACE_BYTES, false);
    // (Blocks that the plain way left alone are none of a reader's: it says so if one looks there first.)
    for (u32 b = 0; b < 2 && i > 0 && s->exact && !s->packed; b++)
      for (u32 at = 0; at < s->used[b]; at += 256)
        if (memcmp(before + b * BUFFER + at, cards[0]->memory + BUFFERS + b * BUFFER + at, 256) == 0) vram_compressed(&o->c, IN_VRAM + BUFFERS + b * BUFFER + at, 256, true);
    const u64 from = s->packed ? FROM_PACKED : FROM;
    for (u32 k = 0; k < s->holes; k++) map(o, o->top, from + BUFFERS + s->hole[k], 0), tlb_forget(&o->c, 1, from + BUFFERS + s->hole[k], PAGE);
    draw_scene(o, s);
    for (u32 k = 0; k < s->holes; k++) map(o, o->top, from + BUFFERS + s->hole[k], IN_VRAM + BUFFERS + s->hole[k]);
    if (o->faulted != cards[0]->faulted) {
      printf("round %llu, %s: %s fault\n", (unsigned long long)round, o->name, o->faulted ? "a" : "no");
      good = false;
    }
    if (o->faulted) {
      faults++;
      bool there = false;
      for (u32 k = 0; k < s->holes; k++) there |= (o->fault & ~(u64)(PAGE - 1)) == from + BUFFERS + s->hole[k];
      if (!there && s->mistake == 0) printf("round %llu, %s: a fault at %llx, where there's a page\n", (unsigned long long)round, o->name, (unsigned long long)o->fault), good = false;
      other_faults += o->fault != cards[0]->fault;
      if (getenv("VERBOSE") != NULL) printf("round %llu, %s: a fault at %llx\n", (unsigned long long)round, o->name, (unsigned long long)o->fault);
      continue;
    }
    // What's marked as compressed was written: a mark that's wrong is a mistake told later of somebody who made none. (But not of the stencil:
    // what's inverted twice is as it was, and was written.)
    for (u32 b = 0; b < 3 && s->packed && s->exact; b++) {
      u32 wrong = 0;
      for (u32 at = 0; at < s->used[b]; at += 256)
        if (vram_is_compressed(&o->c, IN_VRAM + BUFFERS + b * BUFFER + at) && memcmp(before + b * BUFFER + at, o->memory + BUFFERS + b * BUFFER + at, 256) == 0 &&
            (i == 0 || !vram_is_compressed(&cards[0]->c, IN_VRAM + BUFFERS + b * BUFFER + at)) && wrong++ == 0 && i > 0)
          printf("round %llu, %s: buffer %u is marked as compressed at %x, and nothing was written there\n", (unsigned long long)round, o->name, b, at), good = false;
    }
    fflush(stderr);
    // (It has one place for who writes and who reads.)
    rewind(said);
    const size_t n = fread(told[i > 0], 1, sizeof told[0] - 1, said);
    told[i > 0][n] = 0;
    // (What's in a register that nobody wrote is what the thread before left there: so are the pictures.)
    const bool chance = s->mistake == ODD_REGISTER;
    sort_lines(told[i > 0]);
    if (i > 0 && strcmp(told[0], told[1]) != 0) {
      printf("round %llu, %s: something else is said:\n%s\nand not\n%s\n", (unsigned long long)round, o->name, told[1], told[0]);
      good = false;
    }
    for (u32 k = 0; k < COUNT(COUNTS) && !chance; k++) {
      const u64 now = peek(&o->c, COUNTS[k]) | (u64)peek(&o->c, COUNTS[k] + 4) << 32;
      if (i == 0) count[k] = now;
      else if (count[k] != now) {
        printf("round %llu, %s: register %x counts %llu, not %llu\n", (unsigned long long)round, o->name, COUNTS[k], (unsigned long long)now,
               (unsigned long long)count[k]);
        good = false;
      }
    }
    for (u32 b = 0; b < BUFFERS_N && i > 0 && !chance; b++) {
      const u8 *const x = cards[0]->memory + BUFFERS + b * BUFFER, *const y = o->memory + BUFFERS + b * BUFFER;
      if (memcmp(x, y, s->used[b]) == 0) continue;
      const u32 size = b < 2 ? s->target[b].bytes : b == 2 ? s->depth.bytes : 1;
      u32 wrong = 0;
      for (u32 at = 0; at < s->used[b]; at += size) {
        if (same(s, b, x + at, y + at) || wrong++ >= 4) continue;
        printf("round %llu, %s: buffer %u has at %x (tile %x, byte %x)", (unsigned long long)round, o->name, b, at, at / 4096, at % 4096);
        for (u32 k = 0; k < size; k++) printf(" %02x", y[at + k]);
        printf(", not");
        for (u32 k = 0; k < size; k++) printf(" %02x", x[at + k]);
        printf("\n");
      }
      if (wrong > 0) printf("  %u texels are something else\n", wrong), good = false;
    }
  }
  *pixels += count[5];
  sayings += told[0][0] != 0;
  // To compare with another version of the card, which this is built with as well.
  if (getenv("SUMS") != NULL) {
    u64 sum = 0xcbf29ce484222325ull;
    for (u32 b = 0; b < BUFFERS_N; b++)
      for (u32 i = 0; i < s->used[b]; i++) sum = (sum ^ cards[0]->memory[BUFFERS + b * BUFFER + i]) * 0x100000001b3ull;
    for (u32 k = 0; k < COUNT(COUNTS); k++) sum = (sum ^ count[k]) * 0x100000001b3ull;
    printf("round %llu comes to %016llx\n", (unsigned long long)round, (unsigned long long)sum);
  }
  if (told[0][0] != 0 && getenv("VERBOSE") != NULL) printf("round %llu says:\n%s\n", (unsigned long long)round, told[0]);
  if (!good || getenv("VERBOSE") != NULL) describe(s);
  return good;
}

// ------------------------------------------------------------------ speed

/** What's the same for all of them: a picture of BGRA8, depth, nothing blended. */
static void plain_scene(struct scene *s, u32 w, u32 h) {
  memset(s, 0, sizeof *s);
  s->width = w, s->height = h, s->layers = 1;
  s->target[0] = s->target[1] = (struct target){.format = 192, .tile = TILE4, .pitch = round_up(w * 4, 128), .bytes = 4, .align = 1};
  s->depth = (struct target){.tile = TILE4, .pitch = round_up(w * 4, 128), .bytes = 4};
  s->stencil = (struct target){.tile = TILE4, .pitch = round_up(w, 128), .bytes = 1};
  s->depth_format = 1;
  s->layer = s->deep_layer = 2048;
  s->transforms = true;
  s->topology = 4;
  u32 clip[4] = {0}, raster[5] = {0}, wm[2] = {0};
  put(clip, CLIP_ClipEnable, 1);
  put(clip, CLIP_GuardbandClipTestEnable, 1);
  put(clip, CLIP_APIMode, 1);
  s->clip1 = clip[1], s->clip2 = clip[2], s->clip3 = clip[3];
  put(raster, RAS_CullMode, 1);
  s->raster1 = raster[1];
  put(wm, WM_BarycentricInterpolationMode, 1);
  put(wm, WM_StatisticsEnable, 1);
  s->wm1 = wm[1];
  s->line = 1;
  s->sample_mask = 0xffff;
  const float vp[16] = {(float)w / 2, (float)h / 2, 1, (float)w / 2, (float)h / 2, 0, 0, 0, -8, 8, -8, 8, 0, (float)w - 1, 0, (float)h - 1};
  memcpy(s->viewport[0], vp, sizeof vp);
  s->limits[0][1] = 1;
  s->rectangle[2] = w - 1, s->rectangle[3] = h - 1;
  s->shader = PLAIN32;
}
/** A rectangle of two triangles, in pixels. */
static void add_box(struct scene *s, float x, float y, float w, float h, float z) {
  static const float at[6][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1}};
  for (int i = 0; i < 6; i++) {
    struct corner *v = &corners[s->vertices++];
    memset(v, 0, sizeof *v);
    v->at[0] = (x + at[i][0] * w) / (float)s->width * 2 - 1;
    v->at[1] = (y + at[i][1] * h) / (float)s->height * 2 - 1;
    v->at[2] = z, v->at[3] = 1;
    for (int k = 0; k < 8; k++) v->color[k / 4][k % 4] = between(0, 1);
  }
}
/** What was added since is a draw. */
static void add_draw(struct scene *s) {
  const u32 first = s->draws == 0 ? 0 : s->draw[s->draws - 1].first + s->draw[s->draws - 1].count;
  s->draw[s->draws].first = first;
  s->draw[s->draws].count = s->vertices - first;
  s->draw[s->draws].instances = 1;
  s->draw[s->draws].shader = s->shader;
  s->draw[s->draws].both = s->both;
  s->draw[s->draws++].other = s->other;
}
static void depth_less(struct scene *s) {
  put(s->dst, DST_DepthTestEnable, 1);
  put(s->dst, DST_DepthBufferWriteEnable, 1);
  put(s->dst, DST_DepthTestFunction, 2);
  s->clears = true;
  s->clear_to = 1;
}
static void blending(struct scene *s) {
  u32 *const e = &s->blend[1];
  put(e, BE_ColorBufferBlendEnable, 1);
  put(e, BE_SourceBlendFactor, 3), put(e, BE_DestinationBlendFactor, 19);
  put(e, BE_SourceAlphaBlendFactor, 1), put(e, BE_DestinationAlphaBlendFactor, 19);
  put(e, BE_PreBlendColorClampEnable, 1), put(e, BE_PostBlendColorClampEnable, 1), put(e, BE_ColorClampRange, 2);
}
static const char *const SPEED[] = {"whole", "blended", "deep", "hidden", "msaa4", "half floats", "small triangles", "tiny triangles", "many small draws", "many tiny draws",
                                    "clears", "states", "srgb blended", "stencil", "small floats"};
static bool speed_scene(struct scene *s, u32 which) {
  seed = 99;
  plain_scene(s, 1280, 720);
  switch (which) {
  case 0:
    for (int i = 0; i < 4; i++) add_box(s, 0, 0, 1280, 720, 0.5f), add_draw(s);
    s->depth_format = 0;
    break;
  case 1:
    blending(s);
    for (int i = 0; i < 4; i++) add_box(s, 0, 0, 1280, 720, 0.5f), add_draw(s);
    s->depth_format = 0;
    break;
  case 2:
    depth_less(s);
    for (int i = 0; i < 4; i++) add_box(s, 0, 0, 1280, 720, 0.8f - 0.1f * (float)i), add_draw(s);
    break;
  case 3:
    depth_less(s);
    for (int i = 0; i < 20; i++) add_box(s, 0, 0, 1280, 720, 0.1f + 0.01f * (float)i), add_draw(s);
    break;
  case 4:
    depth_less(s);
    s->samples_log2 = 2;
    s->target[0].tile = 1, s->target[0].pitch = round_up(1280 * 4, 1024);
    s->depth.tile = 1, s->depth.pitch = round_up(1280 * 2 * 4, 1024);
    s->raster1 |= BIT(RAS_DXMultisampleRasterizationEnable % 32);
    for (int i = 0; i < 2; i++) add_box(s, 0, 0, 1280, 720, 0.8f - 0.1f * (float)i), add_draw(s);
    break;
  case 5:
    blending(s);
    s->target[0].format = 132, s->target[0].bytes = 8, s->target[0].pitch = 1280 * 8;
    for (int i = 0; i < 4; i++) add_box(s, 0, 0, 1280, 720, 0.5f), add_draw(s);
    s->depth_format = 0;
    break;
  case 6:
  case 7: {
    // Many triangles in some draws: some 12, and 3 pixels in size.
    depth_less(s);
    const float size = which == 6 ? 16 : 3;
    for (int k = 0; k < 4; k++) {
      for (int i = 0; i < 2400; i++) add_box(s, between(0, 1270), between(0, 710), size, size, between(0, 1));
      add_draw(s);
    }
    break;
  }
  case 8:
  case 9: {
    blending(s);
    const float size = which == 8 ? 40 : 10;
    for (int i = 0; i < 600; i++) add_box(s, between(0, 1240), between(0, 680), size, size, 0.5f), add_draw(s);
    s->depth_format = 0;
    break;
  }
  case 10:
    depth_less(s);
    add_box(s, 0, 0, 8, 8, 0.5f), add_draw(s);
    break;
  case 11:
    for (int i = 0; i < 600; i++) add_box(s, 2000, 0, 8, 8, 0.5f), add_draw(s);
    break;
  case 12:
    s->target[0].format = 193;
    blending(s);
    for (int i = 0; i < 4; i++) add_box(s, 0, 0, 1280, 720, 0.5f), add_draw(s);
    s->depth_format = 0;
    break;
  case 13:
    // Half of it is taken out by a triangle, whose stencils others ask for.
    depth_less(s);
    s->has_stencil = true;
    put(s->dst, DST_StencilTestEnable, 1), put(s->dst, DST_StencilBufferWriteEnable, 1);
    put(s->dst, DST_StencilTestFunction, 4), put(s->dst, DST_StencilPassDepthPassOp, 3);
    s->dst[2] = 0xffffffff, s->dst[3] = 0x30000000;
    for (int i = 0; i < 4; i++) add_box(s, 0, 0, 1280, 720, 0.8f - 0.1f * (float)i), add_draw(s);
    break;
  case 14:
    s->target[0].format = 211;
    blending(s);
    for (int i = 0; i < 4; i++) add_box(s, 0, 0, 1280, 720, 0.5f), add_draw(s);
    s->depth_format = 0;
    break;
  default: return false;
  }
  return true;
}
/** Counts what this process, and threads it has from now on, need of the CPU: what clocks say depends on who else is at work. */
static int counter_of(u32 what) {
  struct perf_event_attr a = {.type = PERF_TYPE_HARDWARE, .size = sizeof a, .config = what};
  a.inherit = a.exclude_kernel = a.exclude_hv = 1;
  return (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
}
static double counted(int counter) {
  u64 n = 0;
  return counter >= 0 && read(counter, &n, 8) == 8 ? (double)n : 0;
}
static int speed(const char *name) {
  const int instructions = counter_of(PERF_COUNT_HW_INSTRUCTIONS), cycles = counter_of(PERF_COUNT_HW_CPU_CYCLES);
  struct one_card *const o = card_with("the card", NULL, NULL, SHADERS_NONE);
  load_shaders();
  static struct scene s;
  for (u32 i = 0; i < COUNT(SPEED); i++) {
    if (name != NULL && strcmp(name, SPEED[i]) != 0) continue;
    if (!speed_scene(&s, i)) return 1;
    double best = 1e9, best_i = 1e18, best_c = 1e18;
    const double until = seconds() + 0.7;
    u32 n = 0;
    for (; n < 5 || (seconds() < until && n < 1000); n++) {
      poke(&o->c, 0x2350, 0);
      const double from = seconds(), i0 = counted(instructions), c0 = counted(cycles);
      draw_scene(o, &s);
      best = fmin(best, seconds() - from);
      best_i = fmin(best_i, counted(instructions) - i0);
      best_c = fmin(best_c, counted(cycles) - c0);
    }
    const u32 passed = peek(&o->c, 0x2350);
    printf("%-18s %8.3f ms, %8.2f Mcycles, %8.2f Minstr; %4u draws, %8.2f us each; %8u samples, %6.2f ns, %6.1f cycles each\n", SPEED[i], best * 1e3,
           best_c / 1e6, best_i / 1e6, s.draws, best * 1e6 / s.draws, passed, passed == 0 ? 0 : best * 1e9 / passed, passed == 0 ? 0 : best_c / passed);
  }
  return 0;
}

// ------------------------------------------------------------------ rules

static void raster_put(struct scene *s, u32 field, u32 v) {
  u32 w[2] = {0, s->raster1};
  put(w, field, v);
  s->raster1 = w[1];
}
/** A picture of 256x256 pixels, by rows, whose vertices are in pixels. */
enum { SIDE = 256, CELL = 16 };
static void rules_scene(struct scene *s) {
  plain_scene(s, SIDE, SIDE);
  s->target[0] = s->target[1] = (struct target){.format = 192, .tile = LINEAR, .pitch = SIDE * 4, .bytes = 4, .align = 1};
  s->layer = SIDE;
  s->depth_format = 0;
  s->transforms = false;
  s->clip1 = s->clip2 = s->clip3 = 0;
  s->shader = PLAIN16;
  put(s->dst, DST_DepthTestEnable, 0);
}
static struct corner *add_corner(struct scene *s, i32 x, i32 y) {
  struct corner *v = &corners[s->vertices++];
  *v = (struct corner){.at = {(float)x / 256, (float)y / 256, 0.5f, 1}, .color = {{1, 1, 1, 1}, {1, 1, 1, 1}}};
  return v;
}
/** Draws it by the plain way, or the fast one, onto nothing. */
static const u32 *drawn(const struct scene *s, u32 by) {
  struct one_card *const o = cards[by];
  memset(o->memory + BUFFERS, 0, SIDE * SIDE * 4 * 16);
  draw_scene(o, s);
  return (const u32 *)(const void *)(o->memory + BUFFERS);
}
/** Some place in a cell: often in the middle of a pixel, at its edge, or straight or at 45 degrees from another. */
static i32 in_cell(i32 near) {
  const i32 at = 128 + (i32)below((CELL - 1) * 256);
  return one_in(2) ? at : one_in(2) ? at & ~127 : near >= 0 && one_in(2) ? near : at & ~63;
}
static void some_line(i32 at[2][2]) {
  at[0][0] = in_cell(-1), at[0][1] = in_cell(-1);
  at[1][0] = in_cell(at[0][0]), at[1][1] = in_cell(at[0][1]);
  if (one_in(4)) {
    const i32 on = (i32)below(9) * 64 - 256, x = at[0][0] + on, y = at[0][1] + (one_in(2) ? on : -on);
    if (x >= 128 && x < CELL * 256 - 128 && y >= 128 && y < CELL * 256 - 128) at[1][0] = x, at[1][1] = y;
  }
}
/**
 * Whether the thinnest line lights a pixel: if it's in its diamond at some place, and isn't at its end. A diamond is a square in x + y and x - y, half
 * open, with the right corner for steep lines (PRM, "GIQ (Diamond) Sampling Rules - DX10 Mode").
 */
static bool lights(const i32 (*at)[2], i32 px, i32 py) {
  const i64 x = at[0][0] - (px * 256 + 128), y = at[0][1] - (py * 256 + 128), dx = at[1][0] - at[0][0], dy = at[1][1] - at[0][1];
  const bool steep = llabs(dy) > llabs(dx);
  // Each is where p + q t is over 0, or 0 if that's enough, for t from 0 to 1.
  const struct {
    i64 p, q;
    bool even;
  } in[] = {{x + y + 128, dx + dy, false}, {128 - x - y, -dx - dy, true}, {x - y + 128, dx - dy, true}, {128 - x + y, dy - dx, false}, {0, 1, true}, {1, -1, true}};
  bool ends_in = true, there = true;
  for (u32 i = 0; i < COUNT(in); i++) {
    ends_in &= in[i].p + in[i].q > 0 || (in[i].even && in[i].p + in[i].q == 0);
    there &= in[i].q != 0 || in[i].p > 0 || (in[i].even && in[i].p == 0);
    // (Each two that bound it from both sides have something between them.)
    for (u32 k = 0; k < COUNT(in); k++) {
      if (in[i].q <= 0 || in[k].q >= 0) continue;
      const i64 gap = in[k].p * in[i].q - -in[i].p * -in[k].q;
      there &= gap > 0 || (gap == 0 && in[i].even && in[k].even);
    }
  }
  const bool corner = steep && (128 - x) * dy == -y * dx && -y * (dy > 0 ? 1 : -1) >= 0 && llabs(y) <= llabs(dy), corner_ends = steep && x + dx == 128 && y + dy == 0;
  return (there || corner) && !ends_in && !corner_ends;
}
static u32 wrong_rules;
static void ruled(bool good, const char *what, u32 by, const i32 (*at)[2]) {
  if (good || wrong_rules++ > 8) return;
  printf("%s, by %s: from %d, %d to %d, %d (in 1/256)\n", what, cards[by]->name, at[0][0], at[0][1], at[1][0], at[1][1]);
}
/** Pixels of a cell that were drawn, a bit each. */
static bool lit(const u32 *px, u32 cell, u32 x, u32 y) { return px[(cell / CELL * CELL + y) * SIDE + cell % CELL * CELL + x] != 0; }
static void lines_hold(struct scene *s) {
  enum { CELLS = CELL * CELL };
  static i32 at[CELLS][3][2];
  for (u32 round = 0; round < 40; round++) {
    // The thinnest: each is where it should be; the last pixel, too, if it's asked for.
    rules_scene(s);
    s->topology = 2;
    s->line = 0;
    for (u32 c = 0; c < CELLS; c++) {
      some_line(at[c]);
      for (u32 k = 0; k < 2; k++) add_corner(s, at[c][k][0] + (i32)(c % CELL * CELL * 256), at[c][k][1] + (i32)(c / CELL * CELL * 256));
    }
    add_draw(s);
    for (u32 by = 0; by < 2; by++) {
      const u32 *const px = drawn(s, by);
      for (u32 c = 0; c < CELLS; c++) {
        bool good = true;
        for (u32 i = 0; i < CELL * CELL; i++) good &= lit(px, c, i % CELL, i / CELL) == lights(at[c], (i32)(i % CELL), (i32)(i / CELL));
        ruled(good, "a line has other pixels than those whose diamonds it leaves", by, at[c]);
      }
    }
    // A triangle's outline is three such lines, whether it has an inside or not; its corners are three points.
    static u32 outline[SIDE * SIDE];
    for (u32 corners_ = 0; corners_ < 2; corners_++) {
      for (u32 as_lines = 0; as_lines < 2; as_lines++) {
        rules_scene(s);
        s->topology = as_lines ? corners_ ? 1 : 2 : 4;
        s->line = 0;
        s->point = 3;
        raster_put(s, RAS_FrontFaceFillMode, 1 + corners_);
        raster_put(s, RAS_BackFaceFillMode, 1 + corners_);
        for (u32 c = 0; c < CELLS; c++) {
          if (as_lines == 0) {
            some_line(at[c]);
            at[c][2][0] = c % 3 == 0 ? 2 * at[c][1][0] - at[c][0][0] : in_cell(-1), at[c][2][1] = c % 3 == 0 ? 2 * at[c][1][1] - at[c][0][1] : in_cell(-1);
            for (u32 k = 0; k < 2; k++)
              if (at[c][2][k] < 128 || at[c][2][k] >= CELL * 256 - 128) at[c][2][k] = at[c][0][k];
          }
          for (u32 k = 0; k < (as_lines && !corners_ ? 6 : 3); k++) {
            const i32 *const one = at[c][as_lines && !corners_ ? (k + 1) / 2 % 3 : k];
            add_corner(s, one[0] + (i32)(c % CELL * CELL * 256), one[1] + (i32)(c / CELL * CELL * 256));
          }
        }
        add_draw(s);
        for (u32 by = 0; by < 2; by++) {
          const u32 *const px = drawn(s, by);
          if (as_lines == 0 && by == 0) memcpy(outline, px, sizeof outline);
          for (u32 c = 0; c < CELLS; c++) {
            bool good = true;
            for (u32 i = 0; i < CELL * CELL; i++) good &= lit(px, c, i % CELL, i / CELL) == lit(outline, c, i % CELL, i / CELL);
            ruled(good, corners_ ? "a triangle's corners aren't as three points" : "a triangle's outline isn't as three lines", by, at[c]);
          }
        }
      }
    }
  }
}
/** Pixels in the middle of a point's edges are the left one's, or by OpenGL's rule the right one's; always the upper one's. */
static void points_hold(struct scene *s) {
  for (u32 rule = 0; rule < 2; rule++) {
    rules_scene(s);
    s->topology = 1;
    s->point = 1;
    u32 wm[2] = {0, s->wm1};
    put(wm, WM_PointRasterizationRule, rule);
    s->wm1 = wm[1];
    add_corner(s, 10 * 256, 20 * 256);
    add_draw(s);
    for (u32 by = 0; by < 2; by++) {
      const u32 *const px = drawn(s, by);
      for (u32 i = 0; i < SIDE * SIDE; i++)
        if ((px[i] != 0) != (i == 19 * SIDE + 9 + rule) && wrong_rules++ < 9)
          printf("a point at 10, 20 by rule %u, by %s: pixel %u, %u is %s\n", rule, cards[by]->name, i % SIDE, i / SIDE, px[i] != 0 ? "drawn" : "left out");
    }
  }
}
/** A layer that isn't there is the first; which it is says the first vertex. */
static void layers_hold(struct scene *s) {
  for (u32 want = 0; want < 5; want++) {
    rules_scene(s);
    s->layers = 3;
    s->shader = PLAIN16;
    for (u32 k = 0; k < 3; k++) add_corner(s, (i32)(k == 1) * SIDE * 256, (i32)(k == 2) * SIDE * 256)->header[1] = k == 0 ? want : 1;
    add_draw(s);
    for (u32 by = 0; by < 2; by++) {
      const u32 *const px = drawn(s, by);
      for (u32 l = 0; l < 3; l++)
        if ((px[l * SIDE * SIDE] != 0) != (l == (want < 3 ? want : 0)) && wrong_rules++ < 9)
          printf("layer %u of three, by %s: layer %u is %s\n", want, cards[by]->name, l, px[l * SIDE * SIDE] != 0 ? "drawn to" : "left out");
    }
  }
}
/** Alpha takes no sample away at 1, all at 0, and never more for more; and a mask of the shader's is the only one. */
static void alphas_hold(struct scene *s) {
  for (u32 log2 = 1; log2 <= 4; log2++)
    for (u32 how = 0; how < 3; how++) {
      const u32 samples = 1u << log2;
      rules_scene(s);
      s->samples_log2 = log2;
      s->target[0].tile = TILE64;
      s->shader = how == 2 ? MASK16 : PLAIN16;
      raster_put(s, RAS_DXMultisampleRasterizationEnable, 1);
      put(&s->blend[0], BLEND_AlphaToCoverageEnable, how != 2);
      put(&s->blend[0], BLEND_AlphaToCoverageDitherEnable, how == 1);
      // (Two colors that are the same, but for alpha: 0 on the left, 1 on the right.)
      for (u32 k = 0; k < 3; k++) {
        struct corner *const v = add_corner(s, (i32)(k == 1) * SIDE * 512, (i32)(k == 2) * SIDE * 512);
        v->color[0][3] = k == 1 ? 2 : 0;
      }
      add_draw(s);
      u32 count[SIDE][2] = {{0}};
      for (u32 by = 0; by < 2; by++) {
        struct one_card *const o = cards[by];
        static u32 with[SIDE * 8 * 16];
        for (u32 again = 0; again < (how == 2 ? 2 : 1); again++) {
          // The shader's mask, with alpha's asked for, or not: it's the same.
          put(&s->blend[0], BLEND_AlphaToCoverageEnable, how != 2 || again);
          memset(o->memory + BUFFERS, 0, BUFFER);
          draw_scene(o, s);
          struct surface t;
          u32 words[16];
          surface_put(words, s, &s->target[0], 0);
          surface_of(&o->c, &t, words, "the test");
          for (u32 i = 0; i < SIDE * 8 * samples; i++) {
            u32 px;
            memcpy(&px, o->memory + BUFFERS + surface_at(&t, i / 8 / samples, i / samples % 8, 0, 0, i % samples, 0), 4);
            if (how != 2) count[i / 8 / samples][by] += px != 0;
            else if (again == 0) with[i] = px;
            else if (with[i] != px && wrong_rules++ < 9) printf("a shader's own mask, by %s: alpha has a say in it, too, with %u samples\n", cards[by]->name, samples);
          }
        }
      }
      for (u32 x = 0; how != 2 && x < SIDE; x++) {
        // (Of each column's eight pixels: so many samples on the average, not more than one of a pixel's away. Every other column dithers alike.)
        const u32 before = how == 1 ? 2 : 1;
        const float alpha = ((float)x + 0.5f) / SIDE, off = (float)count[x][0] / 8 - alpha * (float)samples;
        if ((count[x][0] != count[x][1] || off > (how == 1 ? 0.6f : 0.01f) || off < (how == 1 ? -0.6f : -1.01f) || (x >= before && count[x][0] < count[x - before][0])) && wrong_rules++ < 9)
          printf("alpha %g of %u samples%s: %u and %u of 8 pixels' samples are there\n", (double)alpha, samples, how == 1 ? ", dithered" : "", count[x][0], count[x][1]);
      }
    }
}
/** What the manual says, of the plain way and the fast one. */
static bool rules_hold(void) {
  static struct scene s;
  seed = 4711;
  lines_hold(&s);
  points_hold(&s);
  layers_hold(&s);
  alphas_hold(&s);
  printf("lines, points, outlines, layers and alpha's masks are %s\n", wrong_rules == 0 ? "as the manual has them" : "wrong");
  return wrong_rules == 0;
}

int main(int n, char **args) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  if (n > 1 && strcmp(args[1], "speed") == 0) return speed(n > 2 ? args[2] : NULL);
  const char *time = n > 1 ? args[1] : getenv("RASTER_MS"), *with = n > 2 ? args[2] : getenv("RASTER_SEED"), *only = getenv("ROUND");
  const double ms = time != NULL ? atof(time) : 1500;
  const u64 began = with != NULL ? strtoull(with, NULL, 0) : 1;
  setenv("NO_COLOR", "1", 1);
  card_with("one pixel after the other", "1", "slow", SHADERS_NONE);
  card_with("one thread", "1", "", SHADERS_NONE);
  card_with("three threads", "3", "", SHADERS_NONE);
  card_with("eight threads", "8", "", SHADERS_SOME);
  for (u32 i = 0; i < cards_n; i++) cards[i]->c.o.verbose = true;
  load_shaders();
  FILE *said = tmpfile();
  if (said == NULL || dup2(fileno(said), 2) < 0) return printf("no file for what's said\n"), 1;
  static struct scene s;
  u64 pixels = 0, round = only != NULL ? strtoull(only, NULL, 0) : 1;
  u32 bad = only == NULL && !rules_hold();
  const u64 from = round;
  for (const double until = seconds() + ms / 1000; seconds() < until && bad < 5; round++) {
    // (Each round's chances are its own, so that it can be had again.)
    seed = (began * 1000003 + round) * 0x9e3779b97f4a7c15ull | 1;
    any();
    // (Some are too large for the memory there is.)
    while (!random_scene(&s)) continue;
    bad += !round_of(&s, round, &pixels, said);
    if (only != NULL) break;
  }
  printf("%llu rounds of seed %llu, %llu samples drawn by each of %u cards, %llu that say something, %llu faults: %s\n", (unsigned long long)(round - from),
         (unsigned long long)began, (unsigned long long)pixels, cards_n, (unsigned long long)sayings, (unsigned long long)faults,
         bad == 0 ? "they agree" : "they don't agree");
  if (getenv("VERBOSE") != NULL) printf("%llu faults were elsewhere than the plain way's\n", (unsigned long long)other_faults);
  return bad != 0;
}

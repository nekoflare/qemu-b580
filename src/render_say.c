// What a draw's state lacks, or has that the card doesn't bear: told by name
// before the draw, as the card only hangs, or draws garbage. The rules are
// Mesa's (iris_state.c, anv's genX_*.c), and so are the workarounds' numbers.
#include "render.h"

/** What has to have been said once in a context before it draws, and what comes of it if it wasn't. */
static const struct {
  u16 op;
  const char *then;
} NEEDED[] = {
    {OP_SBA, "states and shaders are read from address 0 on, where nothing is: it faults"},
    {OP_POOL, "binding tables are read from address 0 on: it faults"},
    {OP_URB, "vertices have no room in the URB: the card hangs"},
    {OP_URB + 1, "the URB is shared out by what the context before left: the card may hang"},
    {OP_URB + 2, "the URB is shared out by what the context before left: the card may hang"},
    {OP_URB + 3, "the URB is shared out by what the context before left: the card may hang"},
    {OP_VS, "it's drawn with the vertex shader of the context before, or none"},
    {OP_HS, "a hull shader of the context before may run: the card hangs"},
    {OP_TE, "tessellation of the context before may be on: the card hangs"},
    {OP_DS, "a domain shader of the context before may run: the card hangs"},
    {OP_GS, "a geometry shader of the context before may run: the card hangs"},
    {OP_SO, "whether anything's rasterized is what the context before said"},
    {OP_PS, "pixels are shaded by what the context before had"},
    {OP_PSX, "whether there's a pixel shader is what the context before said"},
    {OP_CLIP, "whether triangles are clipped is what the context before said"},
    {OP_RAS, "what's culled is what the context before said"},
    {OP_SF, "whether the viewport is used is what the context before said"},
    {OP_WM, "which barycentrics pixels get is what the context before said"},
    {OP_SBE, "what pixels get of vertices is what the context before said"},
    {OP_MS, "how many samples there are is what the context before said"},
    {OP_SM, "which samples are drawn is what the context before said: none, maybe"},
    {OP_DST, "whether depth and stencil are tested is what the context before said"},
    {OP_DB, "depth goes to where the context before had it"},
    {OP_SB, "stencil goes to where the context before had it"},
    {OP_HZ, "hierarchical depth goes to where the context before had it"},
    {OP_WMHZ, "a depth clear of the context before may still be on: the card hangs"},
    {OP_DR, "what's drawn may be cut to the drawing rectangle of the context before"},
    {OP_VCC, "depth is clamped to what's at an offset of the context before's"},
    {OP_CCP, "blending's constants are what's at an offset of the context before's"},
    {OP_VFT, "what primitives vertices make is what the context before said"},
    {OP_VES, "vertices' elements are those of the context before"},
    {OP_SGVS, "whether vertices are numbered is what the context before said"},
    {OP_SGVS2, "whether vertices are numbered is what the context before said"},
    {OP_PAT, "where samples are in a pixel is what the context before said"},
};
/** These are sent by Mesa's drivers too, but a picture seldom hangs on them. */
static const u16 USUAL[] = {OP_MODE, OP_AAL, OP_WMC, OP_PSO, OP_MESH, OP_TASK, OP_CALL, OP_SWIZ, OP_DBT, OP_VFS, OP_VFG, OP_REP, OP_VFI};

/** What the hardware has of the URB, in KiB, and vertices at least and at most (XE2_URB_MIN_MAX_ENTRIES; the most is the card's own, by its table of facts). */
enum { URB_KIB = 768, VERTICES_LEAST = 64, VERTICES_MOST = 5888 };

static bool urb_check(struct context *x, const char *what) {
  struct card *c = x->c;
  const char *who = x->job.who;
  const u32 *u = packet(&x->state, OP_URB);
  const u32 size = ((u32)get(u, URB_VSURBEntryAllocationSize) + 1) * 64, n = (u32)get(u, URB_VSNumberOfURBEntriesSlice0),
            from = (u32)get(u, URB_VSURBStartingAddressSlice0) * 8;
  if (n < VERTICES_LEAST || n > VERTICES_MOST)
    say(c, WRONG, "%s: 3DSTATE_URB_ALLOC_VS has %u entries for vertices, and between %u and %u can be: the card hangs at %s", who, n, VERTICES_LEAST,
        VERTICES_MOST, what);
  if (from + (n * size + 1023) / 1024 > URB_KIB)
    say(c, WRONG, "%s: 3DSTATE_URB_ALLOC_VS has %u entries of %u bytes from %u KiB on, and the URB has %u KiB", who, n, size, from, URB_KIB);
  // What's pushed as constants lies at the URB's beginning, 32 KiB for all stages (anv: batch_emit_push_constants_alloc()).
  u32 pushed = 0;
  bool constants = false;
  for (u32 stage = 0; stage < STAGES; stage++) {
    // (Pixels' aren't in there: Xe2 has no command for that.)
    if (stage != PIXEL) {
      const u32 *p = packet(&x->state, OP_PCA + stage);
      pushed = most(pushed, (u32)get(p, PCA_ConstantBufferOffset) + (u32)get(p, PCA_ConstantBufferSize));
    }
    for (u32 b = 0; b < 4; b++) constants |= x->state.push[stage].units[b] > 0;
  }
  if (constants && pushed > from)
    say(c, WRONG, "%s: constants that are pushed have the URB's first %u KiB, and vertices begin at %u KiB: they overwrite each other", who, pushed, from);
  if (constants && !was_sent(&x->state, OP_PCA))
    say(c, WRONG, "%s: constants are pushed, and there was no 3DSTATE_PUSH_CONSTANT_ALLOC_VS: there's no room for them", who);
  return n > 0;
}

/** States that are read beyond what the base address's size says: the card gives 0 for them. */
static void bounds(struct context *x, const char *what) {
  const struct state *s = &x->state;
  const u32 *base = packet(s, OP_SBA);
  const u64 dynamic = get(base, SBA_DynamicStateBufferSize) * PAGE;
  const struct {
    u32 op, field, bytes;
    const char *name;
  } all[] = {{OP_BSP, BSP_BlendStatePointer, 12, "blending"},
             {OP_CCP, CCP_ColorCalcStatePointer, 24, "blending's constants"},
             {OP_VCC, VCC_CCViewportPointer, 8, "depth's limits"},
             {OP_VSF, VSF_SFClipViewportPointer, 64, "the viewport"},
             {OP_SCP, SCP_ScissorRectPointer, 8, "the scissor"},
             {OP_SSP, SSP_PointerToVSSamplerState, 16, "the vertex shader's samplers"},
             {OP_SSP + 4, SSP_PointerToVSSamplerState, 16, "the pixel shader's samplers"}};
  for (u32 i = 0; i < COUNT(all); i++) {
    const u64 at = get(packet(s, all[i].op), all[i].field);
    if (was_sent(s, all[i].op) && at + all[i].bytes > dynamic)
      say(x->c, WRONG, "%s: %s has %s %llx bytes from the Dynamic State Base Address on, and STATE_BASE_ADDRESS gives that %llx bytes: the card reads 0 there",
          x->job.who, what, all[i].name, (unsigned long long)at, (unsigned long long)dynamic);
  }
  const u32 *sbe = packet(s, OP_SBE);
  const u32 attributes = (u32)get(sbe, SBE_NumberOfSFOutputAttributes), slots = (u32)get(sbe, SBE_VertexURBEntryReadLength) * 2;
  if (on(sbe, SBE_ForceVertexURBEntryReadLength) && attributes > 0 && slots == 0)
    say(x->c, WRONG, "%s: %s gives pixels %u attributes, and 3DSTATE_SBE reads none of a vertex (Vertex URB Entry Read Length 0): the card hangs", x->job.who,
        what, attributes);
}

static void workarounds(struct context *x, const char *what) {
  struct card *c = x->c;
  const struct state *s = &x->state;
  const char *who = x->job.who;
  const u32 *mode = packet(s, OP_MODE);
  if (!on(mode, MODE_EnableOOOReadsInRCPB))
    say(c, WRONG, "%s: 3DSTATE_3D_MODE didn't set Enable OOO reads in RCPB: Intel's workaround 14019857787 for this card, without which it may hang", who);
  const bool msaa = get(packet(s, OP_MS), MS_NumberOfMultisamples) > 0;
  if (!msaa && !on(mode, MODE_RCCRHWOOptimizationDisable))
    say(c, NOTE, "%s: 3DSTATE_3D_MODE leaves the RHWO optimization on without multisampling: Mesa turns it off (workaround 14024015672)", who);
  if (on(packet(s, OP_DBT), DBT_DepthBoundsTestEnable) && on(packet(s, OP_PSX), PSX_PixelShaderKillsPixel))
    say(c, NOTE, "%s: %s tests depth's bounds with a shader that discards: workaround 14018283232 has something to be set for that", who, what);
}

bool state_check(struct context *x, const char *what, bool indexed) {
  struct card *c = x->c;
  const struct state *s = &x->state;
  const char *who = x->job.who;
  for (u32 i = 0; i < COUNT(NEEDED); i++)
    if (!was_sent(s, NEEDED[i].op))
      say(c, WRONG, "%s: %s comes, and this context never had a %s: %s", who, what, packet_name(NEEDED[i].op), NEEDED[i].then);
  // (Blorp draws without these where they don't matter.)
  if (!was_sent(s, OP_VSF) && (on(packet(s, OP_SF), SF_ViewportTransformEnable) || on(packet(s, OP_CLIP), CLIP_ClipEnable)))
    say(c, WRONG, "%s: %s comes, and this context never had a %s: the viewport is what's at an offset of the context before's", who, what, packet_name(OP_VSF));
  if (!was_sent(s, OP_VF) && indexed)
    say(c, WRONG, "%s: %s takes indices, and this context never had a %s: which index cuts strips is what the context before said", who, what,
        packet_name(OP_VF));
  static const u32 blending[] = {OP_PSB, OP_BSP};
  for (u32 i = 0; i < COUNT(blending); i++)
    if (!was_sent(s, blending[i]) && on(packet(s, OP_PSX), PSX_PixelShaderValid))
      say(c, WRONG, "%s: %s comes, and this context never had a %s: blending is what the context before had", who, what, packet_name(blending[i]));
  for (u32 i = 0; i < COUNT(USUAL); i++)
    if (!was_sent(s, USUAL[i]))
      say(c, NOTE, "%s: %s comes, and this context never had a %s, which Mesa's drivers all send: what the context before said is still so", who, what,
          packet_name(USUAL[i]));
  // (It isn't needed on Xe2, but one that says something else is meant.)
  const u32 *select = packet(s, OP_PSEL);
  if (was_sent(s, OP_PSEL) && (select[0] & 3) != 0 && FIELD(select[0], 9, 8) != 0)
    say(c, UNKNOWN, "%s: %s comes after a PIPELINE_SELECT that chose the compute pipeline: cards before Xe2 hang then, and Xe2 doesn't need "
        "that command, so nobody knows here whether it still looks at it (Mesa sends none: iris_state.c, emit_pipeline_select())", who, what);
  const bool missing = !was_sent(s, OP_SBA) || !was_sent(s, OP_URB) || !was_sent(s, OP_VFT);
  const bool can = urb_check(x, what);
  if (was_sent(s, OP_SBA)) bounds(x, what);
  workarounds(x, what);
  // Stages that aren't there: nothing's drawn, rather than something else.
  const struct {
    bool there;
    const char *name;
  } stages[] = {{on(packet(s, OP_HS), HS_Enable) || on(packet(s, OP_TE), TE_TEEnable) || on(packet(s, OP_DS), DS_Enable), "tessellation"},
                {on(packet(s, OP_GS), GS_Enable), "a geometry shader"},
                {was_sent(s, OP_MESH) && on(packet(s, OP_MESH), MESH_MeshShaderEnable), "a mesh shader"}};
  for (u32 i = 0; i < COUNT(stages); i++)
    if (stages[i].there) {
      say(c, UNKNOWN, "%s: %s has %s, which isn't simulated yet: nothing's drawn", who, what, stages[i].name);
      return false;
    }
  return can && !missing;
}

void dispatch_check(struct context *x, const char *what) {
  struct card *c = x->c;
  const struct state *s = &x->state;
  const char *who = x->job.who;
  if (!was_sent(s, OP_SBA))
    say(c, WRONG, "%s: %s comes, and this context never had a STATE_BASE_ADDRESS: states and shaders are read from address 0 on, where nothing is", who, what);
  if (!was_sent(s, OP_CFE))
    say(c, WRONG, "%s: %s comes, and this context never had a CFE_STATE: how many threads there may be is what the context before said, or 0: the card hangs", who,
        what);
  else if (get(packet(s, OP_CFE), CFE_MaximumNumberOfThreads) == 0)
    say(c, WRONG, "%s: CFE_STATE allows no threads (Maximum Number Of Threads is 0): the card hangs at %s", who, what);
  if (was_sent(s, OP_PSEL) && FIELD(packet(s, OP_PSEL)[0], 9, 8) != 0 && (packet(s, OP_PSEL)[0] & 3) == 0)
    say(c, WRONG, "%s: %s comes, and PIPELINE_SELECT chose the 3D pipeline: the card hangs", who, what);
  // (Also after the last one, but that can't be known here.)
  if (x->walked)
    say(c, WRONG, "%s: two walkers without a PIPE_CONTROL that invalidates the state cache between them: workaround 14025112257 for compute engines", who);
  x->walked = x->engine != RCS0;
}

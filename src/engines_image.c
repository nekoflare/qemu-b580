// A context as it lies in memory: its status page, then from word 0 of the
// next page on what a real card's contexts have there: a batch of
// MI_LOAD_REGISTER_IMMs, with registers in a fixed order at fixed places.
// Drivers and GuC count on the first 0x34 words of it (Linux's
// regs/xe_lrc_layout.h, xe_lrc.c's xe2_*_offsets); the rest is read off
// contexts a B580 saved, and what registers have that nobody has set yet,
// too. Between them are the 3D pipeline's commands there: here render.c's
// state is, in a form of its own.
#include "engines.h"
#include <stdlib.h>
#include <string.h>

enum { IMAGE = 3 * PAGE / 4 };
/** Words of it: the tail's value, MI_LOAD_REGISTER_MEM of the interrupts' mask, STATE_SYSTEM_MEM_FENCE_ADDRESS. */
enum { TAIL = 0x07, INTERRUPTS = 0x50, FENCE = 0xec };
/** xe_mi_commands.h: MI_LOAD_REGISTER_IMM; the offsets are from the engine's base; "remapped" for an engine of the
 * class. */
enum { LRI = 0x11000000, POSTED = BIT(12), REMAPPED = BIT(17), OF_ENGINE = BIT(19) };

struct context_reg {
  /** From the engine's base, or of the GT. */
  u16 off;
  bool masked;
  u32 first;
  const char *name;
};
static const struct context_reg RING_PART[] = {
    {0x244, true, 0, "RING_CONTEXT_CONTROL"},
    {0x34, false, 0, "RING_HEAD"},
    {0x30, false, 0, "RING_TAIL"},
    {0x38, false, 0, "RING_START"},
    {0x3c, false, 0, "RING_CTL"},
    {0x168, false, 0, "RING_BBADDR_UDW"},
    {0x140, false, 0, "RING_BBADDR"},
    {0x110, false, 0, "BB_STATE"},
    {0x1c0, false, 0, "BB_PER_CTX_PTR"},
    {0x1c4, false, 0, "INDIRECT_CTX"},
    {0x1c8, false, 0, "INDIRECT_CTX_OFFSET"},
    {0x180, false, 0, "CCID"},
    {0x2b4, false, 0, "SEMAPHORE_TOKEN"},
    {0x120, false, 0, "PRT_BB_STATE"},
    {0x124, false, 0, "PRT_BB_STATE_UDW"},
};
static const struct context_reg SPACE_PART[] = {
    {0x3a8, false, 0, "RING_CTX_TIMESTAMP"},
    {0x3ac, false, 0, "RING_CTX_TIMESTAMP_UDW"},
    {0x108, false, 0, "INDIRECT_RING_STATE"},
    {0x284, false, 0, NULL},
    {0x280, false, 0, "CS_ACC_CTR_THOLD"},
    {0x27c, false, 0, "CS_CTX_SYS_PASID"},
    {0x278, false, 0, "CS_CTX_ASID"},
    {0x274, false, 0, "PTBP_UDW"},
    {0x270, false, 0, "PTBP_LDW"},
};
static const struct context_reg ATTRIBUTES[] = {
    {0x5a8, true, 0, "CONTEXT_SCHEDULING_ATTRIBUTES"},
    {0x5ac, false, 0, "PREEMPTION_STATUS"},
};
static const struct context_reg POWER[] = {
    {0xc8, false, 0, "R_PWR_CLK_STATE"},
};
static const struct context_reg BLITTER[] = {
    {0x200, true, 0, "BCS_SWCTRL"},
    {0x204, false, 0, "BLIT_CCTL"},
};
static const struct context_reg REPORTS[] = {
    {0xac, false, 0, "RING_INT_STATUS_RPT_PTR"},
    {0xa4, false, 0, "RING_INT_SRC_RPT_PTR"},
};
static const struct context_reg ENGINE_PART[] = {
    {0x588, false, 0, "BB_STACK_WRITE_PORT"},
    {0x588, false, 0, "BB_STACK_WRITE_PORT"},
    {0x588, false, 0, "BB_STACK_WRITE_PORT"},
    {0x588, false, 0, "BB_STACK_WRITE_PORT"},
    {0x588, false, 0, "BB_STACK_WRITE_PORT"},
    {0x588, false, 0, "BB_STACK_WRITE_PORT"},
    {0x28, true, 0, NULL},
    {0x9c, true, 0x1000, "RING_MI_MODE"},
    {0xc0, true, 0, "INSTPM"},
    {0x178, false, 1, "PR_CTR_CTRL"},
    {0x17c, false, 0x145855, "PR_CTR_THRSH"},
    {0x358, false, 0, "RING_TIMESTAMP"},
    {0x170, false, 0, "BB_START_ADDR_UDW"},
    {0x150, false, 0, "BB_START_ADDR"},
    {0x154, false, 0, "BB_ADDR_DIFF"},
    {0x158, false, 1, "BB_OFFSET"},
    {0x41c, false, 0, "MI_PREDICATE_RESULT_1"},
    {0x600, false, 0, NULL},
    {0x604, false, 0, NULL},
    {0x608, false, 0, NULL},
    {0x60c, false, 0, NULL},
    {0x610, false, 0, NULL},
    {0x614, false, 0, NULL},
    {0x618, false, 0, NULL},
    {0x61c, false, 0, NULL},
    {0x620, false, 0, NULL},
    {0x624, false, 0, NULL},
    {0x628, false, 0, NULL},
    {0x62c, false, 0, NULL},
    {0x630, false, 0, NULL},
    {0x634, false, 0, NULL},
    {0x638, false, 0, NULL},
    {0x63c, false, 0, NULL},
    {0x640, false, 0, NULL},
    {0x644, false, 0, NULL},
    {0x648, false, 0, NULL},
    {0x64c, false, 0, NULL},
    {0x650, false, 0, NULL},
    {0x654, false, 0, NULL},
    {0x658, false, 0, NULL},
    {0x65c, false, 0, NULL},
    {0x660, false, 0, NULL},
    {0x664, false, 0, NULL},
    {0x668, false, 0, NULL},
    {0x66c, false, 0, NULL},
    {0x670, false, 0, NULL},
    {0x674, false, 0, NULL},
    {0x678, false, 0, NULL},
    {0x67c, false, 0, NULL},
    {0x68, false, 0, "RING_IPEHR"},
    {0x84, true, 0x100, NULL},
    {0x3b4, false, 0, NULL},
    {0x3b8, false, 0, NULL},
    {0x21c, false, 0, NULL},
    {0x1fc, false, 0, NULL},
};
static const struct context_reg TILED[] = {
    {0x4400, false, 0, "TRTT_CR"},          {0x4404, false, 0, "TRTT_VA_RANGE"},
    {0x4408, false, 0, "TRTT_L3_BASE_LOW"}, {0x440c, false, 0, "TRTT_L3_BASE_HIGH"},
    {0x4410, false, 0, "TRTT_NULL"},        {0x4414, false, 0, "TRTT_INVAL"},
};
static const struct context_reg RENDER_PART[] = {
    {0x1f0, false, 0, NULL},
    {0x184, true, 0x41, NULL},
    {0x310, false, 0, "IA_VERTICES_COUNT"},
    {0x314, false, 0, "IA_VERTICES_COUNT_UDW"},
    {0x318, false, 0, "IA_PRIMITIVES_COUNT"},
    {0x31c, false, 0, "IA_PRIMITIVES_COUNT_UDW"},
    {0x320, false, 0, "VS_INVOCATION_COUNT"},
    {0x324, false, 0, "VS_INVOCATION_COUNT_UDW"},
    {0x300, false, 0, "HS_INVOCATION_COUNT"},
    {0x304, false, 0, "HS_INVOCATION_COUNT_UDW"},
    {0x308, false, 0, "DS_INVOCATION_COUNT"},
    {0x30c, false, 0, "DS_INVOCATION_COUNT_UDW"},
    {0x328, false, 0, "GS_INVOCATION_COUNT"},
    {0x32c, false, 0, "GS_INVOCATION_COUNT_UDW"},
    {0x330, false, 0, "GS_PRIMITIVES_COUNT"},
    {0x334, false, 0, "GS_PRIMITIVES_COUNT_UDW"},
    {0x338, false, 0, "CL_INVOCATION_COUNT"},
    {0x33c, false, 0, "CL_INVOCATION_COUNT_UDW"},
    {0x340, false, 0, "CL_PRIMITIVES_COUNT"},
    {0x344, false, 0, "CL_PRIMITIVES_COUNT_UDW"},
    {0x6e0, false, 0, "MESH_INVOCATION_COUNT"},
    {0x6e4, false, 0, "MESH_INVOCATION_COUNT_UDW"},
    {0x6e8, false, 0, "TASK_INVOCATION_COUNT"},
    {0x6ec, false, 0, "TASK_INVOCATION_COUNT_UDW"},
    {0x6d8, false, 0, "MESH_PRIMITIVE_COUNT"},
    {0x6dc, false, 0, "MESH_PRIMITIVE_COUNT_UDW"},
    {0x2c8, false, 0, NULL},
    {0x2cc, false, 0, NULL},
    {0x2d8, false, 0, NULL},
    {0x2dc, false, 0, NULL},
    {0x580, true, 1, "CS_CHICKEN1"},
    {0x500, false, 0, "GPGPU_DISPATCHDIMX"},
    {0x504, false, 0, "GPGPU_DISPATCHDIMY"},
    {0x508, false, 0, "GPGPU_DISPATCHDIMZ"},
    {0x400, false, 0, "MI_PREDICATE_SRC0"},
    {0x404, false, 0, "MI_PREDICATE_SRC0_UDW"},
    {0x408, false, 0, "MI_PREDICATE_SRC1"},
    {0x40c, false, 0, "MI_PREDICATE_SRC1_UDW"},
    {0x410, false, 0, "MI_PREDICATE_DATA"},
    {0x414, false, 0, "MI_PREDICATE_DATA_UDW"},
    {0x418, false, 0, "MI_PREDICATE_RESULT"},
    {0x420, false, 0, "3DPRIM_END_OFFSET"},
    {0x430, false, 0, "3DPRIM_START_VERTEX"},
    {0x434, false, 0, "3DPRIM_VERTEX_COUNT"},
    {0x438, false, 0, "3DPRIM_INSTANCE_COUNT"},
    {0x43c, false, 0, "3DPRIM_START_INSTANCE"},
    {0x440, false, 0, "3DPRIM_BASE_VERTEX"},
    {0x690, false, 0, "3DPRIM_XP0"},
    {0x694, false, 0, "3DPRIM_XP1"},
    {0x698, false, 0, "3DPRIM_XP2"},
    {0x6f0, false, 0, "3DMESH_TG_COUNT"},
    {0x6f4, false, 0, NULL},
    {0x290, false, 0, "CS_INVOCATION_COUNT"},
    {0x294, false, 0, "CS_INVOCATION_COUNT_UDW"},
    {0x2f0, false, 0, NULL},
    {0x2f4, false, 0, NULL},
    {0x2f8, false, 0, NULL},
    {0x2fc, false, 0, NULL},
    {0x194, false, 0, NULL},
    {0x198, false, 0, NULL},
    {0x360, false, 0, "OACTXCONTROL"},
    {0x364, false, 0, NULL},
    {0x448, false, 0, NULL},
    {0x44c, false, 0, NULL},
    {0x450, false, 0, NULL},
    {0x454, false, 0, NULL},
    {0xd8, true, 0, "CS_DEBUG_MODE2"},
    {0x478, false, 0, NULL},
    {0x47c, false, 0, NULL},
    {0x458, false, 0, NULL},
    {0x45c, false, 0, NULL},
    {0x460, false, 0, NULL},
    {0x464, false, 0, NULL},
    {0x468, false, 0, NULL},
    {0x46c, false, 0, NULL},
    {0x470, false, 0, NULL},
    {0x474, false, 0, NULL},
    {0x4a0, false, 0, NULL},
    {0x4a4, false, 0, NULL},
    {0x4a8, false, 0, NULL},
    {0x4ac, false, 0, NULL},
    {0x5d0, false, 0, NULL},
    {0x5d4, false, 0, NULL},
    {0x5b0, false, 0, NULL},
    {0x5b4, false, 0, NULL},
    {0x5d8, false, 0, NULL},
    {0x5dc, false, 0, NULL},
    {0x5b8, false, 0, NULL},
    {0x5bc, false, 0, NULL},
    {0x1cc, false, 0, NULL},
    {0x1d0, false, 0, NULL},
    {0x490, false, 0, NULL},
    {0x494, false, 0, NULL},
    {0x3f0, false, 0, NULL},
    {0x3f4, false, 0, NULL},
    {0x498, false, 0, NULL},
    {0x49c, false, 0, NULL},
    {0x480, false, 0, NULL},
    {0x484, false, 0, NULL},
    {0x558, false, 0, NULL},
    {0x55c, false, 0, NULL},
    {0x488, false, 0, NULL},
    {0x48c, false, 0, NULL},
    {0x6a0, false, 0, NULL},
    {0x6a4, false, 0, NULL},
    {0x6a8, false, 0, NULL},
    {0x6ac, false, 0, NULL},
    {0x680, false, 0, NULL},
    {0x684, false, 0, NULL},
    {0x6b0, false, 0, NULL},
    {0x6b4, false, 0, NULL},
    {0x688, false, 0, NULL},
    {0x68c, false, 0, NULL},
    {0x6b8, false, 0, NULL},
    {0x6bc, false, 0, NULL},
    {0x6c8, false, 0, NULL},
    {0x6cc, false, 0, NULL},
    {0x1d4, false, 0, NULL},
    {0x1d8, false, 0, NULL},
    {0x6f8, false, 0, NULL},
    {0x6fc, false, 0, NULL},
    {0x6c0, false, 0x8000, NULL},
};
static const struct context_reg COMPUTE_PART[] = {
    {0x1f0, false, 0, NULL},
    {0x184, true, 0x41, NULL},
    {0x580, true, 1, "CS_CHICKEN1"},
    {0x500, false, 0, "GPGPU_DISPATCHDIMX"},
    {0x504, false, 0, "GPGPU_DISPATCHDIMY"},
    {0x508, false, 0, "GPGPU_DISPATCHDIMZ"},
    {0x400, false, 0, "MI_PREDICATE_SRC0"},
    {0x404, false, 0, "MI_PREDICATE_SRC0_UDW"},
    {0x408, false, 0, "MI_PREDICATE_SRC1"},
    {0x40c, false, 0, "MI_PREDICATE_SRC1_UDW"},
    {0x410, false, 0, "MI_PREDICATE_DATA"},
    {0x414, false, 0, "MI_PREDICATE_DATA_UDW"},
    {0x418, false, 0, "MI_PREDICATE_RESULT"},
    {0x290, false, 0, "CS_INVOCATION_COUNT"},
    {0x294, false, 0, "CS_INVOCATION_COUNT_UDW"},
    {0x194, false, 0, NULL},
    {0x198, false, 0, NULL},
    {0x360, false, 0, "OACTXCONTROL"},
    {0x364, false, 0, NULL},
    {0xd8, true, 0, "CS_DEBUG_MODE2"},
};
static const struct context_reg STREAMOUT[] = {
    {0x5200, false, 0, "SO_NUM_PRIMS_WRITTEN0"},   {0x5204, false, 0, "SO_NUM_PRIMS_WRITTEN0_UDW"},
    {0x5208, false, 0, "SO_NUM_PRIMS_WRITTEN1"},   {0x520c, false, 0, "SO_NUM_PRIMS_WRITTEN1_UDW"},
    {0x5210, false, 0, "SO_NUM_PRIMS_WRITTEN2"},   {0x5214, false, 0, "SO_NUM_PRIMS_WRITTEN2_UDW"},
    {0x5218, false, 0, "SO_NUM_PRIMS_WRITTEN3"},   {0x521c, false, 0, "SO_NUM_PRIMS_WRITTEN3_UDW"},
    {0x5240, false, 0, "SO_PRIM_STORAGE_NEEDED0"}, {0x5244, false, 0, "SO_PRIM_STORAGE_NEEDED0_UDW"},
    {0x5248, false, 0, "SO_PRIM_STORAGE_NEEDED1"}, {0x524c, false, 0, "SO_PRIM_STORAGE_NEEDED1_UDW"},
    {0x5250, false, 0, "SO_PRIM_STORAGE_NEEDED2"}, {0x5254, false, 0, "SO_PRIM_STORAGE_NEEDED2_UDW"},
    {0x5258, false, 0, "SO_PRIM_STORAGE_NEEDED3"}, {0x525c, false, 0, "SO_PRIM_STORAGE_NEEDED3_UDW"},
    {0x5280, false, 0, "SO_WRITE_OFFSET0"},        {0x5284, false, 0, "SO_WRITE_OFFSET1"},
    {0x5288, false, 0, "SO_WRITE_OFFSET2"},        {0x528c, false, 0, "SO_WRITE_OFFSET3"},
};
static const struct context_reg GEOMETRY[] = {
    {0x8390, false, 0, NULL}, {0x8394, false, 0, NULL},           {0x8398, false, 0, NULL}, {0x839c, false, 0, NULL},
    {0x83a0, false, 0, NULL}, {0x83a8, true, 0, "VF_SCRATCHPAD"}, {0x83a4, true, 0, NULL},  {0x8494, false, 0, NULL},
};
static const struct context_reg RASTER[] = {
    {0x6b1c, true, 0, NULL},
    {0x6000, true, 0, NULL},
    {0x6604, false, 0x40000, "FF_MODE2"},
    {0x6100, true, 0, NULL},
    {0x62a8, true, 0, "VFLSKPD"},
    {0x6204, true, 0, "CHICKEN_RASTER_1"},
    {0x6208, true, 0, "CHICKEN_RASTER_2"},
    {0x620c, true, 0, NULL},
    {0x6210, false, 0x3c000000, "FF_MODE"},
    {0x6200, true, 0x503, NULL},
};
static const struct context_reg PIXELS[] = {
    {0x7000, true, 0, "CACHE_MODE_0"},
    {0x7004, true, 0, "CACHE_MODE_1"},
    {0x7008, true, 0, "GT_MODE"},
    {0x7010, true, 0, "COMMON_SLICE_CHICKEN1"},
    {0x7014, true, 0, NULL},
    {0x7300, true, 0, "COMMON_SLICE_CHICKEN4"},
    {0x7304, true, 0, "COMMON_SLICE_CHICKEN3"},
    {0x7030, true, 0, NULL},
    {0x7018, true, 0, "HIZ_CHICKEN"},
    {0x7308, true, 0, NULL},
    {0x731c, true, 0, "SLICE_COMMON_ECO_CHICKEN1"},
    {0x7038, true, 0x2000, NULL},
    {0x703c, true, 0x26, NULL},
    {0x7044, true, 0, "PSS_CHICKEN"},
    {0x701c, true, 0, NULL},
    {0x7700, true, 0, NULL},
    {0x7704, true, 0, NULL},
};
static const struct context_reg DEPTH[] = {
    {0x5580, true, 0, NULL},
    {0x5584, true, 0, NULL},
    {0x5588, true, 0, "WM_CHICKEN3"},
};
/** Not where the card has them, which nobody knows: among the 3D pipeline's state. Mesa's queries want them kept. */
static const struct context_reg COUNTS[] = {
    {0x348, false, 0, "PS_INVOCATION_COUNT"},
    {0x34c, false, 0, "PS_INVOCATION_COUNT_UDW"},
    {0x350, false, 0, "PS_DEPTH_COUNT"},
    {0x354, false, 0, "PS_DEPTH_COUNT_UDW"},
};

/** Which engines have it: bits of their class as GuC numbers them. */
enum { R = BIT(0), M = BIT(1) | BIT(2), B = BIT(3), C = BIT(4), ALL = R | M | B | C };
static const struct part {
  u16 at;
  u8 classes, n;
  u32 flags;
  const struct context_reg *regs;
} PARTS[] = {
    {0x001, ALL, COUNT(RING_PART), OF_ENGINE | POSTED, RING_PART},
    {0x021, ALL, COUNT(SPACE_PART), OF_ENGINE | POSTED, SPACE_PART},
    {0x036, R | C, COUNT(ATTRIBUTES), OF_ENGINE | POSTED, ATTRIBUTES},
    {0x041, R | C, COUNT(POWER), OF_ENGINE, POWER},
    {0x041, B, COUNT(BLITTER), OF_ENGINE | POSTED, BLITTER},
    {0x055, ALL, COUNT(REPORTS), OF_ENGINE | POSTED, REPORTS},
    // From here on it's restored only if CTX_CONTEXT_CONTROL's bit 0 lets it.
    {0x061, ALL, COUNT(ENGINE_PART), OF_ENGINE | POSTED, ENGINE_PART},
    {0x0d9, R | B | C, COUNT(TILED), REMAPPED | POSTED, TILED},
    {0x0f1, R, COUNT(RENDER_PART), OF_ENGINE | POSTED, RENDER_PART},
    {0x0f1, C, COUNT(COMPUTE_PART), OF_ENGINE | POSTED, COMPUTE_PART},
    {0x231, R, COUNT(STREAMOUT), POSTED, STREAMOUT},
    {0x440, R, COUNT(GEOMETRY), POSTED, GEOMETRY},
    {0x451, R, COUNT(COUNTS), OF_ENGINE | POSTED, COUNTS},
    {0x655, R, COUNT(RASTER), POSTED, RASTER},
    {0x705, R, COUNT(PIXELS), POSTED, PIXELS},
    {0x731, R, COUNT(DEPTH), POSTED, DEPTH},
};
enum { ENGINES_OWN = 0x061 };
/** Where render.c's state goes: words from, to. What the card has there is said by the commands that set it. */
static const struct {
  u8 classes;
  u16 from, to;
} FREE[] = {{R, 0x1ed, 0x231}, {R, 0x25d, 0x440}, {R, 0x45a, 0x655},
            {R, 0x66a, 0x705}, {R, 0x738, IMAGE - 1}, {C, 0x120, 2 * PAGE / 4 - 1}};

static u32 class_bit(const struct engine_state *e) { return BIT(e->info->guc_class); }
/** xe_gt_lrc_hang_replay_size(). */
u32 image_bytes(const struct engine_state *e) { return (is_render(e) ? 3 : is_compute(e) ? 2 : 1) * PAGE; }
static u32 command_of(const struct part *p) { return LRI | p->flags | (2u * p->n - 1); }
/** Registers for tiled resources are 0x80 apart from one class to the next. */
static u32 tiled_off(const struct engine_state *e) { return is_copy(e) ? 0x80 : is_compute(e) ? 0x180 : 0; }
static u32 offset_of(const struct engine_state *e, const struct part *p, u32 i) {
  if (p->flags & OF_ENGINE) return e->info->base + p->regs[i].off;
  return p->regs[i].off + (p->regs == TILED ? tiled_off(e) : 0);
}

void image_new(struct card *c) {
  for (enum engine id = 0; id < ENGINES; id++) {
    struct engine_state *e = state_of(c, id);
    for (u32 k = 0; k < COUNT(PARTS); k++) {
      const struct part *p = &PARTS[k];
      if (!(p->classes & class_bit(e))) continue;
      for (u32 i = 0; i < p->n; i++) {
        const struct context_reg *x = &p->regs[i];
        const u32 at = offset_of(e, p, i);
        struct reg *r = reg_find(c, at);
        if (r == NULL) {
          r = reg(c, at, x->name != NULL ? x->name : "a register of contexts'", 0, x->masked ? 0xffff : ONES);
          r->masked = x->masked;
          if (p->flags & OF_ENGINE) r->domain = e->info->domain;
        }
        if (x->first != 0) r->value = r->reset = x->first;
      }
    }
  }
  // MI_SET_PREDICATE's other result, which contexts don't have in them.
  for (enum engine id = RCS0; id <= CCS1; id++)
    if (reg_find(c, ENGINE[id].base + 0x3bc) == NULL)
      reg(c, ENGINE[id].base + 0x3bc, "MI_PREDICATE_RESULT_2", 0, 1)->domain = ENGINE[id].domain;
  u32 most[2] = {0, 0};
  for (u32 i = 0; i < COUNT(FREE); i++) most[FREE[i].classes == C] += (u32)(FREE[i].to - FREE[i].from) * 4;
  if (RENDER_STATE_BYTES > most[0] || RENDER_STATE_BYTES > most[1])
    bug("a context has %u bytes for render's state, and %u for compute's: %u are too many", most[0], most[1],
        RENDER_STATE_BYTES);
}

/** render.c's state into the image, or out of it. */
static void state_words(struct engine_state *e, u32 *w, void *state, bool in) {
  u32 n = RENDER_STATE_BYTES;
  u8 *s = state;
  for (u32 i = 0; i < COUNT(FREE) && n > 0; i++) {
    if (!(FREE[i].classes & class_bit(e))) continue;
    const u32 room = (u32)(FREE[i].to - FREE[i].from) * 4, part = n < room ? n : room;
    if (in) memcpy(w + FREE[i].from, s, part);
    else memcpy(s, w + FREE[i].from, part);
    s += part;
    n -= part;
  }
}
static bool has_state(const struct engine_state *e) {
  return (is_render(e) || is_compute(e)) && RENDER_STATE_BYTES > 0;
}

/** Which of a part's registers the command's i-th is for; EMPTY: for none, NONE: for one that isn't of the part. */
enum { EMPTY = 0xfffe, NONE = 0xffff };
static u32 part_reg(const struct part *p, const u32 *w, u32 i) {
  const u32 is = w[p->at + 1 + 2 * i];
  if (p->regs == TILED) return (is & ~0x1ffu) == 0x4400 ? i : NONE;
  if (is == 0) return EMPTY;
  // By the offset from a base, whichever that is: Linux has one image for all engines of a class.
  for (u32 k = 0; k < p->n; k++)
    if ((p->flags & OF_ENGINE ? is & 0xfff : is) == p->regs[(i + k) % p->n].off) return (i + k) % p->n;
  return NONE;
}
/**
 * How many registers the command loads that's where this part's is; 0: it's another command, or one of them isn't among the part's.
 *
 * They're carried out, so what counts is which register each is for, not its place: Linux has them in the order the card saves them in,
 * and all of them; Intel's driver for Windows has fewer, another order, and places left empty (register 0). What's saved are all, in the
 * card's order.
 */
static u32 part_there(struct card *c, struct engine_state *e, const struct part *p, const u32 *w, bool say_so) {
  const u32 first = w[p->at], want = command_of(p), n = ((first & 0xff) + 1) / 2;
  // (Whether writes are posted makes no difference.)
  // (Nor does it whether the offsets are from the engine's base or from 0: part_reg() finds either.)
  if (((first ^ want) & ~((u32)POSTED | (p->flags & OF_ENGINE) | 0xff)) != 0 || (first & 1) == 0 || n > p->n) {
    if (say_so)
      say(c, WRONG,
          "%s: the context at %08x has %08x at word %x of its registers, and the card reads MI_LOAD_REGISTER_IMM of %u "
          "registers there (%08x): "
          "it isn't loaded",
          e->info->name, e->lrca, first, p->at, p->n, want);
    return 0;
  }
  for (u32 i = 0; i < n; i++)
    if (part_reg(p, w, i) == NONE) {
      if (say_so)
        say(c, WRONG, "%s: the context at %08x has register %x at word %x, where the card has %s (%x): it isn't loaded",
            e->info->name, e->lrca, w[p->at + 1 + 2 * i], p->at + 1 + 2 * i, p->regs[i].name != NULL ? p->regs[i].name : "another",
            offset_of(e, p, i));
      return 0;
    }
  return n;
}
/** What the command gives the register with this offset; 0 if it isn't loaded. */
static u32 part_value(const struct part *p, const u32 *w, u32 n, u32 off) {
  for (u32 i = 0; i < n; i++)
    if (part_reg(p, w, i) < p->n && p->regs[part_reg(p, w, i)].off == off) return w[p->at + 2 + 2 * i];
  return 0;
}
/** Whether it loads the one with this offset. */
static bool part_has(const struct part *p, const u32 *w, u32 n, u32 off) {
  for (u32 i = 0; i < n; i++)
    if (part_reg(p, w, i) < p->n && p->regs[part_reg(p, w, i)].off == off) return true;
  return false;
}
/** What saves a batch within a batch: two words for each of those that wait, and two of flags. */
enum { VALID = 1, BY_GGTT = 2 };
static void stack_words(struct engine_state *e, u32 six[6], bool save) {
  if (save) {
    memset(six, 0, 24);
    for (int i = 0; i + 1 < e->depth; i++) {
      six[2 * i] = (u32)(e->batch[i].at >> 32);
      six[2 * i + 1] = (u32)e->batch[i].at | VALID | (e->batch[i].ggtt ? BY_GGTT : 0);
    }
    six[4] = (u32)e->passes | (u32)!e->reads_ahead << 1;
    return;
  }
  const struct place now = e->batch[0];
  int depth = 0;
  for (int i = 0; i + 1 < NESTED; i++)
    if (six[2 * i + 1] & VALID)
      e->batch[depth++] =
          (struct place){(u64)six[2 * i] << 32 | (six[2 * i + 1] & ~3u), (six[2 * i + 1] & BY_GGTT) != 0};
  // (Without one that's running nobody waits.)
  if (e->depth == 1) {
    e->batch[depth++] = now;
    e->depth = depth;
  }
  e->passes = six[4] & 1;
  e->reads_ahead = !(six[4] & 2);
}

static u32 words[IMAGE];
/** render.c's state, in one piece. */
static u8 state[3 * PAGE];

bool image_tail(struct card *c, struct engine_state *e) {
  // (What's submitted sees what was written before.)
  gpu_look(c);
  u32 tail;
  if (!ggtt_read(c, e->lrca + PAGE + TAIL * 4, &tail, 4, e->info->name)) return false;
  if (tail % 8 != 0)
    say(c, WRONG,
        "%s: the context at %08x has a ring's tail of %x: it's in units of 8 bytes, and the lower bits are lost",
        e->info->name, e->lrca, tail);
  tail &= 0x1ffff8;
  if (tail >= e->ring_size) {
    say(c, WRONG, "%s: the context at %08x has a ring's tail of %x, past the ring's end (%x bytes)", e->info->name,
        e->lrca, tail, e->ring_size);
    return false;
  }
  e->tail = tail;
  own_set(c, e, 0x30, tail);
  return true;
}

bool image_load(struct card *c, struct engine_state *e) {
  const char *const who = e->info->name;
  u32 *const w = words;
  if ((e->descriptor & 1) == 0 || FIELD(e->descriptor, 4, 3) != 3)
    say(c, WRONG,
        "%s: a context's descriptor is %llx: bit 0 says it's valid, and 4:3 are 3 for addresses of 64 bits (xe_lrc.c, "
        "LRC_VALID)",
        who, (unsigned long long)e->descriptor);
  if (!ggtt_read(c, e->lrca + PAGE, w, image_bytes(e), who)) {
    say(c, WRONG, "%s: the context at %08x isn't all there: a status page, and %u KiB of registers after it", who,
        e->lrca, image_bytes(e) / 1024);
    return false;
  }
  // (What there's no going without: the ring, and the root of the address space.)
  const u32 ring = part_there(c, e, &PARTS[0], w, true), space = ring == 0 ? 0 : part_there(c, e, &PARTS[1], w, true);
  if (ring == 0 || space == 0) return false;
  if (!part_has(&PARTS[0], w, ring, 0x38) || !part_has(&PARTS[0], w, ring, 0x3c) || !part_has(&PARTS[1], w, space, 0x270)) {
    say(c, WRONG, "%s: the context at %08x has no RING_START, no RING_CTL or no root of its address space (270): it isn't loaded", who, e->lrca);
    return false;
  }
#define RING(off) part_value(&PARTS[0], w, ring, off)
#define SPACE(off) part_value(&PARTS[1], w, space, off)
  const u32 control = RING(0x244);
  const bool fresh = (control & control >> 16 & 1) != 0;
  for (u32 k = 0; k < COUNT(PARTS); k++) {
    const struct part *p = &PARTS[k];
    if (!(p->classes & class_bit(e)) || (fresh && p->at >= ENGINES_OWN)) continue;
    const u32 there = part_there(c, e, p, w, k > 1 && w[p->at] != 0);
    if (there == 0) {
      if (p->at == ENGINES_OWN)
        say(c, WRONG,
            "%s: the context at %08x says there's a state of the engine's to restore (CTX_CONTEXT_CONTROL's bit 0 is "
            "off), and it was never saved: "
            "the engine keeps the registers of the context before it. A first one has 00090009 there",
            who, e->lrca);
      continue;
    }
    for (u32 k2 = 0; k2 < there; k2++) {
      const u32 i = part_reg(p, w, k2), v = w[p->at + 2 + 2 * k2];
      if (i == EMPTY) continue;
      if (p->regs == TILED) {
        e->trtt[i] = v;
        if (e->id != RCS0 && e->id != BCS0 && e->id != CCS0) continue;
      }
      const u32 at = offset_of(e, p, i);
      // (The timestamp only counts.)
      if (at == e->info->base + 0x358) continue;
      const u32 old = peek(c, at);
      poke(c, at, p->regs[i].masked ? (old & ~(v >> 16)) | (v & v >> 16) : v);
    }
  }
  // Interrupts by way of memory (xe_memirq.c), which only a card shared between machines uses.
  if ((w[INTERRUPTS] >> 23 & 0x3f) == 0x29) {
    u32 mask;
    if (ggtt_read(c, w[INTERRUPTS + 2], &mask, 4, who)) own_set(c, e, 0xa8, mask);
    say(c, UNKNOWN, "%s: the context at %08x wants its interrupts reported to memory: they come as others do here", who,
        e->lrca);
  }

  // The ring.
  e->ring = RING(0x38);
  if (e->ring % PAGE != 0)
    say(c, WRONG, "%s: the context at %08x has its ring at %08x: that's no page", who, e->lrca, e->ring);
  e->ring &= ~(PAGE - 1);
  if (!(RING(0x3c) & 1)) {
    say(c, WRONG, "%s: the context at %08x has %08x for its RING_CTL: bit 0 says there's a ring, so there's none", who,
        e->lrca, RING(0x3c));
    return false;
  }
  e->ring_size = (RING(0x3c) & 0x1ff000) + PAGE;
  e->head = RING(0x34) & 0x1ffffc;
  e->wraps = RING(0x34) >> 21;
  if (e->head >= e->ring_size) {
    say(c, WRONG, "%s: the context at %08x has a ring's head of %x, past the ring's end (%x bytes)", who, e->lrca,
        e->head, e->ring_size);
    return false;
  }
  // Its address space.
  e->has_space = (e->descriptor & BIT(8)) != 0;
  e->space = (struct space){((u64)SPACE(0x274) << 32 | SPACE(0x270)) & 0xffffffffff000ull, SPACE(0x278) & 0xfffff};
  if (e->has_space && (e->space.root == 0 || !(SPACE(0x270) & 1)))
    say(c, WRONG,
        "%s: the context at %08x has %08x%08x for its tables' top, and its descriptor says it has an address space",
        who, e->lrca, SPACE(0x274), SPACE(0x270));
  e->clock = (u64)SPACE(0x3ac) << 32 | SPACE(0x3a8);
  e->since = gt_ticks(c);

  // Where it was.
  e->depth = 0;
  e->passes = false;
  e->reads_ahead = true;
  if (RING(0x140) & VALID) {
    e->batch[0] = (struct place){(u64)RING(0x168) << 32 | (RING(0x140) & ~3u), !(RING(0x110) & BIT(5))};
    e->depth = 1;
  }
  if (!fresh && w[ENGINES_OWN] != 0) {
    u32 six[6];
    for (u32 i = 0; i < 6; i++) six[i] = w[ENGINES_OWN + 2 + 2 * i];
    stack_words(e, six, false);
  }
  if (!fresh && w[FENCE] >> 16 == 0x6109) memcpy(e->fence, w + FENCE + 1, sizeof e->fence);
  if (!fresh && has_state(e)) {
    state_words(e, w, state, false);
    render_load(c, e->id, state);
  }
  if (fresh && has_state(e)) render_fresh(c, e->id);
  e->hosted = fresh ? 0 : w[image_bytes(e) / 4 - 1];
  return image_tail(c, e);
#undef RING
#undef SPACE
}

void image_save(struct card *c, struct engine_state *e) {
  u32 *const w = words;
  const u32 bytes = image_bytes(e);
  u32 kept[5];
  const bool keeps = ggtt_read(c, e->lrca + PAGE + INTERRUPTS * 4, kept, sizeof kept, e->info->name);
  memset(w, 0, bytes);
  if (keeps && (kept[0] >> 23 & 0x3f) == 0x29) memcpy(w + INTERRUPTS, kept, sizeof kept);

  engine_show(c, e);
  const u64 clock = engine_clock(c, e);
  own_set(c, e, 0x3a8, (u32)clock);
  own_set(c, e, 0x3ac, (u32)(clock >> 32));
  u32 six[6];
  stack_words(e, six, true);
  for (u32 k = 0; k < COUNT(PARTS); k++) {
    const struct part *p = &PARTS[k];
    if (!(p->classes & class_bit(e))) continue;
    w[p->at] = command_of(p);
    for (u32 i = 0; i < p->n; i++) {
      const u32 at = offset_of(e, p, i), off = p->regs[i].off;
      u32 v = p->regs == TILED ? e->trtt[i] : at == e->info->base + 0x358 ? (u32)gt_ticks(c) : peek(c, at);
      if (p->regs == ENGINE_PART && i < 6) v = six[i];
      // (All of the lower half is set again when it's loaded; bit 8 of RING_MI_MODE isn't: it stops the engine.)
      if (p->regs[i].masked) v = (off == 0x9c ? 0xfeff0000 : 0xffff0000) | (v & 0xffff);
      w[p->at + 1 + 2 * i] = at;
      w[p->at + 2 + 2 * i] = v;
    }
  }
  // It isn't its first time any more; and a compute engine's has bit 6, whatever that is.
  w[0x03] = (w[0x03] & ~1u) | (is_compute(e) ? BIT(6) : 0);
  if (!is_media(e)) {
    w[FENCE] = 0x61090001 | (e->fence[0] == 0 && e->fence[1] == 0 ? BIT(15) : 0);
    w[FENCE + 1] = e->fence[0];
    w[FENCE + 2] = e->fence[1];
  }
  if (is_copy(e)) w[0xf0] = 0x05000001;
  if (has_state(e)) {
    memset(state, 0, RENDER_STATE_BYTES);
    render_save(c, e->id, state);
    state_words(e, w, state, true);
  }
  // The last word: which queue of the host's card goes on with it (host.c).
  w[bytes / 4 - 1] = e->hosted;
  // All but the tail, which a driver, or GuC for it, may have written since.
  const bool there =
      ggtt_write(c, e->lrca + PAGE, w, TAIL * 4, e->info->name) &&
      ggtt_write(c, e->lrca + PAGE + (TAIL + 1) * 4, w + TAIL + 1, bytes - (TAIL + 1) * 4, e->info->name);
  if (!there)
    say(c, WRONG,
        "%s: the context at %08x is to be saved, and isn't there any more: its memory was given back while it was on "
        "the engine",
        e->info->name, e->lrca);
}

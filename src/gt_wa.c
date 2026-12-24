// What has to be set up before an engine runs, looked at when it's first
// given a context: without some of it the engine does nothing, without the
// rest it works until it doesn't. The workarounds are those of Linux's
// xe_wa.c for graphics 20.01 and media 13.01 (`gt_was`, `engine_was`; those
// of contexts are the renderer's to look at), the rest xe_hw_engine.c's,
// xe_gt_ccs_mode.c's and xe_pat.c's.
#include "gt.h"
#include <stdio.h>
#include <string.h>

/** Registers, and the bits that have to be as in `right`. Those at an engine's base are looked at for every engine. */
static const struct workaround {
  const char *number, *what;
  u32 at, bits, right;
  bool of_engine;
} WORKAROUNDS[] = {
    {"16025250150", "LSN_VC_REG2", 0xb0c8, 0xfffff000, 0x11111000, false},
    {"16025250150", "LSC_CHICKEN_BIT_0_UDW", 0xe7cc, BIT(8), BIT(8), false},
    {"18032247524", "LSC_CHICKEN_BIT_0", 0xe7c8, BIT(13), BIT(13), false},
    {"14019811474", "LSC_CHICKEN_BIT_0", 0xe7c8, BIT(26), BIT(26), false},
    {"16018712365", "LSC_CHICKEN_BIT_0_UDW", 0xe7cc, BIT(15), BIT(15), false},
    {"14018471104", "LSC_CHICKEN_BIT_0_UDW", 0xe7cc, BIT(12), BIT(12), false},
    {"14020338487", "ROW_CHICKEN3", 0xe49c, BIT(14), BIT(14), false},
    {"14021402888", "HALF_SLICE_CHICKEN7", 0xe194, BIT(6), BIT(6), false},
    {"13012615864", "TDL_TSL_CHICKEN", 0xe4c4, BIT(6), BIT(6), false},
    {"14021821874", "TDL_TSL_CHICKEN", 0xe4c4, BIT(12), BIT(12), false},
    {"18034896535", "ROW_CHICKEN4", 0xe48c, BIT(9), BIT(9), false},
    {"16018737384", "ROW_CHICKEN", 0xe4f0, BIT(1), BIT(1), false},
    {"16021639441", "CSFE_CHICKEN1", 0xd4, 0xc000, 0xc000, true},
    {"16023105232", "RING_PSMI_CTL", 0x50, BIT(12), BIT(12), true},
};

static void workarounds(struct card *c, enum engine e) {
  const bool draws = ENGINE[e].domain == RENDER;
  char missing[260];
  u32 n = 0;
  missing[0] = 0;
  for (u32 i = 0; i < COUNT(WORKAROUNDS); i++) {
    const struct workaround *w = &WORKAROUNDS[i];
    if (!w->of_engine && !draws) continue;
    const u32 at = w->at + (w->of_engine ? ENGINE[e].base : 0);
    if ((peek(c, at) & w->bits) == w->right) continue;
    if (n < sizeof missing - 1)
      n += (u32)snprintf(missing + n, sizeof missing - n, "%s%s (%s, %x)", n != 0 ? ", " : "", w->number, w->what, at);
  }
  if (missing[0] != 0)
    say(c, WRONG, "%s runs without these workarounds, and may hang, or draw something else, sometimes: %s", ENGINE[e].name, missing);
}

void gt_check_engine(struct card *c, enum engine e) {
  const u32 base = ENGINE[e].base;
  const char *name = ENGINE[e].name;
  const u32 gt = ENGINE[e].domain >= MEDIA ? MEDIA_GT : 0;

  if (!(peek(c, base + 0x29c) & BIT(3)))
    say(c, WRONG, "%s is given a context, and GFX_MODE's bit 3 (%x) isn't set: it's in the mode of rings without contexts, and takes none",
        name, base + 0x29c);
  if (peek(c, base + 0x80) == 0)
    say(c, WRONG, "%s has no status page (RING_HWS_PGA, %x, is 0): it writes what goes there to the GGTT's address 0", name, base + 0x80);
  if (ENGINE[e].irq_class == 5) {
    const u32 mode = peek(c, 0x14804);
    if (!(peek(c, 0x14800) & 1))
      say(c, WRONG, "%s is given a context, and compute engines are off (RCU_MODE, 14800, bit 0): it stands still", name);
    // Whose slice is whose: three bits each, 7: nobody's.
    bool has = false;
    for (u32 slice = 0; slice < 4; slice++) has |= (mode >> slice * 3 & 7) == ENGINE[e].irq_instance;
    if (!has)
      say(c, WRONG, "%s has no slice of the shader cores (CCS_MODE, 14804, is %03x): what it's to compute waits for ever", name, mode);
  }
  // (The media GT's table stays empty on a card under Linux: it can't be written there.)
  bool any = false;
  for (u32 i = 0; i < 16; i++) any |= peek(c, gt + (i < 8 ? 0x4800 + i * 4 : 0x4848 + (i - 8) * 4)) != 0;
  if (!any && gt == 0)
    say(c, WRONG, "%s runs, and nobody has written the PAT (4800 to 4894): every page is cached as entry 0 says, 0, which isn't coherent "
        "with the CPU", name);
  workarounds(c, e);
}

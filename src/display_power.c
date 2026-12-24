// The display's power: its wells, its clock (CDCLK), the slices of its
// buffer, and what it tells the power controller (PMDEMAND). Besides, the
// registers by which a driver learns what the memory can do.
#include "display.h"

// ----------------------------------------------------------------- wells

static const struct well {
  u32 bit, needs;
  const char *name;
} WELLS[] = {
    // (intel_display_power_map.c, "XE_LPD": a tree, PG0 its root.)
    {PW1, 0, "PW1"}, {PW2, PW1, "PW2"}, {PWA, PW1, "pipe A's"}, {PWB, PW2, "pipe B's"}, {PWC, PW2, "pipe C's"}, {PWD, PW2, "pipe D's"},
};
/** The BIOS's, the driver's, KVMR's and a debugger's: any of them keeps a well on. */
static const u32 ASKING[] = {0x45400, 0x45404, 0x45408, 0x4540c};
enum { CONTROL_WELLS = PW1 | PW2 | PWA | PWB | PWC | PWD };

static u32 odd_bits(u32 v) {
  u32 wells = 0;
  for (u32 i = 0; i < 16; i++) wells |= ((v >> (2 * i + 1)) & 1) << i;
  return wells;
}
static u32 states(u32 wells) {
  u32 v = 0;
  for (u32 i = 0; i < 16; i++) v |= ((wells >> i) & 1) << (2 * i);
  return v;
}
void power_update(struct card *c) {
  struct display *d = c->display;
  u32 asked = 0;
  for (u32 i = 0; i < COUNT(ASKING); i++) asked |= odd_bits(peek(c, ASKING[i]));
  u32 on = 0;
  for (u32 i = 0; i < COUNT(WELLS); i++) {
    if (!(asked & WELLS[i].bit)) continue;
    if ((WELLS[i].needs & ~on) == 0) on |= WELLS[i].bit;
    else
      say(c, WRONG, "the power well %s is asked for, and the one it hangs on (%s) is off: it stays off", WELLS[i].name,
          WELLS[i].needs == PW1 ? "PW1" : "PW2");
  }
  const u32 off = d->wells & ~on;
  for (int i = 0; i < PIPES; i++) {
    struct pipe *p = &d->pipe[i];
    // (Transcoder A is PW1's, the others are their pipe's.)
    if (!(off & (PWA << i))) continue;
    if (p->runs) {
      say(c, WRONG, "pipe %c's power well goes off while its transcoder runs: the picture ends there, and the card may hang", p->name);
      pipe_halt(c, p);
    }
    planes_forget(c, p);
  }
  d->wells = on;
  // What's in a well is lost with its power.
  for (int i = 0; off != 0 && i < d->nfed; i++) {
    struct reg *r = d->fed[i];
    if ((needs(r) & off) != 0) poke(c, r->at, r->reset);
  }
  for (u32 i = 0; i < COUNT(ASKING); i++) turn(c, ASKING[i], 0x55555555, states(on));
  // SKL_FUSE_STATUS: the fuses are read, those of PG0, and of each well that's on.
  u32 fuses = 1u << 31 | 1 << 27;
  for (u32 i = 0; i < 16; i++) fuses |= ((on >> i) & 1) << (27 - (i + 1));
  poke(c, 0x42000, fuses);
}
static void power_later(struct card *c, void *arg) { power_update(c); }
static u32 wells_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (odd_bits(now ^ old) & ~(u32)CONTROL_WELLS)
    say(c, NOTE, "%s is written %x: there are wells only at the places 0, 1, and 5 to 8", r->name, now);
  // (Some µs, and fuses are read for them.)
  never(c, power_later, NULL);
  later(c, 15 * US, power_later, NULL);
  return now;
}

/** DC_STATE_EN: 1:0 ask for DC5 and DC6, 3 for DC9. */
static u32 dc_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if ((now & 3) != 0 && (old & 3) == 0 && !dmc_loaded(c))
    say(c, WRONG, "DC_STATE_EN lets the display sleep (%x), and DMC's program isn't loaded: nobody wakes it again", now);
  return now;
}

// ------------------------------------------------------------- the clock

u32 cdclk(struct card *c) {
  const u32 pll = peek(c, 0x46070);
  // (Without its PLL the display runs by the crystal: bxt_get_cdclk, intel_cdclk.c.)
  if (pll >> 30 != 3) return 38400 / 2;
  static const u32 divider[] = {2, 3, 4, 8};
  const u32 vco = (pll & 0xff) * 38400;
  const u32 clock = vco / divider[FIELD(peek(c, 0x46000), 23, 22)];
  const u32 squash = peek(c, 0x46008);
  if (!(squash >> 31)) return clock;
  const u32 size = FIELD(squash, 27, 24) + 1;
  return (u32)((u64)clock * (u32)__builtin_popcount((squash & 0xffff) >> (16 - size)) / size);
}
static void cdclk_locks(struct card *c, void *arg) {
  const u32 v = peek(c, 0x46070);
  if (v >> 31 && (v & 0xff) == 0) return;
  turn(c, 0x46070, 1 << 30 | 1 << 22, (v >> 31) << 30 | FIELD(v, 23, 23) << 22);
}
static u32 cdclk_pll_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if ((old & 0xff) != (now & 0xff) && (old >> 31) && (now >> 31) && !(now & 1 << 23)) {
    // (Crawling writes the ratio first and asks then: adlp_cdclk_pll_crawl. The clock stays as it was till then.)
    say(c, NOTE, "CDCLK's PLL gets another ratio while it runs: it takes it when BXT_DE_PLL_ENABLE's bit 23 asks");
  }
  const u32 ratio = now & 0xff;
  if (now >> 31 && ratio != 34)
    say(c, UNKNOWN, "CDCLK's PLL is to have the ratio %u: a B580 only knows 34 (652.8 MHz: xe2hpd_cdclk_table)", ratio);
  if (!(now >> 31) && old >> 31)
    for (int i = 0; i < PIPES; i++)
      if (c->display->pipe[i].runs)
        say(c, WRONG, "CDCLK's PLL goes off while pipe %c runs: it runs out of pixels, and planes hang", c->display->pipe[i].name);
  never(c, cdclk_locks, NULL);
  later(c, 50 * US, cdclk_locks, NULL);
  return now;
}

// ------------------------------------------------------ the buffer's slices

static const u32 SLICES[] = {0x45008, 0x44fe8, 0x44300, 0x44304};
u32 slices_on(struct card *c) {
  u32 on = 0;
  for (u32 i = 0; i < COUNT(SLICES); i++) on |= FIELD(peek(c, SLICES[i]), 30, 30) << i;
  return on;
}
static void slices_later(struct card *c, void *arg) {
  for (u32 i = 0; i < COUNT(SLICES); i++) turn(c, SLICES[i], 1 << 30, (peek(c, SLICES[i]) >> 31) << 30);
}
static u32 slice_write(struct card *c, struct reg *r, u32 now, u32 old) {
  never(c, slices_later, NULL);
  later(c, 3 * US, slices_later, NULL);
  return now;
}

u32 latency(struct card *c, int level) {
  if (level > 5) return 0;
  const u32 v = peek(c, 0x45780 + (u32)level / 2 * 4);
  return level % 2 == 0 ? v & 0x1fff : FIELD(v, 28, 16);
}

// --------------------------------------------- the power controller is told

/** Bit 26: a demand is under way (GEN12_DCPR_STATUS_1). */
enum { DEMAND = 0x45234, UNDER_WAY = 1 << 26 };
static void demand_done(struct card *c, void *arg) {
  turn(c, DEMAND, 1u << 31, 0);
  turn(c, 0x46440, UNDER_WAY, 0);
  happened(c, &c->display->of_misc, 1 << 3);
}
static u32 demand_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if ((r->at == DEMAND && old >> 31) || peek(c, 0x46440) & UNDER_WAY) {
    say(c, WRONG,
        "%s is written while the last demand is under way: wait until PMDEMAND_1's bit 31 and GEN12_DCPR_STATUS_1's bit 26 are 0",
        r->name);
    return old;
  }
  if (r->at != DEMAND || !(now >> 31)) return now;
  turn(c, 0x46440, 0, UNDER_WAY);
  later(c, 300 * US, demand_done, NULL);
  return now;
}

void power_new(struct card *c) {
  static const char *const who[] = {"HSW_PWR_WELL_CTL1", "HSW_PWR_WELL_CTL2", "HSW_PWR_WELL_CTL3", "HSW_PWR_WELL_CTL4"};
  for (u32 i = 0; i < COUNT(ASKING); i++) does(dreg(c, ASKING[i], who[i], 0, 0xaaaaaaaa, 0), NULL, wells_write, NULL);
  dreg(c, 0x45410, "HSW_PWR_WELL_CTL5", 0, ONES, 0);
  dreg(c, 0x45414, "HSW_PWR_WELL_CTL6", 0, ONES, 0);
  dreg(c, 0x42000, "SKL_FUSE_STATUS", 0, 0, 0);
  does(dreg(c, 0x45504, "DC_STATE_EN", 0, 0x7030000b, 0), NULL, dc_write, NULL);
  dreg(c, 0x45520, "DC_STATE_DEBUG", 0, ONES, 0);
  dreg(c, 0x46408, "HSW_NDE_RSTWRN_OPT", 0x50, ONES, 0);
  dreg(c, 0x46430, "GEN8_CHICKEN_DCPR_1", 0, ONES, 0);
  dreg(c, 0x46434, "GEN11_CHICKEN_DCPR_2", 0, ONES, 0);
  dreg(c, 0x46438, "XELPD_CHICKEN_DCPR_3", 0, ONES, 0);
  dreg(c, 0x46548, "CLKGATE_DIS_DSSDSC", 0, ONES, 0);
  dreg(c, 0x42080, "CHICKEN_MISC_1", 0, ONES, 0);
  dreg(c, 0x42084, "CHICKEN_MISC_2", 0x08000000, ONES, 0);
  dreg(c, 0x42088, "CHICKEN_MISC_3", 0, ONES, 0);
  dreg(c, 0x4208c, "CHICKEN_MISC_4", 0, ONES, 0);

  // What's fused: nothing is off that a pipe needs; the crystal is one of 38.4 MHz. (Read from a card.)
  dreg(c, 0x51000, "SKL_DFSM", 0x800c1e40, 0, 0);
  dreg(c, 0x51004, "SKL_DSSM", 0x40000000, 0, 0);
  dreg(c, 0x42014, "FUSE_STRAP", 0, 0, 0);
  dreg(c, 0x41100, "XE2LPD_DE_CAP", 0, 0, 0);

  // 34 times 38.4 MHz, halved, nothing left out.
  does(dreg(c, 0x46070, "BXT_DE_PLL_ENABLE", 0xc0000022, 0xbfbfffff, 0), NULL, cdclk_pll_write, NULL);
  dreg(c, 0x46000, "CDCLK_CTL", 0x00380518, ONES, 0);
  dreg(c, 0x46008, "CDCLK_SQUASH_CTL", 0x8f00ffff, ONES, 0);

  for (u32 i = 0; i < COUNT(SLICES); i++)
    does(dreg(c, SLICES[i], named("DBUF_CTL_S%u", i), 0xc0400000, 0xbfffffff, 0), NULL, slice_write, NULL);
  dreg(c, 0x4438c, "MBUS_CTL", 0x00022800, ONES, 0);
  dreg(c, 0x45000, "DISP_ARB_CTL", 0, ONES, 0);
  dreg(c, 0x45004, "DISP_ARB_CTL2", 0x00008480, ONES, 0);
  dreg(c, 0x4503c, "MBUS_UBOX_CTL", 0, ONES, 0);
  dreg(c, 0x45040, "MBUS_BBOX_CTL_S1", 0, ONES, 0);
  dreg(c, 0x45044, "MBUS_BBOX_CTL_S2", 0, ONES, 0);
  // (The arbiter's buddies, which only cards that say so need: tgl_bw_buddy_init.)
  for (u32 i = 0; i < 2; i++) {
    dreg(c, 0x45130 + i * 16, named("BW_BUDDY%u_CTL", i), 0, ONES, 0);
    dreg(c, 0x45134 + i * 16, named("BW_BUDDY%u_PAGE_MASK", i), 0, ONES, 0);
  }

  // µs until memory wakes, by how deep it sleeps; and SAGV's block time. GDDR6, six channels, two points of its clock.
  dreg(c, 0x45780, "MTL_LATENCY_LP0_LP1", 40 << 16 | 10, 0, 0);
  dreg(c, 0x45784, "MTL_LATENCY_LP2_LP3", 130 << 16 | 130, 0, 0);
  dreg(c, 0x45788, "MTL_LATENCY_LP4_LP5", 250 << 16 | 250, 0, 0);
  dreg(c, 0x4578c, "MTL_LATENCY_SAGV", 200, 0, 0);
  dreg(c, 0x45700, "MTL_MEM_SS_INFO_GLOBAL", 0x268, 0, 0);
  // (The points themselves nobody read. 19 GT/s in units of 16.667 MHz, as mtl_read_qgv_point_info counts; the rest is made up.)
  for (u32 i = 0; i < 2; i++) {
    dreg(c, 0x45710 + i * 8, named("MTL_MEM_SS_INFO_QGV_POINT_LOW(%u)", i), 0x18180474, 0, 0);
    dreg(c, 0x45714 + i * 8, named("MTL_MEM_SS_INFO_QGV_POINT_HIGH(%u)", i), 0x00002a10, 0, 0);
  }

  does(dreg(c, 0x45230, "PMDEMAND_0", 0xffff3072, ONES, 0), NULL, demand_write, NULL);
  does(dreg(c, DEMAND, "PMDEMAND_1", 0x28d09423, ONES, 0), NULL, demand_write, NULL);
  dreg(c, 0x46440, "GEN12_DCPR_STATUS_1", 0, 0, 0);
}

// The two GTs, main and media: forcewake, steering, fuses, clocks, resets,
// the caches' registers, and those that workarounds and tunings change. What
// they are at first is what a real card's firmware left there.
//
// Linux's sources that say how: xe_force_wake.c, xe_gt_mcr.c,
// xe_gt_topology.c, xe_gt_clock.c, xe_gt.c, xe_pat.c, xe_mocs.c, xe_wa.c,
// xe_tuning.c, regs/xe_gt_regs.h.
#include "host.h"
#include "gt.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/** Six nodes of four banks of L3; 20 cores in five groups. */
enum { NODES = 0x3f, BANKS = 0xf, CORES = 0xfffff, CORES_A_GROUP = 4 };

struct gt {
  /** Engines whose registers have been looked at (gt_wa.c): a bit each. */
  u32 looked_at;
  bool held[DOMAINS];
  /** When it was let go of. */
  u64 since[DOMAINS];
  /** Of the main and of the media GT. */
  struct {
    bool taken;
    u64 since;
  } semaphore[2];
};

// --------------------------------------------------------------- forcewake

static const struct {
  const char *name;
  u32 at, ack;
} WAKE[DOMAINS] = {
    [GT] = {"GT", 0xa188, 0xdfc},
    [RENDER] = {"render", 0xa278, 0xd84},
    [MEDIA] = {"media GT", MEDIA_GT + 0xa188, MEDIA_GT + 0xdfc},
    [VDBOX0] = {"media, VDBOX 0", MEDIA_GT + 0xa540, MEDIA_GT + 0xd50},
    [VDBOX2] = {"media, VDBOX 2", MEDIA_GT + 0xa548, MEDIA_GT + 0xd58},
    [VEBOX0] = {"media, VEBOX 0", MEDIA_GT + 0xa560, MEDIA_GT + 0xd70},
    [VEBOX1] = {"media, VEBOX 1", MEDIA_GT + 0xa564, MEDIA_GT + 0xd74},
    [GSC] = {"media, GSC", MEDIA_GT + 0xa618, MEDIA_GT + 0xdf8},
};
const char *domain_name(enum domain d) { return d == ALWAYS ? "always on" : WAKE[d].name; }
/**
 * Intel's driver for Windows writes 00010001 here before it does anything with the GTs, 00010000 when it's done with that, and takes no
 * domain in between: so bit 0 is taken to hold them all, with a mask above it as forcewake's have. Linux doesn't know it.
 */
enum { HOLD_ALL = 0x11a050 };
bool gt_held(struct card *c, enum domain d) { return d == ALWAYS || c->gt->held[d] || (peek(c, HOLD_ALL) & 1) != 0; }
bool gt_guc_runs(struct card *c, int gt) {
  const struct reg *r = reg_find(c, (gt == 1 ? MEDIA_GT : 0) + 0xc000);
  return r != NULL && FIELD(r->value, 15, 8) == 0xf0;
}
/**
 * GuC has domains woken by requests of its own, and looks at POWERGATE_DOMAIN_STATUS then, whose bits these have: a27c bit 0 is render's, a274
 * the media slices' (bits 0 and 2; 8 and 9 come with them), a61c the GSC's. Found by running its own code (--ucode); Linux has no names for
 * them.
 */
enum { GUC_WAKES_MEDIA = 0xa274, GUC_WAKES_RENDER = 0xa27c, GUC_WAKES_GSC = 0xa61c };
static bool guc_wakes(struct card *c, enum domain d) {
  if (d == RENDER) return peek(c, GUC_WAKES_RENDER) & 1;
  if (d == GSC) return peek(c, MEDIA_GT + GUC_WAKES_GSC) & 1;
  return d > MEDIA && d <= VEBOX1 && (peek(c, MEDIA_GT + GUC_WAKES_MEDIA) & (d == VDBOX0 || d == VEBOX0 ? 1 : 4)) != 0;
}
/** As the firmware leaves the card nothing sleeps. Once GuC runs, what nobody holds and nothing uses does, a while after. */
bool awake(struct card *c, enum domain d) {
  if (gt_held(c, d) || !gt_guc_runs(c, d >= MEDIA) || guc_wakes(c, d)) return true;
  for (enum engine e = 0; e < ENGINES; e++)
    if (engine_running(c, e) != 0 && (d == ENGINE[e].domain || d == (ENGINE[e].domain >= MEDIA ? MEDIA : GT))) return true;
  // (Who holds one of a GT's domains has the GT awake.)
  for (enum domain other = GT; other < DOMAINS; other++)
    if (c->gt->held[other] && d == (other >= MEDIA ? MEDIA : GT)) return true;
  return now_ns(c) < c->gt->since[d] + 1 * MS;
}

static void acknowledge(struct card *c, void *arg) {
  const enum domain d = (enum domain)(uintptr_t)arg;
  const bool on = (peek(c, WAKE[d].at) & 0xffff) != 0;
  poke(c, WAKE[d].ack, peek(c, WAKE[d].at) & 0xffff);
  if (c->gt->held[d] && !on) c->gt->since[d] = now_ns(c);
  c->gt->held[d] = on;
}
static u32 wake_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const enum domain d = (enum domain)(uintptr_t)r->arg;
  // From here on it may sleep; it's awake once it says so.
  if ((now & 0xffff) == 0 && c->gt->held[d]) {
    c->gt->held[d] = false;
    c->gt->since[d] = now_ns(c);
  }
  never(c, acknowledge, r->arg);
  later(c, 20 * US, acknowledge, r->arg);
  return now;
}

// ---------------------------------------------------------------- steering

bool gt_copy_there(enum steering by, u32 group, u32 instance) {
  switch (by) {
  case BY_BANK: return group < 16 && instance < 4 && (NODES >> group & 1) != 0 && (BANKS >> instance & 1) != 0;
  case BY_NODE: return group < 8 && instance < 2 && (NODES >> (group * 2 + instance) & 1) != 0;
  case BY_CORE: return group < 8 && instance < CORES_A_GROUP && (CORES >> (group * CORES_A_GROUP + instance) & 1) != 0;
  default: return group == 0 && instance == 0;
  }
}
struct steered gt_steered(struct card *c, const struct reg *r, const char *how) {
  const int gt = gt_of(r->at) == 1;
  if (!c->gt->semaphore[gt].taken)
    say(c, gt_guc_runs(c, gt) ? WRONG : NOTE,
        "%s (%x), of which there are several, is %s without the steering semaphore (%x): GuC steers by the same register, "
        "so another copy may be meant by then", r->name, r->at, how, gt * MEDIA_GT + 0xfd0);
  const u32 v = peek(c, gt * MEDIA_GT + 0xfd4);
  return (struct steered){v >> 31, FIELD(v, 12, 8), FIELD(v, 3, 0)};
}
static u32 semaphore_read(struct card *c, struct reg *r) {
  const int gt = gt_of(r->at) == 1;
  if (c->gt->semaphore[gt].taken) return 0;
  c->gt->semaphore[gt].taken = true;
  c->gt->semaphore[gt].since = now_ns(c);
  return 1;
}
static u32 semaphore_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const int gt = gt_of(r->at) == 1;
  if (!(now & 1)) return 0;
  if (!c->gt->semaphore[gt].taken) say(c, WRONG, "the steering semaphore (%x) is given back, and nobody had it", r->at);
  if (!(peek(c, r->at + 4) & BIT(31)))
    say(c, WRONG, "the steering semaphore (%x) is given back with MTL_MCR_SELECTOR's bit 31 clear: writes of all copies, GuC's too, "
        "still reach one only", r->at);
  c->gt->semaphore[gt].taken = false;
  return 0;
}
static u32 selector_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const int gt = gt_of(r->at) == 1;
  if (!c->gt->semaphore[gt].taken)
    say(c, gt_guc_runs(c, gt) ? WRONG : NOTE, "steering (%x) is changed without its semaphore (%x): GuC's own accesses go astray", r->at,
        r->at - 4);
  return now;
}

// ------------------------------------------------------------------ resets

bool gt_first_since_reset(struct card *c, enum engine e) {
  const bool first = !(c->gt->looked_at >> e & 1);
  c->gt->looked_at |= BIT(e);
  return first;
}

/** GDRST's bit for an engine (i915's get_reset_domain()): render's and compute's have one between them. GuC's own code goes by the same. */
static const u8 RESETS[ENGINES] = {[RCS0] = 1, [CCS0] = 1, [CCS1] = 1, [BCS0] = 2, [BCS8] = 31, [VCS0] = 5, [VCS2] = 7, [VECS0] = 13, [VECS1] = 14};
/** The bits that are known: the GT, GuC, engines, and the media engines' scalers (SFC0, SFC1), which do nothing here. */
static u32 resets_known(int gt) {
  u32 v = 9 | (gt == 1 ? BIT(17) | BIT(18) : 0);
  for (enum engine e = 0; e < ENGINES; e++)
    if ((ENGINE[e].domain >= MEDIA) == (gt == 1)) v |= BIT(RESETS[e]);
  return v;
}

static void reset_ends(struct card *c, void *arg) {
  if (!host_ended(c)) return later(c, 100 * US, reset_ends, arg);
  poke(c, (u32)(uintptr_t)arg, 0);
}
static u32 gdrst_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const int gt = gt_of(r->at) == 1;
  if (old != 0) say(c, WRONG, "GDRST (%x) is written while a reset is under way (%x): wait until its bits are 0", r->at, old);
  if (now & ~resets_known(gt))
    say(c, UNKNOWN, "GDRST (%x) is written %x: bit 0 is the whole GT, bit 3 GuC, and %x its engines; others aren't known", r->at, now,
        resets_known(gt) & ~9u);
  if (now & 1) {
    for (enum engine e = 0; e < ENGINES; e++)
      if ((ENGINE[e].domain >= MEDIA) == (gt == 1)) c->gt->looked_at &= ~BIT(e);
    engines_reset_of(c, gt);
    if (gt == 0) render_reset(c);
    regs_reset_of(c, gt);
    if (gt == 0) {
      tlb_forget_ggtt(c);
      tlb_forget(c, ONES, 0, ~0ull);
    }
  }
  else
    for (enum engine e = 0; e < ENGINES; e++)
      if ((ENGINE[e].domain >= MEDIA) == (gt == 1) && (now >> RESETS[e] & 1)) engine_kill(c, e);
  if ((now & 9) != 0) (gt == 0 ? guc_reset : guc_reset_media)(c, (now & 1) != 0);
  // (A driver waits for a reset of all of it for 5 ms, by its clock: so it's this write that takes as long as it takes.)
  if (now & 1)
    for (const u64 since = now_ns(c); host_resets(c) && now_ns(c) - since < 3000 * MS;) usleep(100);
  never(c, reset_ends, (void *)(uintptr_t)r->at);
  later(c, now & 1 ? 100 * US : 10 * US, reset_ends, (void *)(uintptr_t)r->at);
  return now | old;
}
/** XE2_GLOBAL_INVAL, and XE2_TDF_CTRL for what's transient only: bit 0 goes off once it's done. */
static void flush_ends(struct card *c, void *arg) {
  const u32 at = (u32)(uintptr_t)arg;
  l2_flushed(c, at == 0xb404);
  poke(c, at, 0);
}
static u32 flush_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (old != 0) say(c, WRONG, "%s (%x) is written while a flush is under way: wait until it's 0", r->name, r->at);
  if (r->at != 0xb404 && (peek(c, 0x4194) & BIT(6)))
    say(c, WRONG,
        "XE2_TDF_CTRL (b418) flushes only what's transient, and the CPU's writes go through the L2 as well (4194's bit 6, Wa_16023588340): "
        "XE2_GLOBAL_INVAL (b404) is for that");
  if (now != 0 && old == 0) later(c, 20 * US, flush_ends, (void *)(uintptr_t)r->at);
  return now | old;
}
void gt_reset(struct card *c) {
  struct gt *g = c->gt;
  if (g == NULL) return;
  ggtt_drained(c, true);
  memset(g, 0, sizeof *g);
  for (enum domain d = GT; d < DOMAINS; d++) never(c, acknowledge, (void *)(uintptr_t)d);
  for (u32 gt = 0; gt <= MEDIA_GT; gt += MEDIA_GT) never(c, reset_ends, (void *)(uintptr_t)(gt + 0x941c));
  never(c, flush_ends, (void *)(uintptr_t)0xb404);
  never(c, flush_ends, (void *)(uintptr_t)0xb418);
}

// ------------------------------------------------------------ what's there

u64 gt_ticks(struct card *c) { return now_ns(c) * 192 / 10000 + host_ticks_ahead(c); }

static u32 clock_read(struct card *c, struct reg *r) {
  // 8:0 the clock in 50/3 MHz, 12:9 the state: 3 is C6.
  return awake(c, gt_of(r->at) == 1 ? MEDIA : GT) ? r->value : 3u << 9;
}
/** Bit 0: the media GT's first slice; 1: render; 2: its second; 8: the GSC. */
static u32 power_read(struct card *c, struct reg *r) {
  const bool first = awake(c, VDBOX0) || awake(c, VEBOX0), second = awake(c, VDBOX2) || awake(c, VEBOX1);
  return (u32)(gt_of(r->at) == 1 ? first | second << 2 | awake(c, GSC) << 8 : awake(c, RENDER) << 1);
}
/** Without GuC's SLPC a driver asks for a clock itself: what it gets is within what the fuses allow. */
static u32 clock_asked(struct card *c, struct reg *r, u32 now, u32 old) {
  const int gt = gt_of(r->at) == 1;
  const u32 cap = peek(c, gt ? 0x138020 : 0x138000), most = FIELD(cap, 8, 0), least = FIELD(cap, 24, 16);
  u32 v = FIELD(now, 31, 23);
  if (v > most)
    say(c, WRONG, "RPNSWREQ (%x) asks for %u MHz, and %u are the most this card has (138000): it gets those", r->at, v * 50 / 3, most * 50 / 3);
  v = v > most ? most : v < least ? least : v;
  if (!gt_guc_runs(c, gt)) poke(c, gt * MEDIA_GT + 0xc60, v);
  return now;
}
static u32 gmd_id_write(struct card *c, struct reg *r, u32 now, u32 old) {
  ggtt_drained(c, true);
  return old;
}
static u32 tlb_write(struct card *c, struct reg *r, u32 now, u32 old) {
  // Its type (11:10) 1: it's an answer to a page fault, as the host gave it (xe_guc_fwif.h FAULT_RESPONSE_DESC).
  if (FIELD(now, 11, 10) == 1) {
    guc_page_fault_answered(c, gt_of(r->at) == 1, now, peek(c, r->at + 4));
    return 0;
  }
  // DESC0's bit 0 has it done; DESC1's bit 6 says it's the GGTT's, all of it (xe_guc_tlb_inval.c). The rest is what GuC's own code writes when
  // it's asked for others (7000): bit 1 for one address space's, whose ASID is 31:12, 4 KiB << 8:3 of it from DESC1's 31:12 and DESC2 on.
  if (now & 1) {
    const u32 how = peek(c, r->at + 4);
    const bool by_guc = guc_tlb_done(c, gt_of(r->at) == 1);
    if (!(how & BIT(6)) && !by_guc)
      say(c, WRONG, "PVC_GUC_TLB_INV_DESC0 is written, and DESC1 (cf80) doesn't say what's to be forgotten (bit 6: all of it)");
    if ((how & BIT(6)) || !by_guc) tlb_forget_ggtt(c);
    else if (now & 2) tlb_forget(c, now >> 12, (u64)peek(c, r->at + 8) << 32 | (how & 0xfffff000), (u64)PAGE << FIELD(now, 8, 3));
    else tlb_forget(c, ONES, 0, ~0ull);
  }
  return 0;
}

/** What the caches' tables are, and what else both GTs have. */
static void caches(struct card *c, u32 gt) {
  for (u32 i = 0; i < 32; i++) {
    static char names[32][16];
    sprintf(names[i], "PAT_INDEX(%u)", i);
    reg(c, gt + (i < 8 ? 0x4800 + i * 4 : 0x4848 + (i - 8) * 4), names[i], 0, ONES);
  }
  // (Bits 1:0 are all a real one's PAT_ATS keeps.)
  reg(c, gt + 0x47fc, "PAT_ATS", 3, 3);
  reg(c, gt + 0x4820, "PAT_PTA", 0x30, ONES);
  for (u32 i = 0; i < 16; i++) {
    static char names[16][20];
    sprintf(names[i], "GLOBAL_MOCS(%u)", i);
    struct reg *r = reg(c, gt + 0x4000 + i * 4, names[i], 0, ONES);
    // (There's one of the media GT's, in a range of steered ones: Linux writes these plainly, xe_mocs.c, regs_are_mcr().)
    if (gt != 0) r->steering = UNSTEERED;
  }
}
static void both(struct card *c, int which) {
  const u32 gt = which * MEDIA_GT;
  struct reg *r;
  r = reg(c, gt + 0xfd0, "STEER_SEMAPHORE", 0, ONES);
  r->read = semaphore_read;
  r->write = semaphore_write;
  r->keeps = true;
  r = reg(c, gt + 0xfd4, "MTL_MCR_SELECTOR", BIT(31), ONES);
  r->write = selector_write;
  r->keeps = true;
  r = reg(c, gt + 0x941c, "GDRST", 0, ONES);
  r->write = gdrst_write;
  r->keeps = true;
  // (In a steered range, and Linux writes these two without steering all the same.)
  reg(c, gt + 0xcf80, "PVC_GUC_TLB_INV_DESC1", 0, ONES)->steering = UNSTEERED;
  reg(c, gt + 0xcf84, "PVC_GUC_TLB_INV_DESC2", 0, ONES)->steering = UNSTEERED;
  r = reg(c, gt + 0xcf7c, "PVC_GUC_TLB_INV_DESC0", 0, ONES);
  r->write = tlb_write;
  r->steering = UNSTEERED;
  reg(c, gt + 0xc60, "MTL_MIRROR_TARGET_WP1", 24, 0)->read = clock_read;
  // 38.4 MHz the crystal, half of it for timestamps.
  reg(c, gt + 0xd00, "RPM_CONFIG0", 0x80000014, 0);
  // What's asked for without GuC: 31:23, in 50/3 MHz.
  reg(c, gt + 0xa008, "RPNSWREQ", 0x06000000, ONES)->write = clock_asked;
  reg(c, gt + 0xa024, "RP_CONTROL", 0, ONES);
  reg(c, gt + 0xa090, "RC_CONTROL", 0, ONES);
  reg(c, gt + 0xa094, "RC_STATE", 0, ONES);
  reg(c, gt + 0xa0ac, "RC_IDLE_HYSTERSIS", 0, ONES);
  reg(c, gt + 0xa0c4, "MEDIA_POWERGATE_IDLE_HYSTERESIS", 0, ONES);
  reg(c, gt + 0xa0c8, "RENDER_POWERGATE_IDLE_HYSTERESIS", 0, ONES);
  reg(c, gt + 0xa210, "POWERGATE_ENABLE", 0, ONES);
  reg(c, gt + GUC_WAKES_MEDIA, "GuC's wish for the media slices", 0, ONES);
  reg(c, gt + GUC_WAKES_RENDER, "GuC's wish for render", 0, ONES);
  if (gt != 0) reg(c, gt + GUC_WAKES_GSC, "GuC's wish for the GSC", 0, ONES);
  reg(c, gt + 0xa2a0, "POWERGATE_DOMAIN_STATUS", 0, 0)->read = power_read;
  caches(c, gt);
}

void gt_new(struct card *c) {
  struct reg *r;
  c->gt = calloc(1, sizeof *c->gt);
  for (enum domain d = GT; d < DOMAINS; d++) {
    static char names[DOMAINS][2][40];
    sprintf(names[d][0], "FORCEWAKE (%s)", WAKE[d].name);
    sprintf(names[d][1], "FORCEWAKE_ACK (%s)", WAKE[d].name);
    r = reg(c, WAKE[d].at, names[d][0], 0, 0xffff);
    r->masked = r->keeps = true;
    r->domain = ALWAYS;
    r->write = wake_write;
    r->arg = (void *)(uintptr_t)d;
    reg(c, WAKE[d].ack, names[d][1], 0, 0)->domain = ALWAYS;
  }
  reg(c, HOLD_ALL, "a hold of all forcewake domains (11a050)", 0, 0xffff)->masked = true;
  reg(c, HOLD_ALL + 4, "a hold's parameter (11a054)", 0, ONES);
  // Graphics 20.01 A0. (Writing it has the card finish the GGTT entries written before: Wa_22019338487.)
  r = reg(c, 0xd8c, "GMD_ID", 20u << 22 | 1 << 14, ONES);
  r->keeps = true;
  r->write = gmd_id_write;
  r = reg(c, MEDIA_GT + 0xd8c, "GMD_ID (media)", 13u << 22 | 1 << 14 | 1, ONES);
  r->keeps = true;
  r->write = gmd_id_write;
  both(c, 0);
  both(c, 1);

  // Fuses.
  reg(c, 0x9114, "XEHP_FUSE4", 0x00030231, 0);
  reg(c, 0x9118, "MIRROR_FUSE3", NODES << 16 | BANKS << 4, 0);
  reg(c, 0x911c, "MIRROR_FUSE1", 0, 0);
  reg(c, 0x9120, "FUSE2", BIT(2), 0);
  reg(c, 0x9130, "MIRROR_L3BANK_ENABLE", 0, 0);
  reg(c, 0x9134, "XELP_EU_ENABLE", 0xff, 0);
  reg(c, 0x9138, "XELP_GT_SLICE_ENABLE", 0x1f, 0);
  reg(c, 0x913c, "XELP_GT_GEOMETRY_DSS_ENABLE", CORES, 0);
  reg(c, 0x9150, "XE2_GT_GEOMETRY_DSS_1", 0, 0);
  reg(c, 0x9154, "XE2_GT_GEOMETRY_DSS_2", 0, 0);
  reg(c, 0x9144, "XEHP_GT_COMPUTE_DSS_ENABLE", CORES, 0);
  reg(c, 0x9148, "XEHPC_GT_COMPUTE_DSS_ENABLE_EXT", 0, 0);
  reg(c, 0x914c, "XE2_GT_COMPUTE_DSS_2", 0, 0);
  reg(c, 0x9170, "SERVICE_COPY_ENABLE", 0x80, 0);
  // No media engines are the main GT's, and no cores the media GT's.
  reg(c, 0x9140, "GT_VEBOX_VDBOX_DISABLE (main)", 0, 0);
  reg(c, MEDIA_GT + 0x9114, "XEHP_FUSE4 (media)", 0, 0);
  reg(c, MEDIA_GT + 0x9118, "MIRROR_FUSE3 (media)", 0, 0);
  reg(c, MEDIA_GT + 0x9134, "XELP_EU_ENABLE (media)", 0, 0);
  // vcs0 and 2, vecs0 and 1 are there (7:0 and 19:16, though named "disable", are those that are).
  reg(c, MEDIA_GT + 0x9140, "GT_VEBOX_VDBOX_DISABLE", 3 << 16 | 5, 0);

  // Where compression's state is, in units of the nodes: 0x2fb800000 / 6.
  const u64 each = VRAM_CCS / 6;
  reg(c, 0x8800, "XE2_FLAT_CCS_BASE_RANGE_LOWER", (u32)each | 1, 0);
  reg(c, 0x8804, "XE2_FLAT_CCS_BASE_RANGE_UPPER", 0x00080000 | (u32)(each >> 32), 0);

  // The caches.
  reg(c, 0x4194, "XE2_GAMREQSTRM_CTRL", 0, ONES);
  reg(c, 0x47e4, "XE2_GAMWALK_CTRL", 0, ONES);
  reg(c, MEDIA_GT + 0x4148, "STATELESS_COMPRESSION_CTRL (media)", 0xf, ONES);
  for (u32 i = 0; i < 4; i++) {
    static const u32 bases[4] = {0x1c0000, 0x1d0000, 0x1c8000, 0x1d8000};
    static const struct {
      u32 off;
      const char *name;
    } gates[4] = {{0x3f08, "VDBOX_CGCTL3F08"}, {0x3f10, "VDBOX_CGCTL3F10"}, {0x3f18, "VDBOX_CGCTL3F18"}, {0x3f1c, "VDBOX_CGCTL3F1C"}};
    for (u32 j = 0; j < 4; j++) reg(c, bases[i] + gates[j].off, gates[j].name, 0, ONES);
  }
  reg(c, MEDIA_GT + 0x4194, "XE2_GAMREQSTRM_CTRL (media)", 0, ONES);
  reg(c, MEDIA_GT + 0x47e4, "XE2_GAMWALK_CTRL (media)", 0, ONES);
  for (u32 i = 0; i < 4; i++) {
    static const char *const names[4] = {"XEHPC_L3CLOS_MASK(0)", "XEHPC_L3CLOS_MASK(1)", "XEHPC_L3CLOS_MASK(2)",
                                         "XEHPC_L3CLOS_MASK(3)"};
    reg(c, 0xb194 + i * 8, names[i], 0xfff, ONES);
  }
  r = reg(c, 0xb404, "XE2_GLOBAL_INVAL", 0, 1);
  r->write = flush_write;
  r->steering = UNSTEERED;
  r = reg(c, 0xb418, "XE2_TDF_CTRL", 0, 1);
  r->write = flush_write;
  // What workarounds and tunings change (xe_wa.c, xe_tuning.c).
  static const struct {
    u32 at;
    const char *name;
    u32 value;
  } PLAIN[] = {
      {0x4148, "STATELESS_COMPRESSION_CTRL", 0xf}, {0x477c, "GAMSTLB_CTRL", 0},
      {0x4788, "GAMSTLB_CTRL2", 0},                {0x47f8, "MMIOATSREQLIMIT_GAM_WALK_3D", 0},
      {0x6210, "FF_MODE", 0x3c000000},             {0x6604, "XEHP_FF_MODE2", 0},
      {0x8718, "SQCNT1", 0},                       {0x8724, "XEHP_SQCM", 0},
      {0x8828, "CCCHKNREG1", 0x00800000},          {0xb0b4, "XEHP_L3NODEARBCFG", 0},
      {0xb0c8, "LSN_VC_REG2", 0x44444440},         {0xb104, "L3SQCREG2", 0x08004440},
      {0xb108, "L3SQCREG3", 0x20200000},           {0xb154, "SCRATCH3_LBCF", 0},
      {0xb158, "XEHP_L3SQCREG5", 0x1ff},           {0xb188, "XEHP_L3SCQREG7", 0},
      {0xb1c0, "L2COMPUTESIDECTRL", 0},            {0xcf2c, "RENDER_MOD_CTRL", 0},
      {0xcf30, "COMP_MOD_CTRL", 0},                {0xcf4c, "XEHP_GAMSTLB_CTRL", 0},
      {0xcf54, "XEHP_GAMCNTRL_CTRL", 0},           {0xe530, "RT_CTRL", 0},
      {0xe7c8, "LSC_CHICKEN_BIT_0", 0},            {0xe7cc, "LSC_CHICKEN_BIT_0_UDW", 0},
      {0xe90c, "SARB_CHICKEN1", 0},                {0x9424, "MISCCPCTL", 0},
      {0x9430, "UNSLCGCTL9430", 0},                {0x9434, "UNSLICE_UNIT_LEVEL_CLKGATE", 0},
      {0x9440, "UNSLCGCTL9440", 0},                {0x9444, "UNSLCGCTL9444", 0},
      {0x9454, "UNSLCGCTL9454", 0},                {0x94d4, "XEHP_SLICE_UNIT_LEVEL_CLKGATE", 0},
      {0x94e4, "UNSLICE_UNIT_LEVEL_CLKGATE2", 0},  {0x9524, "SUBSLICE_UNIT_LEVEL_CLKGATE", 0},
      {0x9528, "SUBSLICE_UNIT_LEVEL_CLKGATE2", 0}, {0x9530, "SSMCGCTL9530", 0},
      {0x9550, "DFR_RATIO_EN_AND_CHICKEN", 0},     {MEDIA_GT + 0x82a8, "XE2LPM_CCCHKNREG1", 0x00800000},
      {MEDIA_GT + 0xb604, "XE2LPM_L3SQCREG2", 0},  {MEDIA_GT + 0xb608, "XE2LPM_L3SQCREG3", 0},
      {MEDIA_GT + 0xb654, "XE2LPM_SCRATCH3_LBCF", 0}, {MEDIA_GT + 0xb658, "XE2LPM_L3SQCREG5", 0x1ff},
  };
  for (u32 i = 0; i < COUNT(PLAIN); i++) reg(c, PLAIN[i].at, PLAIN[i].name, PLAIN[i].value, ONES);
  static const struct {
    u32 at;
    const char *name;
    u32 value;
  } MASKED[] = {
      {0x5588, "WM_CHICKEN3", 0},          {0x6204, "CHICKEN_RASTER_1", 0},
      {0x6208, "CHICKEN_RASTER_2", 0},     {0x62a8, "VFLSKPD", 0},
      {0x7004, "CACHE_MODE_1", 0},         {0x7010, "XEHP_COMMON_SLICE_CHICKEN1", 0},
      {0x7018, "HIZ_CHICKEN", 0},          {0x703c, "XEHP_PSS_MODE2", 0},
      {0x7044, "XEHP_PSS_CHICKEN", 0},     {0x7300, "XEHP_COMMON_SLICE_CHICKEN4", 0},
      {0x7304, "XEHP_COMMON_SLICE_CHICKEN3", 0}, {0x731c, "XEHP_SLICE_COMMON_ECO_CHICKEN1", 0},
      {0x83a4, "VF_PREEMPTION", 0},        {0x83a8, "VF_SCRATCHPAD", 0},
      {0x83b4, "VFG_PREEMPTION_CHICKEN", 0}, {0xb01c, "XEHPC_LNCFMISCCFGREG0", 0},
      {0xe188, "HALF_SLICE_CHICKEN5", 0},  {0xe18c, "SAMPLER_MODE", 0},
      {0xe194, "HALF_SLICE_CHICKEN7", 2},  {0xe420, "CACHE_MODE_SS", 0},
      {0xe48c, "ROW_CHICKEN4", 0xffff0020}, {0xe49c, "ROW_CHICKEN3", 0},
      {0xe4c4, "TDL_TSL_CHICKEN", 0},      {0xe4cc, "TDL_TSL_CHICKEN2", 0},
      {0xe4f0, "ROW_CHICKEN", 0},          {0xe4f4, "ROW_CHICKEN2", 0},
      {0xe5f0, "XEHP_HDC_CHICKEN0", 0},    {0xe5f4, "TDL_CHICKEN", 0},
      {0xe7f0, "ROW_CHICKEN5", 0},         {0x14800, "RCU_MODE", 0},
      {0x14804, "CCS_MODE", 0},
  };
  for (u32 i = 0; i < COUNT(MASKED); i++) reg(c, MASKED[i].at, MASKED[i].name, MASKED[i].value, 0xffff)->masked = true;
  gt_ring_new(c);
  gt_oa_new(c);
  gt_old_new(c);
}

// GuC's kernel as it starts: its 14 parameters (SOFT_SCRATCH(1..14),
// xe_guc_fwif.h GUC_CTL_*) and the ADS, the Additional Data Struct it reads
// once (xe_guc_fwif.h struct guc_ads; xe_guc_ads.c fills it). What a real one
// refuses ends its start with the status Linux knows the name of
// (xe_guc.c guc_load_done); what only goes wrong later is said, and it runs.
#include "guc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** Of struct guc_ads, in bytes. */
enum {
  ADS_POLICIES = 4100, ADS_SYSTEM_INFO = 4104, ADS_GOLDEN = 4116, ADS_GOLDEN_SIZE = 4180, ADS_PRIVATE = 4244,
  ADS_UM_INIT = 4248, ADS_CAPTURE_INSTANCE = 4252, ADS_CAPTURE_CLASS = 4380, ADS_CAPTURE_GLOBAL = 4508,
  ADS_WA_KLV = 4516, ADS_BYTES = 4572,
};
/** GUC_CTL_FEATURE's and GUC_CTL_WA's bits that xe_guc_fwif.h has; GUC_CTL_DEBUG's. */
enum { FEATURES = BIT(2) | BIT(4) | BIT(7) | BIT(9) | BIT(14) | BIT(15) | BIT(24) };
enum { WORKAROUNDS = BIT(10) | BIT(11) | BIT(13) | BIT(14) | BIT(15) | BIT(17) | BIT(18) | BIT(19) | BIT(21) | BIT(22) |
                     BIT(25) };
enum { DUAL_QUEUE = BIT(11), DISABLE_SCHEDULER = BIT(14) };

/**
 * The hardware's table, as a B580's GuC 70.72.1 gave it (card-facts facts/xe/tile0_gt0_hwconfig.txt): 48 of
 * {key, 1, value}. The media GT's GuC has the same (xe reads it from the main GT's only).
 */
static const u32 TABLE[][2] = {
    {1, 5},     {70, 20},  {71, 8},    {4, 2},     {63, 1},  {64, 768}, {10, 2},     {11, 4},    {12, 1},   {13, 1075908608},
    {73, 160},  {15, 8},   {16, 546},  {17, 312},  {18, 336}, {19, 546}, {21, 96},   {66, 16},   {23, 1},   {24, 2},
    {25, 2},    {26, 2},   {27, 1},    {81, 1},    {68, 768}, {29, 64},  {30, 5888}, {31, 0},    {32, 0},   {33, 0},
    {34, 1548}, {35, 2},   {36, 1952}, {37, 50},   {38, 4480}, {77, 0},  {78, 1548}, {79, 4},    {80, 1952}, {39, 32768},
    {41, 8192}, {42, 64},  {44, 192},  {45, 324},  {46, 2048}, {47, 127}, {59, 0},   {60, 26},
};
void hwconfig_table(struct uc *u, u32 *to, u32 *n) {
  *n = COUNT(TABLE) * 3;
  if (to == NULL) return;
  for (u32 i = 0; i < COUNT(TABLE); i++) to[i * 3] = TABLE[i][0], to[i * 3 + 1] = 1, to[i * 3 + 2] = TABLE[i][1];
}

/** The engines a GT has, as GuC has them: class, hardware instance, logical; and which of the card's it is. */
static const struct {
  int gt;
  u8 class, instance, logical;
  enum engine e;
  const char *name;
} THERE[] = {
    {0, RENDER_CLASS, 0, 0, RCS0, "rcs0"},  {0, COPY_CLASS, 0, 0, BCS0, "bcs0"},    {0, COPY_CLASS, 8, 1, BCS8, "bcs8"},
    {0, COMPUTE_CLASS, 0, 0, CCS0, "ccs0"}, {0, COMPUTE_CLASS, 1, 1, CCS1, "ccs1"}, {1, VIDEO_CLASS, 0, 0, VCS0, "vcs0"},
    {1, VIDEO_CLASS, 2, 1, VCS2, "vcs2"},   {1, VIDEOENHANCE_CLASS, 0, 0, VECS0, "vecs0"},
    {1, VIDEOENHANCE_CLASS, 1, 1, VECS1, "vecs1"},
};
/** What an engine's state is in a context's image, past its status page and the ring's 96 words (xe_lrc.c xe_gt_lrc_size). */
static u32 golden_bytes(u32 class) {
  return (class == RENDER_CLASS ? 3 : class == COMPUTE_CLASS ? 2 : 1) * PAGE - 384;
}

/** Workarounds' and features' keys, their words, and the version they're from (xe_guc_ads.c guc_waklv_init). */
static const struct {
  u16 key, words;
  u32 since;
} KEYS[] = {
    {0x5001, 1, 70 << 16 | 66 << 8}, {0x9002, 0, 0}, {0x9004, 0, 0}, {0x9005, 0, 0}, {0x9007, 0, 0},
    {0x9008, 1, 0},                  {0x9009, 0, 0}, {0x900a, 0, 0}, {0x900b, 0, 70 << 16 | 44 << 8},
    {0x900c, 2, 70 << 16 | 47 << 8}, {0x900e, 0, 70 << 16 | 53 << 8}, {0x900f, 0, 70 << 16 | 62 << 8},
    {0x9010, 0, 70 << 16 | 69 << 8},
};
/** Those Linux gives the main GT of a B580 (20.01): Wa_18024947630, 16022287689, 14022293748, 16026508708. */
static const u16 MAIN_KEYS[] = {0x9005, 0x9007, 0x9009, 0x900b};

struct reader {
  struct uc *u;
  u32 error;
};
static void fails(struct reader *r, u32 error) {
  if (r->error == 0) r->error = error;
}
/** n bytes by the GGTT, said if they aren't there. */
static bool get(struct uc *u, u32 at, void *to, u32 n, const char *what) {
  char who[96];
  snprintf(who, sizeof who, "%s (%s)", uc_name(u), what);
  return ggtt_read(u->c, at, to, n, who);
}
static bool mapped(struct uc *u, u32 at, u64 n) {
  for (u64 p = at / PAGE; p <= (at + n - 1) / PAGE; p++)
    if (!(ggtt_entry_read(u->c, (u32)p) & 1)) return false;
  return true;
}

static void parameters(struct reader *r, const u32 *p) {
  struct uc *u = r->u;
  struct card *c = u->c;
  const u32 log = p[0], wa = p[1], features = p[2], debug = p[3], ads = p[4], device = p[5];
  u->log_flags = log;
  u->log_at = u->log_bytes = 0;
  if (log & 1) {
    // Its parts' sizes, less 1: crash (5:4) and events (9:6) in log units, capture (11:10) in its own; MiB or 4 KiB.
    const u64 unit = log & BIT(3) ? MIB : 4 * KIB, capture_unit = log & BIT(2) ? MIB : 4 * KIB;
    const u64 bytes = PAGE + (FIELD(log, 5, 4) + 1) * unit + (FIELD(log, 9, 6) + 1) * unit +
                      (FIELD(log, 11, 10) + 1) * capture_unit;
    u->log_at = log & 0xfffff000;
    u->log_bytes = (u32)bytes;
    if (!mapped(u, u->log_at, bytes))
      say(c, WRONG, "%s's log is %x bytes at %08x (GUC_CTL_LOG_PARAMS %08x), and not all of it is in the GGTT: what it "
          "writes there is lost", uc_name(u), u->log_bytes, u->log_at, log);
  } else
    say(c, NOTE, "%s has no log (GUC_CTL_LOG_PARAMS bit 0): what it would say, a crash's dump and what it captures of a "
        "hang are lost", uc_name(u));
  if (features & ~FEATURES) {
    say(c, WRONG, "%s's features (GUC_CTL_FEATURE) are %08x, of which %08x it doesn't know: it fails (0x76)", uc_name(u),
        features, features & ~FEATURES);
    fails(r, KERNEL_FEATURE_FLAG);
  }
  if (features & DISABLE_SCHEDULER)
    say(c, NOTE, "%s starts without its scheduler (GUC_CTL_FEATURE bit 14): no context it's given runs", uc_name(u));
  if (wa & ~WORKAROUNDS)
    say(c, UNKNOWN, "%s's workarounds (GUC_CTL_WA) are %08x, of which %08x xe_guc_fwif.h doesn't have", uc_name(u), wa,
        wa & ~WORKAROUNDS);
  if (debug & ~0xf3u)
    say(c, UNKNOWN, "%s's GUC_CTL_DEBUG is %08x, of which %08x xe_guc_fwif.h doesn't have", uc_name(u), debug, debug & ~0xf3u);
  if (device >> 16 != 0xe20b) {
    say(c, WRONG, "%s is told it's on a device %04x (GUC_CTL_DEVID %08x): it's an e20b, and it fails (0x02). xe_guc.c "
        "guc_ctl_devid", uc_name(u), device >> 16, device);
    fails(r, KERNEL_DEVID_MISMATCH);
  }
  for (int i = 6; i < 14; i++)
    if (p[i] != 0)
      say(c, UNKNOWN, "%s's parameter %d (SOFT_SCRATCH(%d)) is %08x: xe_guc_fwif.h has no parameter after 5, and Linux "
          "leaves them 0", uc_name(u), i, i + 1, p[i]);
  u->features = features;
  u->workarounds = wa;
  u->ads = FIELD(ads, 21, 1) * PAGE;
  if (ads & ~0x3ffffeu)
    say(c, UNKNOWN, "%s's GUC_CTL_ADS is %08x: its address's page is in bits 21:1, and other bits xe_guc_fwif.h doesn't have",
        uc_name(u), ads);
  if (u->ads == 0) {
    say(c, WRONG, "%s has no ADS (GUC_CTL_ADS %08x): it fails (0x71)", uc_name(u), ads);
    fails(r, KERNEL_INIT_DATA_INVALID);
  }
}

/** Its engines: the mapping table (logical to hardware instances) and the enabled masks. */
static void engines(struct reader *r, const u8 *info) {
  struct uc *u = r->u;
  struct card *c = u->c;
  u32 enabled[CLASSES];
  memcpy(enabled, info + CLASSES * INSTANCES, sizeof enabled);
  u->slots_there = 0;
  for (u32 class = 0; class < CLASSES; class++)
    for (u32 logical = 0; logical < INSTANCES; logical++) {
      const u8 instance = info[class * INSTANCES + logical];
      if (instance >= INSTANCES) continue;
      int found = -1;
      for (u32 i = 0; i < COUNT(THERE); i++)
        if (THERE[i].gt == u->gt && THERE[i].class == class && THERE[i].instance == instance) found = (int)i;
      if (found < 0) {
        say(c, WRONG, "%s's ADS says logical engine %u of class %u is instance %u, which this GT doesn't have (fused "
            "off): what's given to it never runs. Unused entries are 32 (xe_guc_ads.c guc_mapping_table_init)",
            uc_name(u), logical, class, instance);
        continue;
      }
      if (!(enabled[class] >> instance & 1)) {
        say(c, NOTE, "%s's ADS maps %s, and its engine_enabled_masks[%u] (%x) don't have it: it isn't used", uc_name(u),
            THERE[found].name, class, enabled[class]);
        continue;
      }
      if (THERE[found].logical != logical)
        say(c, NOTE, "%s's ADS has %s as class %u's logical engine %u; Linux has it as %u (by the order of instances)",
            uc_name(u), THERE[found].name, class, logical, THERE[found].logical);
      bool twice = false;
      for (int s = 0; s < u->slots_there; s++)
        if (u->slots[s].class == class && u->slots[s].instance == instance) twice = true;
      if (twice) {
        say(c, WRONG, "%s's ADS has %s as two logical engines: it fails (0x71)", uc_name(u), THERE[found].name);
        fails(r, KERNEL_INIT_DATA_INVALID);
        continue;
      }
      if (u->slots_there == (int)COUNT(u->slots)) continue;
      struct slot *s = &u->slots[u->slots_there++];
      *s = (struct slot){.e = THERE[found].e, .class = (u8)class, .instance = instance, .logical = (u8)logical, .there = true};
    }
  for (u32 class = 0; class < CLASSES; class++)
    for (u32 i = 0; i < INSTANCES; i++)
      if (enabled[class] >> i & 1) {
        bool mapped_ = false;
        for (int s = 0; s < u->slots_there; s++) mapped_ |= u->slots[s].class == class && u->slots[s].instance == i;
        if (!mapped_)
          say(c, NOTE, "%s's ADS enables engine %u:%u, which its mapping table doesn't have: it isn't used", uc_name(u),
              class, i);
      }
}

/** What it keeps of each engine through its resets: {offset, value, flags, mask} each (abi/guc_capture_abi.h). */
static void kept(struct reader *r, const u8 *ads) {
  struct uc *u = r->u;
  struct card *c = u->c;
  for (int i = 0; i < u->slots_there; i++) {
    struct slot *s = &u->slots[i];
    u32 head[2];
    memcpy(head, ads + (s->class * INSTANCES + s->instance) * 8, 8);
    const u32 at = head[0], count = head[1] & 0xffff;
    s->kept = 0;
    if (count == 0) continue;
    if (count > 1024) {
      say(c, WRONG, "%s's list of what it keeps of engine %u:%u has %u registers: it fails (0x74)", uc_name(u), s->class,
          s->instance, count);
      fails(r, KERNEL_MMIO_INVALID);
      continue;
    }
    u32 *list = malloc(count * 16);
    if (!get(u, at, list, count * 16, "the registers it keeps")) {
      free(list);
      fails(r, KERNEL_INIT_DATA_INVALID);
      continue;
    }
    for (u32 k = 0; k < count; k++) {
      const u32 offset = list[k * 4], flags = list[k * 4 + 2];
      if (offset % 4 != 0 || offset >= 0x400000) {
        say(c, WRONG, "%s is to keep a register at %x of engine %u:%u: it fails (0x74)", uc_name(u), offset, s->class,
            s->instance);
        fails(r, KERNEL_MMIO_INVALID);
        continue;
      }
      bool twice = false;
      for (u32 j = 0; j < k; j++) twice |= list[j * 4] == offset;
      if (twice) {
        say(c, WRONG, "%s's list of engine %u:%u has %x twice: it fails (0x74). xe_guc_ads.c guc_mmio_regset_write skips "
            "those it has", uc_name(u), s->class, s->instance, offset);
        fails(r, KERNEL_MMIO_INVALID);
        continue;
      }
      // (Offsets below 0x40000 are of its own GT; the media GT's are at MEDIA_GT on the BAR.)
      const u32 bar = offset < 0x40000 ? u->base + offset : offset;
      const struct reg *reg_ = reg_find(c, bar);
      if (reg_ == NULL)
        say(c, UNKNOWN, "%s is to keep %x of engine %u:%u through its resets, a register this card doesn't know",
            uc_name(u), offset, s->class, s->instance);
      else {
        if (((flags & 1) != 0) != reg_->masked)
          say(c, WRONG, "%s (%x) is%s masked, and %s's list says it is%s: after an engine's reset, what it sets again "
              "%s", reg_->name, offset, reg_->masked ? "" : "n't", uc_name(u), flags & 1 ? "" : "n't",
              reg_->masked ? "changes nothing" : "is wrong");
        if (((flags & 2) != 0) != (reg_->steering != UNSTEERED))
          say(c, NOTE, "%s (%x) is%s one of several, and %s's list says it is%s (GUC_REGSET_STEERING_NEEDED)", reg_->name,
              offset, reg_->steering != UNSTEERED ? "" : "n't", uc_name(u), flags & 2 ? "" : "n't");
      }
      if (s->kept < COUNT(s->kept_at)) {
        s->kept_at[s->kept] = bar;
        s->kept_flags[s->kept] = (u8)flags;
        s->kept++;
      }
    }
    free(list);
  }
}

static void goldens(struct reader *r, const u8 *ads) {
  struct uc *u = r->u;
  struct card *c = u->c;
  memcpy(u->golden, ads + ADS_GOLDEN, sizeof u->golden);
  memcpy(u->golden_size, ads + ADS_GOLDEN_SIZE, sizeof u->golden_size);
  for (u32 class = 0; class < CLASSES; class++) {
    bool has = false;
    for (int i = 0; i < u->slots_there; i++) has |= u->slots[i].class == class;
    if (!has) continue;
    if (u->golden_size[class] != golden_bytes(class))
      say(c, WRONG, "%s's ADS says class %u's engine state is %u bytes: it's %u (a context's image past its status page and "
          "96 words of the ring's: xe_guc_ads.c guc_golden_lrc_init). What it restores after an engine's reset is wrong",
          uc_name(u), class, u->golden_size[class], golden_bytes(class));
    if (u->golden[class] % PAGE != 0 || !mapped(u, u->golden[class], PAGE + golden_bytes(class)))
      say(c, WRONG, "%s's ADS has class %u's first context at %08x, which isn't a page in the GGTT: after an engine's "
          "reset it has nothing to begin with", uc_name(u), class, u->golden[class]);
  }
}

static void workaround_keys(struct reader *r, const u8 *ads) {
  struct uc *u = r->u;
  struct card *c = u->c;
  u32 w[3];
  memcpy(w, ads + ADS_WA_KLV, sizeof w);
  u->wa_count = 0;
  u->multi_queue_off = false;
  if (w[2] != 0) {
    if (w[1] != 0 || w[2] % 4 != 0 || w[2] > 4096) {
      say(c, WRONG, "%s's ADS has its workarounds' keys at %08x%08x, %u bytes: they're in the GGTT, whole words; it fails "
          "(0x75)", uc_name(u), w[1], w[0], w[2]);
      fails(r, KERNEL_WA_KLV);
      return;
    }
    u32 *k = malloc(w[2]);
    if (!get(u, w[0], k, w[2], "its workarounds' keys")) {
      free(k);
      fails(r, KERNEL_WA_KLV);
      return;
    }
    const u32 version = u->header[16];
    for (u32 i = 0; i < w[2] / 4;) {
      const u32 key = k[i] >> 16, n = k[i] & 0xffff;
      int found = -1;
      for (u32 j = 0; j < COUNT(KEYS); j++)
        if (KEYS[j].key == key) found = (int)j;
      if (found < 0 || KEYS[found].words != n || i + 1 + n > w[2] / 4 || version < KEYS[found].since) {
        say(c, WRONG, "%s's workarounds' keys have %08x (word %u), which %s: it fails (0x75)", uc_name(u), k[i], i,
            found < 0 ? "it doesn't know" : version < KEYS[found].since ? "is of a later GuC" :
            i + 1 + n > w[2] / 4 ? "goes past their end" : "has another length");
        fails(r, KERNEL_WA_KLV);
        break;
      }
      if (key == 0x5001) u->multi_queue_off = k[i + 1] != 0;
      if (u->wa_count < (int)COUNT(u->wa_keys)) u->wa_keys[u->wa_count++] = key;
      i += 1 + n;
    }
    free(k);
  }
  if (u->gt == 0 && u->slots_there > 0)
    for (u32 i = 0; i < COUNT(MAIN_KEYS); i++) {
      bool has = false;
      for (int j = 0; j < u->wa_count; j++) has |= u->wa_keys[j] == MAIN_KEYS[i];
      if (!has)
        say(c, NOTE, "GuC isn't given workaround %x, which Linux gives a B580 (xe_guc_ads.c guc_waklv_init)", MAIN_KEYS[i]);
    }
}

/** Page faults' queues (struct guc_um_init_params): a fault's, its answer's, and access counters'. */
static void fault_queues(struct reader *r, u32 at) {
  struct uc *u = r->u;
  struct card *c = u->c;
  u32 q[32];
  if (!get(u, at, q, sizeof q, "its page faults' queues")) return;
  u->fault_patience = q[0];
  if (q[0] != ONES || q[1] != ONES)
    say(c, NOTE, "%s's page faults have a time limit of %u µs: Linux has none (xe_guc_ads.c GUC_PAGE_RES_TIMEOUT_US)",
        uc_name(u), q[0]);
  for (int i = 0; i < 3; i++) {
    const u32 *p = q + 8 + i * 8;
    const u64 dpa = (u64)p[1] << 32 | p[0];
    const u32 ggtt = p[2], size = p[3];
    if (size == 0 && i == 2) continue;
    const u64 e = ggtt_entry_read(c, ggtt / PAGE);
    if (size != 64 * KIB || !(e & 1) || (dpa != 0 && (!(e & 2) || (e & 0xffffffffff000ull) != dpa)))
      say(c, WRONG, "%s's page faults' queue %d is %u bytes at %08x (and %llx in video memory): it's 64 KiB, there by both "
          "(xe_guc_ads.c guc_um_init_params); faults aren't told", uc_name(u), i, size, ggtt, (unsigned long long)dpa);
  }
}

u32 start_kernel(struct uc *u) {
  struct card *c = u->c;
  struct reader r = {u, 0};
  u32 p[14];
  for (int i = 0; i < 14; i++) p[i] = uc_get(u, 0xc184 + i * 4);
  memcpy(u->params, p, sizeof p);
  parameters(&r, p);
  if (u->ads == 0) return r.error;
  u8 *ads = malloc(ADS_BYTES);
  if (!get(u, u->ads, ads, ADS_BYTES, "its ADS")) {
    free(ads);
    return KERNEL_INIT_DATA_INVALID;
  }
  u32 w[ADS_BYTES / 4];
  memcpy(w, ads, sizeof w);

  // Policies (struct guc_policies): 16 queues' depths, dpc_promote_time, is_valid, max_num_work_items, global_flags.
  u32 policies[24];
  if (w[ADS_POLICIES / 4] == 0 || !get(u, w[ADS_POLICIES / 4], policies, sizeof policies, "its policies")) {
    say(c, WRONG, "%s's ADS has its policies at %08x: it fails (0x71)", uc_name(u), w[ADS_POLICIES / 4]);
    fails(&r, KERNEL_INIT_DATA_INVALID);
  } else if (policies[17] != 1)
    say(c, NOTE, "%s's policies aren't valid (is_valid is %u): its own are used (xe_guc_ads.c guc_policies_init)", uc_name(u),
        policies[17]);
  else {
    u->policies_flags = policies[19];
    if (policies[18] == 0 || policies[18] > 15)
      say(c, UNKNOWN, "%s's policies have max_num_work_items %u: Linux has 15 (GLOBAL_POLICY_MAX_NUM_WI)", uc_name(u),
          policies[18]);
    if (policies[19] & ~1u)
      say(c, UNKNOWN, "%s's policies have global_flags %x: bit 0 (no engine resets) is all xe_guc_fwif.h has", uc_name(u),
          policies[19]);
  }
  u->global_flags = u->policies_flags;
  u->fault_patience = ONES;

  // The system's description: which engines there are.
  u8 info[CLASSES * INSTANCES + 2 * CLASSES * 4];
  if (w[ADS_SYSTEM_INFO / 4] == 0 || !get(u, w[ADS_SYSTEM_INFO / 4], info, sizeof info, "its system's description")) {
    say(c, WRONG, "%s's ADS has its system's description at %08x: it fails (0x71)", uc_name(u), w[ADS_SYSTEM_INFO / 4]);
    free(ads);
    fails(&r, KERNEL_INIT_DATA_INVALID);
    return r.error;
  }
  engines(&r, info);
  // (Of a load that's only for the hardware's table, with no engines, nothing of the rest matters: Linux's first.)
  if (u->slots_there > 0 && !(u->features & BIT(2)))
    say(c, NOTE, "%s starts without SLPC (GUC_CTL_FEATURE bit 2): the GT's clock is the driver's (RPNSWREQ)", uc_name(u));
  if (u->slots_there > 0 && u->gt == 0 && !(u->workarounds & DUAL_QUEUE))
    say(c, NOTE, "GuC starts without GUC_WA_DUAL_QUEUE (GUC_CTL_WA bit 11): render's and compute's contexts of different "
        "address spaces stall each other in the hardware, and GuC may take one that waits for hung (xe_guc.c "
        "needs_wa_dual_queue)");

  // Its own memory, as big as its header says.
  const u32 private = w[ADS_PRIVATE / 4], bytes = u->header[30];
  if (bytes != 0 && (private == 0 || private % PAGE != 0 || !mapped(u, private, bytes))) {
    say(c, WRONG, "%s's ADS has its private data at %08x: it's %x bytes (its header's private_data_size), a page's beginning, "
        "all in the GGTT. It fails (0x71)", uc_name(u), private, bytes);
    fails(&r, KERNEL_INIT_DATA_INVALID);
  } else if (bytes != 0) {
    bool zero = true;
    for (u32 at = private; at < private + bytes && zero; at += PAGE) {
      const u8 *page = ggtt_page(c, at, false, u->who);
      for (u32 i = 0; page != NULL && i < PAGE && zero; i += 8) zero = *(const u64 *)(page + i) == 0;
    }
    if (!zero) say(c, NOTE, "%s's private data isn't zeroed: Linux zeroes all of the ADS for each load", uc_name(u));
  }

  kept(&r, ads);
  goldens(&r, ads);
  workaround_keys(&r, ads);
  u->capture_global = 0;
  memset(u->capture_class, 0, sizeof u->capture_class);
  memset(u->capture_instance, 0, sizeof u->capture_instance);
  if (u->slots_there > 0) {
    for (int o = 0; o < 2; o++) {
      for (int class = 0; class < 6; class++) {
        const u32 a = w[(ADS_CAPTURE_INSTANCE + (o * CLASSES + class) * 4) / 4],
                  b = w[(ADS_CAPTURE_CLASS + (o * CLASSES + class) * 4) / 4];
        if (o == 0) u->capture_instance[class] = a, u->capture_class[class] = b;
        if ((a != 0 && !mapped(u, a, 4)) || (b != 0 && !mapped(u, b, 4)))
          say(c, WRONG, "%s's capture lists of class %d aren't in the GGTT (%08x, %08x): what a hang would have it dump "
              "can't be read", uc_name(u), class, a, b);
      }
      const u32 g = w[(ADS_CAPTURE_GLOBAL + o * 4) / 4];
      if (o == 0) u->capture_global = g;
      if (g != 0 && !mapped(u, g, 4))
        say(c, WRONG, "%s's global capture list isn't in the GGTT (%08x)", uc_name(u), g);
    }
    if (w[ADS_UM_INIT / 4] != 0) fault_queues(&r, w[ADS_UM_INIT / 4]);
  }
  free(ads);
  return r.error;
}

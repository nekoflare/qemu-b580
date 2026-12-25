// What gt.c, irq.c, whole.c, regs.c and mem.c share, and nobody else needs.
#pragma once
#include "parts.h"

/** The media GT's registers are where the main one's are, and so much further. */
#define MEDIA_GT 0x380000u
/** 0, 1: the main or the media GT's; -1: neither's. */
static inline int gt_of(u32 at) {
  if (at < 0x40000 || (at >= 0x3e0000 && at < 0x3f0000)) return 0;
  return (at >= MEDIA_GT && at < MEDIA_GT + 0x40000) || (at >= 0x1c0000 && at < 0x1e0000) ? 1 : -1;
}

/** Whether the driver has the domain awake: if not, what it does there may go wrong, even if the domain happens not to sleep (awake()). */
bool gt_held(struct card *c, enum domain d);
const char *domain_name(enum domain d);
/** Whether an access gets to a register of that domain; it's said, as `kind`, if the driver doesn't hold it. */
bool reg_reached(struct card *c, const struct reg *r, enum domain d, enum kind kind, const char *how);
/** Whether a GT's GuC runs (0: the main one's): it steers, and has things sleep, by itself then. */
bool gt_guc_runs(struct card *c, int gt);

/** True once for each engine since its GT was reset. */
bool gt_first_since_reset(struct card *c, enum engine e);

/** Where accesses to registers with copies go. */
struct steered {
  bool all;
  u32 group, instance;
};
/** As the selector has it now; it's said if nobody has the semaphore. */
struct steered gt_steered(struct card *c, const struct reg *r, const char *how);
bool gt_copy_there(enum steering by, u32 group, u32 instance);

/** All registers of a GT that a write changes, but those that `keeps` says. */
void regs_reset_of(struct card *c, int gt);
void gt_ring_new(struct card *c);
void gt_oa_new(struct card *c);
void gt_old_new(struct card *c);
/** An error's register changed. */
void irq_errors(struct card *c);

/** Entries of the GGTT the CPU wrote are where the card sees them (GMD_ID was written, VF_CAP_REG read or written). */
void ggtt_drained(struct card *c, bool by_gmd_id);
void tables_new(struct card *c);
/** Video memory all zeroes. */
void vram_wipe(struct card *c);

// ------------------------------------------------------------------- soc.c

void soc_new(struct card *c);
/** Commands of the power controller's that soc.c knows; false: this is none of them. */
bool soc_command(struct card *c, u32 command, u32 sub, u32 what, u32 *data, u32 *error);

// ------------------------------------------------------------------- csc.c

void csc_new(struct card *c);
void csc_reset(struct card *c);
/** irq.c's: the security controller's line (GFX_MSTR_IRQ's bit 10, set when it goes up) is high or not. */
void irq_csc(struct card *c, bool high);

// Contexts, as GuC has them: registered (one LRC, or a parallel one's several
// with a work queue), given policies, switched on and off, given work, and
// handed to engines (engines.c) by priority, a time slice each, taken off by
// force (an engine's reset) when they don't let go in their preemption's
// timeout. What GuC tells of it: MODE_DONE (1002), DEREGISTER_DONE (4600),
// CONTEXT_RESET (1008), a memory CAT error (6000). After Linux's
// xe_guc_submit.c, abi/guc_actions_abi.h and abi/guc_klvs_abi.h; how GuC
// chooses inside is guessed, as is how long it takes (some µs).
#include "guc.h"
#include <stdlib.h>
#include <string.h>

/** How long GuC takes to answer about a context. */
enum { TAKES = 20 * US };
/** The policies' keys (abi/guc_klvs_abi.h GUC_CONTEXT_POLICIES_KLV_ID_*). */
enum { QUANTUM = 0x2001, PREEMPTION = 0x2002, PRIORITY = 0x2003, TO_IDLE = 0x2004, SLPM_FREQUENCY = 0x2005 };
/** Where a context's image has its ring's tail, its ASID and its address space's root (regs/xe_lrc_layout.h), in words past its status page. */
enum { RING_TAIL = 0x06 + 1, ASID = 0x2e + 1, PDP0_UDW = 0x30 + 1, PDP0_LDW = 0x32 + 1 };

static struct ctx *context(struct uc *u, u32 id) { return id < CONTEXTS ? u->ctx[id] : NULL; }

void run_reset(struct uc *u) {
  for (struct ctx *x = u->registered, *next; x != NULL; x = next) {
    next = x->next;
    u->ctx[x->id] = NULL;
    free(x);
  }
  u->registered = NULL;
  u->contexts = 0;
  for (u32 i = 0; i < COUNT(u->slots); i++) u->slots[i].on = NULL, u->slots[i].leaving = false, u->slots[i].since = 0;
  u->recheck_due = 0;
}

static struct slot *slot_of(struct uc *u, enum engine e) {
  for (int i = 0; i < u->slots_there; i++)
    if (u->slots[i].e == e) return &u->slots[i];
  return NULL;
}
static struct uc *uc_with(struct card *c, enum engine e, struct slot **s) {
  for (int gt = 0; gt < GUCS; gt++) {
    struct uc *u = uc_of(c, gt);
    if (u->running && (*s = slot_of(u, e)) != NULL) return u;
  }
  *s = NULL;
  return NULL;
}
/** The slots a context's LRCs are on, from its first's: the next logical engines of its class. */
static struct slot *nth(struct uc *u, const struct slot *first, u32 i) {
  for (int k = 0; k < u->slots_there; k++)
    if (u->slots[k].class == first->class && u->slots[k].logical == first->logical + i) return &u->slots[k];
  return NULL;
}

/** A context's address space, from its image: what dual queue and invalidation by context go by. */
static bool space_of(struct uc *u, const struct ctx *x, struct space *s) {
  u32 w[PDP0_LDW + 1];
  const u32 at = (u32)x->lrc[0] & 0xfffff000u;
  if (!ggtt_read(u->c, at + PAGE, w, sizeof w, uc_name(u))) return false;
  s->root = ((u64)w[PDP0_UDW] << 32 | w[PDP0_LDW]) & ~0xfffull;
  s->asid = w[ASID] & 0xfffff;
  return true;
}
bool run_context_space(struct uc *u, u32 id, struct space *s) {
  const struct ctx *x = context(u, id);
  return x != NULL && space_of(u, x, s);
}

// ---------------------------------------------------------- engine activity

/**
 * struct guc_engine_activity of each class and instance: {u16 change_num, u16 quanta_ratio, u32 last_update_tick, u64
 * active_ticks}; last_update_tick is when it became busy, 0 while it isn't (xe_guc_engine_activity.c).
 */
static void activity(struct uc *u, struct slot *s, bool busy) {
  if (busy == (s->since != 0)) return;
  const u32 ticks = (u32)gt_ticks(u->c) | 1;
  if (u->activity_at == 0) {
    s->since = busy ? ticks : 0;
    return;
  }
  struct card *c = u->c;
  const u32 at = u->activity_at + (s->class * INSTANCES + s->instance) * 16;
  u32 w[4];
  if (!ggtt_read(c, at, w, sizeof w, uc_name(u))) return;
  u64 active = (u64)w[3] << 32 | w[2];
  if (!busy) active += ticks - s->since;
  s->since = busy ? ticks : 0;
  const u16 change = (u16)(w[0] + 1) == 0 ? 1 : (u16)(w[0] + 1);
  w[0] = (w[0] & 0xffff0000u) | change;
  w[1] = s->since;
  w[2] = (u32)active, w[3] = (u32)(active >> 32);
  ggtt_write(c, at, w, sizeof w, uc_name(u));
  if (u->activity_meta != 0) {
    u32 meta[4];
    if (ggtt_read(c, u->activity_meta, meta, sizeof meta, uc_name(u))) {
      meta[2] = meta[2] + 1 == 0 ? 1 : meta[2] + 1;
      ggtt_write(c, u->activity_meta, meta, sizeof meta, uc_name(u));
    }
  }
}
static bool any_busy(struct uc *u) {
  for (int i = 0; i < u->slots_there; i++)
    if (u->slots[i].on != NULL) return true;
  return false;
}

// ---------------------------------------------------------------- events

static void mode_done(struct uc *u, u32 id, u32 on) {
  const u32 d[2] = {id, on};
  talk_event(u, uc_scaled(u, TAKES), 0x1002, d, 2);
}
static void deregistered(struct uc *u, struct ctx *x) {
  const u32 id = x->id;
  u->ctx[id] = NULL;
  u->contexts--;
  if (x->prev != NULL) x->prev->next = x->next;
  else u->registered = x->next;
  if (x->next != NULL) x->next->prev = x->prev;
  free(x);
  talk_event(u, uc_scaled(u, TAKES), 0x4600, &id, 1);
}

// ----------------------------------------------------------- engines' side

/** The engine is free of what it had. */
static void slot_free(struct uc *u, struct slot *s) {
  activity(u, s, false);
  s->on = NULL;
  s->leaving = false;
  s->faulted = false;
}

/** It's off all its engines: what waited for that is done. It may be gone then (DEREGISTER). */
static void off(struct uc *u, struct ctx *x) {
  x->slot = -1;
  if (x->done_when_off) {
    x->done_when_off = false;
    x->changing = false;
    mode_done(u, x->id, 0);
  }
  if (x->dereg_when_off) deregistered(u, x);
}

static void save_kept(struct uc *u, struct slot *s) {
  for (u32 i = 0; i < s->kept; i++) s->kept_value[i] = reg_find(u->c, s->kept_at[i]) ? peek(u->c, s->kept_at[i]) : 0;
}
static void restore_kept(struct uc *u, struct slot *s) {
  for (u32 i = 0; i < s->kept; i++)
    if (reg_find(u->c, s->kept_at[i])) poke(u->c, s->kept_at[i], s->kept_value[i]);
}

/** An engine's reset: what it does is lost, and GuC sets again what the ADS says it keeps (engines.c engine_kill). */
static void reset_engine(struct uc *u, struct slot *s) {
  save_kept(u, s);
  engine_kill(u->c, s->e);
  restore_kept(u, s);
  slot_free(u, s);
}

/** Its engines are reset, and it's off them. */
static void reset_off(struct uc *u, struct ctx *x) {
  if (x->slot < 0) return;
  const struct slot *first = &u->slots[x->slot];
  for (u32 i = 0; i < x->width; i++) {
    struct slot *s = nth(u, first, i);
    if (s != NULL && s->on == x) reset_engine(u, s);
  }
  off(u, x);
}

static void preemption_over(struct uc *u, u32 id);

/** Has its engines let go of it, saved; by the preemption's timeout they're reset. */
static void take_off(struct uc *u, struct ctx *x) {
  if (x->slot < 0) return;
  const struct slot *first = &u->slots[x->slot];
  bool asked = false;
  for (u32 i = 0; i < x->width; i++) {
    struct slot *s = nth(u, first, i);
    if (s == NULL || s->on != x || s->leaving) continue;
    s->leaving = true;
    s->leaving_since = now_ns(u->c);
    asked = true;
    engine_take_off(u->c, s->e);
  }
  if (!asked || x->slot < 0) return;
  // By GuC's timer (ARAT): none if that's masked. 0 is for ever (xe_exec_queue.c: preempt_timeout_us).
  const struct reg *mask = reg_find(u->c, u->base + 0xa168);
  if ((mask != NULL && (mask->value & BIT(9))) || x->preemption == 0) return;
  uc_later(u, (u64)x->preemption * US, preemption_over, x->id);
}

static void preemption_over(struct uc *u, u32 id) {
  struct ctx *x = context(u, id);
  if (x == NULL || x->slot < 0) return;
  const struct slot *first = &u->slots[x->slot];
  bool still = false;
  for (u32 i = 0; i < x->width; i++) {
    const struct slot *s = nth(u, first, i);
    still |= s != NULL && s->on == x && s->leaving && now_ns(u->c) - s->leaving_since >= (u64)x->preemption * US;
  }
  if (!still) return;
  if (u->global_flags & 1) {
    say(u->c, NOTE, "%s's context %u doesn't let go of its engine in its preemption's timeout, and engine resets are off "
        "(the policies' GLOBAL_POLICY_DISABLE_ENGINE_RESET): it waits", uc_name(u), id);
    return;
  }
  say(u->c, NOTE, "%s's context %u didn't let go of its engine in %u µs: the engine is reset, and the context reported "
      "(1008)", uc_name(u), id, x->preemption);
  x->banned = true;
  // What it captures of each of its engines first, then the reset's notice (i915's and xe's order of handling them).
  for (u32 i = 0; i < x->width; i++) {
    const struct slot *s = nth(u, first, i);
    if (s != NULL && s->on == x) log_capture(u, s, x);
  }
  talk_event(u, 0, 0x1008, &id, 1);
  reset_off(u, x);
  slpc_busy(u, any_busy(u));
  run_schedule(u);
}

/** The engine has let go of its context: done (idle), or taken off. */
static void left(struct card *c, enum engine e, bool taken_off) {
  struct slot *s;
  struct uc *u = uc_with(c, e, &s);
  if (u == NULL || s->on == NULL) return;
  struct ctx *x = s->on;
  slot_free(u, s);
  bool all = true;
  for (int i = 0; i < u->slots_there; i++) all &= u->slots[i].on != x;
  if (all) {
    // Taken off for others, it waits again, at the end of the queue; done, until it's given more.
    if (!taken_off) x->ready = false;
    x->waited = now_ns(c);
    off(u, x);
  }
  slpc_busy(u, any_busy(u));
  run_schedule(u);
}
void guc_idle(struct card *c, enum engine e) { left(c, e, false); }
void guc_off(struct card *c, enum engine e) { left(c, e, true); }

/**
 * A CAT error of the context (6000), with its type if that was opted in (4001), which a B580's doesn't say
 * (XE_GUC_CAT_ERR_TYPE_INVALID). GuC resets the engine; Linux takes the error as that reset's notice
 * (xe_guc_exec_queue_memory_cat_error_handler: "Treat the same as engine reset").
 */
static void cat_error(struct uc *u, struct slot *s) {
  struct ctx *x = s->on;
  s->faulted = false;
  if (x == NULL) return;
  const u32 d[2] = {x->id, 0xdeadbeef};
  talk_event(u, 0, 0x6000, d, u->opt_in & BIT(1) ? 2 : 1);
  x->banned = true;
  reset_off(u, x);
  slpc_busy(u, any_busy(u));
  run_schedule(u);
}

static void fault_unanswered(struct uc *u, u32 i) {
  struct slot *s = &u->slots[i];
  if (!s->faulted || now_ns(u->c) - s->fault_since < (u64)u->fault_patience * US) return;
  say(u->c, NOTE, "%s has no answer to %s's page fault at %llx in %u µs (the ADS's page fault timeout): it's a CAT error",
      uc_name(u), ENGINE[s->e].name, (unsigned long long)s->fault_va, u->fault_patience);
  cat_error(u, s);
}

void guc_fault(struct card *c, enum engine e, u64 va, bool write, const char *why) {
  struct slot *s;
  struct uc *u = uc_with(c, e, &s);
  if (u == NULL || s->on == NULL) return;
  struct ctx *x = s->on;
  // A command the engine can't carry out hangs it: GuC finds that out when it wants it to let go (its preemption's
  // timeout), or the driver does (its job's timeout, xe_guc_submit.c guc_exec_queue_timedout_job).
  if (strstr(why, "command") != NULL || strstr(why, "tail") != NULL) return;
  // Its own image isn't there (by the GGTT): nothing to ask about.
  if (strstr(why, "isn't mapped") == NULL) return cat_error(u, s);
  // Memory that isn't there is a page fault, which GuC tells the host of (6002, struct xe_guc_pagefault_desc: level,
  // engine's class and instance, ASID, access, type 0 "not present", address), and waits for its answer (6003). The
  // engine waits meanwhile. (xe_guc_pagefault.c; a VM that isn't in fault mode is refused, and that's a CAT error.)
  struct space sp = {0};
  space_of(u, x, &sp);
  const u32 d[4] = {(u32)ENGINE[e].irq_instance << 19 | (u32)ENGINE[e].irq_class << 25, sp.asid << 12,
                    (write ? 1u : 0u) | ((u32)va & 0xfffff000u), (u32)(va >> 32)};
  s->faulted = true, s->fault_va = va & ~0xfffull, s->fault_since = now_ns(c), s->fault_asid = sp.asid;
  s->fault_write = write;
  talk_event(u, 0, 0x6002, d, 4);
  if (u->fault_patience != ONES) uc_later(u, (u64)u->fault_patience * US, fault_unanswered, (u32)(s - u->slots));
}

void run_fault_answer(const struct asked *a) {
  struct uc *u = a->u;
  // (Linux sends three words, and GuC takes four as well.)
  if (!asked_words(a, 3, 4)) return;
  const u32 w0 = a->w[1], w1 = a->w[2];
  // struct xe_guc_pagefault_reply: valid 0, "success" 1 (set when it failed: xe_guc_pagefault.c guc_ack_fault), reply
  // 4:2 (1: access), its type 11:10 (1: a fault's), ASID 31:12; then the engine's instance 12:7 and class 15:13.
  if (!(w0 & 1) || FIELD(w0, 11, 10) != 1)
    return asked_no(a, E_PARAMETER, "word 1 is %08x: bit 0 says it's valid, 11:10 are 1 (FAULT_RESPONSE_DESC)", w0);
  struct slot *s = NULL;
  for (int i = 0; i < u->slots_there; i++) {
    struct slot *o = &u->slots[i];
    if (o->faulted && ENGINE[o->e].irq_class == FIELD(w1, 15, 13) && ENGINE[o->e].irq_instance == FIELD(w1, 12, 7))
      s = o;
  }
  if (s == NULL)
    return asked_no(a, E_INVALID_STATE, "it answers a page fault of engine %u:%u (word 2 %08x), which has none told "
                    "(6002)", FIELD(w1, 15, 13), FIELD(w1, 12, 7), w1);
  if (FIELD(w0, 31, 12) != s->fault_asid)
    say(u->c, WRONG, "%s is answered a page fault of ASID %u, and %s's was of %u: it's taken as its answer all the same",
        uc_name(u), FIELD(w0, 31, 12), ENGINE[s->e].name, s->fault_asid);
  asked_ok(a, 0);
  if (w0 & 2) return cat_error(u, s);
  s->faulted = false;
  // (engines.c can't go on from a fault yet: what it stands at stays undone.)
  say(u->c, UNKNOWN, "%s's page fault at %llx is answered: its page is there now, and the engine would go on; here it "
      "stays where it is, until it's reset", ENGINE[s->e].name, (unsigned long long)s->fault_va);
}

// ---------------------------------------------------------------- choosing

/** Writes a parallel context's tails, as its work queue's items say, into its LRCs' images. */
static void work_items(struct uc *u, struct ctx *x) {
  struct card *c = u->c;
  u32 desc[4];
  if (x->wq_size == 0 || !ggtt_read(c, x->wq_desc, desc, sizeof desc, uc_name(u))) return;
  const u32 tail = desc[1];
  if (desc[3] != 1) return;
  if (tail >= x->wq_size || tail % 4 != 0) {
    say(c, WRONG, "%s's context %u has its work queue's tail at %u, of %u bytes: its status is set to an error (3)",
        uc_name(u), x->id, tail, x->wq_size);
    desc[2] = tail, desc[3] = 3;
    ggtt_write(c, x->wq_desc, desc, sizeof desc, uc_name(u));
    return;
  }
  for (int items = 0; x->wq_head != tail && items < 64; items++) {
    u32 w[3 + 8];
    if (!ggtt_read(c, x->wq_base + x->wq_head, w, 4, uc_name(u))) return;
    const u32 type = w[0] & 0xff, len = FIELD(w[0], 26, 16);
    if ((type != 4 && type != 5) || x->wq_head + 4 + len * 4 > x->wq_size || (type == 5 && len != x->width + 2)) {
      say(c, WRONG, "%s's context %u has a work item %08x at %u: a no-op (4) or one of %u words for its %u LRCs (5, "
          "xe_guc_submit.c wq_item_append) that doesn't go past the queue's end. Its status is set to an error (3)",
          uc_name(u), x->id, w[0], x->wq_head, x->width + 2, x->width);
      desc[2] = x->wq_head, desc[3] = 3;
      ggtt_write(c, x->wq_desc, desc, sizeof desc, uc_name(u));
      return;
    }
    if (type == 5) {
      if (!ggtt_read(c, x->wq_base + x->wq_head + 4, w + 1, len * 4, uc_name(u))) return;
      // {its LRC's descriptor, guc id 15:0 | its ring's tail / 8 28:18, 0, the others' tails / 8}.
      if ((w[2] & 0xffff) != x->id || w[1] != (u32)x->lrc[0])
        say(c, WRONG, "%s's context %u has a work item of context %u, LRC %08x: it's its own, %08x", uc_name(u), x->id,
            w[2] & 0xffff, w[1], (u32)x->lrc[0]);
      for (u32 i = 0; i < x->width; i++) {
        const u32 t = (i == 0 ? FIELD(w[2], 28, 18) : w[3 + i]) * 8;
        ggtt_write(c, ((u32)x->lrc[i] & 0xfffff000u) + PAGE + RING_TAIL * 4, &t, 4, uc_name(u));
      }
    }
    x->wq_head = (x->wq_head + 4 + len * 4) % x->wq_size;
  }
  desc[0] = x->wq_head;
  ggtt_write(c, x->wq_desc, desc, 4, uc_name(u));
}

/** Its LRCs fit from this engine on: the next logical ones of its class, none of them busy. */
static bool fits(struct uc *u, const struct ctx *x, const struct slot *s) {
  if (x->class != s->class || !(x->mask >> s->logical & 1)) return false;
  for (u32 i = 0; i < x->width; i++) {
    const struct slot *o = nth(u, s, i);
    if (o == NULL || o->on != NULL) return false;
  }
  return true;
}
static bool waits(const struct ctx *x) { return x->on && x->ready && !x->banned && !x->changing && x->slot < 0; }

/** Of those that wait for this engine, who's first: by priority, then who's waited longest. */
static struct ctx *first_waiting(struct uc *u, const struct slot *s, bool free_only) {
  struct ctx *best = NULL;
  for (struct ctx *x = u->registered; x != NULL; x = x->next) {
    if (!waits(x) || x->class != s->class || !(x->mask >> s->logical & 1)) continue;
    if (free_only && !fits(u, x, s)) continue;
    if (best == NULL || x->priority < best->priority || (x->priority == best->priority && x->waited < best->waited))
      best = x;
  }
  return best;
}

/** Render's and compute's engines don't run contexts of different address spaces at once (GUC_WA_DUAL_QUEUE). */
static bool dual_queue_holds(struct uc *u, const struct slot *s, const struct ctx *x) {
  if (!(u->workarounds & BIT(11)) || (s->class != RENDER_CLASS && s->class != COMPUTE_CLASS)) return false;
  struct space mine, theirs;
  if (!space_of(u, x, &mine)) return false;
  for (int i = 0; i < u->slots_there; i++) {
    const struct slot *o = &u->slots[i];
    if (o == s || o->on == NULL || (o->class != RENDER_CLASS && o->class != COMPUTE_CLASS)) continue;
    if (space_of(u, o->on, &theirs) && theirs.root != mine.root) return true;
  }
  return false;
}

static void start(struct uc *u, struct slot *s, struct ctx *x) {
  work_items(u, x);
  x->slot = (int)(s - u->slots);
  x->since = now_ns(u->c);
  for (u32 i = 0; i < x->width; i++) {
    struct slot *o = nth(u, s, i);
    o->on = x;
    o->leaving = false;
    activity(u, o, true);
  }
  // (engine_run may give back at once: one whose ring is empty lets go of it, guc_idle().)
  for (u32 i = 0; i < x->width && x->slot >= 0; i++) engine_run(u->c, nth(u, s, i)->e, x->lrc[i]);
  slpc_busy(u, any_busy(u));
}

static void recheck(struct uc *u, u32 unused) {
  u->recheck_due = 0;
  run_schedule(u);
}
static void recheck_at(struct uc *u, u64 due) {
  if (u->recheck_due != 0 && u->recheck_due <= due) return;
  u->recheck_due = due;
  uc_later(u, due - now_ns(u->c), recheck, 0);
}

void run_schedule(struct uc *u) {
  if (!u->running || (u->features & BIT(14))) return;
  const struct reg *mask = reg_find(u->c, u->base + 0xa168);
  const bool timer = mask == NULL || !(mask->value & BIT(9));
  for (int i = 0; i < u->slots_there; i++) {
    struct slot *s = &u->slots[i];
    struct ctx *now = s->on;
    if (now == NULL) {
      struct ctx *next = first_waiting(u, s, true);
      if (next == NULL || dual_queue_holds(u, s, next)) continue;
      start(u, s, next);
      continue;
    }
    // Who's on it may have to let go: for a higher priority, or at its time slice's end, for one as high.
    if (s->leaving || now->slot != i) continue;
    const struct ctx *next = first_waiting(u, s, false);
    if (next == NULL) continue;
    if (next->priority < now->priority) {
      take_off(u, now);
      continue;
    }
    if (next->priority > now->priority || now->quantum == 0 || !timer) continue;
    const u64 ends = now->since + (u64)now->quantum * US;
    if (now_ns(u->c) >= ends) take_off(u, now);
    else recheck_at(u, ends);
  }
}

// ------------------------------------------------------------- messages

static bool descriptor_right(const struct asked *a, u64 d, int lrc) {
  struct uc *u = a->u;
  const u32 lo = (u32)d;
  // Valid (bit 0), 64-bit addressing with its own address space (4:3 = 3), privilege (8); 31:12 its GGTT address (xe_lrc.c).
  if (!(lo & 1) || FIELD(lo, 4, 3) != 3) {
    asked_no(a, E_INVALID_CONTEXT, "LRC %d's descriptor is %08x: bit 0 says it's valid, 4:3 are 3 (legacy 64-bit "
             "addressing; xe_lrc.c LRC_LEGACY_64B_CONTEXT)", lrc, lo);
    return false;
  }
  for (u32 p = (lo & 0xfffff000u) / PAGE; p < (lo & 0xfffff000u) / PAGE + 2; p++)
    if (!(ggtt_entry_read(u->c, p) & 1)) {
      asked_no(a, E_GGTT, "LRC %d (%08x) isn't in the GGTT: its status page and its registers' are to be there", lrc,
               lo & 0xfffff000u);
      return false;
    }
  return true;
}

static void register_context(const struct asked *a, bool parallel) {
  struct uc *u = a->u;
  const u32 *w = a->w;
  if (!parallel && !asked_words(a, 12, 12)) return;
  if (parallel && (a->n < 13 || a->n != 13 + 2 * (w[10] - 1) || w[10] < 2 || w[10] > 8)) {
    asked_no(a, E_PARAMETER, "it's %u words with %u LRCs (word 10): 13 and 2 for each LRC after the first, 2 to 8 of "
             "them (xe_guc_submit.c __register_mlrc_exec_queue)", a->n, a->n >= 11 ? w[10] : 0);
    return;
  }
  const u32 flags = w[1], id = w[2], class = w[3], mask = w[4];
  if (id >= CONTEXTS) return asked_no(a, E_CONTEXT_INDEX, "word 2 is context %u: they're 0 to 65534 (GUC_ID_MAX)", id);
  if (u->ctx[id] != NULL) return asked_no(a, E_REGISTERED, "context %u is registered already: it's deregistered first (4503)", id);
  if (flags & ~7u) return asked_no(a, E_PARAMETER, "word 1 (flags) is %x: bit 0 KMD, 2:1 its type (abi/guc_scheduler_abi.h)", flags);
  if (FIELD(flags, 2, 1) > 2) return asked_no(a, E_PARAMETER, "word 1's type (2:1) is %u: 0 normal, 1 and 2 compression's", FIELD(flags, 2, 1));
  if (FIELD(flags, 2, 1) != 0)
    say(u->c, UNKNOWN, "%s registers context %u for compression's save or restore (type %u): it's run as a normal one",
        uc_name(u), id, FIELD(flags, 2, 1));
  if (!(flags & 1))
    say(u->c, NOTE, "%s registers context %u without CONTEXT_REGISTRATION_FLAG_KMD: Linux always sets it", uc_name(u), id);
  bool has = false;
  for (int i = 0; i < u->slots_there; i++) has |= u->slots[i].class == class && (mask >> u->slots[i].logical & 1);
  if (!has) return asked_no(a, E_ENGINE, "words 3 and 4 say class %u, logical engines %x, and this GuC has none of them", class, mask);
  const u32 width = parallel ? w[10] : 1;
  if (!parallel && (w[5] | w[6] | w[7] | w[8] | w[9]) != 0)
    say(u->c, NOTE, "%s registers context %u with a work queue (words 5 to 9): one LRC has none, and it isn't read",
        uc_name(u), id);
  if (parallel && (w[6] != 0 || w[8] != 0 || w[9] == 0 || w[9] % 4 != 0 || w[9] > 64 * KIB || w[5] % 4 != 0))
    return asked_no(a, E_PARAMETER, "its work queue is %u bytes at %08x%08x, its descriptor at %08x%08x: in the GGTT, "
                    "whole words (Linux: 1024 bytes, WQ_SIZE)", w[9], w[8], w[7], w[6], w[5]);
  // (Until it's told its own: Linux's defaults, xe_exec_queue.c, which GuC's are taken to be.)
  struct ctx x = {.id = id, .class = (u8)class, .mask = mask, .width = width, .kernel = flags & 1, .priority = 2,
                  .quantum = 1000, .preemption = 640000, .slot = -1};
  x.lrc[0] = (u64)w[parallel ? 12 : 11] << 32 | w[parallel ? 11 : 10];
  for (u32 i = 1; i < width; i++) x.lrc[i] = (u64)w[14 + (i - 1) * 2] << 32 | w[13 + (i - 1) * 2];
  for (u32 i = 0; i < width; i++)
    if (!descriptor_right(a, x.lrc[i], (int)i)) return;
  if (parallel) {
    x.wq_desc = w[5], x.wq_base = w[7], x.wq_size = w[9];
    u32 desc[4];
    if (!ggtt_read(u->c, x.wq_desc, desc, sizeof desc, uc_name(u)) || !ggtt_read(u->c, x.wq_base + x.wq_size - 4, desc, 0, ""))
      return asked_no(a, E_GGTT, "its work queue's descriptor isn't in the GGTT");
    if (desc[3] != 1)
      say(u->c, WRONG, "%s registers parallel context %u, whose work queue's status is %u: it's to be 1 (WQ_STATUS_ACTIVE, "
          "xe_guc_submit.c register_exec_queue), and nothing is taken from it", uc_name(u), id, desc[3]);
    x.wq_head = desc[0] % x.wq_size;
  }
  struct ctx *p = malloc(sizeof *p);
  *p = x;
  p->prev = NULL, p->next = u->registered;
  if (u->registered != NULL) u->registered->prev = p;
  u->registered = p;
  u->ctx[id] = p;
  u->contexts++;
  asked_ok(a, 0);
}

static void policies(const struct asked *a) {
  struct uc *u = a->u;
  if (a->n < 2 || a->n % 2 != 0) return asked_no(a, E_PARAMETER, "it's %u words: the context, then {key, value} pairs", a->n);
  struct ctx *x = context(u, a->w[1]);
  if (x == NULL) return asked_no(a, E_NOT_REGISTERED, "word 1 is context %u, which isn't registered", a->w[1]);
  for (u32 i = 2; i < a->n; i += 2) {
    const u32 key = a->w[i] >> 16, len = a->w[i] & 0xffff, v = a->w[i + 1];
    if (len != 1) return asked_no(a, E_MALFORMED_KLV, "word %u is %08x: each policy is one word", i, a->w[i]);
    switch (key) {
    case QUANTUM: x->quantum = v; break;
    case PREEMPTION: x->preemption = v; break;
    case PRIORITY:
      if (v > 3) return asked_no(a, E_PARAMETER, "word %u is priority %u: 0 (KMD high) to 3 (normal)", i + 1, v);
      x->priority = v;
      break;
    case TO_IDLE:
    case SLPM_FREQUENCY: break;
    default: return asked_no(a, E_UNKNOWN_KEY, "word %u's key is %x: the policies are 2001 to 2005 (abi/guc_klvs_abi.h)", i, key);
    }
  }
  x->told_policies = true;
  asked_ok(a, 0);
  // (A shorter preemption's timeout while it's taken off counts at once.)
  const u32 id = x->id;
  if (x->slot >= 0 && x->preemption != 0) preemption_over(u, id);
  run_schedule(u);
}

static void mode_set(const struct asked *a) {
  struct uc *u = a->u;
  if (!asked_words(a, 3, 3)) return;
  struct ctx *x = context(u, a->w[1]);
  if (x == NULL) return asked_no(a, E_NOT_REGISTERED, "word 1 is context %u, which isn't registered", a->w[1]);
  if (a->w[2] > 1) return asked_no(a, E_PARAMETER, "word 2 is %u: 1 switches its scheduling on, 0 off", a->w[2]);
  if (x->changing)
    return asked_no(a, 0x90, "context %u's scheduling is being changed already: wait for its MODE_DONE (1002)", x->id);
  const bool on = a->w[2] == 1;
  if (x->on == on) {
    say(u->c, UNKNOWN, "%s's context %u has its scheduling switched %s, which it is already: it says it's done", uc_name(u),
        x->id, on ? "on" : "off");
    asked_ok(a, 0);
    return mode_done(u, x->id, a->w[2]);
  }
  if (on && !x->told_policies)
    say(u->c, NOTE, "%s's context %u is switched on without its policies (100b): GuC's own are used (Linux sends them "
        "after registering: xe_guc_submit.c init_policies)", uc_name(u), x->id);
  asked_ok(a, 0);
  x->on = on;
  if (on) {
    // (Switched on, it runs what it has: a context's first submission is by this, xe_guc_submit.c submit_exec_queue.)
    x->ready = true;
    x->waited = now_ns(u->c);
    mode_done(u, x->id, 1);
    run_schedule(u);
    return;
  }
  x->ready = false;
  if (x->slot < 0) return mode_done(u, x->id, 0);
  x->changing = true;
  x->done_when_off = true;
  take_off(u, x);
}

static void submit(const struct asked *a) {
  struct uc *u = a->u;
  if (!asked_words(a, 2, 2)) return;
  struct ctx *x = context(u, a->w[1]);
  if (x == NULL) return asked_no(a, E_NOT_REGISTERED, "word 1 is context %u, which isn't registered", a->w[1]);
  if (!x->on) return asked_no(a, E_INVALID_STATE, "context %u is given work, and its scheduling isn't on (1001 1)", x->id);
  if (x->banned) {
    say(u->c, NOTE, "%s's context %u is given work after it was reset: it doesn't run again", uc_name(u), x->id);
    return asked_ok(a, 0);
  }
  asked_ok(a, 0);
  if (!x->ready) x->waited = now_ns(u->c);
  x->ready = true;
  // On its engines it only sees its tails move; else it waits for them.
  if (x->slot >= 0) {
    const struct slot *s = &u->slots[x->slot];
    if (!s->leaving) {
      work_items(u, x);
      for (u32 i = 0; i < x->width; i++) {
        const struct slot *o = nth(u, s, i);
        if (o != NULL && o->on == x) engine_look(u->c, o->e);
      }
      return;
    }
  }
  run_schedule(u);
}

static void deregister(const struct asked *a) {
  struct uc *u = a->u;
  if (!asked_words(a, 2, 2)) return;
  struct ctx *x = context(u, a->w[1]);
  if (x == NULL) return asked_no(a, E_NOT_REGISTERED, "word 1 is context %u, which isn't registered", a->w[1]);
  if (x->on || x->changing)
    return asked_no(a, E_CONTEXT_REGISTRATION, "context %u is deregistered while its scheduling is on: it's switched off "
                    "first, and MODE_DONE waited for (xe_guc_submit.c)", x->id);
  asked_ok(a, 0);
  if (x->slot >= 0) {
    x->dereg_when_off = true;
    return take_off(u, x);
  }
  deregistered(u, x);
}

bool run_message(const struct asked *a) {
  switch (a->action) {
  case 0x4502: register_context(a, false); return true;
  case 0x4601: register_context(a, true); return true;
  case 0x100b: policies(a); return true;
  case 0x1001: mode_set(a); return true;
  case 0x1000: submit(a); return true;
  case 0x4503: deregister(a); return true;
  case 0x4602:
  case 0x4603:
    // (A B580 has no class for multi-queue groups: xe_pci.c has none for it, and GuC isn't asked.)
    say(a->u->c, UNKNOWN, "%s is asked about a multi-queue group (%x), which Linux doesn't make on a B580: it's refused as "
        "not supported", uc_name(a->u), a->action);
    asked_no(a, E_UNSUPPORTED, "a B580's engines have no multi-queue groups");
    return true;
  case 0x1005:
  case 0x1006:
  case 0x1007:
    asked_no(a, E_UNKNOWN_ACTION, "%x was GuC 69's: GuC 70 takes a context's policies by 100b", a->action);
    return true;
  default: return false;
  }
}

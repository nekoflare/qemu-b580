// The engines: what GuC gives them, contexts, comes and goes here, and is
// read: the ring from its head to its tail, and the batches it starts, those
// within them, and those within these. engines_image.c has a context's form in
// memory, engines_mi.c the commands every engine has; the others go to
// copy.c and render.c. After Linux's xe (xe_lrc.c, xe_ring_ops.c) and what a
// real B580's contexts look like.
//
// An engine has a context only while that has something to do: when its ring
// is empty the context is saved, as the card does it, and GuC is told. It's
// taken off where the card can be interrupted (MI_ARB_CHECK, a semaphore that
// isn't there yet, between commands that draw, compute or copy, and in the
// ring), and only while MI_ARB_ON_OFF has that on. So a batch that jumps to
// itself for ever and has no such point goes on until GuC resets the engine.
//
// All of them take turns of a part of a millisecond, by the main loop. One
// that waits looks again by a timer, at first soon and then less often.
#include "engines.h"
#include "host.h"
#include "render.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/** How long all engines together go on before others have their turn; and commands between two looks at the clock. */
enum { TURN = 800 * US, A_FEW = 16 };
/** How long one that waits sleeps: at first, and at the most. */
enum { FIRST_LOOK = 4 * US, LAST_LOOK = 200 * US };
/** For the host's card, which wakes this program when it's done: only so that nothing's lost if it didn't. */
enum { HOST_LOOK = 2 * MS };

// ----------------------------------------------------------- what's said

/** Where it reads, and what: "MI_NOOP (00000000) at 7fff00201040 of its batch". */
static void put_where(char *s, size_t room, const struct engine_state *e) {
  const u32 *w = e->words;
  const u32 n = command_length(w[0]);
  size_t k = (size_t)snprintf(s, room, "%s (", command_name(w[0]));
  for (u32 i = 0; (i < n || i == 0) && i < 6 && k < room; i++)
    k += (size_t)snprintf(s + k, room - k, i == 0 ? "%08x" : " %08x", w[i]);
  if (k < room) k += (size_t)snprintf(s + k, room - k, n > 6 ? " ...)" : ")");
  if (k >= room) return;
  if (e->depth == 0) snprintf(s + k, room - k, " at %x of its ring", (u32)e->command_at);
  else
    snprintf(s + k, room - k, " at %llx of its batch%s%s", (unsigned long long)e->command_at,
             e->batch[e->depth - 1].ggtt ? " by the GGTT" : "", e->depth > 1 ? ", within another" : "");
}
/** What came before it, the last first. */
static void put_before(char *s, size_t room, const struct engine_state *e) {
  size_t k = 0;
  s[0] = 0;
  // (The last is the one it's at.)
  for (u32 i = 2; i <= REMEMBERED && i <= e->remembered && i <= 6 && k < room; i++) {
    const struct done *d = &e->done[(e->remembered - i) % REMEMBERED];
    k += (size_t)snprintf(s + k, room - k, k == 0 ? "; before it %s" : ", %s", command_name(d->first));
    if (d->times > 1 && k < room) k += (size_t)snprintf(s + k, room - k, " %u times", d->times);
  }
}
void engine_say(struct card *c, struct engine_state *e, enum kind kind, const char *fmt, ...) {
  if (kind == NOTE && !c->o.verbose) return;
  char what[256], where[200], before[160];
  va_list args;
  va_start(args, fmt);
  vsnprintf(what, sizeof what, fmt, args);
  va_end(args);
  put_where(where, sizeof where, e);
  put_before(before, sizeof before, e);
  say(c, kind, "%s: %s %s%s", e->info->name, where, what, kind == WRONG ? before : "");
  explain(c, fmt);
}

void engine_fault(struct card *c, enum engine id, u64 va, bool write, const char *why) {
  struct engine_state *e = state_of(c, id);
  if (!e->by_ports) return guc_fault(c, id, va, write, why);
  e->faulted = true;
  guc_page_fault(c, id, e->space.asid, va, write);
}
/** A catastrophic error: the context is done for, and GuC is told. (RING_RESET_CTL's bit 2: i915's RESET_CTL_CAT_ERROR.) */
static void lost(struct card *c, struct engine_state *e) {
  own_set(c, e, 0xd0, own(c, e, 0xd0) | 4);
  guc_context_error(c, e->id, e->descriptor);
}
void engine_fault_over(struct card *c, enum engine id, bool failed) {
  struct engine_state *e = state_of(c, id);
  if (!e->faulted) return;
  e->faulted = false;
  if (failed) return lost(c, e);
  e->stuck = false;
  engines_wake(c);
}

/** It stands where it is, its registers with it, until GuC resets it. */
static enum result stands(struct card *c, struct engine_state *e, u64 va, bool write, const char *why) {
  e->stuck = true;
  engine_show(c, e);
  if (!e->by_ports) guc_fault(c, e->id, va, write, why);
  // (What the GGTT doesn't have nobody can put there: that's no page fault. A command it can't carry out only hangs it, as guc_run.c has it.)
  else if (strstr(why, "command") == NULL && strstr(why, "tail") == NULL) lost(c, e);
  return FAULTED;
}
enum result engine_lost(struct card *c, struct engine_state *e, struct place to, bool write, const char *what) {
  char space[48] = "the GGTT";
  if (!to.ggtt) snprintf(space, sizeof space, "its address space (ASID %u)", e->space.asid);
  engine_say(c, e, WRONG, "%s %llx for %s, where %s has nothing%s: the context is done for", write ? "writes" : "reads",
             (unsigned long long)to.at, what, space, write ? ", or nothing that may be written" : "");
  if (e->by_ports && !to.ggtt) {
    e->stuck = true;
    engine_show(c, e);
    engine_fault(c, e->id, to.at, write, "");
    return FAULTED;
  }
  return stands(c, e, to.at, write, "an address that isn't mapped");
}
enum result engine_bad(struct card *c, struct engine_state *e, const char *fmt, ...) {
  char what[256];
  va_list args;
  va_start(args, fmt);
  vsnprintf(what, sizeof what, fmt, args);
  va_end(args);
  engine_say(c, e, WRONG, "%s: the engine hangs there", what);
  explain(c, fmt);
  // RING_EIR's bit 0, and GT_CS_MASTER_ERROR_INTERRUPT.
  own_set(c, e, 0xb0, own(c, e, 0xb0) | 1);
  own_set(c, e, 0xb8, 1);
  irq_raise(c, (enum source)e->id, BIT(3));
  return stands(c, e, 0, false, "a command it can't carry out");
}

// --------------------------------------------------------------- memory

void engine_forget_views(struct engine_state *e) { e->reads_ring.good = e->reads_batch.good = false; }

bool engine_read(struct card *c, struct engine_state *e, struct place from, void *to, u32 n, const char *what) {
  if (from.ggtt) {
    if (ggtt_read(c, (u32)from.at, to, n, e->info->name)) return true;
  } else {
    if (!e->has_space) {
      engine_bad(c, e, "reads %llx for %s of the context's own space, and it has none: its descriptor's bit 8 is off",
                 (unsigned long long)from.at, what);
      return false;
    }
    if (space_read(c, &e->space, from.at, to, n, e->info->name, &from.at)) return true;
  }
  engine_lost(c, e, from, false, what);
  return false;
}
bool engine_write(struct card *c, struct engine_state *e, struct place to, const void *from, u32 n, const char *what) {
  // Into what it's about to read?
  if (e->depth > 0 && e->reads_ahead && to.ggtt == e->batch[e->depth - 1].ggtt) {
    const u64 at = e->batch[e->depth - 1].at;
    if (to.at < at + 512 && to.at + n > at) {
      const u64 a = to.at > at ? to.at : at, b = to.at + n < at + 512 ? to.at + n : at + 512;
      e->stale_from = e->stale_to == 0 || a < e->stale_from ? a : e->stale_from;
      e->stale_to = b > e->stale_to ? b : e->stale_to;
    }
  }
  if (to.ggtt) {
    if (ggtt_write(c, (u32)to.at, from, n, e->info->name)) return true;
  } else {
    if (!e->has_space) {
      engine_bad(c, e, "writes %llx for %s in the context's own space, and it has none: its descriptor's bit 8 is off",
                 (unsigned long long)to.at, what);
      return false;
    }
    if (space_write(c, &e->space, to.at, from, n, e->info->name, &to.at)) return true;
  }
  engine_lost(c, e, to, true, what);
  return false;
}

/** The next n words of the ring, `skip` words on; false: they aren't there. */
static bool ring_words(struct card *c, struct engine_state *e, u32 skip, u32 *to, u32 n) {
  u32 at = (e->head + skip * 4) % e->ring_size;
  while (n > 0) {
    struct view *v = &e->reads_ring;
    if (!v->good || at - (u32)v->from >= PAGE) {
      const u32 page = e->ring + (at & ~(PAGE - 1));
      const u8 *p = ggtt_page(c, page, false, e->info->name);
      if (p == NULL) return engine_lost(c, e, (struct place){page, true}, false, "its ring"), false;
      *v = (struct view){true, true, at & ~(PAGE - 1), PAGE, p};
    }
    const u32 in = at % PAGE, part = n * 4 < PAGE - in ? n * 4 : PAGE - in;
    memcpy(to, v->bytes + in, part);
    to += part / 4;
    n -= part / 4;
    at = (at + part) % e->ring_size;
  }
  return true;
}
static bool batch_words(struct card *c, struct engine_state *e, u32 skip, u32 *to, u32 n) {
  const struct place *b = &e->batch[e->depth - 1];
  u64 at = b->at + skip * 4;
  while (n > 0) {
    struct view *v = &e->reads_batch;
    if (!v->good || v->ggtt != b->ggtt || at < v->from || at - v->from >= v->size) {
      u64 left = PAGE;
      const u64 page = at & ~(u64)(PAGE - 1);
      const u8 *p = b->ggtt ? ggtt_page(c, (u32)page, false, e->info->name)
                            : space_at(c, &e->space, page, &left, NULL, false, e->info->name);
      if (p == NULL) return engine_lost(c, e, (struct place){at, b->ggtt}, false, "its batch"), false;
      *v = (struct view){true, b->ggtt, page, left, p};
    }
    const u64 in = at - v->from, there = v->size - in, part = n * 4 < there ? n * 4 : there;
    memcpy(to, v->bytes + in, part);
    to += part / 4;
    n -= (u32)part / 4;
    at += part;
  }
  return true;
}

// ----------------------------------------------------------- its registers

u64 engine_clock(struct card *c, const struct engine_state *e) {
  return e->descriptor == 0 ? e->clock : e->clock + gt_ticks(c) - e->since;
}

void engine_show(struct card *c, struct engine_state *e) {
  const struct place now = e->depth > 0 ? e->batch[e->depth - 1] : (struct place){e->ring + e->head, true};
  own_set(c, e, 0x30, e->tail);
  own_set(c, e, 0x34, e->wraps << 21 | e->head);
  own_set(c, e, 0x74, (u32)now.at);
  own_set(c, e, 0x5c, (u32)(now.at >> 32));
  own_set(c, e, 0x78, (u32)now.at);
  own_set(c, e, 0x60, (u32)(now.at >> 32));
  if (e->depth > 0) {
    own_set(c, e, 0x140, (u32)now.at | 1);
    own_set(c, e, 0x168, (u32)(now.at >> 32));
    own_set(c, e, 0x110, now.ggtt ? 0 : BIT(5));
    own_set(c, e, 0x154, (u32)(now.at - own(c, e, 0x150)));
  } else {
    own_set(c, e, 0x140, own(c, e, 0x140) & ~1u);
  }
  // (Bit 7 as xe_execlist.c has it: something runs, or is about to.)
  own_set(c, e, 0x234, e->descriptor != 0 ? BIT(7) | 1 : 0);
  own_set(c, e, 0x238, (u32)(e->descriptor >> 32));
  own_set(c, e, 0x240, e->lrca);
  own_set(c, e, 0x6c, e->descriptor != 0 ? ONES - 1 : ONES);
  const u64 clock = engine_clock(c, e);
  own_set(c, e, 0x3a8, (u32)clock);
  own_set(c, e, 0x3ac, (u32)(clock >> 32));
}

// ------------------------------------------------------------ one command

enum result engine_wait(struct card *c, struct engine_state *e) {
  e->pause = LOOKS_AGAIN;
  return MORE;
}

static void remember(struct engine_state *e, u64 at, u32 first) {
  struct done *last = &e->done[(e->remembered - 1) % REMEMBERED];
  if (e->remembered > 0 && last->first >> 16 == first >> 16) {
    last->times++;
    last->at = at;
    return;
  }
  e->done[e->remembered++ % REMEMBERED] = (struct done){at, first, 1};
}

/** Carries out the next command. MORE: it isn't through, or waits, and is the next one again. */
static enum result one_command(struct card *c, struct engine_state *e) {
  u32 *const w = e->words;
  const bool in_ring = e->depth == 0;
  struct place *const b = in_ring ? NULL : &e->batch[e->depth - 1];
  const int depth = e->depth;
  const u32 head = e->head, wraps = e->wraps;
  const u64 before = in_ring ? 0 : b->at;
  e->command_at = in_ring ? head : before;
  if (!(in_ring ? ring_words(c, e, 0, w, 1) : batch_words(c, e, 0, w, 1))) return FAULTED;
  const u32 first = w[0], n = command_length(first), client = first >> 29;
  if (n == 0 || n > WORDS) return remember(e, e->command_at, first), engine_bad(c, e, "is no command");
  if (in_ring && n * 4 > (e->tail - head + e->ring_size) % e->ring_size) {
    memset(w + 1, 0, 20);
    return remember(e, e->command_at, first),
           engine_bad(c, e, "has %u words, and the ring ends before that: its tail is %x", n, e->tail);
  }
  if (n > 1 && !(in_ring ? ring_words(c, e, 1, w + 1, n - 1) : batch_words(c, e, 1, w + 1, n - 1))) return FAULTED;
  if (!in_ring && before < e->stale_to && before + n * 4 > e->stale_from) {
    engine_say(c, e, WRONG,
               "was written by the batch it's in, just before: the engine reads ahead, and may carry out what was "
               "there (MI_ARB_CHECK's bits 8 and 0 "
               "keep it from that)");
    e->stale_from = e->stale_to = 0;
  }
  // (Not once more each time it looks again.)
  if (!e->midway && e->pause_ns == 0) remember(e, e->command_at, first);

  // It goes on after it, unless it says otherwise.
  if (in_ring) {
    e->head = (head + n * 4) % e->ring_size;
    if (e->head < head) e->wraps = (wraps + 1) & 0x7ff;
  } else b->at += n * 4;
  own_set(c, e, 0x68, first);

  const u32 op = FIELD(first, 28, 23);
  enum result r;
  if (e->passes && !(client == 0 && (op == 0x01 || op == 0x0a || op == 0x31))) {
    r = DONE;
  } else if (client == 0) {
    e->idle_commands++;
    r = mi_command(c, e, w, n);
  } else if (first >> 16 == 0x7a00) {
    e->idle_commands++;
    r = pipe_control(c, e, w, n);
  } else if (first >> 16 == 0x6109 && !is_media(e)) {
    if (n != 3) r = engine_bad(c, e, "has %u words: it's 3", n);
    else r = DONE, memcpy(e->fence, w + 1, sizeof e->fence), host_heard(c, e, w, n);
  } else {
    const struct job j = {e->id, e->info->name, e->space, privileged(e)};
    e->idle_commands = 0;
    e->point = true;
    if (client == 2 && is_copy(e)) r = copy_command(c, &j, w, n);
    else if ((client == 3 || client == 4 || client == 5) && (is_render(e) || is_compute(e)))
      r = render_command(c, &j, w, n);
    else if (is_media(e) && client == 3 && FIELD(first, 28, 27) <= 2) {
      engine_say(c, e, UNKNOWN, "isn't carried out: video isn't decoded or encoded here");
      r = DONE;
    } else r = engine_bad(c, e, "is no command of this engine's");
    if (r == FAULTED && !e->stuck) stands(c, e, 0, false, "a command that failed");
    // (But what's drawn or dispatched is.)
    if (r == DONE && client == 3 && first >> 24 != 0x7b && first >> 16 != 0x7208) host_heard(c, e, w, n);
    else if (r == DONE) host_not(c);
  }
  // (One that waits hasn't done anything, and may be begun again on its context's next turn on the engine; a draw may not.)
  e->midway = r == MORE && e->pause == GOES_ON;
  // (After a page fault that's answered it's carried out again, all of it.)
  if (r == MORE || (r == FAULTED && e->faulted)) {
    e->head = head;
    e->wraps = wraps;
    e->depth = depth;
    if (b != NULL) b->at = before;
  }
  if (r != MORE) e->progress = 0;
  return r;
}

// ------------------------------------------------------------- its context

static void let_go(struct card *c, struct engine_state *e) {
  if (c->recorder != NULL) record_leave(c, e);
  host_stop(c, e);
  e->hosted = 0;
  e->descriptor = 0;
  e->stuck = e->faulted = e->leaves = e->restoring = false;
  e->pause = GOES_ON;
  e->depth = 0;
  e->progress = 0;
  e->midway = false;
  engine_forget_views(e);
}
/** It's saved, and the engine is free. */
static void put_away(struct card *c, struct engine_state *e) {
  image_save(c, e);
  if (c->o.trace)
    trace(c, "%s lets go of the context at %08x, at %x of its ring%s", e->info->name, e->lrca, e->head,
          e->depth > 0 ? ", in a batch" : "");
  // (engine_clock() is the context's no more.)
  e->clock = engine_clock(c, e);
  let_go(c, e);
  engine_show(c, e);
}

/** What runs whenever a context is put on an engine: all of it now. Linux's store a number, or load a register again.
 */
bool engine_run_now(struct card *c, struct engine_state *e, u32 ggtt, u32 n) {
  const int depth = e->depth;
  const struct place was = e->batch[0], two = e->batch[1], three = e->batch[2];
  const bool passes = e->passes, ahead = e->reads_ahead;
  e->depth = 1;
  e->batch[0] = (struct place){ggtt, true};
  e->passes = false;
  e->reads_ahead = true;
  e->restoring = true;
  engine_forget_views(e);
  u32 left = 4096;
  while (e->depth > 0 && !e->stuck && (n == 0 || e->batch[e->depth - 1].at < (u64)ggtt + n * 4)) {
    if (--left == 0) {
      engine_bad(c, e, "is of what runs whenever the context is put on an engine, and that doesn't end");
      break;
    }
    if (one_command(c, e) == FAULTED) break;
  }
  if (e->stuck) return false;
  e->pause = GOES_ON;
  e->pause_ns = 0;
  e->restoring = false;
  e->depth = depth;
  e->batch[0] = was, e->batch[1] = two, e->batch[2] = three;
  e->passes = passes, e->reads_ahead = ahead;
  e->reads_batch.good = false;
  return true;
}

static bool put_on(struct card *c, struct engine_state *e, u64 descriptor) {
  let_go(c, e);
  e->descriptor = descriptor;
  e->lrca = (u32)descriptor & ~(PAGE - 1);
  e->arbitrates = true;
  e->pause_ns = 0;
  e->here_since = now_ns(c);
  e->idle_commands = 0;
  e->remembered = 0;
  e->stale_from = e->stale_to = 0;
  e->ring_size = PAGE;
  e->head = e->tail = 0;
  if (!image_load(c, e)) {
    stands(c, e, e->lrca, false, "a context that can't be loaded");
    return false;
  }
  if (is_compute(e) && !(peek(c, 0x14800) & 1))
    say(c, WRONG,
        "%s is given a context, and RCU_MODE (14800) has compute engines switched off (bit 0): on the card nothing "
        "would run",
        e->info->name);
  // INDIRECT_CTX: an address, and 64 bytes of commands so many times; BB_PER_CTX_PTR: a batch, if bit 0 is on.
  const u32 indirect = own(c, e, 0x1c4), batch = own(c, e, 0x1c0);
  if ((indirect & 63) != 0 && !engine_run_now(c, e, indirect & ~63u, (indirect & 63) * 16)) return false;
  if ((batch & 1) && !engine_run_now(c, e, batch & ~(PAGE - 1), 0)) return false;
  engine_show(c, e);
  if (c->o.trace)
    trace(c, "%s goes on with the context at %08x, from %x to %x of its ring", e->info->name, e->lrca, e->head,
          e->tail);
  return true;
}

// ----------------------------------------------------------------- turns

/** Its ring is empty, or it's at a point where it may be taken off. */
static void leaves_now(struct card *c, struct engine_state *e, bool idle) {
  const bool asked = e->leaves;
  const u64 descriptor = e->descriptor;
  put_away(c, e);
  if (e->by_ports) return engine_ports_next(c, e, descriptor, asked);
  if (asked) guc_off(c, e->id);
  else if (idle) {
    e->rests = descriptor;
    guc_idle(c, e->id);
  }
}

/** One engine's turn, until then. Whether it has more to do at once. */
static bool turn(struct card *c, struct engine_state *e, u64 until) {
  engine_forget_views(e);
  // (What was on it is stopped, and the host's card isn't rid of it yet.)
  if (host_ending(c, e->id) && !host_ended(c)) {
    e->pause = LOOKS_AGAIN;
    e->until = now_ns(c) + LAST_LOOK;
    return false;
  }
  for (u32 n = 1;; n++) {
    if (e->descriptor == 0 || e->stuck) return false;
    // (What the host's card is at has to be done first.)
    const bool there = host_busy(c, e);
    if (e->leaves && e->arbitrates && !e->midway && !there && (e->point || e->depth == 0)) return leaves_now(c, e, false), false;
    if (e->depth == 0 && e->head == e->tail) return leaves_now(c, e, true), false;
    e->point = false;
    const enum result r = one_command(c, e);
    if (c->recorder != NULL) record_look(c, e);
    if (r == FAULTED) return false;
    if (e->pause != GOES_ON) {
      // Until it's as it's wanted, or, for one that only goes round: a tenth of the time.
      if (e->pause_ns == 0) e->waits_since = now_ns(c);
      e->pause_ns = e->pause == TURNS_ROUND ? (u64)LAST_LOOK : e->pause_ns == 0 ? (u64)FIRST_LOOK : e->pause_ns * 2;
      if (e->pause_ns > LAST_LOOK) e->pause_ns = LAST_LOOK;
      if (host_waits(c, e)) e->pause_ns = HOST_LOOK;
      e->until = now_ns(c) + e->pause_ns;
      if (e->leaves && e->arbitrates && e->point) continue;
      engine_show(c, e);
      return false;
    }
    e->pause_ns = 0;
    // (After what's no MI command always: a copy may have taken all of it.)
    if ((r == MORE || e->idle_commands == 0 || n % A_FEW == 0) && now_ns(c) >= until) {
      engine_show(c, e);
      return true;
    }
  }
}

static void woken(struct card *c, void *arg) { c->engines->woken = false; }
/** The main loop comes round in so many ns at the latest. */
static void wake_in(struct card *c, u64 ns) {
  struct engines *all = c->engines;
  const u64 at = now_ns(c) + ns;
  // (One that's due by now is about to go, and wakes nobody after this.)
  if (all->woken && all->wake_at <= at && all->wake_at > at - ns) return;
  if (all->woken) never(c, woken, NULL);
  all->woken = true;
  all->wake_at = at;
  later(c, ns, woken, NULL);
}
void engines_wake(struct card *c) { wake_in(c, 0); }

static bool runs(struct engine_state *e) { return e->descriptor != 0 && !e->stuck && !e->halted; }
bool engines_host_woke(struct card *c) {
  bool any = false;
  for (enum engine id = 0; id < ENGINES; id++) {
    struct engine_state *e = state_of(c, id);
    if (runs(e) && host_waits(c, e)) e->until = 0, any = true;
  }
  return any;
}
static bool work(struct card *c) {
  if (c->stopped) return false;
  u32 n = 0;
  for (enum engine id = 0; id < ENGINES; id++) {
    struct engine_state *e = state_of(c, id);
    if (e->rests == 0 || e->descriptor != 0 || !e->leaves) continue;
    e->rests = 0;
    e->leaves = false;
    guc_off(c, id);
  }
  for (enum engine id = 0; id < ENGINES; id++) n += runs(state_of(c, id));
  if (n == 0) return false;
  bool more = false;
  u64 now = now_ns(c), next = ~0ull;
  for (enum engine id = 0; id < ENGINES; id++) {
    struct engine_state *e = state_of(c, id);
    if (!runs(e)) continue;
    if (e->pause != GOES_ON && e->until > now && !(e->leaves && e->arbitrates && e->point)) {
      if (e->until < next) next = e->until;
      continue;
    }
    e->pause = GOES_ON;
    more |= turn(c, e, now + TURN / n);
    if (runs(e) && e->pause != GOES_ON && e->until < next) next = e->until;
    now = now_ns(c);
  }
  if (!more && next != ~0ull) wake_in(c, next > now ? next - now : 0);
  return more;
}

// ------------------------------------------------------------- who calls

void engine_give(struct card *c, struct engine_state *e, u64 descriptor, bool by_ports) {
  if (e->descriptor != 0 && !e->stuck) {
    // The same again: only its tail is new.
    if ((u32)e->descriptor >> 12 == (u32)descriptor >> 12) return engine_look(c, e->id);
    put_away(c, e);
  }
  e->by_ports = by_ports;
  e->rests = 0;
  gt_check_engine(c, e->id);
  put_on(c, e, descriptor);
  engines_wake(c);
}
void engine_run(struct card *c, enum engine id, u64 descriptor) { engine_give(c, state_of(c, id), descriptor, false); }
void engine_look(struct card *c, enum engine id) {
  struct engine_state *e = state_of(c, id);
  if (e->descriptor == 0 && e->rests != 0) return engine_give(c, e, e->rests, false);
  if (e->descriptor == 0 || e->stuck) return;
  if (!image_tail(c, e)) stands(c, e, e->lrca, false, "a tail that makes no sense");
  engines_wake(c);
}
void engine_take_off(struct card *c, enum engine id) {
  struct engine_state *e = state_of(c, id);
  if (e->descriptor == 0 && e->rests == 0) return;
  e->leaves = true;
  engines_wake(c);
}
void engine_kill(struct card *c, enum engine id) {
  struct engine_state *e = state_of(c, id);
  if (e->descriptor != 0 && !e->stuck) {
    // What it was at is the driver's best hint of why it hangs.
    const unsigned long long ms = (now_ns(c) - e->here_since) / MS;
    if (e->remembered == 0)
      say(c, WRONG,
          "%s is stopped by force, %llu ms after it was given the context at %08x, of which it had done nothing yet",
          e->info->name, ms, e->lrca);
    else if (e->pause == LOOKS_AGAIN)
      engine_say(c, e, WRONG, "is where it's stopped by force: for %llu ms it has waited for %x at %llx, where %x is",
                 (unsigned long long)((now_ns(c) - e->waits_since) / MS), e->wait_for, (unsigned long long)e->wait_at,
                 e->wait_is);
    else
      engine_say(c, e, WRONG, "is where it's stopped by force, %llu ms after it was given the context at %08x%s", ms,
                 e->lrca, e->idle_commands > 4096 ? ": it goes round without doing anything" : "");
  }
  render_stop(c, id);
  let_go(c, e);
  e->halted = false;
  memset(e->next, 0, sizeof e->next);
  e->rests = 0;
  // Its own registers are as after a reset, but those GuC sets again.
  const u32 base = e->info->base;
  for (u32 off = 0; off < 0x1000; off += 4) {
    struct reg *r = reg_find(c, base + off);
    if (r != NULL && !(off >= 0x4d0 && off < 0x500)) poke(c, base + off, r->reset);
  }
  engine_show(c, e);
}
u64 engine_running(struct card *c, enum engine id) { return state_of(c, id)->descriptor; }

/**
 * RING_RESET_CTL, as i915's gen8_engine_reset_prepare() uses it, and GuC's own code: bit 0 asks the engine to get ready for a reset, and bit 1
 * says it is. (Bit 2: it met a catastrophic error, lost().)
 */
static u32 reset_asked(struct card *c, struct reg *r, u32 now, u32 old) {
  struct engine_state *e = r->arg;
  e->halted = now & 1;
  if (!e->halted) engines_wake(c);
  engine_show(c, e);
  return (now & ~2u) | (e->halted ? 2 : 0);
}

void engines_new(struct card *c) {
  c->engines = calloc(1, sizeof *c->engines);
  if (c->engines == NULL) bug("no memory");
  for (enum engine id = 0; id < ENGINES; id++) {
    struct engine_state *e = state_of(c, id);
    e->id = id;
    e->info = &ENGINE[id];
    struct reg *r = reg(c, e->info->base + 0xd0, "RING_RESET_CTL", 0, 0xffff);
    r->masked = true;
    r->domain = e->info->domain;
    r->write = reset_asked;
    r->arg = e;
  }
  image_new(c);
  engine_ports_new(c);
  // (copy.c has its pictures by surface.c.)
  surfaces_new();
  work_add(c, work);
}
void engines_reset_of(struct card *c, int gt) {
  for (enum engine id = 0; id < ENGINES; id++) {
    struct engine_state *e = state_of(c, id);
    if ((e->info->domain >= MEDIA) != (gt == 1)) continue;
    if (c->recorder != NULL) record_leave(c, e);
    host_stop(c, e);
    const struct engine_info *const info = e->info;
    memset(e, 0, sizeof *e);
    e->id = id;
    e->info = info;
  }
}
void engines_reset(struct card *c) {
  engines_reset_of(c, 0);
  engines_reset_of(c, 1);
}

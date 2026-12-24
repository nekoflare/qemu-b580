// DSB, three for each pipe: an engine that writes registers from a list in
// memory (intel_dsb.c), so that a driver's flips and color tables are written
// at the right line without its CPU. An instruction has two words: what's
// written, or waited for; and above it (31:24) what's to be done, and with
// which register.
#include "display.h"
#include <stdlib.h>

enum { DSBS = 3, SLICE = 2048 };
/** Registers, from 0x70b00 + pipe * 0x1000 + number * 0x100 on. */
enum { HEAD = 0, TAIL = 4, CTRL = 8, MMIOCTRL = 0xc, POLLFUNC = 0x10, POLLMASK = 0x1c, STATUS = 0x24, INTERRUPT = 0x28, CURRENT = 0x2c, CHICKEN = 0xf0 };
enum { WAIT_FOR_BLANK = 1 << 28, WAIT_FOR_LINE = 1 << 27, HALT = 1 << 16, BUSY = 1 };
/** DSB_INTERRUPT: what happened, and 16 further up whether that's told. */
enum { PROGRAM = 1 << 0, POLL_FAILED = 1 << 1, GTT_FAULT = 1 << 3, STATES = 0x3f };

struct dsb {
  struct pipe *p;
  int i;
  char name[16];
  u32 at;
  bool busy;
  /** What it does next: an instruction's address in the GGTT. */
  u32 next;
  /** Vblanks it waits for. */
  u32 blanks;
  u32 polls;
  /** Words that are still to go to one register, and which. */
  u32 words, to;
  /** The line it waited for has come: however late this program was to see it, it's that line. */
  bool line_came;
};
static struct dsb all[PIPES][DSBS];

static void run(struct card *c, void *arg);
static void raise(struct card *c, struct dsb *d, u32 what) {
  struct reg *r = reg_find(c, d->at + INTERRUPT);
  r->value |= what;
  if (r->value >> 16 & what) happened(c, &c->display->of_pipe[d->p->i], 1u << (13 + d->i));
}
static void stop(struct card *c, struct dsb *d) {
  never(c, run, d);
  d->busy = false;
  d->blanks = d->words = 0;
}
static void fail(struct card *c, struct dsb *d, u32 what) {
  stop(c, d);
  raise(c, d, what);
}

/** Only these it reaches (intel_dsb.c's introduction: pipe, plane, transcoder and their tables). */
static bool reaches(u32 at) { return (at >= 0x60000 && at < 0x64000) || (at >= 0x68000 && at < 0x80000) || (at >= 0x49000 && at < 0x4c000); }
static void write(struct card *c, struct dsb *d, u32 at, u32 v, u32 bytes) {
  if (!reaches(at)) return say(c, WRONG, "%s writes %x to a register at %x: it only reaches a pipe's, its planes' and its colors'", d->name, v, at);
  if (bytes != 15) {
    u32 mask = 0;
    for (u32 i = 0; i < 4; i++) mask |= bytes >> i & 1 ? 0xffu << (8 * i) : 0;
    const struct reg *r = reg_find(c, at);
    v = (v & mask) | ((r != NULL ? r->value : 0) & ~mask);
  }
  mmio_write(c, at, v);
}

/** One instruction; false: it's to go on later, or not at all. */
static bool step(struct card *c, struct dsb *d) {
  u32 w[2];
  if (!ggtt_read(c, d->next, w, 8, d->name)) return fail(c, d, GTT_FAULT), false;
  const u32 op = w[1] >> 24, at = w[1] & 0xfffff;
  const u32 here = d->next;
  d->next += 8;
  struct pipe *p = d->p;
  switch (op) {
  case 0: return true;
  case 1: write(c, d, at, w[0], FIELD(w[1], 23, 20)); return d->busy;
  case 2:
    later(c, w[0] * US, run, d);
    return false;
  case 3:
  case 5:
  case 6: {
    // A line, or a window of lines that it's to be in, or out of: as PIPEDSL counts.
    if (!p->runs) break;
    const u32 from = w[0] & 0xfffff, to = op == 3 ? from : (w[1] & 0xff) << 12 | w[0] >> 20;
    const u32 now = pipe_line(c, p);
    const bool in = now >= from && now <= to;
    if (in == (op != 6) || d->line_came) {
      d->line_came = false;
      return true;
    }
    d->next = here;
    d->line_came = true;
    later(c, pipe_until(c, p, op == 6 ? to + 1 : from), run, d);
    return false;
  }
  case 4:
    if (!p->runs) break;
    d->blanks = w[0] & 0xfffff;
    return d->blanks == 0;
  case 7: raise(c, d, PROGRAM); return true;
  case 9:
    // As many words as the first says, all to one register: run() takes them.
    d->words = w[0] & 0xffff;
    d->to = at;
    return true;
  case 10: {
    const u32 mask = peek(c, d->at + POLLMASK), func = peek(c, d->at + POLLFUNC);
    if ((mmio_read(c, at) & mask) == (w[0] & mask)) {
      d->polls = 0;
      return true;
    }
    if (d->polls++ >= FIELD(func, 22, 15)) {
      say(c, WRONG, "%s waits for %x to be %x (under %x), and gives up", d->name, at, w[0], mask);
      d->polls = 0;
      return fail(c, d, POLL_FAILED), false;
    }
    d->next = here;
    later(c, (FIELD(func, 30, 23) + 1) * US, run, d);
    return false;
  }
  default:
    say(c, WRONG, "%s meets %08x %08x at %08x of the GGTT, which is no instruction this display knows: it hangs", d->name, w[0], w[1], here);
    return false;
  }
  say(c, WRONG, "%s waits for a line or a vblank, and pipe %c stands still: it waits for ever", d->name, p->name);
  return false;
}
/** Some of the words that go to one register; how many. */
static u32 some_words(struct card *c, struct dsb *d) {
  u32 v[64];
  const u32 n = d->words < COUNT(v) ? d->words : COUNT(v);
  if (d->next + (u64)n * 4 > peek(c, d->at + TAIL) || !ggtt_read(c, d->next, v, n * 4, d->name)) {
    fail(c, d, GTT_FAULT);
    return n;
  }
  d->next += n * 4;
  d->words -= n;
  // (The next instruction is at a multiple of eight.)
  if (d->words == 0) d->next = (d->next + 7) & ~7u;
  for (u32 i = 0; i < n && d->busy; i++) write(c, d, d->to, v[i], 15);
  return n;
}
static void run(struct card *c, void *arg) {
  struct dsb *d = arg;
  // (Some at a time, words counted as instructions are: a guest waits for its answers meanwhile.)
  for (u32 done = 0; done < SLICE && d->busy;) {
    const u32 at = d->next;
    if (d->words > 0) done += some_words(c, d);
    else if (at >= peek(c, d->at + TAIL)) return stop(c, d);
    else if (!step(c, d)) return;
    else done++;
    // (Past the last address there's nothing more, though it counts on from 0.)
    if (d->busy && d->next < at) return stop(c, d);
  }
  if (d->busy) later(c, 1 * US, run, d);
}
void dsb_blank(struct card *c, struct pipe *p) {
  for (int i = 0; i < DSBS; i++) {
    struct dsb *d = &all[p->i][i];
    if (d->busy && d->blanks > 0 && --d->blanks == 0) run(c, d);
  }
}
void dsb_forget(struct card *c, struct pipe *p) {
  for (int i = 0; i < DSBS; i++) stop(c, &all[p->i][i]);
}

// -------------------------------------------------------------- registers

/** The tail's written last, and that starts it, if it's on. */
static u32 tail_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct dsb *d = whose(r);
  r->value = now;
  const u32 ctrl = peek(c, d->at + CTRL);
  if (!(ctrl >> 31) || d->busy) return now;
  d->next = peek(c, d->at + HEAD);
  if ((d->next | now) & 63) say(c, WRONG, "%s's list goes from %08x to %08x: both have to be a multiple of 64", d->name, d->next, now);
  if (d->next >= now) return now;
  d->busy = true;
  d->polls = 0;
  d->line_came = false;
  d->blanks = ctrl & WAIT_FOR_BLANK && d->p->runs ? 1 : 0;
  if (d->blanks == 0) later(c, 1 * US, run, d);
  return now;
}
static u32 ctrl_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct dsb *d = whose(r);
  if (!(now >> 31) || now & HALT) stop(c, d);
  return now & ~(u32)BUSY;
}
static u32 ctrl_read(struct card *c, struct reg *r) { return r->value | (((struct dsb *)whose(r))->busy ? BUSY : 0); }
static u32 current_read(struct card *c, struct reg *r) { return ((struct dsb *)whose(r))->next; }
/** What happened goes by being written. */
static u32 interrupt_write(struct card *c, struct reg *r, u32 now, u32 old) { return (now & ~(u32)STATES) | (old & STATES & ~now); }

void dsb_new(struct card *c, struct pipe *p) {
  const u32 well = PWA << p->i;
  static const struct {
    u32 at;
    const char *name;
  } plain[] = {{HEAD, "HEAD"}, {MMIOCTRL, "MMIOCTRL"}, {POLLFUNC, "POLLFUNC"}, {0x14, "DEBUG"}, {POLLMASK, "POLLMASK"}, {STATUS, "STATUS"},
               {0x30, "RM_TIMEOUT"}, {0x34, "RMTIMEOUTREG_CAPTURE"}, {0x38, "PMCTRL"}, {0x3c, "PMCTRL_2"}, {0x40, "PF_LN_LOWER"},
               {0x44, "PF_LN_UPPER"}, {0x48, "BUFRPT_CNT"}, {CHICKEN, "CHICKEN"}};
  for (int i = 0; i < DSBS; i++) {
    struct dsb *d = &all[p->i][i];
    *d = (struct dsb){.p = p, .i = i, .at = 0x70b00 + (u32)p->i * 0x1000 + (u32)i * 0x100};
    const char *name = named("DSB %d%c", i, p->name);
    for (u32 k = 0; k < sizeof d->name - 1 && name[k] != 0; k++) d->name[k] = name[k];
    for (u32 k = 0; k < COUNT(plain); k++) dreg(c, d->at + plain[k].at, named("DSB_%s_%d%c", plain[k].name, i, p->name), 0, ONES, well);
    does(dreg(c, d->at + TAIL, named("DSB_TAIL_%d%c", i, p->name), 0, ONES, well), NULL, tail_write, d);
    does(dreg(c, d->at + CTRL, named("DSB_CTRL_%d%c", i, p->name), 0, ONES, well), ctrl_read, ctrl_write, d);
    does(dreg(c, d->at + INTERRUPT, named("DSB_INTERRUPT_%d%c", i, p->name), 0, ONES, well), NULL, interrupt_write, d);
    does(dreg(c, d->at + CURRENT, named("DSB_CURRENT_HEAD_%d%c", i, p->name), 0, 0, well), current_read, NULL, d);
  }
}

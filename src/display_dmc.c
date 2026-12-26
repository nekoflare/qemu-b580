// DMC, the display's microcontrollers: one that puts all of it to sleep and
// wakes it, and one for each pipe. Their programs are taken, and read back as
// they were written (Linux looks: assert_dmc_loaded), but they aren't run: the
// display never sleeps here.
//
// Of what the pipes' programs do one thing is done in their place, their flip
// queue (intel_flipq.c), as Intel's driver for Windows shows its pictures by
// it: a ring of entries in the controller's memory for a plane, from which it
// takes one a frame, when the line comes that the driver set. Linux's entries,
// of later displays, name a DSB. Here an entry is a time, and two times a
// register and what's written there: PLANE_SURF. All that's known of it is
// what that driver was seen to do: pipe A, plane 1's queue; 16 places, and a
// head and tail that count on past them. The time is 0 for the desktop, at
// once; a window that has the plane to itself is shown when it's due, by the
// queue's clock, in us. (The driver adds how long it still is to what it reads
// there. While that stood still at 0, it gave up after two seconds, and
// Windows reset the card: what vkcube did.)
#include "display.h"

enum { RING = 0x90008, ENTRIES = 16, ENTRY_WORDS = 5, COUNTS_TO = 32 };
/** Of pipe A's registers: the queue's control, the lines it's done at, and its head, tail, the head it's at, and its clock. */
enum { FQ_CTRL = 0x5f078, LOWER = 0x5f120, UPPER = 0x5f124, HEAD = 0x5f128, TAIL = 0x5f12c, AT = 0x5f130, CLOCK = 0x5f134 };
enum { ON = 1u << 31, PREEMPT = 1, LINE = 0x1fffff };

static u32 clock_now(struct card *c) { return (u32)(now_ns(c) / US); }
static u32 clock_read(struct card *c, struct reg *r) { return clock_now(c); }

static void flip(struct card *c, void *arg) {
  struct pipe *p = arg;
  const u32 head = peek(c, HEAD) % COUNTS_TO, at = RING + head % ENTRIES * ENTRY_WORDS * 4;
  if (!p->runs || head == peek(c, TAIL)) return;
  const u32 due = peek(c, at);
  if (due != 0 && (i32)(due - clock_now(c)) > 0) return later(c, pipe_until(c, p, peek(c, LOWER) & LINE), flip, p);
  for (u32 i = 0; i < 2; i++) {
    const u32 to = peek(c, at + 4 + i * 8);
    if (to >= 0x70000 && to < 0x71000) mmio_write(c, to, peek(c, at + 8 + i * 8));
    else say(c, WRONG, "pipe A's flip queue writes to %x: that's no register of its planes", to);
  }
  poke(c, HEAD, (head + 1) % COUNTS_TO);
  poke(c, AT, (head + 1) % COUNTS_TO);
  // (One a frame: this one's line has gone by.)
  if (peek(c, HEAD) != peek(c, TAIL)) later(c, pipe_until(c, p, peek(c, LOWER) & LINE), flip, p);
}
/** It's to look at its queue when the line comes, or now if that's gone on already, if there's something in it. */
static u32 queue_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct pipe *p = whose(r);
  r->value = now;
  never(c, flip, p);
  const u32 ctrl = peek(c, FQ_CTRL), lower = peek(c, LOWER);
  if (!p->runs || !(ctrl & ON) || ctrl & PREEMPT || !(lower & ON) || peek(c, HEAD) == peek(c, TAIL)) return now;
  const u32 line = pipe_line(c, p);
  later(c, line >= (lower & LINE) && line <= (peek(c, UPPER) & LINE) ? 0 : pipe_until(c, p, lower & LINE), flip, p);
  return now;
}

bool dmc_loaded(struct card *c) {
  // (Its stack's address, which every program for it sets, and the first word of its memory.)
  return peek(c, 0x8f074) != 0 && peek(c, 0x80000) != 0;
}
void dmc_new(struct card *c) {
  // The main one's memory and registers; then those of pipes A and B; C, D, and all four pipes' registers (0x5f000 + pipe * 0x400).
  dregs(c, 0x80000, 0x10000 / 4, "DMC", 0, 0);
  dregs(c, 0x90000, 0x10000 / 4, "PIPEDMC_AB", 0, 0);
  dregs(c, 0x52000, 0xd000 / 4, "PIPEDMC_CD", 0, 0);
  dregs(c, 0x5f000, 0x1000 / 4, "PIPEDMC", 0, 0);
  dreg(c, 0x45250, "MTL_PIPEDMC_CONTROL", 0, ONES, 0);
  does(reg_find(c, FQ_CTRL), NULL, queue_write, &c->display->pipe[0]);
  does(reg_find(c, TAIL), NULL, queue_write, &c->display->pipe[0]);
  does(reg_find(c, CLOCK), clock_read, NULL, NULL);
}

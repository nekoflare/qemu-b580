// The wire that asks a monitor what it is (DDC, an I2C bus of each HDMI
// port's), by the controller Linux uses (GMBUS), in the time it takes: 100
// kHz, or as GMBUS0 says. The same wires can be moved by hand (GPIO).
#include "display.h"
#include <stdlib.h>

enum { CLEAR = 1u << 31, GO = 1 << 30, IN_USE = 1 << 15, RESTART_WAIT = 1 << 14, READY = 1 << 11, NAK = 1 << 10, BUSY = 1 << 9 };
enum { OVERRIDE = 1 << 6 };
struct bus {
  /** Who listens on the pin GMBUS0 has; NULL: nobody. */
  struct port *port;
  u32 pin;
  bool busy, ready, waits, nak, reads;
  /** Nothing goes on: GMBUS2 says it's ready then, as after a reset. A real one reads 00008800; Intel's driver for Windows waits for it. */
  bool idle;
  /** GMBUS2's bit 15: who reads it as 0 has the controller, and it's 1 until somebody writes a 1 there. Linux doesn't look at it. */
  bool in_use;
  /** A cycle's first bytes, and what's left of it. */
  bool begins;
  int left;
  u32 cycle, data;
  /** By hand: what the two wires were, and where in a byte it is. */
  struct hand {
    bool clock, wire, drives, runs, first, sends, will_send;
    int bits;
    u32 byte;
  } hand[PORTS];
};

static bool has_pin(u32 pin) { return (pin >= 1 && pin <= 5) || (pin >= 9 && pin <= 12); }
static struct port *port_at(struct card *c, u32 pin) {
  // (On a DisplayPort monitor's cable there are no such wires: AUX is all it has.)
  if (monitor_is_dp(c)) return NULL;
  struct port *q = monitor_port(c);
  if (q == NULL) return NULL;
  return pin == (q->i == 0 ? 1u : 8u + (u32)q->i) ? q : NULL;
}
static u64 byte_time(struct card *c) {
  static const u64 us[] = {90, 180, 23, 9};
  return us[FIELD(peek(c, 0xc5100), 10, 8) & 3] * US;
}
/** The controller has something new: an interrupt, if GMBUS4 asks for one of that (ready, waiting, idle, no answer). */
static void news(struct card *c) {
  const struct bus *b = c->display->bus;
  const u32 v = peek(c, 0xc5110);
  if ((v & 1 && b->ready) || (v & 2 && b->waits) || (v & 4 && !b->busy) || (v & 8 && b->nak)) happened(c, &c->display->of_sde, 1 << 23);
}
static void step(struct card *c, void *arg);
static void more(struct card *c, u32 bytes) { later(c, bytes * byte_time(c), step, NULL); }
/** An address has gone over the wire, or up to four bytes. */
static void step(struct card *c, void *arg) {
  struct bus *b = c->display->bus;
  if (b->begins) {
    b->begins = false;
    const u32 at = FIELD(b->cycle, 7, 1);
    bool there = b->port != NULL && port_at(c, b->pin) == b->port;
    // An index is written first, a byte or two (GMBUS5), then the bus starts again.
    const u32 two = peek(c, 0xc5120);
    if (there && (FIELD(b->cycle, 27, 25) & 2 || two >> 31)) {
      there = i2c_start(c, at, false);
      if (there && two >> 31) there = i2c_put(c, (u8)(two >> 8)) && i2c_put(c, (u8)two);
      else if (there) there = i2c_put(c, (u8)(b->cycle >> 8));
    }
    if (there) there = i2c_start(c, at, b->reads);
    if (!there) {
      b->nak = b->idle = true;
      b->busy = false;
      return news(c);
    }
    if (b->left > 0) return more(c, b->left < 4 ? (u32)b->left : 4);
    b->waits = true;
    return news(c);
  }
  const bool goes_on = peek(c, 0xc5100) & OVERRIDE;
  const int n = goes_on || b->left > 4 ? 4 : b->left;
  if (b->reads) {
    b->data = 0;
    for (int i = 0; i < n; i++) b->data |= (u32)i2c_get(c) << (8 * i);
  } else
    for (int i = 0; i < n; i++) i2c_put(c, (u8)(b->data >> (8 * i)));
  b->left -= n;
  // (More than its counter has: it's 256 more each time it's empty, as long as GMBUS0's bit 6 says so.)
  if (goes_on && b->left <= 0) b->left += 256;
  b->ready = b->reads || b->left > 0;
  if (!b->reads && b->left <= 0) b->waits = true;
  news(c);
}
static void stopped(struct card *c, void *arg) {
  struct bus *b = c->display->bus;
  b->busy = b->waits = false;
  b->idle = true;
  news(c);
}

static u32 select_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct bus *b = c->display->bus;
  if (b->busy) say(c, WRONG, "GMBUS0 is written while the bus is busy: end the cycle (GMBUS1, STOP) and wait for GMBUS2's bit 9 to go");
  b->pin = now & 0x1f;
  if (b->pin != 0 && !has_pin(b->pin)) say(c, WRONG, "GMBUS0 chooses pin %u, which this card doesn't have: TC1 to TC4 are 9 to 12", b->pin);
  b->port = port_at(c, b->pin);
  return now;
}
static u32 command_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct bus *b = c->display->bus;
  if (now & CLEAR) {
    never(c, step, NULL);
    never(c, stopped, NULL);
    b->nak = b->ready = b->waits = b->busy = false;
    b->idle = true;
    b->left = 0;
    return now;
  }
  if (!(now & GO)) return now;
  if (b->pin == 0) return say(c, WRONG, "GMBUS1 begins a cycle, and GMBUS0 has chosen no pin"), now;
  // (An end is no beginning: Windows' driver has a cycle that nobody answered end that way.)
  if (b->nak && FIELD(now, 27, 25) == 4) return now;
  if (b->nak) return say(c, WRONG, "GMBUS1 begins a cycle, and that nobody answered the last one isn't cleared (GMBUS1 bit 31): it stays so"), now;
  b->cycle = now;
  if (FIELD(now, 27, 25) == 4) {
    if (b->busy && !b->waits) say(c, WRONG, "GMBUS1 stops in the middle of a cycle: wait for GMBUS2's bit 14 first");
    i2c_stop(c);
    later(c, 20 * US, stopped, NULL);
    return now;
  }
  if (b->busy && !b->waits) say(c, WRONG, "GMBUS1 begins a cycle in the middle of another: wait for GMBUS2's bit 14 first");
  b->busy = b->begins = true;
  b->waits = b->ready = b->idle = false;
  b->reads = now & 1;
  b->left = (int)FIELD(now, 24, 16);
  never(c, step, NULL);
  more(c, FIELD(now, 27, 25) & 2 ? 3 : 1);
  return now;
}
static u32 status_read(struct card *c, struct reg *r) {
  struct bus *b = c->display->bus;
  const u32 v = (b->in_use ? IN_USE : 0) | (b->waits ? RESTART_WAIT : 0) | (b->ready || b->idle ? READY : 0) | (b->nak ? NAK : 0) | (b->busy ? BUSY : 0);
  b->in_use = true;
  return v;
}
static u32 status_write(struct card *c, struct reg *r, u32 now, u32 old) {
  if (now & IN_USE) c->display->bus->in_use = false;
  return old;
}
static u32 data_read(struct card *c, struct reg *r) {
  struct bus *b = c->display->bus;
  if (!b->ready || !b->reads) {
    say(c, WRONG, "GMBUS3 is read before there's anything in it: wait for GMBUS2's bit 11");
    return 0;
  }
  b->ready = false;
  if (b->left > 0) more(c, b->left < 4 ? (u32)b->left : 4);
  else {
    b->waits = true;
    news(c);
  }
  return b->data;
}
static u32 data_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct bus *b = c->display->bus;
  b->data = now;
  if (b->busy && !b->reads && b->ready) {
    b->ready = false;
    more(c, b->left < 4 ? (u32)b->left : 4);
  }
  return now;
}

// ----------------------------------------------------------------- by hand

/** The monitor's side of it: a bit is there when the clock rises. */
static void clock_rises(struct hand *h, bool wire) {
  if (!h->runs) return;
  if (h->sends) {
    // (The ninth is the master's: it has enough.)
    if (h->bits == 8 && wire) h->runs = false;
  } else if (h->bits < 8)
    h->byte = h->byte << 1 | wire;
  h->bits++;
}
/** And the next one is put there when it falls. */
static void clock_falls(struct card *c, struct hand *h) {
  if (h->runs && !h->sends && h->bits == 8) {
    const bool ok = h->first ? i2c_start(c, (h->byte & 0xff) >> 1, h->byte & 1) : i2c_put(c, (u8)h->byte);
    h->will_send = h->first && h->byte & 1;
    h->first = false;
    h->runs = h->drives = ok;
    return;
  }
  if (h->runs && h->bits == 9) {
    h->sends = h->will_send;
    h->byte = h->sends ? i2c_get(c) : 0;
    h->bits = 0;
  }
  h->drives = h->runs && h->sends && h->bits < 8 && !(h->byte >> (7 - h->bits) & 1);
}
/** GPIO: each wire has a direction (out: it's pulled down, or let go) and a value, and masks for writing both. */
static u32 wires_read(struct card *c, struct reg *r) {
  const u32 pin = (r->at - 0xc5010) / 4;
  const struct port *q = port_at(c, pin);
  const u32 v = r->value;
  const bool clock_low = v & 1 << 1 && !(v & 1 << 3), data_low = v & 1 << 9 && !(v & 1 << 11);
  const bool pulled = q != NULL && c->display->bus->hand[q->i].drives;
  return (v & 0xa2a) | (clock_low ? 0 : 1 << 4) | (data_low || pulled ? 0 : 1 << 12);
}
static u32 wires_write(struct card *c, struct reg *r, u32 now, u32 old) {
  u32 v = old;
  // (Of the clock bits 0 to 4, of the data 8 to 12: the mask of the direction, that, the mask of the value, that, what's there.)
  for (u32 s = 0; s <= 8; s += 8) {
    if (now >> s & 1) v = (v & ~(2u << s)) | (now & 2u << s);
    if (now >> s & 4) v = (v & ~(8u << s)) | (now & 8u << s);
    v = (v & ~(0x20u << s)) | (now & 0x20u << s);
  }
  struct port *q = port_at(c, (r->at - 0xc5010) / 4);
  if (q == NULL) return v;
  struct hand *h = &c->display->bus->hand[q->i];
  const bool clock = !(v & 1 << 1 && !(v & 1 << 3)), mine = !(v & 1 << 9 && !(v & 1 << 11));
  const bool wire = mine && !h->drives;
  if (clock && h->clock && wire != h->wire) {
    // The data changes while the clock is high: a start, or a stop.
    if (wire && h->runs) i2c_stop(c);
    *h = (struct hand){.runs = !wire, .first = true};
  } else if (clock && !h->clock)
    clock_rises(h, wire);
  else if (!clock && h->clock)
    clock_falls(c, h);
  h->clock = clock;
  h->wire = mine && !h->drives;
  return v;
}

void ddc_reset(struct card *c) {
  struct bus *b = c->display->bus;
  never(c, step, NULL);
  never(c, stopped, NULL);
  *b = (struct bus){0};
}
void ddc_new(struct card *c) {
  c->display->bus = calloc(1, sizeof(struct bus));
  c->display->bus->idle = true;
  does(dreg(c, 0xc5100, "GMBUS0", 0, ONES, 0), NULL, select_write, NULL);
  does(dreg(c, 0xc5104, "GMBUS1", 0, ONES, 0), NULL, command_write, NULL);
  does(dreg(c, 0xc5108, "GMBUS2", 0, ONES, 0), status_read, status_write, NULL);
  does(dreg(c, 0xc510c, "GMBUS3", 0, ONES, 0), data_read, data_write, NULL);
  dreg(c, 0xc5110, "GMBUS4", 0, ONES, 0);
  dreg(c, 0xc5120, "GMBUS5", 0, ONES, 0);
  for (u32 pin = 1; pin <= 12; pin++)
    if (has_pin(pin)) does(dreg(c, 0xc5010 + pin * 4, named("GPIO_CTL_%u", pin), 0, ONES, 0), wires_read, wires_write, NULL);
}

// Ports: TC1 to TC4, which this card brings out, and A, which it doesn't.
// Each has a PHY, Synopsys's C20 all of them (C10s are other chips':
// intel_encoder_is_c10phy), of two lanes with two transmitters each. Its PLL
// is set by words in the PHY's own memory, which is reached by messages of a
// byte. Order and times are intel_cx0_phy.c's and intel_ddi.c's.
#include "display.h"
#include <stdlib.h>
#include <string.h>

/** Registers from port->phy on, but port A's, whose are elsewhere (at[]). */
enum phy_reg { BUF_CTL1, BUF_CTL2, BUF_CTL3, M2P, P2M, TIMER, CLOCK_CTL, PHY_REGS };
static const u32 AT_TC[PHY_REGS] = {0x00, 0x04, 0x08, 0x40, 0x48, 0x58, 0x60};
static const u32 AT_A[PHY_REGS] = {0x04, 0x08, 0x0c, 0x40, 0x48, 0xd8, 0xe0};
static u32 at(const struct port *q, enum phy_reg r) { return q->phy + (q->i == 0 ? AT_A : AT_TC)[r]; }
static u32 valfreq(const struct port *q) { return q->ddi + 0x30; }

enum { LINK_ASKED = 1 << 29, LINK = 1 << 28, READY = 1 << 24, REVERSED = 1 << 16, IDLE = 1 << 7 };
#define ANSWER 0x80000000u
#define PENDING 0x80000000u

struct port *port_by_clock(struct card *c, u32 clk_sel) {
  struct display *d = c->display;
  for (int i = 0; i < PORTS; i++)
    if (d->port[i].clock_select == clk_sel >> 28) return &d->port[i];
  return NULL;
}
struct port *port_by_function(struct card *c, u32 func) {
  struct display *d = c->display;
  for (int i = 0; i < PORTS; i++)
    if (d->port[i].select == FIELD(func, 30, 27)) return &d->port[i];
  return NULL;
}

// ---------------------------------------------------- the PHY's own registers

/** Its memory: where the words of its two contexts are, each counted down (intel_cx0_phy_regs.h, _XE2HPD_C20_...). */
static const struct {
  u16 tx, cmn, mplla, mpllb;
} CONTEXT[2] = {{0xcf5e, 0xce8e, 0xce58, 0xccc2}, {0xcf5a, 0xce89, 0xce4d, 0xccb6}};
/** Of a lane's: which context is in use (bit 0), and for what (6 DisplayPort, 7 HDMI's fixed rate). */
enum { SERDES_RATE = 0xd00, HDMI_RATE = 0xd01, CUSTOM_WIDTH = 0xd02 };

static u8 phy_read(struct card *c, struct port *q, int lane, u32 a) {
  const u8 *r = q->lane[lane].regs;
  if (a == 0xc08 || a == 0xc09) {
    const u16 w = q->sram[r[0xc07] << 8 | r[0xc06]];
    return a == 0xc09 ? (u8)(w >> 8) : (u8)w;
  }
  return r[a];
}
static void phy_write(struct card *c, struct port *q, int lane, u32 a, u8 v, bool committed) {
  u8 *r = q->lane[lane].regs;
  // (The low byte is written last, and committed, and that writes the word: intel_c20_sram_write.)
  if (a == 0xc04) {
    if (!committed) say(c, WRONG, "port %s's PHY: a word's low byte (c04) is written, not committed: its memory stays as it was", q->name);
    else q->sram[r[0xc03] << 8 | r[0xc02]] = (u16)(r[0xc05] << 8 | v);
  }
  if (a == SERDES_RATE && ((v ^ r[a]) & 1) && q->locked)
    say(c, WRONG, "port %s's PHY: the context its PLL runs by is switched (d00 bit 0) while it runs", q->name);
  r[a] = v;
}

struct words {
  u16 tx[3], cmn[4], mpll[11];
  bool b;
};
static struct words words_of(const struct port *q) {
  struct words w = {0};
  const int k = q->lane[0].regs[SERDES_RATE] & 1;
  for (int i = 0; i < 3; i++) w.tx[i] = q->sram[CONTEXT[k].tx - i];
  for (int i = 0; i < 4; i++) w.cmn[i] = q->sram[CONTEXT[k].cmn - i];
  w.b = w.tx[0] & 0x80;
  for (int i = 0; i < (w.b ? 11 : 10); i++) w.mpll[i] = q->sram[(w.b ? CONTEXT[k].mpllb : CONTEXT[k].mplla) - i];
  return w;
}
static u64 rounded(u64 a, u64 b) { return (a + b / 2) / b; }
/** kHz, of ten bits, as intel_c20pll_calc_port_clock has it; vco: what the oscillator runs at then, in kHz. */
static u32 clock_of(const struct words *w, u64 *vco) {
  const u32 enabled = FIELD(w->mpll[6], w->b ? 13 : 14, w->b ? 13 : 14);
  const u32 frac = enabled ? w->mpll[8] + (u32)rounded(w->mpll[9], w->mpll[7] != 0 ? w->mpll[7] : 1) : 0;
  const u32 multiplier = w->mpll[0] & 0xfff;
  const u32 divider = w->b ? FIELD(w->mpll[0], 15, 13) : FIELD(w->mpll[1], 10, 8);
  const u32 four = w->b ? 0 : FIELD(w->mpll[0], 13, 13);
  const u64 ref = rounded(38400ull << (1 + four), 1ull << FIELD(w->mpll[6], 12, 10));
  const u64 v = rounded((ref * ((u64)multiplier * 32768 + frac)) >> 17, 10);
  *vco = (v << (w->b ? 1 : 2)) * 10;
  return (u32)((v << (w->b ? 1 : 2)) >> divider >> (w->tx[0] & 7));
}

// ----------------------------------------------------------- its messages

static u32 m2p_read(struct card *c, struct reg *r) {
  struct port *q = whose(r);
  struct lane *l = &q->lane[(r->at - at(q, M2P)) / 4];
  l->looked = true;
  return r->value | (now_ns(c) < l->busy_until ? PENDING : 0);
}
static u32 p2m_read(struct card *c, struct reg *r) {
  struct port *q = whose(r);
  struct lane *l = &q->lane[(r->at - at(q, P2M)) / 4];
  l->looked = true;
  return now_ns(c) < l->busy_until ? 0 : r->value;
}
/** 31 and 15 go by being written. */
static u32 p2m_write(struct card *c, struct reg *r, u32 now, u32 old) { return old & ~(now & (ANSWER | 1 << 15)); }
static u32 m2p_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct port *q = whose(r);
  const int n = (int)(r->at - at(q, M2P)) / 4;
  struct lane *l = &q->lane[n];
  const u32 p2m = at(q, P2M) + (u32)n * 4;
  // (Its reset is done before anybody can look.)
  if (now & 1 << 15) {
    l->busy_until = 0;
    l->reset_since = true;
    return 0;
  }
  if (!(now & PENDING)) return now;
  const u64 t = now_ns(c);
  if (t < l->busy_until || (!l->looked && t < l->busy_until + 100 * US)) {
    say(c, WRONG, "port %s's PHY, lane %d: a message is sent, and nobody saw the last one done (PORT_M2P_MSGBUS_CTL bit 31): it's lost", q->name, n);
    if (t < l->busy_until) return old;
  }
  if (q->in_reset) {
    say(c, WRONG, "port %s's PHY gets a message while its lanes are in reset (PORT_BUF_CTL2 bits 31:28): nobody answers", q->name);
    turn(c, at(q, TIMER) + (u32)n * 4, 0, 1u << 31);
    return now & ~PENDING;
  }
  if ((peek(c, at(q, TIMER) + (u32)n * 4) & 0xffffff) != 0xa000)
    say(c, WRONG, "port %s's PHY gets a message, and PORT_MSGBUS_TIMER of lane %d isn't a000: messages may be given up too soon", q->name, n);
  if (peek(c, 0x45504) & 0xb)
    say(c, WRONG, "port %s's PHY gets a message while DC_STATE_EN lets the display sleep: it may never be answered", q->name);
  if (peek(c, p2m) & ANSWER)
    say(c, WRONG, "port %s's PHY, lane %d: a message is sent, and the last answer is still there (PORT_P2M_MSGBUS_STATUS bit 31): it would be taken for this one's",
        q->name, n);
  if (!l->reset_since)
    say(c, WRONG, "port %s's PHY, lane %d: a message is sent, and the bus wasn't reset after the last (PORT_M2P_MSGBUS_CTL bit 15): it may hang (__intel_cx0_read_once)",
        q->name, n);
  l->reset_since = l->looked = false;
  l->busy_until = t + 4 * US;
  const u32 a = now & 0xfff, kind = FIELD(now, 30, 27);
  switch (kind) {
  case 1:
  case 2:
    phy_write(c, q, n, a, (u8)FIELD(now, 23, 16), kind == 2);
    if (kind == 2) poke(c, p2m, ANSWER | 5 << 27);
    break;
  case 3: poke(c, p2m, ANSWER | 4 << 27 | (u32)phy_read(c, q, n, a) << 16); break;
  default:
    say(c, WRONG, "port %s's PHY gets a message of kind %u: there are 1 (write), 2 (write, committed) and 3 (read)", q->name, kind);
    poke(c, p2m, ANSWER | 1 << 15);
  }
  return now & ~PENDING;
}

// ------------------------------------------------------------------ its PLL

/** Lane n's bits in PORT_CLOCK_CTL: a request of its PLL's, and of its reference clock's; the answers are one further down. */
static u32 pll_bit(int n) { return 1u << (31 - 4 * n); }
static u32 ref_bit(int n) { return 1u << (29 - 4 * n); }

static void ref_later(struct card *c, void *arg) {
  struct port *q = arg;
  const u32 v = peek(c, at(q, CLOCK_CTL)), asked = v & (ref_bit(0) | ref_bit(1));
  turn(c, at(q, CLOCK_CTL), ref_bit(0) >> 1 | ref_bit(1) >> 1, asked >> 1);
}
static void unlock(struct card *c, struct port *q) {
  const bool was = q->locked;
  q->locked = false;
  turn(c, at(q, CLOCK_CTL), pll_bit(0) >> 1 | pll_bit(1) >> 1, 0);
  if (was) port_changed(c, q);
}
static void lock_later(struct card *c, void *arg) {
  struct port *q = arg;
  const u32 v = peek(c, at(q, CLOCK_CTL)), asked = v & (pll_bit(0) | pll_bit(1));
  if (asked == 0) return unlock(c, q);
  const int n = asked & pll_bit(0) ? 0 : 1;
#define NO(...) return say(c, WRONG, __VA_ARGS__)
  if (!(v & ref_bit(n) >> 1)) NO("port %s's PLL is asked for, and lane %d has no reference clock (PORT_CLOCK_CTL): it doesn't lock", q->name, n);
  if (q->in_reset) NO("port %s's PLL is asked for while its lanes are in reset (PORT_BUF_CTL2): it doesn't lock", q->name);
  if (q->power != 2) NO("port %s's PLL is asked for, and its lanes' power state is %u, not 2 (ready): it doesn't lock", q->name, q->power);
  const u32 select = FIELD(v, 15, 12);
  if (select != 8 && select != 9) NO("port %s's PLL is asked for, and PORT_CLOCK_CTL's bits 15:12 (%u) take the clock of another one: 8 is the PHY's", q->name, select);
  if (!(v & 1 << 10)) NO("port %s's PLL is asked for, and its clock isn't let through (PORT_CLOCK_CTL bit 10)", q->name);
  const struct words w = words_of(q);
  u64 vco = 0;
  const u32 clock = clock_of(&w, &vco);
  if (clock == 0 || (w.mpll[0] & 0xfff) == 0)
    NO("port %s's PLL is asked for, and context %c, which is in use, has no words for it: it doesn't lock", q->name,
       'A' + (q->lane[0].regs[SERDES_RATE] & 1));
  // (The slowest of Linux's words has 5 GHz, the fastest 13.5; MPLLA's 10 GHz twice.)
  if (vco < 4900000 || vco > 20100000)
    NO("port %s's PLL would run at %llu MHz by its words (for %u kHz): out of reach, it doesn't lock", q->name, (unsigned long long)vco / 1000, clock);
#undef NO
  if (w.tx[0] != 0xbe88 && w.tx[0] != 0xbe98 && w.tx[0] != 0xbe21 && w.tx[0] != 0xbea0 && w.tx[0] != 0xbe20)
    say(c, UNKNOWN, "port %s's PHY has %04x as its transmitters' first word, which Linux has for nothing: who knows what comes out", q->name, w.tx[0]);
  // (In kHz of ten bits; for DisplayPort's 128b/132b it's of 32: intel_ddi_link_symbol_clock.)
  const u32 said = peek(c, valfreq(q));
  if (said != 0 && (said > clock + clock / 500 || said + clock / 500 < clock) && clock < 1000000)
    say(c, UNKNOWN, "port %s's PLL makes %u kHz by its words, and DDI_CLK_VALFREQ says %u: the two should be the same", q->name, clock, said);
  if (said == 0) say(c, WRONG, "port %s's PLL is asked for, and DDI_CLK_VALFREQ is 0: the display doesn't know its clock", q->name);
  const u32 told = FIELD(peek(c, 0x45234), 18, 8);
  if (clock < 1000000 && told < clock / 1000)
    say(c, WRONG, "port %s's PLL runs at %u kHz, and the power controller was told of %u MHz at most (PMDEMAND_1 bits 18:8): the voltage may be too low", q->name, clock, told);
  q->locked = true;
  q->clock = clock;
  turn(c, at(q, CLOCK_CTL), 0, pll_bit(n) >> 1);
}
static u32 clock_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct port *q = whose(r);
  const u32 both = pll_bit(0) | pll_bit(1);
  r->value = now;
  if ((now ^ old) & (ref_bit(0) | ref_bit(1))) later(c, 2 * US, ref_later, q);
  if ((now ^ old) & both) {
    never(c, lock_later, q);
    if (!(now & both) && q->on)
      say(c, WRONG, "port %s's PLL goes off while its buffer drives the cable (DDI_BUF_CTL): the buffer goes off first, and gets idle", q->name);
    later(c, now & both ? 400 * US : 5 * US, lock_later, q);
  }
  // TBT's clock is another chip's: it never comes.
  return r->value;
}

// ------------------------------------------------------ its lanes and buffer

static void reset_later(struct card *c, void *arg) {
  struct port *q = arg;
  const u32 v = peek(c, at(q, BUF_CTL2));
  turn(c, at(q, BUF_CTL2), 3 << 28, v >> 30 << 28);
  q->in_reset = v >> 30 != 0;
  if (!q->in_reset) return;
  // What a real one had there after a reset: it's for DisplayPort, and context A is in use.
  for (int n = 0; n < 2; n++) {
    memset(q->lane[n].regs, 0, 0x1000);
    q->lane[n].regs[SERDES_RATE] = 0x54;
  }
}
static void power_later(struct card *c, void *arg) {
  struct port *q = arg;
  const u32 v = peek(c, at(q, BUF_CTL2));
  q->power = v & 1 << 25 ? FIELD(v, 23, 20) : FIELD(v, 19, 16);
  turn(c, at(q, BUF_CTL2), 3 << 24, 0);
}
static u32 ctl2_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct port *q = whose(r);
  if (now >> 30 != old >> 30) {
    if (now >> 30 != 0 && q->locked) say(c, WRONG, "port %s's lanes are reset while its PLL runs: the PLL goes off first", q->name);
    if (now >> 30 == 0 && !(peek(c, at(q, CLOCK_CTL)) & (ref_bit(0) >> 1 | ref_bit(1) >> 1)))
      say(c, WRONG, "port %s's lanes come out of reset without a reference clock (PORT_CLOCK_CTL bits 29 and 25): they don't get ready", q->name);
    never(c, reset_later, q);
    later(c, now >> 30 != 0 ? 3 * US : 1 * MS, reset_later, q);
  }
  if ((now & ~old) & 3 << 24) later(c, 50 * US, power_later, q);
  return now;
}

static void link_later(struct card *c, void *arg) {
  struct port *q = arg;
  const bool up = peek(c, at(q, BUF_CTL1)) & LINK_ASKED;
  turn(c, at(q, BUF_CTL1), up ? 0 : LINK, up ? LINK : 0);
}
static u32 ctl1_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct port *q = whose(r);
  if ((now ^ old) & LINK_ASKED) {
    if (now & LINK_ASKED && !q->locked)
      say(c, WRONG, "port %s's link to the pipes (PORT_BUF_CTL1 bit 29) is asked for, and its PLL isn't locked: it doesn't come up", q->name);
    else {
      never(c, link_later, q);
      later(c, 10 * US, link_later, q);
    }
  }
  return now;
}

static void buffer_later(struct card *c, void *arg) {
  struct port *q = arg;
  q->on = peek(c, q->ddi) >> 31;
  turn(c, q->ddi, IDLE, q->on ? 0 : IDLE);
  turn(c, at(q, BUF_CTL1), IDLE, q->on ? 0 : IDLE);
}
static u32 buffer_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct port *q = whose(r);
  if (now >> 31 == old >> 31) return now;
  never(c, buffer_later, q);
  if (now >> 31) {
    if (!q->locked) return say(c, WRONG, "port %s's buffer goes on (DDI_BUF_CTL), and its PLL isn't locked: it stays idle", q->name), now;
    if (!(peek(c, at(q, BUF_CTL1)) & LINK))
      return say(c, WRONG, "port %s's buffer goes on, and its link to the pipes (PORT_BUF_CTL1 bits 29, 28) isn't up: it stays idle", q->name), now;
    if (FIELD(now, 3, 1) != FIELD(peek(c, at(q, BUF_CTL1)), 3, 1))
      say(c, WRONG, "port %s's DDI_BUF_CTL and PORT_BUF_CTL1 have another number of lanes (bits 3:1): %u and %u", q->name, FIELD(now, 3, 1),
          FIELD(peek(c, at(q, BUF_CTL1)), 3, 1));
  }
  if (now >> 31) {
    // At once, as a driver sees it: Intel's for Windows reads the idle bit once right after, and gives the mode up if it's still there.
    r->value = now;
    buffer_later(c, q);
    return r->value;
  }
  later(c, 300 * US, buffer_later, q);
  return now;
}

// ----------------------------------------------------------------- all of it

void port_reset(struct card *c, struct port *q) {
  timer_fn *const all[] = {ref_later, lock_later, reset_later, power_later, link_later, buffer_later};
  for (u32 i = 0; i < COUNT(all); i++) never(c, all[i], q);
  q->locked = q->on = q->in_reset = false;
  q->clock = q->power = 0;
  for (int n = 0; n < 2; n++) {
    memset(q->lane[n].regs, 0, 0x1000);
    q->lane[n].regs[SERDES_RATE] = 0x54;
    q->lane[n].busy_until = 0;
    q->lane[n].looked = q->lane[n].reset_since = true;
  }
  memset(q->sram, 0, 0x20000);
}
void port_light(struct card *c, struct port *q) {
  static const u16 tx[] = {0xbe88, 0x9800, 0x0085}, cmn[] = {0x0500, 0x0005, 0, 0x016b},
                   mpllb[] = {0x409a, 0x7d20, 0xca06, 0xbe40, 0, 0, 0x2200, 0x0001, 0x5800, 0, 0x0001};
  for (u32 i = 0; i < COUNT(tx); i++) q->sram[CONTEXT[1].tx - i] = tx[i];
  for (u32 i = 0; i < COUNT(cmn); i++) q->sram[CONTEXT[1].cmn - i] = cmn[i];
  for (u32 i = 0; i < COUNT(mpllb); i++) q->sram[CONTEXT[1].mpllb - i] = mpllb[i];
  for (int n = 0; n < 2; n++) {
    q->lane[n].regs[SERDES_RATE] = 1;
    poke(c, at(q, TIMER) + (u32)n * 4, 0xa000);
  }
  // Its lanes are the other way round on this card, so that lane 1 has the clock.
  poke(c, at(q, BUF_CTL1), 0x31f19006);
  poke(c, at(q, BUF_CTL2), 0x0c220020);
  poke(c, at(q, CLOCK_CTL), 0x0f008500);
  poke(c, q->ddi, 0x80010006);
  poke(c, valfreq(q), 148500);
  q->power = 2;
  q->locked = q->on = true;
  q->clock = 148500;
}

void ports_new(struct card *c) {
  struct display *d = c->display;
  static const char *const names[] = {"A", "TC1", "TC2", "TC3", "TC4"};
  for (int i = 0; i < PORTS; i++) {
    struct port *q = &d->port[i];
    // PORT_TC1 is the fourth port, PHY_F, TC1's, the sixth PHY; both count from 1 here.
    *q = (struct port){.i = i, .name = names[i], .ddi = i == 0 ? 0x64000 : 0x64200 + (u32)i * 0x100,
                       .phy = i == 0 ? 0x64000 : 0x16f000 + (u32)i * 0x200, .select = i == 0 ? 1 : (u32)i + 3,
                       .clock_select = i == 0 ? 1 : (u32)i + 5};
    q->sram = calloc(0x10000, sizeof *q->sram);
    const char *n = q->name;
    does(dreg(c, q->ddi, named("DDI_BUF_CTL_%s", n), IDLE, 0xffffff7f, 0), NULL, buffer_write, q);
    dreg(c, valfreq(q), named("DDI_CLK_VALFREQ_%s", n), 0, ONES, 0);
    does(dreg(c, at(q, BUF_CTL1), named("PORT_BUF_CTL1_%s", n), 0x01f09000 | IDLE, 0xeeffff7f, 0), NULL, ctl1_write, q);
    does(dreg(c, at(q, BUF_CTL2), named("PORT_BUF_CTL2_%s", n), 0, 0xcfffffff, 0), NULL, ctl2_write, q);
    dreg(c, at(q, BUF_CTL3), named("PORT_BUF_CTL3_%s", n), 0, ONES, 0);
    does(dreg(c, at(q, CLOCK_CTL), named("PORT_CLOCK_CTL_%s", n), 0, 0xaafbffff, 0), NULL, clock_write, q);
    for (u32 l = 0; l < 2; l++) {
      q->lane[l].regs = calloc(1, 0x1000);
      does(dreg(c, at(q, M2P) + l * 4, named("PORT_M2P_MSGBUS_CTL_LN%u_%s", l, n), 0, ONES, 0), m2p_read, m2p_write, q);
      does(dreg(c, at(q, P2M) + l * 4, named("PORT_P2M_MSGBUS_STATUS_LN%u_%s", l, n), 0, ONES, 0), p2m_read, p2m_write, q);
      dreg(c, at(q, TIMER) + l * 4, named("PORT_MSGBUS_TIMER_LN%u_%s", l, n), 0x100, ONES, 0);
    }
  }
  dreg(c, 0x16fe68, "PICA_PHY_CONFIG_CONTROL", 0, ONES, 0);
}

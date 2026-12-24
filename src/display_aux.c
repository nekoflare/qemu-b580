// DisplayPort's side channel (AUX), and hotplug: who notices that a monitor
// comes or goes.
#include "display.h"

/** Each port's registers: control, then five words of data. */
static u32 aux_at(const struct port *q) { return q->i == 0 ? 0x64010 : q->phy + 0x10; }
enum { OVER = 1 << 30, INTERRUPTS = 1 << 29, TIMED_OUT = 1 << 28, GARBLED = 1 << 25, POWER = 1 << 19, POWERED = 1 << 18 };
#define SEND 0x80000000u

static void answered(struct card *c, void *arg) {
  struct port *q = arg;
  const u32 v = peek(c, aux_at(q));
  // Bytes are in the words with the first one highest.
  u8 ask[20], answer[20] = {0};
  const u32 n = FIELD(v, 24, 20);
  for (u32 i = 0; i < 20; i++) ask[i] = (u8)(peek(c, aux_at(q) + 4 + i / 4 * 4) >> (24 - i % 4 * 8));
  const u32 got = n <= 20 ? aux_ask(c, q, ask, n, answer) : 0;
  if (got > 0) {
    for (u32 i = 0; i < 5; i++)
      poke(c, aux_at(q) + 4 + i * 4, (u32)answer[i * 4] << 24 | (u32)answer[i * 4 + 1] << 16 | (u32)answer[i * 4 + 2] << 8 | answer[i * 4 + 3]);
    turn(c, aux_at(q), SEND | 31 << 20, OVER | got << 20);
  } else
    turn(c, aux_at(q), SEND, OVER | TIMED_OUT);
  if (v & INTERRUPTS) happened(c, &c->display->of_pica, q->i == 0 ? 1 << 6 : 1u << (7 + q->i));
}
static u32 aux_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct port *q = whose(r);
  // What happened goes by being written; the power's state follows what's asked for.
  const u32 events = OVER | TIMED_OUT | GARBLED;
  u32 v = (now & ~(events | POWERED | SEND)) | (old & events & ~now) | (now & POWER ? POWERED : 0) | (old & SEND);
  if (!(now & SEND)) return v;
  if (old & SEND) {
    say(c, WRONG, "port %s's AUX channel is asked to send while it still does (DP_AUX_CH_CTL bit 31)", q->name);
    return v;
  }
  if (!(old & POWERED)) {
    say(c, WRONG, "port %s's AUX channel is asked to send without power (DP_AUX_CH_CTL bits 19, 18): nothing comes", q->name);
    return v | OVER | TIMED_OUT;
  }
  // A bit takes a microsecond; and somebody who isn't there takes as long as it's waited for.
  static const u64 most[] = {400, 600, 800, 4000};
  const bool there = monitor_is_dp(c) && monitor_port(c) == q;
  later(c, (there ? 60 + FIELD(now, 24, 20) * 8 : most[FIELD(now, 27, 26)]) * US, answered, q);
  return v | SEND;
}

/** 24 and up in SDE's are TC1's and up, 16 A's (SDE_TC_HOTPLUG_ICP, SDE_DDI_HOTPLUG_ICP). */
static u32 sde_bit(const struct port *q) { return q->i == 0 ? 1 << 16 : 1u << (23 + q->i); }
static struct reg *detector(struct card *c, const struct port *q, u32 *shift) {
  *shift = q->i == 0 ? 0 : (u32)(q->i - 1) * 4;
  return reg_find(c, q->i == 0 ? 0xc4030 : 0xc4034);
}
void plugged(struct card *c, struct port *q, bool there) {
  turn(c, 0xc4000, sde_bit(q), there ? sde_bit(q) : 0);
  u32 shift;
  struct reg *r = detector(c, q, &shift);
  // Four bits for each: 3 it's looked at, 1 a long pulse, 0 a short one.
  if (!(r->value >> shift & 8)) return;
  r->value |= 2u << shift;
  happened(c, &c->display->of_sde, sde_bit(q));
}
/** What was detected goes by being written. */
static u32 detector_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const u32 events = 0x33333333;
  return (now & ~events) | (old & events & ~now);
}
static u32 pica_detector_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const u32 events = 0x33;
  return (now & ~events) | (old & events & ~now);
}

/** DP_TP_CTL: what a transcoder sends to a DisplayPort; once it's been idle (pattern 2) for a while, DP_TP_STATUS says so. */
static u32 transport_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const bool idle = now >> 31 && FIELD(now, 10, 8) == 2;
  turn(c, r->at + 4, 1 << 25, idle ? 1 << 25 : 0);
  return now;
}

void aux_reset(struct card *c) {
  struct display *d = c->display;
  for (int i = 0; i < PORTS; i++) never(c, answered, &d->port[i]);
  if (monitor_port(c) != NULL) turn(c, 0xc4000, 0, sde_bit(monitor_port(c)));
}
void aux_new(struct card *c) {
  struct display *d = c->display;
  for (int i = 0; i < PORTS; i++) {
    struct port *q = &d->port[i];
    does(dreg(c, aux_at(q), named("DP_AUX_CH_CTL_%s", q->name), 0, ONES, 0), NULL, aux_write, q);
    dregs(c, aux_at(q) + 4, 5, named("DP_AUX_CH_DATA_%s", q->name), 0, 0);
    if (i > 0) does(dreg(c, q->phy + 0x70, named("PORT_HOTPLUG_CTL_%s", q->name), 0, ONES, 0), NULL, pica_detector_write, q);
  }
  for (u32 i = 0; i < PIPES; i++) {
    const u32 well = i == 0 ? PW1 : (u32)PWA << i;
    does(dreg(c, 0x60540 + i * 0x1000, named("DP_TP_CTL_%c", 'A' + (int)i), 0, ONES, well), NULL, transport_write, NULL);
    dreg(c, 0x60544 + i * 0x1000, named("DP_TP_STATUS_%c", 'A' + (int)i), 0, ONES, well);
  }
  // (Port B's is asked for its state, too: it's there for a port this card hasn't got.)
  dregs(c, 0x64110, 6, "DP_AUX_CH_B", 0, 0);
  does(dreg(c, 0xc4030, "SHOTPLUG_CTL_DDI", 0, ONES, 0), NULL, detector_write, NULL);
  does(dreg(c, 0xc4034, "SHOTPLUG_CTL_TC", 0, ONES, 0), NULL, detector_write, NULL);
  dreg(c, 0xc4038, "SHPD_FILTER_CNT", 0x1d9, ONES, 0);
  dreg(c, 0x44030, "GEN11_TBT_HOTPLUG_CTL", 0, ONES, 0);
  dreg(c, 0x44038, "GEN11_TC_HOTPLUG_CTL", 0, ONES, 0);
  dreg(c, 0xc2000, "SOUTH_CHICKEN1", 0x07808900, ONES, 0);
  dreg(c, 0xc2004, "SOUTH_CHICKEN2", 0, ONES, 0);
}

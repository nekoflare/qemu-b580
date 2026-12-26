// The monitor: one of nobody's, with an EDID made here. It's on HDMI, or, by
// --monitor dp, on DisplayPort, and then it has the registers such a one has
// (DPCD), and a link that has to be trained before anything is seen.
#include "display.h"
#include <stdlib.h>
#include <string.h>

/** A mode, as a detailed descriptor has it: kHz; pixels, and those of the front porch, sync and back porch; lines likewise. */
struct mode {
  u32 clock;
  u16 width, hfront, hsync, hback, height, vfront, vsync, vback;
  bool hpositive, vpositive;
};
/** The first is the one it likes best; a smaller monitor lacks those that are larger than it. CTA-861's 16 and 4, and VESA's formula for the others (CVT, reduced blanking). */
static const struct mode MODES[] = {
    {148500, 1920, 88, 44, 148, 1080, 4, 5, 36, true, true},
    {241500, 2560, 48, 32, 80, 1440, 3, 5, 33, true, false},
    {198500, 1920, 48, 32, 80, 1080, 3, 5, 36, true, false},
    {235500, 1920, 48, 32, 80, 1080, 3, 5, 45, true, false},
    {74250, 1280, 110, 40, 220, 720, 5, 5, 20, true, true},
};
enum { DPCD = 1 << 20 };
struct monitor {
  u8 edid[256];
  /** Where its cable is, or was, and whether it's in. */
  struct port *port;
  bool in, dp, small;
  /** Its registers, if it's a DisplayPort one; what training has come to: bits, 0 for its clock, 1 for all. */
  u8 *dpcd;
  u32 trained;
  /** An I2C message over AUX that isn't at its end, and which way it goes. */
  enum { NO_MESSAGE, WRITING, READING } open;
  /** I2C: who's spoken to, and where in it. */
  u32 at;
  u8 segment, offset;
  bool first;
};

static void detailed(u8 *to, const struct mode *m) {
  const u32 c = m->clock / 10, hb = m->hfront + m->hsync + m->hback, vb = m->vfront + m->vsync + m->vback;
  const u8 d[18] = {
      (u8)c, (u8)(c >> 8), (u8)m->width, (u8)hb, (u8)(m->width >> 8 << 4 | hb >> 8), (u8)m->height, (u8)vb,
      (u8)(m->height >> 8 << 4 | vb >> 8), (u8)m->hfront, (u8)m->hsync, (u8)((m->vfront & 15) << 4 | (m->vsync & 15)),
      (u8)(m->hfront >> 8 << 6 | m->hsync >> 8 << 4 | m->vfront >> 4 << 2 | m->vsync >> 4),
      // 598 by 336 mm.
      0x56, 0x50, 0x21, 0, 0, (u8)(0x18 | m->vpositive << 2 | m->hpositive << 1),
  };
  memcpy(to, d, sizeof d);
}
static void text(u8 *to, u8 tag, const char *s) {
  memset(to, ' ', 18);
  const u8 head[5] = {0, 0, 0, tag, 0};
  memcpy(to, head, sizeof head);
  const size_t n = strlen(s);
  memcpy(to + 5, s, n);
  if (n < 13) to[5 + n] = '\n';
}
static void seal(u8 *block) {
  u8 sum = 0;
  for (int i = 0; i < 127; i++) sum = (u8)(sum + block[i]);
  block[127] = (u8)-sum;
}
static void make_edid(u8 *e, bool dp, bool small) {
  static const u8 head[54] = {
      0, 255, 255, 255, 255, 255, 255, 0,
      // "QMU", 0580, no serial number, made in 2026; EDID 1.3; digital, 60 by 34 cm, gamma 2.2.
      0x45, 0xb5, 0x80, 0x05, 0, 0, 0, 0, 1, 36, 1, 3, 0x80, 60, 34, 120, 0x0e,
      // sRGB's colors.
      0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26, 0x0f, 0x50, 0x54,
      // 640x480, 800x600 and 1024x768 at 60 Hz.
      0x21, 0x08, 0,
      // 1680x1050, 1440x900, 1280x1024, 1280x800 at 60 Hz.
      0xb3, 0x00, 0x95, 0x00, 0x81, 0x80, 0x81, 0x00, 1, 1, 1, 1, 1, 1, 1, 1,
  };
  memcpy(e, head, sizeof head);
  // (By DisplayPort it's EDID 1.4, of 8 bits a color.)
  if (dp) e[19] = 4, e[20] = 0xa5;
  // (Another model, as systems remember what they did with one.)
  if (small) e[10]++;
  const struct mode *has[COUNT(MODES)];
  u32 n = 0;
  for (u32 i = 0; i < COUNT(MODES); i++)
    if (!small || MODES[i].width <= 1920) has[n++] = &MODES[i];
  detailed(e + 54, has[0]);
  detailed(e + 72, has[1]);
  text(e + 90, 0xfc, "B580 monitor");
  // 48 to 100 Hz, 30 to 120 kHz, up to 340 MHz.
  static const u8 range[18] = {0, 0, 0, 0xfd, 0, 48, 100, 30, 120, 34, 0, '\n', ' ', ' ', ' ', ' ', ' ', ' '};
  memcpy(e + 108, range, sizeof range);
  e[126] = 1;
  seal(e);
  // CTA-861: its modes 16 (best), 4, 3 and 1, and HDMI's block: 340 MHz of TMDS.
  u8 *x = e + 128;
  static const u8 cta[9] = {2, 3, 9, 0x40, 0x44, 0x90, 4, 3, 1}, hdmi[8] = {0x67, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x00, 68};
  memcpy(x, cta, sizeof cta);
  if (!dp) {
    memcpy(x + x[2], hdmi, sizeof hdmi);
    x[2] += sizeof hdmi;
  }
  for (u32 i = 2; i < n; i++) detailed(x + x[2] + (i - 2) * 18, has[i]);
  seal(x);
}

struct port *monitor_port(struct card *c) {
  const struct monitor *m = c->display->monitor;
  return m->in ? m->port : NULL;
}
const char *monitor_refuses(struct card *c, const struct timing *t) {
  const struct monitor *m = c->display->monitor;
  if (m->dp && !(m->trained & 2)) return "the link isn't trained (DPCD 202 to 204)";
  if (m->dp && (m->dpcd[0x102] & 15) != 0) return "it still gets a training pattern (DPCD 102)";
  if (m->dp && (m->dpcd[0x600] & 7) != 1) return "it sleeps (DPCD 600)";
  // (What its EDID's range says, with some room, as real ones have.)
  const u64 lines = (u64)t->clock * 1000 / t->htotal, frames = lines / t->vtotal;
  if (t->clock > 340000) return "more than 340 MHz";
  if (t->width > (m->small ? 1920 : 2560) || t->height > (m->small ? 1080 : 1600)) return "more pixels than it has";
  if (lines > 125000 || lines < 28000) return "its lines take 30 to 120 kHz";
  if (frames > 102 || frames < 47) return "its frames take 48 to 100 Hz";
  return NULL;
}

/** 50 is its EDID, 30 says which 256 bytes of that. */
bool i2c_start(struct card *c, u32 address, bool read) {
  struct monitor *m = c->display->monitor;
  if (address != 0x50 && !(address == 0x30 && !read)) return false;
  m->at = address;
  m->first = !read;
  return true;
}
u8 i2c_get(struct card *c) {
  struct monitor *m = c->display->monitor;
  const u32 at = m->segment * 256u + m->offset++;
  return m->at == 0x50 && at < sizeof m->edid ? m->edid[at] : 0xff;
}
bool i2c_put(struct card *c, u8 v) {
  struct monitor *m = c->display->monitor;
  if (!m->first) return false;
  if (m->at == 0x30) m->segment = v;
  else m->offset = v;
  m->first = false;
  return true;
}
void i2c_stop(struct card *c) {
  struct monitor *m = c->display->monitor;
  m->at = 0;
  m->segment = 0;
}

// -------------------------------------------------------------- DisplayPort

/** The transcoder that feeds the port, by its function's register, and what it sends: DP_TP_CTL. */
static u32 transport(struct card *c, const struct port *q) {
  for (u32 i = 0; i < PIPES; i++) {
    if (i > 0 && !(c->display->wells & (u32)PWA << i)) continue;
    const u32 func = peek(c, 0x60400 + i * 0x1000);
    if (FIELD(func, 30, 27) == q->select && FIELD(func, 26, 24) >= 2) return peek(c, 0x60540 + i * 0x1000);
  }
  return 0;
}
/** What the monitor sees of the signal while it's trained: whether its clock is recovered, whether all is. */
static void train(struct card *c) {
  struct monitor *m = c->display->monitor;
  const struct port *q = m->port;
  const u32 pattern = m->dpcd[0x102] & 15;
  if (pattern == 0) return;
  const u32 tp = transport(c, q), sent = FIELD(tp, 10, 8), rate = m->dpcd[0x100] * 27000u, lanes = m->dpcd[0x101] & 31;
  static const u8 as_sent[] = {3, 0, 1, 4};
  const u32 width = FIELD(peek(c, q->ddi), 3, 1), has = width == 4 ? 3 : width + 1;
  if (!q->on || !(tp >> 31) || pattern > 3 || sent != as_sent[pattern]) {
    m->trained = 0;
    return;
  }
  if (rate > q->clock + q->clock / 200 || q->clock > rate + rate / 200) {
    say(c, WRONG, "port %s's link: the monitor is told of %u kHz (DPCD 100), and the PLL makes %u: it can't be trained", q->name, rate, q->clock);
    m->trained = 0;
    return;
  }
  if (lanes != has) {
    say(c, WRONG, "port %s's link: the monitor is told of %u lanes (DPCD 101), and DDI_BUF_CTL has %u: it can't be trained", q->name, lanes, has);
    m->trained = 0;
    return;
  }
  if (pattern == 1) m->trained = 1;
  else if (m->trained & 1) m->trained = 3;
}
static u8 dpcd_get(struct card *c, u32 at) {
  struct monitor *m = c->display->monitor;
  const u32 lanes = m->dpcd[0x101] & 31, a_lane = m->trained & 2 ? 7 : m->trained;
  switch (at) {
  case 0x202: return (u8)(lanes >= 2 ? a_lane * 17 : a_lane);
  case 0x203: return (u8)(lanes >= 4 ? a_lane * 17 : 0);
  case 0x204: return m->trained >> 1;
  case 0x205: return m->trained >> 1;
  default: return m->dpcd[at];
  }
}
/** What it can comes first: these no one writes. */
static bool dpcd_fixed(u32 at) { return at < 0x100 || (at >= 0x200 && at < 0x201) || (at >= 0x202 && at < 0x220) || (at >= 0x400 && at < 0x600) || at >= 0x2200; }

/** A request of the AUX channel's, and its answer, whose length is given: 0: nobody's there. */
u32 aux_ask(struct card *c, const struct port *q, const u8 *ask, u32 n, u8 *answer) {
  struct monitor *m = c->display->monitor;
  if (!m->dp || !m->in || m->port != q || n < 3) return 0;
  const u32 kind = ask[0] >> 4, at = (u32)(ask[0] & 15) << 16 | (u32)ask[1] << 8 | ask[2];
  const u32 size = n > 3 ? ask[3] + 1u : 0;
  answer[0] = 0;
  if (kind >= 8) {
    // Its registers: 8 writes, 9 reads.
    if (size == 0 || size > 16 || at + size > DPCD) return answer[0] = 1 << 4, 1;
    if (kind == 9) {
      train(c);
      for (u32 i = 0; i < size; i++) answer[1 + i] = dpcd_get(c, at + i);
      return size + 1;
    }
    for (u32 i = 0; i < size && 4 + i < n; i++)
      if (!dpcd_fixed(at + i)) m->dpcd[at + i] = ask[4 + i];
    if (at <= 0x101 && at + size > 0x100) m->trained = 0;
    if (at <= 0x102 && at + size > 0x102) train(c);
    return 1;
  }
  // Its EDID, by I2C (drm_dp_i2c_xfer). A request without a length only says the address: with bit 2 (MOT) a message begins with it,
  // again if there's one, and without that it ends. What has a length goes on with the message there is, or begins one.
  const bool read = kind & 1, more = kind & 4;
  const u32 way = read ? READING : WRITING;
  bool ok = true;
  if (m->open != way || (size == 0 && more)) ok = i2c_start(c, at & 127, read);
  m->open = ok && more ? way : NO_MESSAGE;
  u32 got = 1;
  if (read) for (u32 i = 0; ok && i < size && i < 16; i++) answer[got++] = i2c_get(c);
  else for (u32 i = 0; ok && i < size && 4 + i < n; i++) ok = i2c_put(c, ask[4 + i]);
  if (!more) i2c_stop(c);
  if (!ok) return answer[0] = 4 << 4, 1;
  return got;
}

// ------------------------------------------------------------------ in all

void monitor_reset(struct card *c) {
  struct monitor *m = c->display->monitor;
  m->at = m->segment = m->offset = 0;
  m->open = NO_MESSAGE;
  m->trained = 0;
  // DisplayPort 1.2: 5.4 GHz, four lanes, patterns up to the third, one screen, awake.
  static const u8 can[] = {0x12, 0x14, 0xc4, 0x01, 0x01, 0x00, 0x01, 0x00, 0x00};
  memset(m->dpcd, 0, DPCD);
  memcpy(m->dpcd, can, sizeof can);
  m->dpcd[0x200] = 0x41;
  m->dpcd[0x600] = 1;
}
void display_plug(struct card *c, bool in) {
  struct monitor *m = c->display->monitor;
  if (m->port == NULL || m->in == in) return;
  m->in = in;
  if (in) monitor_reset(c);
  plugged(c, m->port, in);
}
bool display_plugged(struct card *c) { return c->display->monitor->in; }
bool monitor_is_dp(struct card *c) { return c->display->monitor->dp; }
void monitor_new(struct card *c) {
  struct monitor *m = c->display->monitor = calloc(1, sizeof *m);
  m->dp = c->o.monitor == MONITOR_DP;
  m->dpcd = calloc(1, DPCD);
  m->small = c->o.monitor_1080;
  make_edid(m->edid, m->dp, m->small);
  // (TC3 is a socket for HDMI on this card, TC1 one for DisplayPort.)
  m->port = c->o.monitor == MONITOR_NONE ? NULL : &c->display->port[m->dp ? TC1 : TC1 + 2];
  m->in = m->port != NULL;
}

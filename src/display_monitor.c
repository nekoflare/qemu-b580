// The monitor: one of nobody's, with an EDID made here. It has HDMI, takes up
// to 340 MHz, and is happiest with 1920x1080 at 100 Hz.
#include "display.h"
#include <stdlib.h>
#include <string.h>

/** A mode, as a detailed descriptor has it: kHz; pixels, and those of the front porch, sync and back porch; lines likewise. */
struct mode {
  u32 clock;
  u16 width, hfront, hsync, hback, height, vfront, vsync, vback;
  bool hpositive, vpositive;
};
/** The first is the one it likes best. CTA-861's 16 and 4, and VESA's formula for the others (CVT, reduced blanking). */
static const struct mode MODES[] = {
    {148500, 1920, 88, 44, 148, 1080, 4, 5, 36, true, true},
    {241500, 2560, 48, 32, 80, 1440, 3, 5, 33, true, false},
    {198500, 1920, 48, 32, 80, 1080, 3, 5, 36, true, false},
    {235500, 1920, 48, 32, 80, 1080, 3, 5, 45, true, false},
    {74250, 1280, 110, 40, 220, 720, 5, 5, 20, true, true},
};
struct monitor {
  u8 edid[256];
  struct port *port;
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
static void make_edid(u8 *e) {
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
  detailed(e + 54, &MODES[0]);
  detailed(e + 72, &MODES[1]);
  text(e + 90, 0xfc, "B580 monitor");
  // 48 to 100 Hz, 30 to 120 kHz, up to 340 MHz.
  static const u8 range[18] = {0, 0, 0, 0xfd, 0, 48, 100, 30, 120, 34, 0, '\n', ' ', ' ', ' ', ' ', ' ', ' '};
  memcpy(e + 108, range, sizeof range);
  e[126] = 1;
  seal(e);
  // CTA-861: its modes 16 (best), 4, 3 and 1, and HDMI's block: 340 MHz of TMDS.
  u8 *x = e + 128;
  static const u8 cta[17] = {2, 3, 17, 0x40, 0x44, 0x90, 4, 3, 1, 0x67, 0x03, 0x0c, 0x00, 0x10, 0x00, 0x00, 68};
  memcpy(x, cta, sizeof cta);
  for (u32 i = 2; i < COUNT(MODES); i++) detailed(x + 17 + (i - 2) * 18, &MODES[i]);
  seal(x);
}

struct port *monitor_port(struct card *c) { return c->display->monitor->port; }
const char *monitor_refuses(struct card *c, const struct timing *t) {
  // (What its EDID's range says, with some room, as real ones have.)
  const u64 lines = (u64)t->clock * 1000 / t->htotal, frames = lines / t->vtotal;
  if (t->clock > 340000) return "more than 340 MHz";
  if (t->width > 2560 || t->height > 1600) return "more pixels than it has";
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

void monitor_reset(struct card *c) {
  struct monitor *m = c->display->monitor;
  m->at = m->segment = m->offset = 0;
}
void monitor_new(struct card *c) {
  struct monitor *m = c->display->monitor = calloc(1, sizeof *m);
  make_edid(m->edid);
  m->port = &c->display->port[TC1 + 2];
}

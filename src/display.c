// The display, as a whole: its registers in general, what the firmware
// leaves lit, and in a line why the monitor shows what it shows. display.h
// says which file has what.
#include "display.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------- registers

struct more {
  u32 wells;
  read_fn *read;
  write_fn *write;
  void *of;
};
static const char *well_name(u32 wells) {
  return wells & PWA ? "pipe A's" : wells & PWB ? "pipe B's" : wells & PWC ? "pipe C's" : wells & PWD ? "pipe D's"
         : wells & PW2 ? "PW2" : "PW1";
}
static bool fed(struct card *c, struct reg *r, const char *how) {
  const struct more *m = r->arg;
  if ((m->wells & ~c->display->wells) == 0) return true;
  say(c, WRONG, "%s (%x) is %s while its power well (%s) is off: ask for it in HSW_PWR_WELL_CTL2 (45404) and wait", r->name,
      r->at, how, well_name(m->wells & ~c->display->wells));
  return false;
}
static u32 fed_read(struct card *c, struct reg *r) {
  const struct more *m = r->arg;
  if (!fed(c, r, "read")) return 0;
  catch_up(c);
  return m->read != NULL ? m->read(c, r) : r->value;
}
static u32 fed_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct more *m = r->arg;
  if (!fed(c, r, "written")) return old;
  catch_up(c);
  return m->write != NULL ? m->write(c, r, now, old) : now;
}
struct reg *dreg(struct card *c, u32 at, const char *name, u32 value, u32 bits, u32 wells) {
  struct display *d = c->display;
  struct reg *r = reg(c, at, name, value, bits);
  struct more *m = calloc(1, sizeof *m);
  m->wells = wells;
  r->arg = m;
  r->read = fed_read;
  r->write = fed_write;
  if (wells != 0) {
    d->fed = realloc(d->fed, (size_t)(d->nfed + 1) * sizeof *d->fed);
    d->fed[d->nfed++] = r;
  }
  return r;
}
struct reg *does(struct reg *r, read_fn *read, write_fn *write, void *of) {
  struct more *m = r->arg;
  m->read = read;
  m->write = write;
  m->of = of;
  return r;
}
void *whose(struct reg *r) { return ((struct more *)r->arg)->of; }
u32 needs(const struct reg *r) { return ((struct more *)r->arg)->wells; }
void dregs(struct card *c, u32 at, u32 n, const char *name, u32 value, u32 wells) {
  for (u32 i = 0; i < n; i++) dreg(c, at + i * 4, name, value, ONES, wells);
}
const char *named(const char *fmt, ...) {
  char s[64];
  va_list args;
  va_start(args, fmt);
  vsnprintf(s, sizeof s, fmt, args);
  va_end(args);
  return strdup(s);
}
void turn(struct card *c, u32 at, u32 clear, u32 set) { poke(c, at, (peek(c, at) & ~clear) | set); }

// ------------------------------------------------- as the firmware leaves it

/** The picture the firmware shows: video memory 0, there by the GGTT from fc000000 on. */
enum { WIDTH = 1920, HEIGHT = 1080, PICTURE = 0xfc000000, PICTURE_BYTES = WIDTH * 4 * HEIGHT };

/** Something to be seen until somebody draws: a soft gradient, and a frame that shows the picture's edges. */
static void draw(struct card *c) {
  u8 *to = vram(c, 0, PICTURE_BYTES, "the firmware");
  for (u32 y = 0; y < HEIGHT; y++)
    for (u32 x = 0; x < WIDTH; x++) {
      const bool edge = x < 4 || y < 4 || x >= WIDTH - 4 || y >= HEIGHT - 4;
      const u32 v = edge ? 0x3a6ea5 : (0x08 + y * 0x18 / HEIGHT) << 16 | (0x10 + y * 0x20 / HEIGHT) << 8 | (0x28 + x * 0x30 / WIDTH);
      memcpy(to + (y * WIDTH + x) * 4, &v, 4);
    }
}

/** What a real card's registers said when its firmware (UEFI's GOP) had lit an HDMI monitor on TC3, before a driver had touched it. */
static void firmware(struct card *c) {
  struct display *d = c->display;
  // Wells: PW1, PW2 and pipes A to C, asked for in the driver's register, not in the BIOS's.
  poke(c, 0x45404, 0xa80a);
  power_update(c);
  // (It lights an HDMI monitor only: what it does with others nobody has seen.)
  struct port *q = monitor_port(c);
  if (q == NULL || monitor_is_dp(c)) return;
  static const u32 lit[][2] = {
      // 1920x1080 at 60 Hz, as CTA-861's 16.
      {0x60000, 0x0897077f}, {0x60004, 0x0897077f}, {0x60008, 0x080307d7}, {0x6000c, 0x04640437}, {0x60010, 0x04640437},
      {0x60014, 0x0440043b}, {0x6001c, 0x077f0437}, {0x45270, 0x77},
      // The AVI infoframe.
      {0x60200, 0x1000}, {0x60220, 0x000d0282}, {0x60224, 0x0003006c},
      {0x604e0, 0x0200c010}, {0x70030, 0x01000000}, {0x70038, 0x40000000}, {0x7003c, 0xa9030a48},
      {0x4a480, 0x20000000}, {0x49028, 0x20000000},
      // Plane 1: linear XRGB8888; 682 blocks of the buffer; one watermark.
      {0x70188, WIDTH * 4 / 64}, {0x70190, 0x0437077f}, {0x701cc, 0x2000}, {0x7027c, 0x02a90000}, {0x70240, 0x80004011},
      {0x70244, 0x4011}, {0x70248, 0x4011}, {0x7024c, 0x4011}, {0x70250, 0x4011}, {0x70254, 0x4011},
      {0x70180, 0x84000008}, {0x7019c, PICTURE},
      {0x44404, 0xf7fffffe},
  };
  for (u32 i = 0; i < COUNT(lit); i++) poke(c, lit[i][0], lit[i][1]);
  poke(c, 0x60400, 1u << 31 | q->select << 27 | 0x30006);
  poke(c, 0x46140, q->clock_select << 28);
  port_light(c, q);
  for (u32 at = 0; at < PICTURE_BYTES; at += PAGE) ggtt_set(c, (PICTURE + at) / PAGE, (u64)at | 3);
  if (!d->drawn) draw(c);
  d->drawn = true;

  struct pipe *p = &d->pipe[0];
  p->layer[1].is_armed = true;
  poke(c, 0x70008, 1u << 31);
  pipe_run(c, p);
  planes_latch(c, p);
}

void display_new(struct card *c) {
  c->display = calloc(1, sizeof *c->display);
  power_new(c);
  pipes_new(c);
  ports_new(c);
  monitor_new(c);
  ddc_new(c);
  aux_new(c);
  dmc_new(c);
  rest_new(c);
  display_reset(c);
}
void display_reset(struct card *c) {
  struct display *d = c->display;
  d->wells = 0;
  for (int i = 0; i < PIPES; i++) {
    pipe_halt(c, &d->pipe[i]);
    planes_forget(c, &d->pipe[i]);
    d->pipe[i].frames_before = d->pipe[i].flips = 0;
  }
  for (int i = 0; i < PORTS; i++) port_reset(c, &d->port[i]);
  monitor_reset(c);
  ddc_reset(c);
  aux_reset(c);
  firmware(c);
}

const char *display_uses(struct card *c, u32 page) {
  const struct display *d = c->display;
  for (u32 i = 0; i < COUNT(d->uses); i++)
    if (page >= d->uses[i].first && page <= d->uses[i].last && d->uses[i].name[0] != '\0') return d->uses[i].name;
  return NULL;
}

// --------------------------------------------------------- how it's all going

struct pipe *lit(struct card *c) {
  struct display *d = c->display;
  const struct port *q = monitor_port(c);
  if (q == NULL || !q->locked || !q->on) return NULL;
  for (int i = 0; i < PIPES; i++)
    if (d->pipe[i].runs && d->pipe[i].port == q) return monitor_refuses(c, &d->pipe[i].t) == NULL ? &d->pipe[i] : NULL;
  return NULL;
}

bool display_pointer(struct card *c) {
  catch_up(c);
  const struct port *q = monitor_port(c);
  for (int i = 0; q != NULL && i < PIPES; i++) {
    const struct pipe *p = &c->display->pipe[i];
    if (p->runs && p->port == q && p->layer[0].on) return true;
  }
  return false;
}
const char *display_status(struct card *c) {
  struct display *d = c->display;
  catch_up(c);
  const size_t n = sizeof d->status;
  char *s = d->status;
  struct port *q = monitor_port(c);
  if (q == NULL) return "dark: no monitor is plugged in";
  struct pipe *p = NULL;
  for (int i = 0; i < PIPES; i++)
    if (d->pipe[i].runs && d->pipe[i].port == q) p = &d->pipe[i];
  if (p == NULL) {
    if (cdclk(c) == 0) return "dark: the display's clock (CDCLK) stands still";
    for (int i = 0; i < PIPES; i++)
      if (d->pipe[i].runs) {
        snprintf(s, n, "dark: pipe %c runs, but for port %s, and the monitor is on %s", d->pipe[i].name,
                 d->pipe[i].port == NULL ? "none" : d->pipe[i].port->name, q->name);
        return s;
      }
    for (int i = 0; i < PIPES; i++)
      if (peek(c, 0x70008 + (u32)i * 0x1000) >> 31) {
        snprintf(s, n, "dark: transcoder %c is asked for and doesn't run", d->pipe[i].name);
        return s;
      }
    snprintf(s, n, "dark: no transcoder is on (port %s: PLL %s)", q->name, q->locked ? "locked" : "off");
    return s;
  }
  if (!q->locked) return snprintf(s, n, "dark: port %s's PLL isn't locked", q->name), s;
  if (!q->on) return snprintf(s, n, "dark: port %s's buffer is off (DDI_BUF_CTL bit 31)", q->name), s;
  const u64 per = (u64)p->t.htotal * p->t.vtotal;
  const u32 hz = (u32)(((u64)p->t.clock * 100000 + per / 2) / per);
  char mode[64];
  if (hz % 100 == 0) snprintf(mode, sizeof mode, "%ux%u at %u Hz", p->t.width, p->t.height, hz / 100);
  else snprintf(mode, sizeof mode, "%ux%u at %u.%02u Hz", p->t.width, p->t.height, hz / 100, hz % 100);
  const char *why = monitor_refuses(c, &p->t);
  if (why != NULL) return snprintf(s, n, "dark: %s, which the monitor doesn't show: %s", mode, why), s;
  int layers = 0;
  for (int i = 0; i < LAYERS; i++) layers += p->layer[i].on;
  if (layers == 0) return snprintf(s, n, "black: %s, and no plane of pipe %c is on", mode, p->name), s;
  snprintf(s, n, "%s on %s%s", mode, q->name, p->underruns > 0 ? ", and it ran out of pixels" : "");
  return s;
}

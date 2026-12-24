// Pipes and their transcoders: a mode's lines and frames go by in real time,
// as the registers and the port's PLL say, and at each vblank planes change
// and interrupts come. Nothing runs line by line: where a pipe is, is worked
// out from the clock whenever somebody looks, and one timer waits for the next vblank.
#include "display.h"
#include <string.h>

// ------------------------------------------------------------- interrupts

/** Bits of a pipe's interrupts (intel_display_regs.h: GEN8_DE_PIPE_ISR). */
enum { VBLANK = 1 << 0, VSYNC = 1 << 1, VBLANK_UNMOD = 1 << 19 };
#define UNDERRUN 0x80000000u
enum { INT_CTL = 0x44200 };

static u32 reasons(struct card *c) {
  struct display *d = c->display;
  u32 v = 0;
  const struct irqs *all[] = {&d->of_pipe[0], &d->of_pipe[1], &d->of_pipe[2], &d->of_pipe[3],
                              &d->of_port,    &d->of_misc,    &d->of_hpd,     &d->of_sde};
  for (u32 i = 0; i < COUNT(all); i++)
    if (all[i]->iir->value & all[i]->ier->value) v |= all[i]->bit;
  return v;
}
/** Tells irq.c, if it's changed. */
static void tell(struct card *c) {
  struct display *d = c->display;
  // What the PHYs' own (PICA) has comes through the south display's, whose bit 31 it is.
  const bool now = (d->of_pica.iir->value & d->of_pica.ier->value) != 0;
  if (now && !d->pica && !(d->of_sde.imr->value >> 31)) d->of_sde.iir->value |= 1u << 31;
  d->pica = now;
  irq_display(c, peek(c, INT_CTL) >> 31 && reasons(c) != 0);
}
void happened(struct card *c, struct irqs *i, u32 bits) {
  if ((bits & ~i->imr->value) == 0) return;
  i->iir->value |= bits & ~i->imr->value;
  tell(c);
}
static u32 int_ctl_read(struct card *c, struct reg *r) { return (r->value & 1u << 31) | reasons(c); }
static u32 int_ctl_write(struct card *c, struct reg *r, u32 now, u32 old) {
  r->value = now;
  tell(c);
  return now;
}
/** What's written goes. */
static u32 iir_write(struct card *c, struct reg *r, u32 now, u32 old) {
  r->value = old & ~now;
  tell(c);
  return r->value;
}
static u32 ier_write(struct card *c, struct reg *r, u32 now, u32 old) {
  r->value = now;
  tell(c);
  return now;
}
struct irqs irqs_new(struct card *c, u32 at, const char *name, u32 bit, u32 wells) {
  return (struct irqs){
      .isr = dreg(c, at, named("%s_ISR", name), 0, 0, wells),
      .imr = dreg(c, at + 4, named("%s_IMR", name), ONES, ONES, wells),
      .iir = does(dreg(c, at + 8, named("%s_IIR", name), 0, ONES, wells), NULL, iir_write, NULL),
      .ier = does(dreg(c, at + 12, named("%s_IER", name), 0, ONES, wells), NULL, ier_write, NULL),
      .bit = bit,
  };
}

// ------------------------------------------------------------------- time

struct timing timing_of(struct card *c, const struct pipe *p) {
  const u32 at = (u32)p->i * 0x1000;
  const u32 h = peek(c, 0x60000 + at), hs = peek(c, 0x60008 + at), v = peek(c, 0x6000c + at), vs = peek(c, 0x60014 + at);
  struct timing t = {
      .width = (h & 0xffff) + 1, .htotal = (h >> 16) + 1, .hsync = (hs & 0xffff) + 1, .hsync_end = (hs >> 16) + 1,
      .height = (v & 0xffff) + 1, .vtotal = (v >> 16) + 1, .vsync = (vs & 0xffff) + 1, .vsync_end = (vs >> 16) + 1,
  };
  // (From display 13 on TRANS_VBLANK's start isn't looked at: intel_set_transcoder_timings.)
  t.blank = t.height + (peek(c, 0x6007c + at) & 0xffff);
  return t;
}
/** Pixels since its first frame began. */
static u64 pixels(struct card *c, const struct pipe *p) {
  return (u64)((unsigned __int128)(now_ns(c) - p->since) * p->t.clock / 1000000);
}
/** When it's so many pixels on. (The next whole ns, so that it's true then.) */
static u64 when(const struct pipe *p, u64 pixel) {
  return p->since + (u64)(((unsigned __int128)pixel * 1000000 + p->t.clock - 1) / p->t.clock);
}
/** How many vblanks have begun until then. */
static u64 blanks(const struct pipe *p, u64 pixel) {
  const u64 line = pixel / p->t.htotal;
  return line < p->t.blank ? 0 : (line - p->t.blank) / p->t.vtotal + 1;
}

u64 display_next(struct card *c, u64 from) {
  catch_up(c);
  const struct pipe *p = lit(c);
  if (p == NULL || from < p->since) return from;
  const u64 n = blanks(p, (u64)((unsigned __int128)(from - p->since) * p->t.clock / 1000000));
  return when(p, (n * p->t.vtotal + p->t.blank) * p->t.htotal);
}

static void blank_timer(struct card *c, void *arg);
static void blank_later(struct card *c, struct pipe *p) {
  const u64 at = when(p, (p->blanks * p->t.vtotal + p->t.blank) * p->t.htotal);
  const u64 now = now_ns(c);
  later(c, at > now ? at - now : 0, blank_timer, p);
}
static void pipe_catch_up(struct card *c, struct pipe *p) {
  if (!p->runs) return;
  const u64 n = blanks(p, pixels(c, p));
  if (n == p->blanks) return;
  // (Several went by at once if this program hadn't its turn. What was armed is taken at the first of them.)
  p->blanks = n;
  const u32 also = planes_latch(c, p);
  happened(c, &c->display->of_pipe[p->i], VBLANK | VBLANK_UNMOD | VSYNC | also);
  dsb_blank(c, p);
  if (p->stops) pipe_halt(c, p);
}
static void blank_timer(struct card *c, void *arg) {
  struct pipe *p = arg;
  pipe_catch_up(c, p);
  if (p->runs) blank_later(c, p);
}
void catch_up(struct card *c) {
  struct display *d = c->display;
  for (int i = 0; i < PIPES; i++) pipe_catch_up(c, &d->pipe[i]);
}

/** It counts one behind: the first line of the picture is the frame's last here (intel_crtc_scanline_offset, intel_vblank.c). */
u32 pipe_line(struct card *c, const struct pipe *p) {
  const u32 n = p->t.vtotal;
  return (u32)((pixels(c, p) / p->t.htotal + n - 1) % n);
}
u64 pipe_until(struct card *c, const struct pipe *p, u32 line) {
  const u32 n = p->t.vtotal;
  const u64 now = pixels(c, p) / p->t.htotal;
  u64 then = now - now % n + (line + 1) % n;
  if (then <= now) then += n;
  const u64 at = when(p, then * p->t.htotal), t = now_ns(c);
  return at > t ? at - t : 0;
}
static u32 line_read(struct card *c, struct reg *r) {
  const struct pipe *p = whose(r);
  return p->runs ? pipe_line(c, p) : 0;
}
static u32 frames_read(struct card *c, struct reg *r) {
  const struct pipe *p = whose(r);
  return p->frames_before + (p->runs ? (u32)p->blanks : 0);
}
static u32 flips_read(struct card *c, struct reg *r) { return ((struct pipe *)whose(r))->flips; }
/** µs, when the frame's vblank began. */
static u32 stamp_read(struct card *c, struct reg *r) {
  const struct pipe *p = whose(r);
  if (!p->runs || p->blanks == 0) return 0;
  return (u32)(when(p, ((p->blanks - 1) * p->t.vtotal + p->t.blank) * p->t.htotal) / US);
}
static u32 clock_read(struct card *c, struct reg *r) { return (u32)(now_ns(c) / US); }

void underrun(struct card *c, struct pipe *p) {
  p->underruns++;
  happened(c, &c->display->of_pipe[p->i], UNDERRUN);
}

// ------------------------------------------------- a transcoder, on and off

static u32 at_of(const struct pipe *p, u32 a) { return a + (u32)p->i * 0x1000; }

/** What's wrong with a mode, or NULL. */
static const char *wrong_timing(const struct timing *t) {
  if (t->width < 64 || t->height < 64 || t->width > 8192 || t->height > 8192) return "the picture's size makes no sense";
  if (t->hsync < t->width || t->hsync_end <= t->hsync || t->htotal < t->hsync_end) return "HSYNC isn't within HTOTAL's blank";
  if (t->vsync < t->height || t->vsync_end <= t->vsync || t->vtotal < t->vsync_end) return "VSYNC isn't within VTOTAL's blank";
  if (t->blank >= t->vtotal) return "TRANS_SET_CONTEXT_LATENCY leaves no vblank";
  return NULL;
}
/** A pixel takes more than a clock of the port's with deeper colors: kHz of pixels. */
static u32 pixel_clock(struct card *c, const struct pipe *p, const struct port *q) {
  const u32 func = peek(c, at_of(p, 0x60400));
  const u32 mode = FIELD(func, 26, 24);
  if (mode >= 2) {
    // DisplayPort: by the ratio in LINK_M and N.
    const u32 m = peek(c, at_of(p, 0x60040)) & 0xffffff, n = peek(c, at_of(p, 0x60044)) & 0xffffff;
    return n == 0 ? 0 : (u32)((u64)q->clock * m / n);
  }
  // (8, 10, 6 and 12 bits a color.)
  static const u32 tenths[] = {10, 12, 10, 15};
  const u32 bpc = FIELD(func, 22, 20);
  return bpc == 1 ? q->clock * 4 / 5 : bpc < 4 ? (u32)((u64)q->clock * 10 / tenths[bpc]) : q->clock;
}
static void start(struct card *c, void *arg) {
  struct pipe *p = arg;
  if (!p->runs && peek(c, at_of(p, 0x70008)) >> 31) pipe_run(c, p);
}
/** TRANSCONF's bit 31 goes on: hsw_crtc_enable's order is that the port's PLL, its link, the transcoder's clock, timings and function come first. */
static bool may_start(struct card *c, struct pipe *p) {
  const u32 func = peek(c, at_of(p, 0x60400));
  const struct port *q = port_by_function(c, func);
#define NO(...) return say(c, WRONG, __VA_ARGS__), false
  if (cdclk(c) <= 38400) NO("transcoder %c is turned on, and CDCLK's PLL isn't: no picture comes", p->name);
  if (!(func >> 31)) NO("transcoder %c is turned on, and its function (TRANS_DDI_FUNC_CTL_%c bit 31) is off: nothing leaves it", p->name, p->name);
  if (q == NULL) NO("transcoder %c is turned on, and TRANS_DDI_FUNC_CTL_%c (%08x) names no port there is", p->name, p->name, func);
  const struct port *by = port_by_clock(c, peek(c, 0x46140 + (u32)p->i * 4));
  if (by == NULL) NO("transcoder %c is turned on without a clock (TRANS_CLK_SEL_%c): the real one hangs", p->name, p->name);
  if (by != q) NO("transcoder %c feeds port %s and takes port %s's clock: the two have to be the same", p->name, q->name, by->name);
  if (!q->locked) NO("transcoder %c is turned on, and port %s's PLL isn't locked: the real one hangs", p->name, q->name);
  const struct timing t = timing_of(c, p);
  const char *why = wrong_timing(&t);
  if (why != NULL) NO("transcoder %c is turned on with a mode that can't be: %s", p->name, why);
#undef NO
  return true;
}
void pipe_run(struct card *c, struct pipe *p) {
  p->port = port_by_function(c, peek(c, at_of(p, 0x60400)));
  if (p->port == NULL || !p->port->locked) return;
  p->t = timing_of(c, p);
  if (wrong_timing(&p->t) != NULL) return;
  p->t.clock = pixel_clock(c, p, p->port);
  if (p->t.clock == 0) return say(c, WRONG, "transcoder %c has no pixel clock: PIPE_LINK_N1 is 0", p->name);
  p->since = now_ns(c);
  p->blanks = 0;
  p->runs = true;
  p->stops = false;
  p->underruns = 0;
  turn(c, at_of(p, 0x70008), 0, 1 << 30);
  // (Two pixels a clock: intel_pixel_rate_to_cdclk.)
  if (p->t.clock > cdclk(c) * 2) {
    say(c, WRONG, "pipe %c has %u kHz of pixels, more than two for each clock of CDCLK's (%u kHz): it runs out of them", p->name,
        p->t.clock, cdclk(c));
    underrun(c, p);
  }
  blank_later(c, p);
}
void pipe_halt(struct card *c, struct pipe *p) {
  never(c, blank_timer, p);
  never(c, start, p);
  dsb_forget(c, p);
  if (p->runs) p->frames_before += (u32)p->blanks;
  p->runs = p->stops = false;
  turn(c, at_of(p, 0x70008), 1 << 30, 0);
}
static u32 conf_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct pipe *p = whose(r);
  if (now >> 31 && !(old >> 31)) {
    if (p->runs) {
      say(c, WRONG, "transcoder %c is turned on before it had stopped: wait for TRANSCONF_%c's bit 30 to go", p->name, p->name);
      p->stops = false;
    } else if (may_start(c, p))
      later(c, 100 * US, start, p);
  } else if (!(now >> 31) && old >> 31) {
    // (One that's off from the next vblank on goes with the transcoder's last frame: Linux doesn't wait between the two.)
    for (int i = 0; i < LAYERS; i++)
      if (p->layer[i].on && !layer_goes(c, p, i))
        say(c, WRONG, "transcoder %c is turned off while %s is on: planes go first, and a vblank later the transcoder, or the display may hang",
            p->name, layer_name(p, i));
    never(c, start, p);
    // It ends with its frame.
    p->stops = p->runs;
  }
  return now;
}

/** Timings are written while the transcoder is off. */
static u32 still_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct pipe *p = whose(r);
  if (now != old && p->runs)
    say(c, WRONG, "%s is changed while the transcoder runs: the monitor loses the picture. Turn the transcoder off first", r->name);
  return now;
}
static u32 clock_write(struct card *c, struct reg *r, u32 now, u32 old) {
  const struct pipe *p = whose(r);
  if (now == old) return now;
  if (p->runs) say(c, WRONG, "%s is changed while the transcoder runs: it hangs without its clock", r->name);
  const struct port *q = port_by_clock(c, now);
  if (now >> 28 != 0 && q == NULL) say(c, WRONG, "%s is %08x: there's no such PHY on this card", r->name, now);
  else if (q != NULL && !q->locked) say(c, WRONG, "%s takes the clock of port %s, whose PLL isn't locked", r->name, q->name);
  return now;
}
static u32 function_write(struct card *c, struct reg *r, u32 now, u32 old) {
  struct pipe *p = whose(r);
  if (now >> 31 && !(old >> 31)) {
    if (port_by_function(c, now) == NULL) say(c, WRONG, "%s is %08x, which names no port there is", r->name, now);
    if (peek(c, 0x46140 + (u32)p->i * 4) >> 28 == 0)
      say(c, WRONG, "%s goes on, and the transcoder has no clock yet (TRANS_CLK_SEL_%c)", r->name, p->name);
  }
  if (p->runs && (now ^ old) >> 24 != 0)
    say(c, WRONG, "%s changes its port or mode, or goes off, while the transcoder runs: turn that off first", r->name);
  return now;
}

void port_changed(struct card *c, struct port *q) {
  struct display *d = c->display;
  for (int i = 0; i < PIPES; i++) {
    struct pipe *p = &d->pipe[i];
    if (!p->runs || p->port != q || q->locked) continue;
    say(c, WRONG, "port %s's PLL goes off while transcoder %c runs on it: the display hangs. The transcoder goes off first", q->name, p->name);
    pipe_halt(c, p);
  }
}

// -------------------------------------------------------------- registers

static void pipe_new(struct card *c, struct pipe *p) {
  const u32 at = (u32)p->i * 0x1000;
  // (Transcoder A is in PW1, all else is in the pipe's well.)
  const u32 pipe = PWA << p->i, trans = p->i == 0 ? PW1 : pipe;
  const char n = p->name;
  static const struct {
    u32 at;
    const char *name;
    u32 value;
  } still[] = {
      {0x60000, "TRANS_HTOTAL", 0},   {0x60004, "TRANS_HBLANK", 0},     {0x60008, "TRANS_HSYNC", 0},
      {0x6000c, "TRANS_VTOTAL", 0},   {0x60014, "TRANS_VSYNC", 0},      {0x60028, "TRANS_VSYNCSHIFT", 0},
      {0x6002c, "TRANS_MULT", 0},     {0x6001c, "PIPESRC", 0},          {0x60404, "TRANS_DDI_FUNC_CTL2", 0},
  };
  for (u32 i = 0; i < COUNT(still); i++)
    does(dreg(c, still[i].at + at, named("%s_%c", still[i].name, n), still[i].value, ONES, trans), NULL, still_write, p);
  static const struct {
    u32 at;
    const char *name;
    u32 value;
  } plain[] = {
      {0x60010, "TRANS_VBLANK", 0},      {0x60030, "PIPE_DATA_M1", 0},      {0x60034, "PIPE_DATA_N1", 0},
      {0x60038, "PIPE_DATA_M2", 0},      {0x6003c, "PIPE_DATA_N2", 0},      {0x60040, "PIPE_LINK_M1", 0},
      {0x60044, "PIPE_LINK_N1", 0},      {0x60048, "PIPE_LINK_M2", 0},      {0x6004c, "PIPE_LINK_N2", 0},
      {0x6007c, "TRANS_SET_CONTEXT_LATENCY", 0},                            {0x600a0, "TRANS_DP2_CTL", 0},
      {0x600a4, "TRANS_DP2_VFREQHIGH", 0}, {0x600a8, "TRANS_DP2_VFREQLOW", 0}, {0x600ac, "DP_MIN_HBLANK_CTL", 0},
      {0x60200, "VIDEO_DIP_CTL", 0},     {0x60210, "VIDEO_DIP_GCP", 0},     {0x60410, "TRANS_MSA_MISC", 0},
      {0x604e0, "CHICKEN_TRANS", 0},
  };
  for (u32 i = 0; i < COUNT(plain); i++) dreg(c, plain[i].at + at, named("%s_%c", plain[i].name, n), plain[i].value, ONES, trans);
  // Infoframes, and their ECC.
  dregs(c, 0x60220 + at, 9, named("VIDEO_DIP_AVI_DATA_%c", n), 0, trans);
  dregs(c, 0x60260 + at, 9, named("VIDEO_DIP_VS_DATA_%c", n), 0, trans);
  dregs(c, 0x602a0 + at, 9, named("VIDEO_DIP_SPD_DATA_%c", n), 0, trans);
  dregs(c, 0x602e0 + at, 9, named("VIDEO_DIP_GMP_DATA_%c", n), 0, trans);
  dregs(c, 0x60320 + at, 10, named("VIDEO_DIP_VSC_DATA_%c", n), 0, trans);
  dregs(c, 0x60350 + at, 34, named("VIDEO_DIP_PPS_DATA_%c", n), 0, trans);
  dregs(c, 0x60440 + at, 9, named("VIDEO_DIP_DRM_DATA_%c", n), 0, trans);
  dregs(c, 0x60484 + at, 9, named("VIDEO_DIP_AS_DATA_%c", n), 0, trans);
  // Variable refresh rates, which our monitors don't have.
  static const struct {
    u32 at;
    const char *name;
  } vrr[] = {{0x60420, "TRANS_VRR_CTL"},  {0x60424, "TRANS_VRR_VMAX"}, {0x60428, "TRANS_VRR_VMAXSHIFT"}, {0x6042c, "TRANS_VRR_STATUS"},
             {0x60434, "TRANS_VRR_VMIN"}, {0x60438, "TRANS_VRR_FLIPLINE"}, {0x6043c, "TRANS_VRR_STATUS2"}};
  for (u32 i = 0; i < COUNT(vrr); i++) dreg(c, vrr[i].at + at, named("%s_%c", vrr[i].name, n), 0, ONES, trans);

  does(dreg(c, 0x46140 + (u32)p->i * 4, named("TRANS_CLK_SEL_%c", n), 0, ONES, trans), NULL, clock_write, p);
  // (What a real one says of pipes that nobody has touched: both syncs positive.)
  does(dreg(c, 0x60400 + at, named("TRANS_DDI_FUNC_CTL_%c", n), 0x30000, ONES, trans), NULL, function_write, p);
  does(dreg(c, 0x70008 + at, named("TRANSCONF_%c", n), 0, 0xbfffffff, trans), NULL, conf_write, p);

  does(dreg(c, 0x70000 + at, named("PIPEDSL_%c", n), 0, 0, pipe), line_read, NULL, p);
  does(dreg(c, 0x70040 + at, named("PIPE_FRMCOUNT_%c", n), 0, 0, pipe), frames_read, NULL, p);
  does(dreg(c, 0x70044 + at, named("PIPE_FLIPCOUNT_%c", n), 0, 0, pipe), flips_read, NULL, p);
  does(dreg(c, 0x70048 + at, named("PIPE_FRMTMSTMP_%c", n), 0, 0, pipe), stamp_read, NULL, p);
  static const struct {
    u32 at;
    const char *name;
    u32 value;
  } own[] = {
      {0x70020, "HSW_STEREO_3D_CTL", 0},  {0x70028, "PIPE_ARB_CTL", 0},      {0x7002c, "PIPE_MISC2", 0},
      {0x70030, "PIPE_MISC", 0},          {0x70034, "SKL_BOTTOM_COLOR", 0},  {0x70038, "PIPE_CHICKEN", 0},
      {0x7003c, "PIPE_MBUS_DBOX_CTL", 0}, {0x70064, "UNDERRUN_DBG1", 0},     {0x70068, "UNDERRUN_DBG2", 0},
  };
  for (u32 i = 0; i < COUNT(own); i++) dreg(c, own[i].at + at, named("%s_%c", own[i].name, n), own[i].value, ONES, pipe);
  dreg(c, 0x45270 + (u32)p->i * 4, named("WM_LINETIME_%c", n), 0, ONES, pipe);
  dreg(c, 0x420b0 + (u32)p->i * 4, named("CHICKEN_PIPESL_1_%c", n), 0, ONES, 0);

  struct display *d = c->display;
  char name[] = "DE_PIPE_A";
  name[8] = n;
  d->of_pipe[p->i] = irqs_new(c, 0x44400 + (u32)p->i * 0x10, name, 1u << (16 + p->i), pipe);
}

void pipes_new(struct card *c) {
  struct display *d = c->display;
  does(dreg(c, INT_CTL, "GEN11_DISPLAY_INT_CTL", 0, 1u << 31, 0), int_ctl_read, int_ctl_write, NULL);
  d->of_port = irqs_new(c, 0x44440, "DE_PORT", 1 << 20, 0);
  d->of_misc = irqs_new(c, 0x44460, "DE_MISC", 1 << 22, 0);
  d->of_hpd = irqs_new(c, 0x44470, "DE_HPD", 1 << 21, 0);
  d->of_pica = irqs_new(c, 0x16fe50, "PICAINTERRUPT", 0, 0);
  d->of_sde = irqs_new(c, 0xc4000, "SDE", 1 << 23, 0);
  does(dreg(c, 0x44070, "IVB_TIMESTAMP_CTR", 0, 0, 0), clock_read, NULL, NULL);
  for (int i = 0; i < PIPES; i++) {
    struct pipe *p = &d->pipe[i];
    p->i = i;
    p->name = (char)('A' + i);
    pipe_new(c, p);
    planes_new(c, p);
    color_new(c, p);
    dsb_new(c, p);
  }
}

// What the display's files share. The display is Xe2's, 14.01 B0: four pipes
// (A to D), each with five planes and a pointer, a transcoder that times what
// they make, and five ports, of which this card brings four out: TC1 to TC4.
//
//   display.c           its registers in general, and as the firmware leaves them
//   display_power.c     wells, clocks, the buffer's slices, the power controller
//   display_pipe.c      transcoders and time, vblanks, interrupts
//   display_plane.c     planes and pointers: when they change, and what's wrong with them
//   display_picture.c   what comes out, pixel by pixel
//   display_color.c     what a pipe does to colors
//   display_port.c      a port, its PHY and its PLL
//   display_ddc.c       the wire that asks an HDMI monitor what it is
//   display_aux.c       the one that asks a DisplayPort one, and who notices that one is plugged in
//   display_monitor.c   the monitor
//   display_dmc.c       the display's microcontrollers
//   display_dsb.c       engines that write registers from a list
//   display_rest.c      registers that nothing comes of
//
// What's said to be so comes from Linux 7.x's drivers/gpu/drm/i915/display
// (the file is named), or was read from a real card.
#pragma once
#include "parts.h"

/** Power wells, by their bits in what's here called `wells`: HSW_PWR_WELL_CTL has two bits at twice the place of each. */
enum { PW1 = 1 << 0, PW2 = 1 << 1, PWA = 1 << 5, PWB = 1 << 6, PWC = 1 << 7, PWD = 1 << 8 };
enum { PIPES = 4, LAYERS = 6, PORTS = 5, TC1 = 1 };
/** The words a layer (0: the pointer, 1 to 5: planes) has for registers, from 0x70080 + layer * 0x100 on. */
enum { WORDS = 64 };

/** When the lines and frames of a mode are, in pixels and lines. */
struct timing {
  u32 width, hsync, hsync_end, htotal;
  u32 height, vsync, vsync_end, vtotal;
  /** The line at which planes change: the picture's height, and more if the driver wants it later. */
  u32 blank;
  /** kHz */
  u32 clock;
};

struct layer {
  /** The registers as it's shown; at a vblank those are taken over that are there then, if it's armed. */
  u32 live[WORDS];
  bool is_armed, on;
};
/** Where a layer's registers are among its words: a plane's, and the pointer's that are elsewhere. */
enum word {
  PLANE_MORE = 59, CTL = 0, STRIDE = 2, POS = 3, SIZE = 4, KEYVAL = 5, KEYMSK = 6, SURF = 7, KEYMAX = 8, OFFSET = 9, SURFLIVE = 11,
  AUX_DIST = 16, AUX_OFFSET = 17, CUS_CTL = 18, COLOR_CTL = 19, WM = 48, WM_TRANS = 58, BUF_CFG = 63,
  CURBASE = 1, CURPOS = 2, CUR_FBC = 8,
};

struct pipe {
  int i;
  char name;
  /** Its transcoder runs. */
  bool runs, stops;
  /** When its first frame began. */
  u64 since;
  struct timing t;
  /** Vblanks since then that have been seen to. */
  u64 blanks;
  /** Of when it last wasn't running. */
  u32 frames_before;
  struct port *port;
  struct layer layer[LAYERS];
  u32 flips;
  u32 underruns;
};

/** One of the display's four registers for interrupts: status, mask, what happened, what of that is told. */
struct irqs {
  struct reg *isr, *imr, *iir, *ier;
  /** Its bit in DISPLAY_INT_CTL. */
  u32 bit;
};

struct port {
  int i;
  const char *name;
  /** Its registers, and those of its PHY. */
  u32 ddi, phy;
  /** As TRANS_DDI_FUNC_CTL and TRANS_CLK_SEL call it. */
  u32 select, clock_select;
  /** The PLL's: kHz, of what it makes: ten bits of a lane. */
  bool locked;
  u32 clock;
  /** Its buffer drives the cable. */
  bool on;
  bool in_reset;
  u32 power;
  struct lane {
    u8 *regs;
    u64 busy_until;
    bool looked, reset_since;
  } lane[2];
  u16 *sram;
};

struct display {
  struct pipe pipe[PIPES];
  struct port port[PORTS];
  /** Wells that are on. */
  u32 wells;
  /** All registers that some well feeds. */
  struct reg **fed;
  int nfed;
  struct irqs of_pipe[PIPES], of_port, of_misc, of_hpd, of_pica, of_sde;
  /** PICA's had something when it was last looked at. */
  bool pica;
  /** What a page of the GGTT is used for: one a layer. */
  struct use {
    u32 first, last;
    char name[24];
  } uses[PIPES * LAYERS];
  struct bus *bus;
  struct monitor *monitor;
  u32 *picture;
  size_t picture_size;
  /** The host's card is bringing a picture's pages (host.c). */
  bool fetching;
  /** display_picture.c's: what it was made of. */
  struct looked *looked;
  char status[200];
  /** The firmware's picture was drawn: only once, as it's in video memory. */
  bool drawn;
};

// --------------------------------------------------------------- display.c

typedef u32 read_fn(struct card *c, struct reg *r);
typedef u32 write_fn(struct card *c, struct reg *r, u32 now, u32 old);
/** A register of the display's: without its wells it's 0, and isn't written. */
struct reg *dreg(struct card *c, u32 at, const char *name, u32 value, u32 bits, u32 wells);
/** What reading and writing it do, and whose it is. */
struct reg *does(struct reg *r, read_fn *read, write_fn *write, void *of);
void *whose(struct reg *r);
/** Its wells. */
u32 needs(const struct reg *r);
/** n registers, 4 bytes apart, that only hold what's written. */
void dregs(struct card *c, u32 at, u32 n, const char *name, u32 value, u32 wells);
/** A name with something in it, which stays: names of registers. */
const char *named(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
/** Bits of a register, by the card itself. */
void turn(struct card *c, u32 at, u32 clear, u32 set);
/** The pipe whose picture the monitor shows; NULL: it's dark. */
struct pipe *lit(struct card *c);

// ---------------------------------------------------------- display_power.c

void power_new(struct card *c);
/** Wells as the registers ask for them, at once. */
void power_update(struct card *c);
/** kHz; 0: it stands still. */
u32 cdclk(struct card *c);
/** Slices of the display's buffer that are on: bits. */
u32 slices_on(struct card *c);
/** µs it takes until memory gives something, at a level of the watermarks; 0: there's no such level. */
u32 latency(struct card *c, int level);

// ----------------------------------------------------------- display_pipe.c

void pipes_new(struct card *c);
/** Everything that has happened until now, by the clock. */
void catch_up(struct card *c);
void pipe_run(struct card *c, struct pipe *p);
void pipe_halt(struct card *c, struct pipe *p);
/** The port isn't what it was: its PLL, its buffer. */
void port_changed(struct card *c, struct port *q);
/** The line it's at, as PIPEDSL has it; and how long, in ns, until it gets to one. */
u32 pipe_line(struct card *c, const struct pipe *p);
u64 pipe_until(struct card *c, const struct pipe *p, u32 line);
/** Something happened of what `i` has bits for. */
void happened(struct card *c, struct irqs *i, u32 bits);
struct irqs irqs_new(struct card *c, u32 at, const char *name, u32 bit, u32 wells);
void underrun(struct card *c, struct pipe *p);
/** The timing in a pipe's registers. */
struct timing timing_of(struct card *c, const struct pipe *p);

// ---------------------------------------------------------- display_plane.c

void planes_new(struct card *c, struct pipe *p);
/** At a vblank: what was armed is shown from now on. Gives the interrupts of that. */
u32 planes_latch(struct card *c, struct pipe *p);
/** After the pipe has gone off, or another well has. */
void planes_forget(struct card *c, struct pipe *p);
const char *layer_name(const struct pipe *p, int layer);
/** It's off from the next vblank on. */
bool layer_goes(struct card *c, const struct pipe *p, int layer);
/** Bytes from one row to the next, and in all from its surface's address on. */
u32 layer_stride(const struct layer *l, int layer);
u64 layer_bytes(const struct layer *l, int layer);
/** Bytes of a pixel; 0: such a format there isn't (PLANE_CTL's bits 27:23). */
u32 format_bytes(u32 control);
u32 layer_surface(const struct layer *l, int layer);
/**
 * Whether that's the address of a table of the picture's pages, with entries like the GGTT's, and not the picture's (Linux's intel_dpt.c, "display
 * page table"): so it is from display 13 on for every plane in tiles, unless PLANE_CHICKEN's bit 19 says otherwise.
 */
bool layer_by_table(const struct layer *l, int layer);
/** The pointer's width and height; 0: a kind this doesn't know. */
u32 pointer_size(u32 control);

// ----------------------------------------------------------- display_color.c

void color_new(struct card *c, struct pipe *p);
/** What a pipe does to its colors on their way out: its tables, and its matrix. */
struct colors {
  /** Whether it does anything at all. */
  bool any, matrix;
  /** A color's 8 bits as they go in, and what comes out for each of 1024 steps. */
  float in[3][256];
  u8 out[3][1024];
  float m[9], pre[3], post[3];
  /** Without a matrix: what comes of each, where it is in a pixel. */
  u32 each[3][256];
};
void colors_of(struct card *c, const struct pipe *p, struct colors *o);
void color_out(const struct colors *o, u32 *pixels, size_t n);

// ----------------------------------------------------------- display_port.c

void ports_new(struct card *c);
void port_reset(struct card *c, struct port *q);
/** As the firmware leaves the one with the monitor: 148.5 MHz. */
void port_light(struct card *c, struct port *q);
struct port *port_by_clock(struct card *c, u32 clk_sel);
struct port *port_by_function(struct card *c, u32 func);

// ----------------------------------------------- display_ddc.c, display_aux.c

void ddc_new(struct card *c);
void ddc_reset(struct card *c);
void aux_new(struct card *c);
void aux_reset(struct card *c);
/** A monitor came or went. */
void plugged(struct card *c, struct port *q, bool there);

// -------------------------------------------------------- display_monitor.c

void monitor_new(struct card *c);
void monitor_reset(struct card *c);
/** The port that the monitor is on; NULL: there's none. */
struct port *monitor_port(struct card *c);
/** Why the monitor shows nothing of such a signal; NULL: it does. */
const char *monitor_refuses(struct card *c, const struct timing *t);
/** Its side of the I2C bus: whether anybody has that address; a byte; one for it. */
bool i2c_start(struct card *c, u32 address, bool read);
u8 i2c_get(struct card *c);
bool i2c_put(struct card *c, u8 v);
void i2c_stop(struct card *c);
bool monitor_is_dp(struct card *c);
/** DisplayPort's side channel: a request of n bytes, and its answer of at most 20, whose length is given; 0: nobody's there. */
u32 aux_ask(struct card *c, const struct port *q, const u8 *ask, u32 n, u8 *answer);

// ----------------------------------------------------------- display_dmc.c

void dmc_new(struct card *c);
bool dmc_loaded(struct card *c);

// -------------------------------------------- display_dsb.c, display_rest.c

void dsb_new(struct card *c, struct pipe *p);
/** A vblank has begun; the pipe has gone off. */
void dsb_blank(struct card *c, struct pipe *p);
void dsb_forget(struct card *c, struct pipe *p);
void rest_new(struct card *c);

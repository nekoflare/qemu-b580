// The display of an Arc B580: finding what's lit, and setting another mode on
// an HDMI port, as an example of how that's done. What the registers are, and
// the order of things, is as Linux's display driver has it (i915/display/,
// display 14.01), whose functions are named where each step begins.
//
// Whoever switched the card on has lit a mode: its power wells, its clock
// (CDCLK), its buffer (DBUF) and that mode are there. So none of that is
// done here, and a mode that would need more than the first one had (of the
// clock, the buffer, the memory's speed) isn't offered.
#include "arc.h"

#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define BIT(n) (1u << (n))
#define PAGE 4096u

const struct timing ARC_MODES[] = {
    // CTA-861's code 4; VESA's (DMT) for the others.
    {74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, true, true},
    {83500, 1280, 1352, 1480, 1680, 800, 803, 809, 831, false, true},
    {65000, 1024, 1048, 1184, 1344, 768, 771, 777, 806, false, false},
    {40000, 800, 840, 968, 1056, 600, 601, 605, 628, true, true},
    {25175, 640, 656, 752, 800, 480, 490, 492, 525, false, false},
};
const u32 ARC_MODE_COUNT = COUNT(ARC_MODES);

// --------------------------------------------------------------- registers

// A pipe's, 0x1000 apart: intel_display_regs.h, skl_universal_plane_regs.h.
enum {
  HTOTAL = 0x60000,
  HBLANK = 0x60004,
  HSYNC = 0x60008,
  VTOTAL = 0x6000c,
  VBLANK = 0x60010,
  VSYNC = 0x60014,
  PIPESRC = 0x6001c,
  VSYNCSHIFT = 0x60028,
  TRANS_MULT = 0x6002c,
  CONTEXT_LATENCY = 0x6007c,
  VIDEO_DIP_CTL = 0x60200,
  DDI_FUNC_CTL = 0x60400,
  DDI_FUNC_CTL2 = 0x60404,
  VRR_CTL = 0x60420,
  CHICKEN_TRANS = 0x604e0,
  PIPEDSL = 0x70000,
  TRANSCONF = 0x70008,
  PIPE_FRMCOUNT = 0x70040,
  CURCNTR = 0x70080,
  PLANE_CTL = 0x70180,
  PLANE_STRIDE = 0x70188,
  PLANE_POS = 0x7018c,
  PLANE_SIZE = 0x70190,
  PLANE_SURF = 0x7019c,
  PLANE_OFFSET = 0x701a4,
};
// A pipe's, 4 apart; and the whole display's.
enum {
  TRANS_CLK_SEL = 0x46140,
  WM_LINETIME = 0x45270,
  PWR_WELL_CTL1 = 0x45400,
  PWR_WELL_CTL2 = 0x45404,
  CHICKEN_MISC_2 = 0x42084,
};
// A port's, 0x100 apart, and its PHY's, 0x200 apart: intel_cx0_phy_regs.h.
enum {
  DDI_BUF_CTL = 0x64300,
  DDI_CLK_VALFREQ = 0x64330,
  PORT_BUF_CTL1 = 0x16f200,
  PORT_BUF_CTL2 = 0x16f204,
  PORT_BUF_CTL3 = 0x16f208,
  M2P_MSGBUS_CTL = 0x16f240,    // lane 1's is 4 on
  P2M_MSGBUS_STATUS = 0x16f248, // lane 1's is 4 on
  MSGBUS_TIMER = 0x16f258,      // lane 1's is 4 on
  PORT_CLOCK_CTL = 0x16f260,
};
enum { GMBUS0 = 0xc5100, GMBUS1 = 0xc5104, GMBUS2 = 0xc5108, GMBUS3 = 0xc510c, GMBUS4 = 0xc5110 };
/** The GGTT's entries, 8 bytes for each page. */
enum { GGTT = 0x800000 };

#define ON BIT(31)
/** TRANSCONF's: it runs, whatever's been asked for. */
#define RUNS BIT(30)

static u32 get(struct arc *a, u32 at) { return a->read(a->of, at); }
static void put(struct arc *a, u32 at, u32 v) { a->write(a->of, at, v); }
static void change(struct arc *a, u32 at, u32 clear, u32 set) { put(a, at, (get(a, at) & ~clear) | set); }
static u32 pipe_get(struct arc *a, u32 at) { return get(a, at + (u32)a->pipe * 0x1000); }
static void pipe_put(struct arc *a, u32 at, u32 v) { put(a, at + (u32)a->pipe * 0x1000, v); }
static void pipe_change(struct arc *a, u32 at, u32 clear, u32 set) { change(a, at + (u32)a->pipe * 0x1000, clear, set); }
static u32 ddi(const struct arc *a, u32 at) { return at + (u32)a->port * 0x100; }
static u32 phy(const struct arc *a, u32 at) { return at + (u32)a->port * 0x200; }

/** Until those bits are as wanted; false after that many microseconds. */
static bool until(struct arc *a, u32 at, u32 bits, u32 wanted, u32 us) {
  for (u32 went = 0;; went += 10) {
    if ((get(a, at) & bits) == wanted) return true;
    if (went >= us) return false;
    a->wait(a->of, 10);
  }
}
static bool frames(struct arc *a, u32 n) {
  const u32 from = pipe_get(a, PIPE_FRMCOUNT);
  for (u32 ms = 0; ms < 100 * n; ms++) {
    if (pipe_get(a, PIPE_FRMCOUNT) - from >= n) return true;
    a->wait(a->of, 1000);
  }
  return false;
}

// -------------------------------------------------------------- what's lit

static u16 low(u32 v) { return (u16)((v & 0xffff) + 1); }
static u16 high(u32 v) { return (u16)((v >> 16) + 1); }

const char *arc_look(struct arc *a) {
  // A pipe's registers are there only while its power well is on: wells 5 to 8 are pipes A's to D's, 2i a well's state.
  const u32 wells = get(a, PWR_WELL_CTL1) | get(a, PWR_WELL_CTL2);
  if (wells == ~0u) return "the card isn't there";
  a->pipe = -1;
  for (int p = 0; p < 4 && a->pipe < 0; p++) {
    if ((wells & BIT(2 * (5 + p))) == 0) continue;
    a->pipe = p;
    if ((pipe_get(a, DDI_FUNC_CTL) & ON) == 0 || (pipe_get(a, TRANSCONF) & (ON | RUNS)) != (ON | RUNS)) a->pipe = -1;
  }
  if (a->pipe < 0) return "no pipe is lit";

  // 30:27 is the port's number + 1, of which TC1's is 3 (intel_display_limits.h); 26:24 what it speaks.
  const u32 func = pipe_get(a, DDI_FUNC_CTL), port = (func >> 27 & 15) - 4;
  a->port = port < 4 ? (int)port : -1;
  a->tmds = a->port >= 0 && (func >> 24 & 7) <= 1;
  a->reversed = a->port >= 0 && (get(a, ddi(a, DDI_BUF_CTL)) & BIT(16)) != 0;
  const u32 h = pipe_get(a, HTOTAL), hs = pipe_get(a, HSYNC), v = pipe_get(a, VTOTAL), vs = pipe_get(a, VSYNC);
  a->first = (struct timing){
      .khz = a->tmds ? get(a, ddi(a, DDI_CLK_VALFREQ)) : 0,
      .width = low(h), .hsync_from = low(hs), .hsync_to = high(hs), .htotal = high(h),
      .height = low(v), .vsync_from = low(vs), .vsync_to = high(vs), .vtotal = high(v),
      .h_positive = (func & BIT(16)) != 0, .v_positive = (func & BIT(17)) != 0,
  };
  a->now = a->first;

  // Plane 1 has to be on, and show plain linear XRGB8888 from the upper left on.
  const u32 plane = pipe_get(a, PLANE_CTL);
  if ((plane & ON) == 0) return "the lit pipe's plane is off";
  if ((plane & 0x0ff09c00) != 0x04000000) return "the picture isn't linear XRGB8888";
  const u32 size = pipe_get(a, PLANE_SIZE);
  if (low(size) != a->first.width || high(size) != a->first.height || pipe_get(a, PLANE_POS) != 0 || pipe_get(a, PLANE_OFFSET) != 0)
    return "the picture doesn't fill the screen";
  a->surface = pipe_get(a, PLANE_SURF) & ~(PAGE - 1);
  a->stride = (pipe_get(a, PLANE_STRIDE) & 0xfff) * 64;
  if (a->stride < a->first.width * 4u) return "the picture's lines overlap";

  // Where that is in video memory. (The CPU sees all of that in BAR 2, and it's to see the picture in one piece.)
  const u32 pages = (a->stride * a->first.height + PAGE - 1) / PAGE;
  for (u32 i = 0; i < pages; i++) {
    const u32 at = GGTT + (a->surface / PAGE + i) * 8;
    const u64 entry = get(a, at) | (u64)get(a, at + 4) << 32;
    // Bit 0: it's there; bit 1: in video memory, not the computer's.
    if ((entry & 3) != 3) return "the picture isn't in video memory";
    const u64 vram = entry & 0x000ffffffffff000;
    if (i == 0) a->vram = vram;
    if (vram != a->vram + i * (u64)PAGE) return "the picture is in pieces";
  }
  return NULL;
}

// ------------------------------------------------- the monitor's EDID (DDC)

/** GMBUS2: 11 four bytes are there, 14 all are, 10 nobody answered, 9 it's busy. */
static bool gmbus_wait(struct arc *a, u32 bit) {
  for (u32 went = 0; went < 50000; went += 50) {
    const u32 v = get(a, GMBUS2);
    if ((v & BIT(10)) != 0) return false;
    if ((v & bit) != 0) return true;
    a->wait(a->of, 50);
  }
  return false;
}
/** do_gmbus_xfer, gmbus_index_xfer (intel_gmbus.c): the controller itself tells the monitor which byte to begin at. */
static bool gmbus_block(struct arc *a, u32 block, u8 *to) {
  put(a, GMBUS4, 0);
  // TC1's to TC4's pins, at 100 kHz.
  put(a, GMBUS0, 9 + (u32)a->port);
  // Go; an index, then wait; 128 bytes from there, of the EDID's address (0x50), to be read.
  put(a, GMBUS1, BIT(30) | BIT(26) | BIT(25) | 128u << 16 | (block * 128) << 8 | 0x50 << 1 | 1);
  bool good = true;
  for (u32 i = 0; i < 128 && good; i += 4) {
    good = gmbus_wait(a, BIT(11));
    const u32 v = good ? get(a, GMBUS3) : 0;
    for (u32 k = 0; k < 4; k++) to[i + k] = (u8)(v >> (8 * k));
  }
  if (good && gmbus_wait(a, BIT(14))) {
    // Stop.
    put(a, GMBUS1, BIT(30) | BIT(27));
    until(a, GMBUS2, BIT(9), 0, 10000);
  } else {
    // First idle, and only then is the error cleared: else the bus stays busy.
    until(a, GMBUS2, BIT(9), 0, 10000);
    put(a, GMBUS1, BIT(31));
    put(a, GMBUS1, 0);
  }
  put(a, GMBUS0, 0);
  // It's free again: reading GMBUS2 took it, and Intel's driver for Windows waits until nobody has it.
  put(a, GMBUS2, BIT(15));
  return good;
}
bool arc_edid(struct arc *a, u32 block, u8 *to) {
  if (a->port < 0 || block > 1) return false;
  for (int tries = 0; tries < 2; tries++) {
    if (!gmbus_block(a, block, to)) continue;
    u8 sum = 0;
    for (u32 i = 0; i < 128; i++) sum += to[i];
    if (sum == 0 && (block > 0 || (to[0] == 0 && to[1] == 0xff))) return true;
  }
  return false;
}

/** Whether a detailed timing (18 bytes) is that one, its clock apart. */
static bool detailed(const u8 *d, const struct timing *t) {
  if (d[0] == 0 && d[1] == 0) return false;
  return (d[2] | (d[4] & 0xf0) << 4) == t->width && (d[5] | (d[7] & 0xf0) << 4) == t->height &&
         (d[3] | (d[4] & 0x0f) << 8) == t->htotal - t->width && (d[6] | (d[7] & 0x0f) << 8) == t->vtotal - t->height;
}
bool arc_offers(const struct arc *a, const struct timing *t, const u8 *e, u32 n) {
  // Only what an HDMI port can do, and no faster than what the first mode asked of the display's clocks.
  if (!a->tmds || n == 0 || t->khz > a->first.khz || t->width > a->first.width || t->height > a->first.height) return false;
  if (t->width == a->first.width && t->height == a->first.height) return false;
  // Established timings: a bit each.
  if (t->width == 640 && (e[35] & 0x20)) return true;
  if (t->width == 800 && (e[35] & 0x01)) return true;
  if (t->width == 1024 && (e[36] & 0x08)) return true;
  // Standard timings, two bytes each: the width, the shape, and the rate, which is 60 for all of ours.
  static const u8 shape[4][2] = {{16, 10}, {4, 3}, {5, 4}, {16, 9}};
  for (u32 i = 38; i < 54; i += 2) {
    const u32 width = (e[i] + 31u) * 8, s = e[i + 1] >> 6;
    if (e[i] != 1 && width == t->width && width * shape[s][1] / shape[s][0] == t->height && (e[i + 1] & 63) == 0) return true;
  }
  for (u32 i = 54; i < 126; i += 18)
    if (detailed(e + i, t)) return true;
  if (n < 2 || e[128] != 2) return false;
  // CTA-861's block: byte 2 is where its detailed timings begin, and the data blocks before them name modes by code.
  const u8 *c = e + 128;
  const u32 end = c[2] < 127 ? c[2] : 127;
  for (u32 i = 4; i < end; i += 1 + (c[i] & 31u)) {
    if (c[i] >> 5 != 2) continue;
    for (u32 k = 1; k <= (c[i] & 31u) && i + k < end; k++)
      if ((c[i + k] & 127) == (t->width == 1280 && t->height == 720 ? 4 : t->width == 640 ? 1 : 0)) return true;
  }
  for (u32 i = end; i >= 4 && i + 18 <= 127; i += 18)
    if (detailed(c + i, t)) return true;
  return false;
}

// ------------------------------------------------------- the PHY's registers

// They're reached by messages, a byte each; and its memory, by those (intel_cx0_phy.c).
enum { LANE0 = 1, LANE1 = 2, BOTH = 3 };
enum { WRITE = 1, WRITE_COMMITTED = 2, READ = 3 };
/** A PHY's own registers: PHY_C20_* (intel_cx0_phy_regs.h). */
enum {
  TX1_CONTROL2 = 0x402,
  TX2_CONTROL2 = 0x602,
  SRAM_WRITE_ADDRESS = 0xc02, // high byte in the next one, as the others
  SRAM_WRITE_DATA = 0xc04,
  SERDES_RATE = 0xd00,
  HDMI_RATE = 0xd01,
  CUSTOM_WIDTH = 0xd02,
  LEVEL_OVERRIDE = 0xd71,
  LEVELS = 0xd80,
};

/** __intel_cx0_read_once, __intel_cx0_write_once, and the reset of the bus which this display wants after each (intel_cx0_bus_reset). */
static bool message_once(struct arc *a, u32 lane, u32 what, u32 address, u32 data, u8 *answer) {
  const u32 ask = phy(a, M2P_MSGBUS_CTL) + lane * 4, status = phy(a, P2M_MSGBUS_STATUS) + lane * 4;
  bool good = until(a, ask, ON, 0, 1000);
  // (What's written to the answer's flags clears them: 31 there's one, 15 it's an error.)
  put(a, status, get(a, status) | ON | BIT(15));
  if (good) {
    put(a, ask, ON | what << 27 | data << 16 | address);
    if (what == WRITE) {
      good = until(a, ask, ON, 0, 1000) && (get(a, status) & BIT(15)) == 0;
    } else {
      good = until(a, status, ON, ON, 1000);
      const u32 v = get(a, status);
      // 30:27 say what it answers: 4 a read, 5 a write.
      good = good && (v & BIT(15)) == 0 && (v >> 27 & 15) == (what == READ ? 4 : 5);
      if (answer != NULL) *answer = (u8)(v >> 16);
    }
  }
  put(a, ask, BIT(15));
  good = until(a, ask, BIT(15), 0, 1000) && good;
  put(a, status, get(a, status) | ON | BIT(15));
  return good;
}
static bool message(struct arc *a, u32 lane, u32 what, u32 address, u32 data, u8 *answer) {
  for (int tries = 0; tries < 3; tries++)
    if (message_once(a, lane, what, address, data, answer)) return true;
  return false;
}
/** intel_cx0_rmw, on the lanes of a mask. */
static bool phy_change(struct arc *a, u32 lanes, u32 address, u32 clear, u32 set) {
  for (u32 lane = 0; lane < 2; lane++) {
    if ((lanes & BIT(lane)) == 0) continue;
    u8 was = 0;
    if (!message(a, lane, READ, address, 0, &was)) return false;
    const u32 now = (was & ~clear) | set;
    if (now != was && !message(a, lane, WRITE_COMMITTED, address, now, NULL)) return false;
  }
  return true;
}
/** intel_c20_sram_write: 16 bits, by lane 0. */
static bool phy_store(struct arc *a, u32 address, u32 v) {
  return message(a, 0, WRITE, SRAM_WRITE_ADDRESS + 1, address >> 8, NULL) &&
         message(a, 0, WRITE, SRAM_WRITE_ADDRESS, address & 0xff, NULL) &&
         message(a, 0, WRITE, SRAM_WRITE_DATA + 1, v >> 8, NULL) &&
         message(a, 0, WRITE_COMMITTED, SRAM_WRITE_DATA, v & 0xff, NULL);
}
/** intel_cx0_powerdown_change_sequence: both lanes into a power state. */
static bool phy_power(struct arc *a, u32 state) {
  change(a, phy(a, PORT_BUF_CTL2), 0x00ff0000, state << 20 | state << 16);
  for (u32 lane = 0; lane < 2; lane++) until(a, phy(a, M2P_MSGBUS_CTL) + lane * 4, ON, 0, 1000);
  change(a, phy(a, PORT_BUF_CTL2), 0, 0x03000000);
  return until(a, phy(a, PORT_BUF_CTL2), 0x03000000, 0, 2000);
}
enum { P2_READY = 2, P4_GATED = 12 };

// ----------------------------------------------------------------- its PLL

/** What the PHY makes a clock of: the words of a context of its memory. */
struct pll {
  u16 tx[3], cmn[4], mpllb[11];
};
static u32 log2_of(u64 v) {
  u32 n = 0;
  while (v >>= 1) n++;
  return n;
}
/** intel_c20_compute_hdmi_tmds_pll, for this display's kind of transmitter; and the words that Intel gives for 74.25 and 148.5 MHz, which go before those (mtl_c20_hdmi_tables). */
static struct pll pll_for(u32 khz) {
  struct pll p = {.tx = {0xbe88, 0x9800, 0}, .cmn = {0x0500, 0x0005, 0, 0}};
  static const u16 cta[11] = {0x409a, 0x7d20, 0xca06, 0xbe40, 0, 0, 0x2200, 1, 0x5800, 0, 1};
  if (khz == 148500 || khz == 74250) {
    for (u32 i = 0; i < 11; i++) p.mpllb[i] = cta[i];
    if (khz == 74250) p.mpllb[0] = 0x609a, p.mpllb[1] = 0x7d40;
    return p;
  }
  // Ten bits on the wire for a color's eight. The VCO runs at that times a power of two, and the divider after it takes it back.
  const u64 rate = khz * 10000ull;
  const u32 divider = log2_of(9999999999ull / rate), shift = log2_of(4999999999ull * 256 / rate);
  const u64 vco = (rate << shift) >> 8;
  // A sixteenth of the crystal's 38.4 MHz, as 4.28 bits.
  const u64 multiplier = (vco << 28) / (38400000 >> 4);
  const u32 word = (u32)((vco * 16 + rate / 2) / rate) & 0xff;
  const u32 range = vco <= 3000000000ull ? 3 : vco <= 3500000000ull ? 2 : vco <= 4000000000ull ? 1 : 0;
  p.tx[1] = 0x5800;
  p.mpllb[0] = (u16)(divider << 13 | 2 * (u32)(multiplier >> 32));
  p.mpllb[1] = (u16)(31 << 10 | 1 << 8 | word);
  p.mpllb[2] = (u16)(range << 14 | 20 << 7 | 6);
  p.mpllb[3] = 2 << 14 | 30 << 7 | 28;
  p.mpllb[6] = 0x2200;
  p.mpllb[7] = 0xffff;
  p.mpllb[8] = (u16)(multiplier >> 16);
  p.mpllb[9] = (u16)multiplier;
  p.mpllb[10] = 1;
  return p;
}

/** PORT_CLOCK_CTL's, of a lane: 31 the PLL's asked for, 30 it's there, 29 its reference is, 28 that's there. Lane 1's are 4 lower. */
#define PLL_ASKED(lane) BIT(31 - 4 * (lane))
#define PLL_THERE(lane) BIT(30 - 4 * (lane))
#define REF_ASKED(lane) BIT(29 - 4 * (lane))
#define REF_THERE(lane) BIT(28 - 4 * (lane))

/** intel_cx0pll_disable */
static void pll_stop(struct arc *a) {
  const u32 clock = phy(a, PORT_CLOCK_CTL);
  phy_power(a, P4_GATED);
  change(a, clock, PLL_ASKED(0) | PLL_ASKED(1) | REF_ASKED(0) | REF_ASKED(1), 0);
  put(a, ddi(a, DDI_CLK_VALFREQ), 0);
  until(a, clock, PLL_THERE(0) | PLL_THERE(1) | REF_THERE(0) | REF_THERE(1), 0, 100);
  // No clock to the port, and that gated.
  change(a, clock, 0xf000, 0);
  change(a, clock, BIT(10), 0);
}
/** intel_cx0pll_enable, whose numbers these are. */
static const char *pll_start(struct arc *a, u32 khz) {
  const u32 clock = phy(a, PORT_CLOCK_CTL), ctl2 = phy(a, PORT_BUF_CTL2), lane = a->reversed ? 1 : 0;
  // 4. How long a message may take, before the first one.
  change(a, phy(a, MSGBUS_TIMER), 0xffffff, 0xa000);
  change(a, phy(a, MSGBUS_TIMER) + 4, 0xffffff, 0xa000);
  // 1. The clocks' ways (intel_program_port_clock_ctl): the port has the PHY's (8), let through; no spread spectrum.
  change(a, phy(a, PORT_BUF_CTL1), BIT(16), a->reversed ? BIT(16) : 0);
  change(a, clock, BIT(8) | 0xf000 | 3, (a->reversed ? BIT(8) : 0) | 0x8000 | BIT(10));
  // 2. Out of reset (intel_cx0_phy_lane_reset).
  if (!until(a, phy(a, PORT_BUF_CTL1), BIT(24), BIT(24), 100)) return "the port's PHY isn't ready";
  change(a, ctl2, 0, 0xc0000000);
  if (!until(a, ctl2, 0x30000000, 0x30000000, 100)) return "the port's PHY doesn't go into reset";
  change(a, clock, REF_ASKED(0) | REF_ASKED(1), REF_ASKED(lane));
  if (!until(a, clock, REF_THERE(0) | REF_THERE(1), REF_THERE(lane), 100)) return "the port's PHY has no reference clock";
  phy_power(a, P2_READY);
  change(a, ctl2, 0xf0, P2_READY << 4);
  change(a, phy(a, PORT_BUF_CTL3), 0xff0f, 0);
  change(a, ctl2, 0xc0000000, 0);
  if (!until(a, ctl2, 0x30000000, 0, 15000)) return "the port's PHY stays in reset";
  // 3. Ready.
  if (!phy_power(a, P2_READY)) return "the port's PHY doesn't become ready";
  // 5. The words (intel_c20_pll_program). There are two contexts: the one that isn't in use is written, and then used.
  static const u16 tx[2] = {0xcf5e, 0xcf5a}, cmn[2] = {0xce8e, 0xce89}, mpllb[2] = {0xccc2, 0xccb6};
  u8 rate = 0;
  bool good = message(a, 0, READ, SERDES_RATE, 0, &rate);
  const u32 into = (rate & 1) ^ 1;
  const struct pll p = pll_for(khz);
  for (u32 i = 0; i < 3; i++) good = good && phy_store(a, tx[into] - i, p.tx[i]);
  for (u32 i = 0; i < 4; i++) good = good && phy_store(a, cmn[into] - i, p.cmn[i]);
  for (u32 i = 0; i < 11; i++) good = good && phy_store(a, mpllb[into] - i, p.mpllb[i]);
  good = good && phy_change(a, BOTH, CUSTOM_WIDTH, 3, 0) &&
         // Neither DisplayPort nor HDMI 2.1's rates; and the context, last.
         phy_change(a, BOTH, SERDES_RATE, 0xde, 0) && phy_change(a, BOTH, HDMI_RATE, 3, 0) &&
         phy_change(a, BOTH, SERDES_RATE, 1, into) &&
         // 6. All four transmitters: none of them off.
         phy_change(a, BOTH, TX1_CONTROL2, BIT(6), 0) && phy_change(a, BOTH, TX2_CONTROL2, BIT(6), 0);
  if (!good) return "the port's PHY doesn't answer";
  // 8 to 10.
  put(a, ddi(a, DDI_CLK_VALFREQ), khz);
  change(a, clock, PLL_ASKED(0) | PLL_ASKED(1), PLL_ASKED(lane));
  if (!until(a, clock, PLL_THERE(0) | PLL_THERE(1), PLL_THERE(lane), 3200)) return "the port's PLL doesn't lock";
  return NULL;
}
/** intel_cx0_phy_set_signal_levels, with those Linux has for TMDS (_mtl_c20_trans_hdmi's first): a swing of 48, no emphasis. */
static bool levels(struct arc *a) {
  bool good = true;
  for (u32 tx = 0; tx < 4; tx++) {
    const u32 lane = tx >> 1, at = LEVELS + (lane ^ (tx & 1)) * 0x10;
    good = good && phy_change(a, BIT(lane), at, 0x3f, 0) && phy_change(a, BIT(lane), at + 1, 0x3f, 48) &&
           phy_change(a, BIT(lane), at + 2, 0x3f, 0);
  }
  return good && phy_change(a, BOTH, LEVEL_OVERRIDE, 0, 5);
}

// ----------------------------------------------------------------- a mode

/** Whatever's armed here is shown from the next vblank on, and all of it together, if that isn't about to begin. */
static void away_from_vblank(struct arc *a) {
  const u32 v = pipe_get(a, VTOTAL), total = high(v), height = low(v);
  for (u32 tries = 0; tries < 500; tries++) {
    const u32 line = ((pipe_get(a, PIPEDSL) & 0xfffff) + 1) % total;
    if (line + total / 50 < height || line >= height) return;
    a->wait(a->of, 10);
  }
}
/** All off, from the picture down to the PLL: hsw_crtc_disable (intel_display.c), intel_ddi_post_disable_hdmi (intel_ddi.c). */
static void down(struct arc *a) {
  away_from_vblank(a);
  pipe_put(a, PLANE_CTL, 0);
  pipe_put(a, PLANE_SURF, 0);
  frames(a, 2);
  pipe_change(a, TRANSCONF, ON, 0);
  until(a, TRANSCONF + (u32)a->pipe * 0x1000, RUNS, 0, 100000);
  pipe_put(a, VRR_CTL, 0);
  pipe_put(a, DDI_FUNC_CTL2, 0);
  // On, the port, and what it speaks.
  pipe_change(a, DDI_FUNC_CTL, 0xff000000, 0);
  pipe_change(a, VIDEO_DIP_CTL, BIT(12), 0);
  change(a, ddi(a, DDI_BUF_CTL), ON, 0);
  until(a, phy(a, PORT_BUF_CTL1), BIT(7), BIT(7), 10000);
  change(a, phy(a, PORT_BUF_CTL1), BIT(29), 0);
  until(a, phy(a, PORT_BUF_CTL1), BIT(28), 0, 100);
  put(a, TRANS_CLK_SEL + (u32)a->pipe * 4, 0);
  pll_stop(a);
}
static u32 both(u32 upper, u32 lower) { return (upper - 1) << 16 | (lower - 1); }

/** hsw_crtc_enable, with intel_ddi_pre_enable_hdmi and intel_ddi_enable_hdmi. func, dip: what the first mode had, as HDMI or DVI. */
static const char *up(struct arc *a, const struct timing *t, u32 func, u32 dip) {
  const char *why = pll_start(a, t->khz);
  if (why != NULL) return why;
  // Its clock is that of the PHY's number + 1, of which TC1's is 5 (intel_ddi_enable_transcoder_clock).
  put(a, TRANS_CLK_SEL + (u32)a->pipe * 4, (u32)(a->port + 6) << 28);
  // The AVI infoframe: the first one's, which says nothing of a mode. (Its words are still there, and may be changed only now.)
  pipe_change(a, VIDEO_DIP_CTL, 0, dip & BIT(12));

  pipe_put(a, PIPESRC, both(t->width, t->height));
  pipe_put(a, CONTEXT_LATENCY, 0);
  pipe_put(a, VSYNCSHIFT, 0);
  pipe_put(a, HTOTAL, both(t->htotal, t->width));
  pipe_put(a, HBLANK, both(t->htotal, t->width));
  pipe_put(a, HSYNC, both(t->hsync_to, t->hsync_from));
  pipe_put(a, VTOTAL, both(t->vtotal, t->height));
  pipe_put(a, VBLANK, both(t->vtotal, t->height));
  pipe_put(a, VSYNC, both(t->vsync_to, t->vsync_from));
  pipe_put(a, TRANS_MULT, 0);
  // A line's time in eighths of a microsecond (hsw_set_linetime_wm).
  put(a, WM_LINETIME + (u32)a->pipe * 4, (t->htotal * 8000u + t->khz - 1) / t->khz);
  func &= ~(BIT(17) | BIT(16));
  pipe_put(a, DDI_FUNC_CTL, func | ON | (t->v_positive ? BIT(17) : 0) | (t->h_positive ? BIT(16) : 0));
  // (DP_FEC_BS_JITTER_WA on, DP_DSC_INSERT_SF_AT_EOL_WA off: intel_enable_transcoder.)
  pipe_change(a, CHICKEN_TRANS, BIT(4), BIT(15));
  pipe_put(a, TRANSCONF, ON);

  // The link between the pipes and the port; the levels; four lanes; and the port.
  const u32 reversed = a->reversed ? BIT(16) : 0;
  change(a, phy(a, PORT_BUF_CTL1), 0, BIT(29));
  if (!until(a, phy(a, PORT_BUF_CTL1), BIT(28), BIT(28), 100)) return "the port has no link to the pipes";
  if (!levels(a)) return "the port's PHY doesn't answer";
  change(a, phy(a, PORT_BUF_CTL1), BIT(16) | 0xe, 3 << 1 | reversed);
  put(a, ddi(a, DDI_BUF_CTL), ON | 3 << 1 | reversed);
  if (!until(a, phy(a, PORT_BUF_CTL1), BIT(7), 0, 10000)) return "the port stays idle";
  if (!until(a, TRANSCONF + (u32)a->pipe * 0x1000, RUNS, RUNS, 100000) || !frames(a, 1)) return "the pipe stands still";
  return NULL;
}
/** The picture: as the first one was, but for its size. Its part of the buffer and its watermarks stay, which are enough for less. */
static void show(struct arc *a, const struct timing *t) {
  // Before any plane goes on, on this display: icl_display_core_init (intel_display_power.c), its step 9.
  change(a, CHICKEN_MISC_2, BIT(27), BIT(0));
  pipe_put(a, PLANE_STRIDE, t->width * 4 / 64);
  pipe_put(a, PLANE_POS, 0);
  pipe_put(a, PLANE_SIZE, both(t->height, t->width));
  pipe_put(a, PLANE_OFFSET, 0);
  away_from_vblank(a);
  // On, XRGB8888, linear. PLANE_SURF arms what was written before it.
  pipe_put(a, PLANE_CTL, ON | 8 << 23);
  pipe_put(a, PLANE_SURF, a->surface);
  frames(a, 1);
}

const char *arc_set(struct arc *a, const struct timing *t) {
  if (!a->tmds) return "only HDMI's modes can be set";
  if (t->width % 16 != 0 || t->khz < 25175 || t->khz > a->first.khz) return "that mode can't be set";
  const u32 func = pipe_get(a, DDI_FUNC_CTL), dip = pipe_get(a, VIDEO_DIP_CTL);
  const struct timing before = a->now;
  // (Nobody has a pointer on yet: it would have to go first.)
  if ((pipe_get(a, CURCNTR) & 0x27) != 0) return "somebody shows a pointer";
  down(a);
  const char *why = up(a, t, func, dip);
  if (why != NULL) {
    // Back to what was, once: a dark monitor helps nobody.
    down(a);
    t = &before;
    if (up(a, t, func, dip) != NULL) return why;
  }
  show(a, t);
  a->now = *t;
  a->stride = t->width * 4u;
  return why;
}

// What of the display's registers only keeps what's written, because nothing
// here comes of it: colors of sound, self refresh, stream compression, HDCP,
// clock gating, workarounds. A driver finds them, and reads what it wrote.
#include "display.h"

/** How often there's one: once; for each transcoder, or each pipe (in their wells), so far apart. */
enum each { ONCE, TRANSCODER, PIPE };
static const struct {
  u32 at;
  u16 n;
  u8 each;
  u32 step;
  const char *name;
  u32 value;
} REST[] = {
    // VGA, which the firmware leaves off.
    {0x41000, 1, ONCE, 0, "VGACNTRL", 0x80000000},
    {0x42004, 1, ONCE, 0, "ILK_DISPLAY_CHICKEN2", 0},
    {0x42020, 1, ONCE, 0, "FUSE_STRAP3", 0},
    {0x42060, 1, ONCE, 0, "RM_TIMEOUT", 0},
    {0x420e0, 1, ONCE, 0, "RM_TIMEOUT_REG_CAPTURE", 0},
    {0x42090, 1, ONCE, 0, "CHICKEN_PAR2_1", 0},
    // Compression of the picture's memory, which no B580 does (Wa_16023588340).
    {0x43200, 16, ONCE, 0, "FBC_A", 0},
    {0x43240, 16, ONCE, 0, "FBC_B", 0},
    {0x50380, 2, ONCE, 0, "MSG_FBC_REND_STATE", 0},
    {0x44040, 1, ONCE, 0, "GEN7_ERR_INT", 0},
    {0x44050, 1, ONCE, 0, "DERRMR", ONES},
    {0x4421c, 1, ONCE, 0, "XELPD_DISPLAY_ERR_FATAL_MASK", ONES},
    {0x45010, 1, ONCE, 0, "GEN7_MSG_CTL", 0},
    {0x45038, 1, ONCE, 0, "MBUS_ABOX_CTL_S0", 0},
    {0x45048, 1, ONCE, 0, "MBUS_ABOX_CTL_S1", 0},
    {0x45050, 1, ONCE, 0, "HDPORT_STATE", 0},
    {0x45300, 1, ONCE, 0, "RR_HW_CTL", 0},
    {0x456a0, 1, ONCE, 0, "CMTG_SCANLINE_GB1", 0},
    {0x457b4, 2, ONCE, 0, "DC_COUNT", 0},
    {0x46160, 1, ONCE, 0, "CMTG_CLK_SEL", 0},
    {0x46200, 1, ONCE, 0, "CDCLK_FREQ", 0},
    {0x46460, 1, ONCE, 0, "LNL_PKG_C_LATENCY", 0},
    {0x46520, 4, ONCE, 0, "CLKGATE_DIS_PSL", 0},
    {0x46530, 5, ONCE, 0, "GEN9_CLKGATE_DIS", 0},
    {0x4654c, 4, ONCE, 0, "CLKGATE_DIS_PSL_EXT", 0},
    {0x48400, 1, ONCE, 0, "UTIL_PIN_CTL", 0},
    {0x48414, 1, ONCE, 0, "AUD_PIN_BUF_CTL", 0},
    {0x4f000, 32, ONCE, 0, "SWF", 0},
    // Transcoders.
    {0x60018, 1, TRANSCODER, 0x1000, "TRANS_EXITLINE", 0},
    {0x60050, 10, TRANSCODER, 0x1000, "PIPE_CRC", 0},
    {0x60078, 1, TRANSCODER, 0x1000, "TRANS_VRR_VSYNC", 0},
    {0x600b0, 6, TRANSCODER, 0x1000, "PIPE_WGC", 0},
    {0x60114, 1, TRANSCODER, 0x1000, "MTL_PIPE_CLKGATE_DIS2", 0},
    {0x60204, 1, TRANSCODER, 0x1000, "EMP_AS_SDP_TL", 0},
    {0x60414, 2, TRANSCODER, 0x1000, "TRANS_VRR_DCB", 0},
    {0x60480, 1, TRANSCODER, 0x1000, "TRANS_VRR_VTOTAL_PREV", 0},
    {0x604c0, 8, TRANSCODER, 0x1000, "TRANS_ADAPTIVE_SYNC_DCB", 0},
    {0x604e8, 1, TRANSCODER, 0x1000, "MTL_CLKGATE_DIS_TRANS", 0},
    {0x604f0, 4, TRANSCODER, 0x1000, "TRANS_CMRR", 0},
    {0x605f0, 4, TRANSCODER, 0x1000, "DDI_DP_COMP", 0},
    {0x60800, 1, TRANSCODER, 0x1000, "EDP_PSR_CTL", 0},
    {0x60810, 1, TRANSCODER, 0x1000, "EDP_PSR_AUX_CTL", 0},
    {0x60814, 1, TRANSCODER, 0x1000, "TRANS_PSR_IMR", 0},
    {0x60840, 3, TRANSCODER, 0x1000, "EDP_PSR_STATUS", 0},
    {0x60860, 1, TRANSCODER, 0x1000, "EDP_PSR_DEBUG", 0},
    {0x60900, 1, TRANSCODER, 0x1000, "EDP_PSR2_CTL", 0},
    {0x60910, 4, TRANSCODER, 0x1000, "PSR2_MAN_TRK_CTL", 0},
    {0x60940, 6, TRANSCODER, 0x1000, "EDP_PSR2_STATUS", 0},
    {0x60a70, 1, TRANSCODER, 0x1000, "TRANS_PUSH", 0},
    {0x6fa88, 3, ONCE, 0, "TRANS_CMTG", 0},
    // Sound: its conversion and what the monitor can (ELD), which the card's other PCI function plays by.
    {0x65000, 1, TRANSCODER, 0x100, "HSW_AUD_CFG", 0},
    {0x65010, 1, TRANSCODER, 0x100, "HSW_AUD_MISC_CTRL", 0},
    {0x65028, 1, TRANSCODER, 0x100, "HSW_AUD_M_CTS_ENABLE", 0},
    {0x65050, 1, TRANSCODER, 0x100, "HSW_AUD_EDID_DATA", 0},
    {0x65080, 1, TRANSCODER, 0x100, "AUD_DIG_CNVT", 0},
    {0x650b4, 1, TRANSCODER, 0x100, "HSW_AUD_DIP_ELD_CTRL", 0},
    {0x650bc, 1, TRANSCODER, 0x100, "AUD_DP_2DOT0_CTRL", 0},
    {0x6507c, 1, ONCE, 0, "HSW_AUD_PIPE_CONV_CFG", 0},
    {0x650c0, 1, ONCE, 0, "HSW_AUD_PIN_ELD_CP_VLD", 0},
    {0x65900, 1, ONCE, 0, "AUD_FREQ_CNTRL", 0},
    {0x65ea0, 2, ONCE, 0, "AUD_TS_CDCLK", 0},
    {0x65ef0, 1, ONCE, 0, "AUD_CONFIG_BE", 0},
    {0x65f10, 1, ONCE, 0, "HSW_AUD_CHICKENBIT", 0},
    {0x65f1c, 1, ONCE, 0, "AUD_CHICKENBIT_REG3", 0},
    // HDCP, whose keys are there; no monitor here has it.
    {0x66400, 8, TRANSCODER, 0x100, "TRANS_HDCP", 0},
    {0x66498, 1, TRANSCODER, 0x100, "TRANS_HDCP2_AUTH", 0},
    {0x664b0, 2, TRANSCODER, 0x100, "TRANS_HDCP2_CTL", 0},
    {0x664c0, 1, TRANSCODER, 0x100, "TRANS_HDCP2_STREAM_STATUS", 0},
    {0x66c00, 1, ONCE, 0, "HDCP_KEY_CONF", 0},
    {0x66c04, 1, ONCE, 0, "HDCP_KEY_STATUS", 0x23},
    {0x66c10, 2, ONCE, 0, "HDCP_AKSV", 0},
    {0x66d00, 8, ONCE, 0, "HDCP_REP", 0},
    {0x66f00, 4, ONCE, 0, "TRANS_HDCP2_AUTH_STREAM", 0},
    // Pipes: sharpening, a flip's times, pieces for self refresh, stream compression.
    {0x682b0, 3, PIPE, 0x800, "SHARPNESS", 0},
    {0x7004c, 1, PIPE, 0x1000, "PIPE_FLIPTMSTMP", 0},
    {0x70054, 1, PIPE, 0x1000, "PIPE_FLIPDONETMSTMP", 0},
    {0x70070, 2, PIPE, 0x1000, "PIPE_SRCSZ_ERLY_TPT", 0},
    {0x70880, 64, PIPE, 0x1000, "SEL_FETCH", 0},
    {0x78000, 0x60, PIPE, 0x200, "PIPE_DSS", 0},
    // How often DMC let the display sleep: never.
    {0x134154, 3, ONCE, 0, "DG1_DMC_DEBUG", 0},
    // The south display's, of which only names are left.
    {0xc2014, 1, ONCE, 0, "SFUSE_STRAP", 0},
    {0xc2020, 1, ONCE, 0, "SOUTH_DSPCLK_GATE_D", 0},
    {0xc4040, 1, ONCE, 0, "SERR_INT", 0},
    {0xc6204, 1, ONCE, 0, "PCH_RAWCLK_FREQ", 0},
    {0xc7200, 5, ONCE, 0, "PCH_PP", 0},
    {0xc8250, 3, ONCE, 0, "BXT_BLC_PWM0", 0},
    {0xc8350, 3, ONCE, 0, "BXT_BLC_PWM1", 0},
};

/** What happened of self refresh goes by being written: nothing ever does. */
static u32 nothing_write(struct card *c, struct reg *r, u32 now, u32 old) { return old & ~now; }

void rest_new(struct card *c) {
  for (u32 i = 0; i < COUNT(REST); i++)
    for (u32 k = 0; k < (REST[i].each == ONCE ? 1 : (u32)PIPES); k++) {
      const u32 well = REST[i].each == ONCE ? 0 : REST[i].each == TRANSCODER && k == 0 ? PW1 : (u32)PWA << k;
      dregs(c, REST[i].at + k * REST[i].step, REST[i].n, REST[i].each == ONCE ? REST[i].name : named("%s_%c", REST[i].name, 'A' + (int)k),
            REST[i].value, well);
    }
  for (u32 k = 0; k < PIPES; k++)
    does(dreg(c, 0x60818 + k * 0x1000, named("TRANS_PSR_IIR_%c", 'A' + (int)k), 0, ONES, k == 0 ? PW1 : (u32)PWA << k), NULL, nothing_write, NULL);
}

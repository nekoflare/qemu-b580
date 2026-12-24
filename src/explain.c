// More about what the card says (--explain), and docs/messages.md, which is
// the same (--messages writes it).
//
// An entry goes by a piece of the message as it's in the source, without its
// numbers: tests/explain.c sees to it that there still is such a message.
#include "b580.h"
#include <stdio.h>
#include <string.h>

/** A heading (more is NULL), or a message. */
struct entry {
  const char *words, *more;
};
static const struct entry ENTRIES[] = {
    // ---------------------------------------------------------------------
    {"The bus, and the machine's memory", NULL},
    {"and the card isn't a bus master (PCI's command register, bit 2)",
     "PCI's command register has two bits that a driver sets first: memory (1), so that the card answers at its BARs, and bus master (2), "
     "so that it may read and write the machine's memory. Without the second whatever the card sends that way is dropped: page tables' "
     "entries that lead to the machine's memory lead nowhere, and there are no interrupts, as an MSI is a write to memory, too. "
     "Linux: pci_set_master() in xe_pci.c."},
    {"where there's none for it",
     "The address isn't of the machine's memory, or it's of something the card can't reach. Mostly it's the CPU's virtual address where a "
     "physical one belongs, an address that was cut to 32 bits, or a page table's entry without the bit for video memory (1 in the GGTT, "
     "11 in a page table), so that a place in video memory is taken for one in the machine's. On a real computer the access is dropped, "
     "or the IOMMU reports it, and the engine gets a fault."},
    {"QEMU doesn't share the guest's memory",
     "The card is another process than QEMU, and only sees the machine's memory if QEMU has it in a file both can map. That's what "
     "-object memory-backend-memfd,share=on with -machine memory-backend= does. A driver that keeps everything in video memory goes on "
     "without."},
    {"is empty, as if nothing had been written to memory yet",
     "QEMU gave a file for the machine's memory, but uses a private copy of it: what the guest writes stays in QEMU. That's share=off, "
     "which is what most of QEMU's memory backends have unless told otherwise."},
    {"reaches for video memory at",
     "The address is past the end of video memory. How much there is says SG_TILE_ADDR_RANGE (1083a0, bits 17:8, in GiB), not the size of "
     "BAR 2, which is 16 GiB with 12 GiB of memory behind it. Linux: xe_vram_probe()."},
    {"BAR 2 is larger than that",
     "BAR 2's size is a power of two, and the card's memory isn't. What's between the two is nothing. Linux takes the smaller of what "
     "SG_TILE_ADDR_RANGE says and of what the BAR shows, less stolen memory and compression's state: xe_vram_probe()."},
    {"is used while the card is in D3hot",
     "The function sleeps, by PCI's power management (config d4, bits 1:0). It only answers to configuration space: write 0 there, and wait "
     "10 ms. Firmware or an operating system may leave a device that has no driver like that."},
    {"within 100 ms of a function level reset",
     "PCI Express gives a function 100 ms to come back after a reset (6.6.2 of its specification). Until then it may not answer, or "
     "answer with all ones. The real card does come back sooner, sometimes. Linux: pcie_flr() sleeps for 100 ms."},
    {"and MSIs are off",
     "The card has something to say, and PCI's MSI capability isn't enabled. The card has no INTx: without the MSI a driver polls."},

    // ---------------------------------------------------------------------
    {"Registers", NULL},
    {"without its forcewake domain",
     "Parts of the GT switch themselves off when they're idle. Their registers read as 0 then, and what's written is lost. A driver says "
     "that it wants a domain awake (FORCEWAKE_GT a188, FORCEWAKE_RENDER a278: 00010001), and waits for the answer (dfc, d84: bit 0). It's "
     "said here even if the domain happens to be awake: on the real card that works for a while, until GuC runs and lets it sleep. "
     "Linux: xe_force_wake_get()."},
    {"its upper 16 bits say which of the lower ones change",
     "It's a masked register: bits 31:16 of what's written are a mask for 15:0. 00010001 sets bit 0, 00010000 clears it, 00000001 does "
     "nothing. That way one bit can be changed without reading the others first. Linux marks them XE_REG_OPTION_MASKED, and writes them "
     "with REG_MASKED_FIELD_ENABLE() and REG_MASKED_FIELD_DISABLE()."},
    {"which this card doesn't know",
     "Nothing here says what that register does. It may be one the real card has, that neither Linux nor a look at a card told of; or an "
     "older card's, whose place moved. Linux's xe/regs/ and i915/display/ have most of them: if it's there, it's a gap here."},
    {"without the steering semaphore",
     "Some registers are there once for each core or cache bank, and MTL_MCR_SELECTOR (fd4) says which one is meant. GuC's firmware uses "
     "the same register for its own accesses. Who reads 1 from STEER_SEMAPHORE (fd0) has it, and writes 1 when done. Without that both "
     "change it under each other: a workaround reaches one core of twenty, now and then. Linux: mcr_lock()."},
    {"the steering semaphore (%x) is given back, and nobody had it",
     "Writing 1 to STEER_SEMAPHORE says that you're done, not that you'd like to have it: it's taken by reading it. If GuC had it, it's "
     "GuC's that was given away."},
    {"is given back with MTL_MCR_SELECTOR's bit 31 clear",
     "Bit 31 has writes reach all copies. GuC, and everybody who writes a steered register without a thought, counts on it being set. "
     "Linux sets it again before it gives the semaphore back: mcr_lock(), mcr_unlock()."},
    {"changed without its semaphore",
     "MTL_MCR_SELECTOR is GuC's, too. See the message about the steering semaphore."},
    {"which this card hasn't (its fuses say which there are)",
     "Copies of a register are asked for by group and instance, and this one isn't on the card, or was switched off when it was made. "
     "Which cores there are say 913c and 9144 (a bit each, four to a group), which banks of the L3 9118. Reading one that isn't there "
     "gives 0, which looks like a workaround that didn't stay. Linux: xe_gt_mcr_init(), xe_gt_topology_init()."},
    {"GDRST (%x) is written while a reset is under way",
     "Each bit of GDRST begins a reset, and goes off when it's done, some 10 to 1000 microseconds later. What's written meanwhile may be "
     "lost, or restart it. Linux waits for the bit, 5 ms at most: do_gt_reset(), xe_guc_reset()."},
    {"bytes of its 8 are written",
     "The card may use an entry of the GGTT between two writes of its halves, with the new lower half and the old upper one: that's "
     "another page. An entry is written with one access of 64 bits. Where a CPU can't do that: clear the lower half (it's gone then), "
     "write the upper, then the lower with bit 0. Linux: xe_ggtt_set_pte(), a writeq."},

    // ---------------------------------------------------------------------
    {"Addresses: the GGTT, page tables, TLBs, caches", NULL},
    {"more than 1100 entries of the GGTT are written",
     "A mistake of the hardware (Wa_22019338487): it can't keep up with entries that are written one after another, and loses some. A write "
     "of 0 to GMD_ID (d8c), which can't be written, has it finish what's under way. Linux counts, and does it at each 1100th: "
     "ggtt_update_access_counter()."},
    {"the GGTT at %08x: nothing's there",
     "The entry's bit 0 isn't set. On the real card the engine stops, or GuC does, with no more than a bit in a register to say why. An "
     "address that's a little past the end of something is mostly the reason, or one that was given without the offset it's mapped at. "
     "Linux fills all entries it doesn't use with one page of zeroes, so that a stray read does no harm: xe_ggtt_init()."},
    {"whose entry was written with nothing after it that makes sure it's there",
     "Writes to BAR 0 are on their way for a while (\"posted\"), and the entry isn't in the table yet when the engine looks. Reading any "
     "register waits until all that was written before has arrived. Linux: ggtt_invalidate_gt_tlb() has xe_device_wmb() and more."},
    {"by what the TLB still has of it",
     "The card has used the entry before, and remembers what it said. Changing it in the table isn't enough: the TLB has to be told. "
     "Before GuC runs: PVC_GUC_TLB_INV_DESC1 (cf80) = 40, then PVC_GUC_TLB_INV_DESC0 (cf7c) = 1. After that GuC does it, with action 7000 "
     "and kind 3, and says 7001 when it's done. Linux: ggtt_invalidate_gt_tlb()."},
    {"and the TLB wasn't told (GuC's action 7000 with asid",
     "An entry of an address space's page table was changed, and an engine still used the old one. On the real card it's a race, and "
     "mostly goes well. A page may only be given to somebody else once GuC has answered (7001) that the TLB forgot it, or after a flush in "
     "the ring with the TLB's bit (PIPE_CONTROL bit 18, MI_FLUSH_DW bit 18). Linux: xe_tlb_inval_range()."},
    {"which an engine wrote and which is still in the L2",
     "The display reads memory itself and never looks into the GT's caches. What an engine draws has to be out of them before it's shown: "
     "by a PAT index that writes through, by MOCS \"uncached\", by a flush at the end of the batch, or of the whole L2 "
     "(XE2_GLOBAL_INVAL, b404). Else the picture has old spots, a cache line each. Linux: xe_device_td_flush(), xe_device_l2_flush()."},
    {"which isn't video memory of a driver's",
     "Page tables have to be in video memory on this card, and an entry that leads to one has its address alone, without a table between. "
     "The end of video memory is the hardware's: stolen memory, the GGTT's table, compression's state."},
    {"is a page, and none is that big",
     "Bit 7 of an entry says that it's a page and not a table. That's right in level 2 (1 GiB) and level 1 (2 MiB). In level 0 bit 7 is "
     "part of the PAT index, and in 3 and 4 it has to be 0. Linux: xe_gtt_defs.h, XE_PDE_PS_2M and XE_PDPE_PS_1G."},
    {"which doesn't say that it may be compressed",
     "What's written by a PAT index with compression on lies in memory in a form of its own, with a state for each 512 bytes elsewhere. Read "
     "by an index without it, that's garbage. The CPU always reads it so. PAT entries' bit 9 is compression. Whoever shares memory writes "
     "it uncompressed, or resolves it first."},
    {"shows: the picture goes wrong, or the display stops",
     "The page is part of what a plane shows right now, and the display looks its entries up for every frame. A new picture is put "
     "elsewhere, PLANE_SURF is pointed there, and the old one's pages are free after the next vblank."},

    // ---------------------------------------------------------------------
    {"Engines, before they run", NULL},
    {"runs without these workarounds",
     "The hardware has mistakes, and each has a number and a bit somewhere that works around it. Linux lists them by version in xe_wa.c "
     "(gt_was, engine_was, lrc_was) and xe_tuning.c: those for 20.01, and for a B580 (platform BATTLEMAGE), are a driver's to set. Without "
     "them most things work, and some hang after hours."},
    {"GFX_MODE's bit 3",
     "Engines once took commands from one ring, without contexts. That mode is still there at first, and is switched off by GFX_MODE's "
     "(base + 29c) bit 3: write 00080008. Linux: hw_engine_setup_default_state()'s and xe_hw_engine_enable_ring()'s registers."},
    {"has no status page",
     "RING_HWS_PGA (base + 80) is the GGTT address of a page the engine writes to by itself. At 0 that's whatever is mapped first. "
     "Linux: xe_hw_engine_enable_ring()."},
    {"has compute engines switched off",
     "ccs0 and ccs1 share the shader cores with rcs0, and are switched on by RCU_MODE (14800) bit 0: write 00010001. "
     "Linux: hw_engine_setup_default_state(), XE_RTP_ACTION RCU_MODE."},
    {"has no slice of the shader cores",
     "CCS_MODE (14804) says for each slice which compute engine has it, 3 bits each; 7 is none. With one compute engine used it has all of "
     "them. It's set after GuC was loaded, before the first job. Linux: __xe_gt_apply_ccs_mode()."},
    {"and nobody has written the PAT",
     "Every page table's entry says by an index how its page is cached, and the PAT is the table of what an index means. It's empty after a "
     "reset. Linux writes 28 entries, and two for page tables and PCIe's translations: xe_pat.c, xe2_pat_table."},

    // ---------------------------------------------------------------------
    {"Interrupts", NULL},
    {"and nobody asked IIR_REG_SELECTOR",
     "For each bit of GT_INTR_DW a driver writes that bit to IIR_REG_SELECTOR (190070, 190074), waits for bit 31 of INTR_IDENTITY_REG "
     "(190060, 190064), and writes back what it read there. That's what clears the interrupt's cause. Only then GT_INTR_DW is "
     "written back. Left out, the interrupt comes again and again. Linux: gt_engine_identity(), gt_irq_handler()."},
    {"it takes one bit of GT_INTR_DW",
     "The selector names one source. With several bits the identity is of any of them. Linux: gt_engine_identity(), once for each bit."},
    {"no identity will come",
     "The selector was given a bit that GT_INTR_DW doesn't have: there's nothing to tell, and INTR_IDENTITY_REG's bit 31 stays 0. A driver "
     "that waits for it without an end hangs here."},
    {"before the last identity was given back",
     "INTR_IDENTITY_REG holds one answer until it's written back with what was read. Linux: gt_engine_identity()."},

    // ---------------------------------------------------------------------
    {"The power controller", NULL},
    {"while the power controller is busy",
     "PCODE_MAILBOX (138124) takes one command at a time. Bit 31 is set with the command, and goes off when it's done: a driver waits for "
     "that before it writes the next one, or the data registers (138128, 13812c). Linux: __pcode_mailbox_rw()."},
    {"which isn't known here: it says that it's illegal",
     "The power controller answers a command it doesn't know with an error in bits 7:0 (1: illegal). A driver only needs one: 7e, which "
     "asks whether the card is ready. Linux: xe_pcode_api.h."},

    // ---------------------------------------------------------------------
    {"The display: power and clocks", NULL},
    {"while its power well",
     "Each pipe, and what they share, is in a power well. Registers in one that's off read as 0. A well is asked for in HSW_PWR_WELL_CTL2 "
     "(45404: two bits each, the higher one asks, the lower one answers), after the one it hangs on: PW1, then PW2, then the pipes'. "
     "Linux: hsw_power_well_enable()."},
    {"and the one it hangs on",
     "PW1 has what all share, and the others are inside it. One that's asked for in the wrong order never answers. "
     "Linux: hsw_power_well_enable(), and the tables in intel_display_power_map.c."},
    {"wait until PMDEMAND_1's bit 31",
     "The display tells the power controller what it needs (bandwidth, pipes, the fastest port's clock) by PMDEMAND_0 and 1, and has to "
     "wait for its answer before the next time. Linux: intel_pmdemand_program_params()."},
    {"more than two for each clock of CDCLK's",
     "CDCLK is the display's own clock. A pipe makes at most two pixels in each. On a B580 it's always 652.8 MHz, so that's a mode of more "
     "than 1305 MHz of pixels: it takes two pipes, or the monitor's compression."},
    {"CDCLK's PLL goes off while",
     "All pipes run by it. First planes, transcoders and ports go off. Linux: intel_cdclk.c, bxt_de_pll_disable()."},

    // ---------------------------------------------------------------------
    {"The display: planes and pointers", NULL},
    {"scans out the GGTT from",
     "Every page of what a plane shows is looked up in the GGTT, for each frame. One that isn't there, or isn't video memory, gives a fault, "
     "and garbage or black. The size is PLANE_SIZE's rows times PLANE_STRIDE, not the picture's alone. "
     "Linux: intel_plane_pin_fb() keeps a surface mapped while it's shown, and until a vblank after."},
    {"and its watermark 0 is off",
     "A watermark says how full a plane's part of the buffer has to be before it asks for more memory. Level 0 is what it always "
     "needs; the others let memory sleep. Linux: skl_compute_plane_wm(), skl_write_plane_wm()."},
    {"and has no part of the display's buffer",
     "What's shown goes through a buffer (4096 blocks of 512 bytes), which the driver shares out among planes by PLANE_BUF_CFG. A plane "
     "without a part gets no pixels. Linux: skl_crtc_allocate_plane_ddb()."},
    {"have blocks of the display's buffer in common",
     "Parts of the buffer may not overlap, not for one frame: when they're changed, those that shrink go first, then a vblank is waited "
     "for, then those that grow. Linux: skl_ddb_allocation_overlaps(), skl_commit_modeset_enables()."},
    {"a row of its memory only",
     "PLANE_STRIDE counts pieces of 64 bytes where rows lie one after another, and tiles' widths where they're tiled. It's how far apart "
     "rows are, and at least a row. Linux: skl_plane_stride()."},
    {"what's beyond makes the pipe run out of pixels",
     "A plane has to lie inside its pipe, whose size is PIPESRC. Linux cuts what reaches beyond: skl_plane_check()."},
    {"a surface begins with a page",
     "PLANE_SURF and CURBASE have a GGTT address in bits 31:12. A picture that begins within a page is shown by PLANE_OFFSET."},

    // ---------------------------------------------------------------------
    {"The display: modes and ports", NULL},
    {"changed while the transcoder runs",
     "Timings, clock and port are only changed while the transcoder (TRANSCONF bit 31, and bit 30: it still runs) is off. The order down: "
     "planes, transcoder, its function (TRANS_DDI_FUNC_CTL), its clock, the port, the PLL; and up the other way round. "
     "Linux: hsw_crtc_disable(), hsw_crtc_enable()."},
    {"planes go first, and a vblank later the transcoder",
     "A transcoder that stops while planes are on may leave them waiting for a vblank that doesn't come, and the pipe hangs until a reset. "
     "Linux: intel_crtc_disable_planes(), then hsw_crtc_disable()."},
    {"runs on it: the display hangs",
     "Everything of a pipe that's on waits for its port's clock. Without it registers of the pipe may not even answer. "
     "Linux: intel_ddi_post_disable(), then intel_mtl_pll_disable()."},
    {"whose PLL isn't locked",
     "TRANS_CLK_SEL takes the port's clock: PORT_CLOCK_CTL's bit 30 has to have answered bit 31 before. Linux: intel_cx0pll_enable(), "
     "then intel_ddi_enable_transcoder_clock()."},
    {"has no clock yet",
     "TRANS_CLK_SEL says which port's clock a transcoder runs by, and comes before TRANS_DDI_FUNC_CTL. "
     "Linux: intel_ddi_enable_transcoder_clock()."},
    {"gets a message while its lanes are in reset",
     "The PHY's own registers are reached by messages (PORT_M2P_MSGBUS_CTL), and nobody's there while PORT_BUF_CTL2's bits 31:28 hold its "
     "lanes in reset. Linux: intel_cx0_phy_lane_reset()."},
    {"and nobody saw the last one done",
     "One message at a time: bit 31 goes off when the PHY has it, and an answer comes in PORT_P2M_MSGBUS_STATUS. "
     "Linux: __intel_cx0_read_once(), __intel_cx0_write_once()."},
    {"has no reference clock",
     "PORT_CLOCK_CTL's bits 29 and 25 ask for each lane's reference clock, 28 and 24 answer. The PLL makes its clock from that. "
     "Linux: intel_cx0pll_enable()."},
    {"and DDI_CLK_VALFREQ is 0",
     "The PHY has the clock in its words, and the display is told of it besides, in kHz. Linux: intel_cx0pll_enable()."},
    {"the voltage may be too low",
     "The power controller has a voltage for the fastest port, which it hears of by PMDEMAND_1 (bits 18:8, in MHz). A faster one runs, and "
     "flickers. Linux: intel_pmdemand_pre_plane_update()."},
    {"GMBUS",
     "GMBUS is how a monitor on HDMI is asked what it can (its EDID, by I2C). GMBUS0 chooses the connector; GMBUS1 begins, with how "
     "many bytes and the address; GMBUS2 says when four bytes are in GMBUS3 (bit 11), when a phase is over (14), and that nobody "
     "answered (10). At the end comes a STOP. Linux: do_gmbus_xfer()."},
    {"AUX channel is asked to send",
     "AUX is how a monitor on DisplayPort is asked. DP_AUX_CH_CTL's bit 31 begins, and goes off when it's done; its power is bits 19 (asked "
     "for) and 18 (there). Linux: intel_dp_aux_xfer()."},
};

static const struct entry *entry_of(const char *fmt) {
  for (u32 i = 0; i < COUNT(ENTRIES); i++)
    if (ENTRIES[i].more != NULL && strstr(fmt, ENTRIES[i].words) != NULL) return &ENTRIES[i];
  return NULL;
}
/** In lines of at most so many characters, each with that before it. */
static void wrapped(FILE *to, const char *text, const char *before, int most) {
  while (*text != 0) {
    int n = (int)strlen(text);
    if (n > most) {
      n = most;
      while (n > 0 && text[n] != ' ') n--;
      if (n == 0) n = most;
    }
    fprintf(to, "%s%.*s\n", before, n, text);
    text += n;
    while (*text == ' ') text++;
  }
}

void explain(struct card *c, const char *fmt) {
  static bool told[COUNT(ENTRIES)];
  if (!c->o.explain) return;
  const struct entry *e = entry_of(fmt);
  if (e == NULL || told[e - ENTRIES]) return;
  told[e - ENTRIES] = true;
  wrapped(stderr, e->more, "               ", 100);
}

bool explains(const char *fmt) { return entry_of(fmt) != NULL; }
const char *explained(u32 i) { return i >= COUNT(ENTRIES) ? NULL : ENTRIES[i].more != NULL ? ENTRIES[i].words : ""; }

void explain_all(void) {
  printf("# What the card says, and what's behind it\n\n"
         "(Written by `make docs/messages.md` from `src/explain.c`. `--explain` has the same said below each message, the first time.)\n\n"
         "Messages are here by a piece of them that's always the same. Not all are: most say all there is to say.\n");
  for (u32 i = 0; i < COUNT(ENTRIES); i++) {
    if (ENTRIES[i].more == NULL) {
      printf("\n## %s\n", ENTRIES[i].words);
      continue;
    }
    // (As it's read: without what's put in later.)
    printf("\n**... ");
    for (const char *w = ENTRIES[i].words; *w != 0; w++) {
      if (*w != '%') {
        putchar(*w);
        continue;
      }
      printf("N");
      while (w[1] != 0 && strchr("0123456789l", w[1]) != NULL) w++;
      if (w[1] != 0) w++;
    }
    printf(" ...**\n\n");
    wrapped(stdout, ENTRIES[i].more, "", 78);
  }
}

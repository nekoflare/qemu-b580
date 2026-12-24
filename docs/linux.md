# Linux's own driver on it

`tests/linux.sh NAME SECONDS [ARGUMENT...]` boots this computer's kernel in a
VM with the card, and loads its `xe`, unmodified, with the firmware that's
installed. Its log is in `tmp/NAME-serial.txt` then, what the card said of it
in `tmp/NAME-card.txt`. Of the arguments, which go to the kernel's command line: `configfs.gt_types_allowed=primary`
leaves the media GT out, `test=store` runs `tests/linux/store.c` in the end,
`cat=info,tile0/gt0/mocs` shows files of the card's folder in debugfs,
`drm.debug=0` makes xe say less, `MODULES="mei-gsc mtd-intel-dg"` in the
environment loads those, too.

xe starts on it whole, and its messages are, line for line, those it has on a
real B580:

- The probe begins: `xe` binds to `8086:e20b`, maps BAR 0, and reads `GMD_ID`
  of graphics and display.
- GT and memory: both GTs wake up and are told apart; it finds 12 GiB of which
  11.93 are free, stolen memory, and compression's state.
- The display is read out as the firmware left it: pipe A, plane 1A, TC PLL 3,
  HDMI-A-3 at 1920x1080, its infoframe; the VBT is found in the flash, and DMC's
  firmware loaded.
- GuC is loaded, twice as xe does it, on both GTs, and HuC on the media GT.
  Messages go both ways, and SLPC runs.
- The first jobs: each engine's golden context (render's with its 4146 words of
  workarounds), and migration's clears.
- `/dev/dri/card0` and `renderD128` are there, and connectors as on the card.
- fbcon is on our monitor: `tmp/NAME-monitor.ppm` is its picture.
- A program that has only xe's interface (`test=store`) makes an address space,
  and on render, copy, compute, decode and enhance engines a queue; its batches
  store numbers in both kinds of memory, and the copy engine copies a page.
- The security controller answers `mei-gsc`, whose `mei_lb` is bound to xe, and
  `mtd-intel-dg` finds the flash's descriptor and its option ROM.

Files of debugfs that are the same as the real card's, all but those lines that
depend on the monitor, the time, and addresses: `info`, `i915_display_info`,
`i915_shared_dplls_info`, `i915_ddb_info`, `i915_cdclk_info`, `i915_dmc_info`,
`intel_display_caps`, `stolen_mm`, and of GT 0 `hwconfig`, `mocs`, `pat`,
`steering`, `topology`, `register-save-restore`, `workarounds`, `tunings`.

What's different, and why:

- "DMC 1 program storage start incorrect", and "mmio[0]" to "[2]": now and then,
  and not on a real card. xe's worker still writes DMC's program while the probe
  already looks at it (`intel_dmc_enable_pipe`, which goes by the firmware's file
  having been read). A write takes far longer here, as each one leaves the VM;
  so the race is Linux's, and the card has nothing to do with it.
- "OAG_OACONTROL is written without its forcewake domain", and the media GT's
  `OAM_CONTROL`, said by the card: xe does that (`__xe_oa_init_oa_units`), and
  writes only what's there anyway.
- `tile0/gt1/pat` is all zeroes on a real card, though xe writes the media GT's
  table there as it does the main one's, and here it reads as written. Why isn't
  known.
- `default_lrc_rcs` has no state of the 3D pipeline: a real card saves that as
  commands in the context's image, and this one keeps it in a form of its own.

Tried with 7.3.3. What it still wants of the parts is in
[linux-wants.md](linux-wants.md).

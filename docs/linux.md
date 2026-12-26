# Linux's own driver on it

`tests/linux.sh NAME SECONDS [ARGUMENT...]` boots this computer's kernel in a
VM with the card, and loads its `xe`, unmodified, with the firmware that's
installed. Its log is in `tmp/NAME-serial.txt` then, what the card said of it
in `tmp/NAME-card.txt`. The arguments go on the kernel's command line:

| | |
|---|---|
| `configfs.gt_types_allowed=primary` | xe leaves the media GT alone |
| `drm.debug=0` | xe says less, and is faster |
| `again=1` | xe is unbound, and bound a second time |
| `cat=info,tile0/gt0/mocs` | shows files of the card's folder in debugfs |
| `test=store`, `gl`, `zink`, `frame`, `vulkan` | what's run in the end: see below |

`MODULES="mei-gsc mei_lb mtd-intel-dg"` in the environment loads those, too.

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
- xe lets go of the card, and starts on it a second time (`again=1`).
- The security controller answers `mei-gsc`, whose `mei_lb` is bound to xe, and
  `mtd-intel-dg` finds the flash's descriptor and its option ROM.

Files of debugfs that are the same as the real card's, all but those lines that
depend on the monitor, the time, and addresses: `info`, `i915_display_info`,
`i915_shared_dplls_info`, `i915_ddb_info`, `i915_cdclk_info`, `i915_dmc_info`,
`intel_display_caps`, `stolen_mm`, and of GT 0 `hwconfig`, `mocs`, `pat`,
`steering`, `topology`, `register-save-restore`, `workarounds`, `tunings`.

## OpenGL and Vulkan

`test=gl`, `test=zink` and `test=vulkan` have this computer's own Mesa in the VM,
as it's installed, without windows. The pictures are in `tmp/NAME-files` then.

- `gl`: the 504 pictures of `tests/mesa/gl.c` (128x96 each) by iris, and by
  llvmpipe to compare with; `only=clears,triangles,textures` draws those alone.
  All are the same, but for what OpenGL leaves to each: which samples alpha takes
  away, and whose a pixel in the middle of a point's edge is. For those the file
  says how far they may be off, and why. Without Linux (`tests/mesa.sh`) it's the
  same, in a few seconds.
- `zink`: the same pictures by OpenGL on Vulkan, which is anv. Of these 28 are
  something else: it draws quads and what's flat by geometry shaders, which aren't
  there (the group `old`); its alpha isn't dithered (`multisampled-4`, `samples-0`,
  `-4` and `-5`); and it has values without `sample` in a pixel's middle when
  there's a thread for each sample (`samples-17`).
- `vulkan`: `tests/linux/compute.c`, a compute shader on anv that works out
  Mandelbrot's set in whole numbers, 256x256. The CPU works out the same, and all
  65536 numbers are equal.

- `frame`: `tests/mesa/frame.c`, a frame as games have it, by iris: a shadow map, a
  landscape with 4 samples a pixel, blended sprites, and a glow by compute shaders.
  It's there to be measured; its picture is llvmpipe's but for rounding.

Several run one after the other: `test=gl,frame,vulkan`.

The card finds nothing wrong with iris. Of anv's commands it tells one: on the
compute engine it writes `00060002` to `CS_CHICKEN1` (2580), which is the render
engine's, and is told that nothing happens. Whether a real card lets that one
through isn't known here.

## What's different, and why

- **DMC's warning is one of Linux's own**: "DMC 1 program storage start
  incorrect", "mmio[0]" to "[2]", with a stack trace each
  (`intel_dmc.c`, `assert_dmc_loaded`). It isn't there on a real card; here
  every boot with `drm.debug=0` has it, and few of the others, whose probe is
  slower. A worker (`dmc_load_work_fn`) reads the firmware's file, takes it apart
  and writes it to the card, while the probe goes on. As soon as the file is taken
  apart (`has_dmc_id_fw`), `intel_dmc_enable_pipe()` compares what the card has
  with it, though the worker is still writing. On a real card that takes the worker
  a moment; here every write leaves the VM, so that the probe catches up with
  it. The warnings come before "Finished loading DMC firmware" each time, and
  what they name is there afterwards (`i915_dmc_info`). The card does nothing
  wrong, and there's nothing in it to repair.
- `tile0/gt1/pat` is all zeroes on a real card, though xe writes the media GT's
  table there as it does the main one's, and here it reads as written. Why isn't
  known.
- `default_lrc_rcs` has no state of the 3D pipeline: a real card saves that as
  commands in the context's image, and this one keeps it in a form of its own.

Tried with 7.3.3. What it still wants of the parts is in
[linux-wants.md](linux-wants.md).

## A real card

`tests/native/` has a real Xe2 card carry out what `--record` wrote, through Linux's
`xe` driver and at the guest's own addresses, and compares memory with what this card
made of it. `tests/linux.sh NAME 90 test=native` runs it in the VM, where the "real" card
is this one: that shows that memory and batches get there, and that what hangs is given
up. On a computer's own card it's `native_replay --my-card FILE...`, which may hang it;
`-w` says at which of the commands ahead of the batch, then:

```sh
clang -O2 -o tmp/native_replay tests/native/native.c tests/native/replay.c
```

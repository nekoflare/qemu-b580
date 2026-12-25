# How the card is made up, and in what order a driver goes

For somebody who wants to write a driver for the Arc B580, and has never
written one for a GPU. `tests/first-driver.c` is the same as a program: from
finding the card to a rectangle on the screen, step by step. It's best read
beside this.

The names of registers are Linux's (its driver `xe`, and `i915/display` for the
display), as everybody uses them. Numbers are hexadecimal where they're
addresses, bits are counted from 0, and `15:8` is bits 15 to 8.

- [What's on the board](#whats-on-the-board)
- [What the CPU sees](#what-the-cpu-sees)
- [The order of things](#the-order-of-things)
- [Awake or asleep](#awake-or-asleep)
- [Memory, and the four ways to it](#memory-and-the-four-ways-to-it)
- [GuC](#guc)
- [Contexts and rings](#contexts-and-rings)
- [Commands](#commands)
- [Drawing and computing](#drawing-and-computing)
- [Interrupts](#interrupts)
- [The display](#the-display)
- [When it hangs](#when-it-hangs)
- [What can harm a real card](#what-can-harm-a-real-card)
- [Where to read on](#where-to-read-on)

## What's on the board

One PCI function, `8086:e20b`, behind a small switch that's on the card, too:
that's why the function says it has one slow lane, whatever the slot has.

- **The GT**, "graphics technology": engines, and the cores that run shaders. It's
  Xe2, version 20.01: one render engine, two for compute, two that copy, 20
  cores.
- **The media GT**, version 13.01, which has the video decoders and encoders,
  with registers like the GT's at `+380000`. A driver can leave it alone.
- **GuC**, a processor in each GT, which hands work to the engines. It runs
  Intel's firmware, which the driver loads.
- **The display**, version 14.01: four pipes, and four connectors.
- **Memory**, 12 GiB.
- The **power controller** ("pcode"), which has its own firmware, and looks after
  clocks, voltages and the fan. A driver asks it things by a mailbox.

## What the CPU sees

| Where | What |
|---|---|
| BAR 0, `0` to `7fffff` | registers, 32 bits each |
| BAR 0, `800000` to `ffffff` | the GGTT: a table of 1M entries, 64 bits each |
| BAR 2 | video memory, from its beginning on |
| the option ROM | the firmware's driver, and a table (VBT) of how the connectors are wired |

BAR 2 is 16 GiB where the computer's firmware has "resizable BAR" on, and 256
MiB where it hasn't. In the second case the CPU reaches only the first 256
MiB, and the rest has to be written by a copy engine (`--bar2 256M` is that
computer). In the first it's larger than the memory: how much there is says
`SG_TILE_ADDR_RANGE`, not the BAR.

There's one interrupt, an MSI. It has no INTx.

Some of BAR 0:

| Offsets | What |
|---|---|
| `2000`, `1a000`, `1c000`, `22000`, `3ee000` | the engines rcs0, ccs0, ccs1, bcs0, bcs8 |
| `4000` to `4aff` | what caches do: MOCS and PAT |
| `9110` to `91ff` | fuses: which cores and engines there are |
| `941c` | resets |
| `a000` to `a7ff` | power and clocks of the GT, forcewake |
| `b000` to `b4ff` | L3 and L2 |
| `c000` to `cfff` | GuC |
| `42000` to `17ffff` | the display, the power controller, the board |
| `190000` to `1903ff` | interrupts, and the door to GuC |
| `380000` to `3bffff` | the media GT |

## The order of things

Each step needs those before it.

| | Step | Registers | If it's left out |
|---|---|---|---|
| 1 | Find the card, let it answer at its BARs | PCI command (`04`) bits 1, 2 | all ones everywhere |
| 2 | See that it's alive, and how much memory there is | `GMD_ID` `d8c`, `GU_CNTL` `101010` bit 7, `SG_TILE_ADDR_RANGE` `1083a0`, `DSMBASE` `1080c0`, `GSMBASE` `108100` | the end of memory is overwritten, which the hardware uses |
| 3 | Ask whether the power controller is ready | `PCODE_MAILBOX` `138124` | |
| 4 | Wake the GT | `FORCEWAKE_GT` `a188`, its answer `dfc`; `FORCEWAKE_RENDER` `a278`, `d84` | registers read as 0, and writes are lost |
| 5 | Read the fuses | `9114`, `9118`, `9134`, `913c` to `9154` | copies of registers are read that aren't there |
| 6 | Fill in PAT and MOCS | `4800`..., `4848`..., `47fc`, `4820`, `4000`... | the CPU and the card see different things in the same memory |
| 7 | Workarounds and tunings of the GT | `xe_wa.c`, `gt_was`; `xe_tuning.c` | it hangs, sometimes |
| 8 | Map what's needed in the GGTT, and tell its TLB | BAR 0 + `800000`, `cf80`, `cf7c` | the engine reads something else |
| 9 | Each engine: status page, mode, workarounds | base + `80`, `98`, `29c`, ...; `RCU_MODE` `14800` | it takes no contexts |
| 10 | Load GuC | `c050`, `c340`, `941c` bit 3, `c180`..., `c300` to `c314`, then `GUC_STATUS` `c000` | nobody hands out work |
| 11 | Open GuC's rings | `190240`..., `1901f0` | |
| 12 | Address spaces, contexts | memory | |
| 13 | Interrupts | `190008`, `190010`, `190030`... | the driver has to look again and again |
| 14 | First jobs: an empty one, then one that stores a number | | |

The display is apart from all that: it goes on by itself, showing what the
computer's firmware left, whatever the GT does.

## Awake or asleep

The GT and its parts switch themselves off when there's nothing to do.
Registers of a part that sleeps read as 0, and writes to them are lost. A
driver that uses one says first that it's to be awake:

```
FORCEWAKE_GT = 00010001        bit 0, and in 31:16 that bit 0 is meant
wait until FORCEWAKE_ACK_GT bit 0 is 1, 50 ms at most
...
FORCEWAKE_GT = 00010000        it may sleep again
```

Many registers are "masked" like this one: bits 31:16 of what's written say which
of 15:0 change. A value without the upper half changes nothing.

A real card usually is awake when a driver starts, as nothing has allowed it
to sleep yet; it begins to once GuC runs. So a driver without forcewake works
at first, and fails later, now and then.

Registers from about `40000` on are always there, but for bcs8 (`3e0000` to
`3effff`), which goes with the GT, and the media GT's, which has domains of its own.

**Steering.** Some registers are there once for each core, or for each part of
the cache. `MTL_MCR_SELECTOR` (`fd4`) says which copy is meant: 12:8 its group, 3:0
its instance, and with bit 31 a write reaches all of them. GuC's firmware
uses that register, too, so there's a semaphore, `STEER_SEMAPHORE` (`fd0`):
who reads 1 has it, and gives it back by writing 1. It's always left with bit
31 set. The ranges are in `xe_gt_mcr.c`.

## Memory, and the four ways to it

1. **BAR 2**: the CPU, and only to video memory.
2. **The GGTT**: 4 GiB of addresses, one table for all. For GuC, for contexts and
   rings, and for the display.
3. **Page tables** of an address space: for the commands and shaders of a
   program, 48 bits of addresses.
4. **Without any table**: only page tables themselves are found that way.

An entry of the GGTT:

| Bits | |
|---|---|
| 0 | it's there |
| 1 | video memory; else the computer's |
| 51:12 | the page |
| 53:52 | PAT index |

An entry of a page table (five levels, 512 entries each; the root is level 4):

| Bits | |
|---|---|
| 0 | it's there |
| 1 | it may be written |
| 4:3, 7 (12 for a big page), 62, 61 | PAT index, from its lowest bit up |
| 7, in levels 1 and 2 | it's a page of 2 MiB or 1 GiB, not a table |
| 9 | a null page: reads give 0, writes are lost |
| 11 | video memory; else the computer's |
| 51:12 | the page, or the next table, which is always in video memory |

**The TLB.** An entry that was used is remembered. After one was *changed* (not
only added) the old one may still be used, until the TLB is told: by
registers for the GGTT (`cf80` = 40, then `cf7c` = 1), by GuC's action `7000` for
both, and by `PIPE_CONTROL` or `MI_FLUSH_DW` in a ring. Memory may be given to
somebody else only after that was answered.

**Caches.** PAT and MOCS are tables that say what an index means: whether the L3
and L2 keep it, and whether the CPU's caches are looked at. Every entry of a
page table has a PAT index, and commands and surfaces a MOCS index. Whatever's
in them, two things aren't coherent:

- **The display** reads memory, not the L2. A picture is written uncached, or the L2
  is flushed before it's shown (`XE2_GLOBAL_INVAL`, `b404`).
- **The CPU's writes** to BAR 2 are gathered in the CPU, and are on their way for a
  while. Before the card is told of them: a store fence, and a write of 0 to
  `VF_CAP_REG` (`1901f8`), as Linux has it.

**Stolen memory**: the upper end of video memory has the GGTT's own table, the
state of compression (a byte for each 512) and memory of the firmware's. None
of that is the driver's.

**The card's errata**: no more than 1100 entries of the GGTT are written without a
write of `GMD_ID` between them (`Wa_22019338487`).

## GuC

The driver doesn't hand work to the engines itself. The firmware is
`bmg_guc_70.bin`, of the linux-firmware collection (it's there as
`xe/bmg_guc_70.bin.zst` on most Linux systems). It's signed, and can't be
replaced.

To load it:

1. `GUC_WOPCM_SIZE` and `DMA_GUC_WOPCM_OFFSET` give GuC its part of a memory of
   its own. They can be written once, until the power goes off.
2. `GDRST` bit 3 resets GuC, and `GUC_STATUS` bit 0 says that it's in reset.
3. The firmware, a log, and the "ADS" are put into video memory, mapped in the
   GGTT. The ADS tells it which engines there are, which registers it has to
   set again after it has reset one, and gives it 9 MiB for itself.
4. `SOFT_SCRATCH` 1 to 14 have its parameters: where log and ADS are, features.
5. `UOS_RSA_SCRATCH` has the GGTT address of the signature.
6. `DMA_CTRL` moves header and code to `2000` of GuC's memory.
7. `GUC_STATUS` says how far it is: 15:8 = `f0` is "running". 7:1 is the boot ROM's:
   `50` is a wrong signature, `76` "started it".

Then it's talked with: at first by four registers (`VF_SW_FLAG`, `190240`, and a
write to `GUC_HOST_INTERRUPT`, `1901f0`), and by those it's told of two rings in
memory, one each way.

A message is a word for the ring, 31:16 its number and 7:0 its length, and then
what's said. The first word of that:

| Bits | |
|---|---|
| 31 | who says it: 0 the driver, 1 GuC |
| 30:28 | 0 a request, 1 an event, 2 a request without an answer, 3 busy, 5 "ask again", 6 an error, 7 success |
| 15:0 | what's to be done, or an error's number |

| Action | |
|---|---|
| `0508` | where the rings are (by registers) |
| `4509` | rings on (by registers) |
| `4100` | its table of the hardware |
| `4502`, `4503`, then it says `4600` | here's a context; forget it; it's forgotten |
| `100b` | a context's priority, and how long it may run |
| `1001`, then it says `1002` | a context may run, or not any more; it's done |
| `1000` | there's more in a context's ring |
| `7000`, then it says `7001` | the TLB is to forget; it has |
| it says `1008` | it had to reset the engine under a context |
| it says `6000` | an address of a context's led nowhere |

`--trace` shows them all.

**Without GuC.** An engine still takes contexts from the driver itself, by the older
way ("execlists"): the context's descriptor is written to `RING_EXECLIST_SQ_CONTENTS`
(base + `510`, and its upper half, which has the context's number in 54:39, to
`514`), then 1 to `RING_EXECLIST_CONTROL` (base + `550`). Linux keeps that for
debugging (`force_execlist=1`). It's a good first goal, as nothing has to be loaded for
it: `first-driver --no-guc` goes that way. But nobody takes a context off that hangs,
and nobody looks after the clock. Whether a real B580 does all of it right that way
hasn't been tried for this.

## Contexts and rings

A context is a thread of the GPU: an image of an engine's registers in
memory, with a ring of commands. It has, one after the other, a page of status and
the registers (1 page for the copy engines, 2 for compute, 3 for render). The
registers are written as `MI_LOAD_REGISTER_IMM` commands with offsets and values,
in an order that's fixed (`xe_lrc.c`, `xe2_*_offsets`). A driver fills in:

| Word | Register | |
|---|---|---|
| 3 | `CTX_CONTROL` | `00090009` the first time: nothing's restored |
| 5, 7 | `RING_HEAD`, `RING_TAIL` | in bytes |
| 9 | `RING_START` | the ring's GGTT address |
| b | `RING_CTL` | its size less a page, and bit 0 |
| 2f | ASID | the address space's number |
| 31, 33 | `PDP0` | its root table, upper half first |

GuC is told of it by a descriptor: the GGTT address of the status page, with bits
0 (valid), 4:3 (3: 48 bits of addresses), 8 (it has page tables).

To give it work:

1. Commands are written to the ring, after the last ones; the ring goes on at its
   beginning after its end.
2. A store fence, and `VF_CAP_REG`.
3. The new tail is written to the image, in bytes, a multiple of 8.
4. GuC is told: `1001` the first time, `1000` after that.

What a job looks like in the ring (`xe_ring_ops.c`):

```
flush and invalidate caches, if need be
MI_BATCH_BUFFER_START          the program's commands
flush what they wrote
store the job's number         so that the driver sees that it's done
MI_USER_INTERRUPT
```

## Commands

Bits 31:29 of a command's first word say whose it is, and its lowest bits how
many words it has, less two.

| Word | |
|---|---|
| `00000000` | `MI_NOOP` |
| `05000000` | `MI_BATCH_BUFFER_END` |
| `10000002` | `MI_STORE_DATA_IMM`: address (2 words), value. Bit 22: the address is the GGTT's |
| `11000001` | `MI_LOAD_REGISTER_IMM`: register, value |
| `13004002` | `MI_FLUSH_DW` with a value stored after it (copy engines) |
| `18800101` | `MI_BATCH_BUFFER_START`, in the context's address space; without bit 8, in the GGTT |
| `01000000` | `MI_USER_INTERRUPT` |
| `7a000004` | `PIPE_CONTROL`: flushes, and a value stored after them (render and compute) |
| `56800008` | `MEM_COPY` |
| `56c20005` | `MEM_SET` |
| `5100000e` | `XY_FAST_COLOR_BLT`: a rectangle of one color |

## Drawing and computing

Shaders are programs for the card's cores, in its own machine code. A thread of one
has 16 or 32 lanes that go together, 128 registers of 64 bytes (or 256), and gets
its inputs in the first of them. It reads and writes memory, textures and pixels by
messages, and the last instruction is one, too. The hardware doesn't look whether
a result is there before it's used: each instruction says what it waits for.
Without a compiler for them start with one that somebody else compiled.

To compute, on a render or compute engine:

1. `STATE_BASE_ADDRESS` says where surfaces' states, other states and shaders begin
   in the address space. All that points to one is an offset from there.
2. `CFE_STATE` says how many threads there may be, and where they have memory of
   their own.
3. `COMPUTE_WALKER` starts groups of threads. It has the interface descriptor in it:
   where the shader is, how many threads a group has, its shared memory, its
   barriers. It can store a value when all are done.
4. `PIPE_CONTROL` flushes what they wrote.

To draw, on the render engine, there's a line of stages, and commands called
`3DSTATE_...` that set each of them. What's set stays until it's set again.
A triangle takes, at the least:

- `STATE_BASE_ADDRESS`, and the binding tables' pool
- the URB's division (`3DSTATE_URB_ALLOC_VS`), which has the vertices that are shaded
- vertices: buffers, elements, topology (`3DSTATE_VERTEX_BUFFERS`, `_ELEMENTS`,
  `3DSTATE_VF_TOPOLOGY`)
- `3DSTATE_VS`, and the stages that aren't used, switched off
- viewports, scissors, clipping, `3DSTATE_SF`, `3DSTATE_RASTER`
- `3DSTATE_SBE`, `3DSTATE_WM`, `3DSTATE_PS`, `3DSTATE_PS_EXTRA`: what pixels are given,
  and their shader
- blending, and depth and stencil, if only to say that there's none
- a binding table with a surface state for the picture that's drawn to
- `3DPRIMITIVE`, and a `PIPE_CONTROL` that flushes the render target's cache

Mesa's `src/intel/genxml` describes each field of each command and state. `blorp`
(`src/intel/blorp/blorp_genX_exec_brw.h`) is the shortest whole way to a rectangle
there is, and the place to begin reading.

## Interrupts

What's to come through is enabled in three places: the engine's bits (`190030`
and those after it are enables, `190090` and those after it masks, in which a 1
keeps it out), the tile (`DG1_MSTR_TILE_INTR`, `190008`, bit 31), and PCI's MSI.

Before the first: the card may have hardware errors from before the driver, which
keep the interrupt's line up until they're cleared. If `GFX_MSTR_IRQ` (`190010`) has
one of its bits 26, 27 and 28, what `DEV_ERR_STAT` (`10017c`, `100178`, `100174`)
reads is written back there. The real card had one after each boot.

When one comes, in this order (`dg1_irq_handler`):

1. `DG1_MSTR_TILE_INTR` = 0; it's read, and written back.
2. `GFX_MSTR_IRQ` (`190010`) is read and written back: bits 0 and 1 the engines',
   10 the security controller's, 16 the display's, 26 to 28 errors.
3. For each bit of `GT_INTR_DW` (`190018`, `19001c`): it's written to
   `IIR_REG_SELECTOR` (`190070`, `190074`), and `INTR_IDENTITY_REG` (`190060`,
   `190064`) says who it was, once its bit 31 is set. That's written back.
4. `GT_INTR_DW` is written back.
5. `DG1_MSTR_TILE_INTR` = `80000000`: what came meanwhile makes the next one.

## The display

A picture comes from memory to a monitor like this:

```
plane -> pipe -> transcoder -> port (DDI) -> PHY -> connector
```

- A **plane** shows a surface: `PLANE_SURF` its GGTT address, `PLANE_STRIDE`,
  `PLANE_SIZE`, `PLANE_POS`, `PLANE_CTL` its format and whether it's on. There are
  five for each pipe, and a pointer, 100 apart from `70080` on; a pipe's are 1000
  apart. What's written to them takes effect at the next vblank, and only once
  `PLANE_SURF` was written: that's how a frame is flipped.
- The **pipe** and its **transcoder** make the timing (`60000`..., `TRANSCONF`
  `70008`).
- The **port** and its **PHY** make signals. The PHY has its own PLL, whose settings
  are some twenty words that are computed from the clock.

The computer's firmware leaves one monitor on. Until a driver wants another
mode, all there is to do is draw where `PLANE_SURF` points, or point it elsewhere.

To set another mode, planes go off first, then the transcoder, the port and the
PLL; and on again from the PLL to the planes. `rom/arc.c` does it, for HDMI, with
Linux's functions named. What's needed before any of that if nothing is on
(power wells, `CDCLK`, the buffer) the firmware has done.

Each plane needs a part of the display's buffer (`PLANE_BUF_CFG`) and
"watermarks" (`PLANE_WM`), which say when it has to ask for more memory. With
too few the pipe runs out of pixels, and the picture flickers or is gone.

## When it hangs

An engine that meets an address that isn't there stops. GuC says so (`6000`), or
resets the engine after a while, and says that (`1008`). The context is done for
then: it's switched off (`1001`, `1002`) and forgotten (`4503`, `4600`).

If GuC itself doesn't answer, `GDRST` bit 0 resets the whole GT. All of GuC's
state is gone then, and the driver begins again at step 6. Video memory and the
display stay as they are.

More than that does a reset of the function by PCI Express, or `GU_CNTL` bit 31.
Both also end the display, and video memory has to be taken for lost. After it the
card needs 100 ms before it's touched.

## What can harm a real card

Nothing here can: that's what this card is for. It says DANGER when a driver does
something that could, on hardware. What to keep away from:

- the **flash** and its registers (`102040` to `1020bf`), which has the card's firmware;
- the **power controller's** commands that change limits of power, voltage or
  temperature, or the fan;
- the memory's clocks and training;
- a **PHY** with other voltages than Linux gives it.

What a wrong display mode does is mostly a dark monitor.

## Where to read on

- Linux, `drivers/gpu/drm/xe`: `xe_device.c` (`xe_device_probe`) and `xe_gt.c`
  (`xe_gt_init`) are the order of things; `xe_guc.c`, `xe_guc_ads.c`,
  `xe_guc_ct.c`, `xe_guc_submit.c`; `xe_lrc.c`, `xe_ring_ops.c`; `xe_migrate.c` for
  copies; `xe_wa.c`.
- Linux, `drivers/gpu/drm/i915/display`: `intel_ddi.c`, `intel_cx0_phy.c`,
  `skl_universal_plane.c`, `skl_watermark.c`.
- Mesa, `src/intel`: `genxml` for commands and state, `compiler` for shaders,
  `isl` for how surfaces lie in memory.

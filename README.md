# An Intel Arc B580 for QEMU

A graphics card made of software, for whoever writes a driver for the real
one, to try it before it runs on hardware. Where the real card hangs without a
word, this one says what the driver did wrong:

```
WRONG GDRST (941c) is written while a reset is under way (1): wait until its bits are 0
WRONG bcs0 uses the GGTT at 0200a000, whose entry was written with nothing after it that makes sure it's there
WRONG 1 is written to FORCEWAKE_GT (a188): its upper 16 bits say which of the lower ones change, so none does
```

It isn't fast, and it isn't perfect. It's a program of its own, in C, and QEMU
needs no patch: its `vfio-user-pci` speaks to it by a socket.

## Trying it

On Linux, with Clang, GNU make and QEMU 10.1 or later (SDL3 for the window,
LLVM's `lld-link` for the option ROM):

```sh
make && make rom
./b580 --window --input /tmp/qmp.sock /tmp/b580.sock &
qemu-system-x86_64 -enable-kvm -cpu host -m 4G \
  -machine q35,memory-backend=ram -object memory-backend-memfd,id=ram,size=4G,share=on \
  -device '{"driver":"vfio-user-pci","socket":{"type":"unix","path":"/tmp/b580.sock"}}' \
  -qmp unix:/tmp/qmp.sock,server=on,wait=off -device qemu-xhci -device usb-kbd -device usb-tablet \
  -cdrom your-system.iso
```

The window is the card's monitor. What's typed and clicked there goes to the
machine (`--input`). `tests/live.sh IMAGE` does all of this with one command, with
the card as the only screen, and leaves the image as it is.

Windows 11 runs with Intel's own driver, and no real card is needed for that.
With the driver as Intel's site has it, and a disk with Windows on it (or its
`.iso`, too, to install it: [docs/windows.md](docs/windows.md)):

```sh
tests/windows.sh windows.qcow2 gfx_win_101.9261.exe
```

[docs/running.md](docs/running.md) has the rest: UEFI, where the firmware files
come from, the options, and how to find a mistake with it.

## Writing a driver

- [docs/card.md](docs/card.md): how the card is made up, and in what order a
  driver goes.
- [tests/first-driver.c](tests/first-driver.c): a whole one, from finding the
  card to a rectangle on the screen, for somebody who has never written one.
  `make test` runs it.
- [rom/arc.c](rom/arc.c): setting a display mode.
- [docs/messages.md](docs/messages.md): what the card says, and what's behind it.

## What it says

- **WRONG**: the real card does something else than the driver wants. It hangs,
  faults, or takes no notice.
- **DANGER**: the real card, its flash or its voltages could suffer.
- **unknown**: nothing is known of it here. The driver may well be right.
- **note** (with `--verbose`): unusual, but fine.

What it knows comes from Linux's and Mesa's sources, and from looking at a real
card. It's not from Intel, and Intel has nothing to do with it.

## What it does, and what it doesn't

There:

- the function on the bus: configuration space, BARs, the MSI, resets, D3hot
- video memory, the GGTT, page tables, and TLBs that remember what they weren't
  told to forget
- the GT's registers: forcewake, steering, fuses, resets, workarounds
- interrupts
- GuC: its boot ROM, its messages, contexts, its power management
- the engines: rings, batches, copies and fills, by GuC or by an engine's own ports
- drawing and computing: vertices, triangles, pixels, textures, depth, blending, and
  shaders by their machine code, with each instruction's waits looked at
- the display: what the firmware leaves, planes, modes, a monitor that has an EDID,
  on HDMI or on DisplayPort, whose cable can be pulled
- the power controller's mailbox, sensors, the flash (to be read)

Linux's `xe` starts on it, unmodified, and Mesa's drivers for OpenGL and Vulkan
(iris and anv) draw through it: [docs/linux.md](docs/linux.md).

Not there: tessellation, geometry and mesh shaders, ray tracing, coarse and
conservative rasterization, stipples, smooth lines and points; video (the media engines take contexts, and decode
nothing); sound by the monitor's cable; performance counters. What's asked for
and missing is said, as unknown.

What it won't be:

- **Fast.** Shaders run on the CPU, and time is only roughly the card's.
- **A proof.** A driver that runs here can still hang the real card: by timing, by
  a mistake of the hardware's that isn't known here, by whatever this card doesn't
  look at. Nothing here has Intel's word for it. The other way round it's
  better: what's WRONG here is wrong, by what Linux's sources say.
- **Another card.** It's an ASRock B580, `8086:e20b`, with four connectors. Other
  Xe2 cards are much like it, but not looked at.

## Tests

`make test` takes some seconds, and needs no QEMU. `make SAN=1 test` does the same
with Clang's sanitizers. `FUZZ_MS=60000 FUZZ_SEED=7 make SAN=1 test` goes on for
longer with accesses by chance. `tests/qemu.sh` tries it with QEMU and a guest of one
sector; `tests/linux.sh` and `tests/uefi.sh` boot machines.

## Licence

MIT: [LICENSE](LICENSE). Facts were taken from Linux's and Mesa's sources, no
code was.

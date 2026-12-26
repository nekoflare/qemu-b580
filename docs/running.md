# Running it with an operating system

## The card

```sh
make                 # ./b580
make rom             # rom/b580.rom, for machines with UEFI
./b580 --window /tmp/b580.sock
```

It waits at the socket. QEMU connects when it starts, and when it ends the
card waits for the next one. So it can stay there while an operating system is
built and booted again and again. A machine that restarts gets a card that was
switched on again, but for what's in video memory. One QEMU at a time: another
card is another `b580`, with another socket.

| Option | |
|---|---|
| `--window` | what the monitor shows, in a window (takes SDL3). The title says the mode, or why it's dark. `U` pulls the monitor's cable, and puts it in again (without `--input`: then all keys are the machine's; `SIGUSR2` does it, too) |
| `--power-button` | with `--input`: closing the window presses the machine's power button, for an operating system that wants to be shut down, as Windows does. Closing it again ends the card, and cuts the power |
| `--input SOCKET` | what's typed and clicked in the window goes to the machine: see [below](#keyboard-and-mouse) |
| `--monitor dp` | the monitor is on DisplayPort (TC1) instead of HDMI (TC3), and dark until a driver trains its link; `none`: there's none. `SIGUSR2` pulls the cable, and puts it in again |
| `--monitor-size 1920x1080` | the most the monitor shows, at 60, 85 or 100 Hz. Unless said it's 2560x1440 (at 60), which Intel's driver for Windows then always sends, whatever the size of the desktop: the card scales that up |
| `--picture FILE` | the same, as a PNG or PPM in the end, and whenever the process gets `SIGUSR1` |
| `--fatal wrong` | the card stops at the first mistake: it does nothing more, and every register reads as all ones, as with a card that's gone. The other kinds are `danger` and `unknown` |
| `--explain` | below a message, the first time, what the hardware does there, and where Linux does it right |
| `--shaders HOW` | which of a shader's threads are looked at closely, for registers that nobody wrote and waits (SWSB) that lack: `some` (the first ones, and a few of the others), `all` (slow) or `none` |
| `--gpu`, `--gpu=NAME` | shaders run on the host's own GPU, too, by Vulkan: the first real one, or the one whose name has NAME in it. See [below](#shaders-on-the-hosts-gpu) |
| `--trace` | every access to a register, the GGTT and configuration space, in words, and the messages to GuC |
| `--watch-ggtt` | every write of the GGTT's table comes to the card, instead of to memory QEMU maps: only so does it notice an entry that's used before it's sure to be there, or more than 1100 in one go (Wa_22019338487). It takes 80 µs for each, so more than a minute for the whole table |
| `--guc-log` | the messages to GuC and what it answers, as `--trace` has them, without the rest. With `--ucode` also what it writes to its log: when by its own clock, the event's number and two values, whose meaning is its own (Linux has it write more with `xe.guc_log_level=5`) |
| `--guc-accesses FILE` | with `--ucode`: every access of its code to a register or, by the GGTT, to memory, into a file. That's how what `src/guc_ucode.c` does was found out |
| `--ucode` | runs GuC's own code, the file the driver loads, translated to x86-64 (`src/xtensa.h`), instead of what's done here in its place. It runs contexts, a time slice each, and resets engines that hang; page faults get to the host, and its answers back. A refused one, or an address the GGTT doesn't have, is told at once as an error of the context's (6000), without a type: which one a card gives isn't known |
| `--record FOLDER` | as long as there's such a folder, every batch that draws or computes is written into it, a file each, with the memory it looked at and what came of it: make the folder right before what's to be recorded, and move it away after. See [below](#a-picture-thats-wrong-or-slow) |
| `--verbose` | notes, too: what's unusual, but not wrong |
| `--bar2 256M` | a computer without "resizable BAR": the CPU sees only the first 256 MiB of video memory |
| `--vram 2G` | less memory, for a driver to run out of |
| `--rom FILE`, `--rom none` | another option ROM, or none. A file that has the card's data and no driver for UEFI, as Intel's package for Windows has one, gets the driver of `rom/b580.rom` behind it: see [windows.md](windows.md) |

What it says goes to standard error. Colors are left out if `NO_COLOR` is set.

## Shaders on the host's GPU

With `--gpu` compute and pixel shaders are translated to SPIR-V, and the host's
GPU runs many of their threads at once, if it has Vulkan 1.3. The rest stays as
it is: vertices, triangles, tests of depth and stencil, blending, everything
that's written to targets, and what comes out is the same but for the last bits
of math functions, and of what a texture's filter rounds. (Ray tracing makes more
of those: a ray that grazes an edge meets something else.) Shaders that can't be
translated run on the CPU, and so do those that are faster there: that's measured
all the time, and a shader that loses is tried again only now and then. A thread
that meets something the GPU can't do stops there, and the CPU goes on with it.

A shader is translated and compiled beside, on a thread of its own, and the CPU
runs it until that's done: a second or less for most, half a minute for the
largest. It's kept in `$XDG_CACHE_HOME/qemu-b580/pipelines` for the next time.

What a driver does wrong is told all the same: the first threads of each shader
and one in 256 after them are run on the CPU, and looked at closely. `--shaders
all` has all of them there, and leaves the GPU nothing to do.

| Variable | |
|---|---|
| `GPU_SAYS=1` | which programs were translated, and why others weren't; `draws`: how long each draw took, too, and how long it would have by the CPU |
| `GPU_TIMES=1` | how long each dispatch took, by program |
| `GPU_CACHE=DIR` | where compiled shaders are kept; `none`: nowhere |
| `GPU_RULE=always` | the GPU does all it can, however long that takes, compiling, too; `ready`: all it can but what isn't compiled yet |
| `GPU_VALIDATE=1` | Vulkan's validation layer looks on |

The guest's memory is given to the GPU where it is, 2 MiB at a time and only as
shaders ask for it, and what's only read is copied to the GPU's own memory once
that's worth it: 1 GiB at the most. If the GPU is lost (a driver's hang), that's
said, and the CPU does everything from then on.

## QEMU

It takes QEMU 10.1 or later on Linux, unmodified. (Tried with 11.1.) These are
needed:

```sh
-machine q35,memory-backend=ram
-object memory-backend-memfd,id=ram,size=4G,share=on    # as much as -m
-device '{"driver":"vfio-user-pci","socket":{"type":"unix","path":"/tmp/b580.sock"}}'
```

The second is how the card reaches the machine's memory. Without `share=on` it
sees none of what the guest writes there, and says so.

With KVM video memory and the GGTT's table are as fast as the machine's own
memory. An access to a register is a message to the card and back, some 60
microseconds. Registers are read and written with plain `mov`s: KVM can't carry
out most of SSE's and AVX's instructions there, and stops the machine ("emulation
failure"), where a real computer would go on.

**When the card ends** while QEMU runs (its window is closed, or it gets a
`SIGTERM`), the machine goes on, and the driver sees what it would if the card had
been pulled out: all ones wherever it reads. QEMU writes an error for each access.
A card that's killed with `SIGKILL`, or crashes, takes QEMU 11.1 with it, by a
mistake of QEMU's. The card can't come back to a machine that's running.

Put the card behind a root port, as a real one is, if the operating system wants
PCI Express to look right:

```sh
-device pcie-root-port,id=port1,chassis=1
-device '{"driver":"vfio-user-pci","bus":"port1","socket":{...}}'
```

### With UEFI

The card's option ROM is a UEFI driver, so the card is the machine's screen: the
firmware's menu, the boot loader, and the framebuffer that the operating system
is handed are on its monitor. That's how a real one is found, too, and a driver
can see what the firmware left.

```sh
-vga none
-drive if=pflash,unit=0,format=raw,readonly=on,file=OVMF_CODE.fd
-drive if=pflash,unit=1,format=raw,file=OVMF_VARS.fd                # a copy of your own
```

OVMF is in the package `edk2-ovmf` or `ovmf` of most distributions, somewhere in
`/usr/share`.

**The disk can't be read, now and then** (`BdsDxe: failed to load Boot0002 ... Not
Found`, or a boot loader that can't open its files): that's not the card, and
happens without it. QEMU 10.2 to 11.1 at least, where they use io_uring, can sleep
through the end of a read of the disk after UEFI has written one of its variables.
Start QEMU without io_uring, then it doesn't:

```sh
enosys -s io_uring_setup qemu-system-x86_64 ...      # enosys is util-linux's
```

`tests/uefi.sh` and `tests/live.sh` do that where there's `enosys`. (What's started
so gets no more rights by set-user-ID programs, as `-nic bridge` needs.)
[qemu-wakeup.md](qemu-wakeup.md) has what's wrong there, and `PLAIN=1
tests/stick.sh` tells whether your QEMU still has it.

### Keyboard and mouse

With `-vga none` QEMU has no window to type in; the card's has to do. Give both the
same socket, and the machine a keyboard and a tablet (whose place on the screen is
the pointer's):

```sh
./b580 --window --input /tmp/qmp.sock /tmp/b580.sock
-qmp unix:/tmp/qmp.sock,server=on,wait=off
-device qemu-xhci -device usb-kbd -device usb-tablet
```

Keys are sent by their place, so the layout is the operating system's to choose. The
window grabs nothing: shortcuts of your own desktop stay its. Your pointer is hidden
over the picture while the driver uses the display's own pointer (`CURCNTR`). The
window's title says it if nothing gets to the machine: QEMU isn't there yet, or
something else has the socket, which only one can have at a time (give QEMU a second
`-qmp` for that).

`tests/live.sh IMAGE` does all of it, with UEFI and the card as the only screen.

### While the driver doesn't draw yet

Leave QEMU's own graphics card there (don't say `-vga none`), and a serial port
(`-serial stdio`): the operating system's messages are seen there, and the card is
a second one. That's also the way to boot by BIOS: there's nothing in the option
ROM for that, as Intel has nothing for it either.

## Firmware

A driver has to load GuC's firmware, and may load two others:

| File | For | Needed |
|---|---|---|
| `bmg_guc_70.bin` | GuC, which hands work to the engines | yes |
| `bmg_huc.bin` | video | no |
| `bmg_dmc.bin` | the display's sleep states | no |

They're Intel's, and in the linux-firmware collection: on a Linux system they are
in `/usr/lib/firmware/xe` and `/usr/lib/firmware/i915`, mostly packed (`zstd -d`). Their
licence, `LICENSE.xe` there, lets them be passed on as they are. None is in this
repository, and the emulated card doesn't run them: it looks at the file as the
hardware would, and then does itself what the firmware does.

## Finding a mistake

1. Read the first WRONG, not the last: others often follow from it.
2. `--fatal wrong` stops the card there. The guest's own log then ends near the
   place, and a debugger (`-s -S`, `gdb`, `target remote :1234`) shows which line it
   was.
3. `--trace` shows what led there. It's long; `2> card.txt` and a search for the
   words of the message find the place.
4. `--explain` says more about what's behind a message; [messages.md](messages.md)
   has all of that.

Run the driver once with `--watch-ggtt`, too, whenever it maps something in a
new way: two kinds of mistakes are only seen then.

If the driver waits for something and nothing's said, look at the end of
`--trace`: the last register it reads again and again is what it waits for.

## A picture that's wrong, or slow

Start the card with `--record FOLDER`, and when the machine is about to draw what's
wrong, `mkdir FOLDER`; `mv` it away when it's drawn. Each file there is one batch of
the render engine's or a compute engine's: its commands, what the context had been told
before, every page it came to as it was then, and what it had written in the end. So it
can be drawn again by itself, on any version of the card, without a machine or a driver:

```sh
make obj/tests/render_replay
obj/tests/render_replay FOLDER/00012-rcs0.b580          # whether it comes to the same again
obj/tests/render_replay FOLDER/00012-rcs0.b580 OUT      # memory it may write, as it is then
RECORDINGS=FOLDER tests/speed.sh 00012                  # how long it takes
```

Recording is slow, and files have some 100 KiB to 100 MiB each. **They have what was in the
memory a program draws with**: its pictures, and so whatever was on the screen. The form
is described at the beginning of [tests/render_replay.c](../tests/render_replay.c).
`tests/speed.sh` times all of `tests/render_replay/`, and compares with an earlier run
(`-c`).

Drawing and computing have three quarters of the computer's threads, while there's
something to draw; `B580_THREADS=N` in the environment has N of them instead. Pictures
are the same with any number. If one is wrong, `B580_DRAW=slow` helps to find out why:
triangles, depth and colors are done the plain way then, a pixel at a time, which has to
come to the same.

## IOMMU

QEMU starts with `-device intel-iommu` and the card; whether a guest's
translations are right hasn't been tried.

## Without QEMU

`tests/client.h` is a small library in C that speaks to the card as QEMU does. A
test of a driver's parts takes milliseconds with it. `tests/first-driver.c` is an
example.

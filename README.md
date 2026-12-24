# An Intel Arc B580 for QEMU

A graphics card made of software, for whoever writes a driver for the real
one, to try it before it runs on hardware. It isn't fast and it isn't
perfect. It says what a driver does wrong, where the real card just hangs.

It's a program of its own, in C, and QEMU (10.1 or later) needs no patch: its
`vfio-user-pci` speaks to it by a socket.

```sh
make
./b580 --window /tmp/b580.sock &
qemu-system-x86_64 -enable-kvm -machine q35,memory-backend=ram -m 4G \
  -object memory-backend-memfd,id=ram,size=4G,share=on \
  -device '{"driver":"vfio-user-pci","socket":{"type":"unix","path":"/tmp/b580.sock"}}' ...
```

`make rom` makes `rom/b580.rom`, the card's option ROM, of our own: a UEFI driver, so
that with `-vga none` the firmware, the boot menu and what's booted are on the
card's monitor, and a VBT, which tells display drivers how the outputs are
wired. The card has it from then on (or `--rom FILE`; `--rom none`). It takes
Clang and LLVM's lld-link. `rom/arc.c` is a short example of finding out what
the display does and of setting another mode. There's nothing for BIOS boots:
Intel wants UEFI for the real cards, too.

It's being written. What's there so far: the card on the bus, its video memory,
the table of registers.

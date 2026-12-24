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

It's being written. What's there so far: the card on the bus, its video memory,
the table of registers.

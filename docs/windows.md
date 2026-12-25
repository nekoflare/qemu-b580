# Windows, with Intel's own driver

Windows 11 comes up on this card with the driver Intel has for the real one: its
desktop is drawn by the card, and Task Manager shows an Intel Arc B580 with 12
GB. **You don't need a real card for that**, and no file of one.

You need Windows (its `.iso`, or a disk of a virtual machine that has it), and
Intel's driver for Arc cards, as Intel's site has it (`gfx_win_....exe`). Neither
is in this repository. On the host: KVM, QEMU 10.1 or later, `swtpm`, OVMF
(`edk2-ovmf` or `ovmf`), 7-Zip (`7z`), and what building the card takes: Clang,
`lld-link` and SDL3.

Tried with Windows 11 LTSC (build 26100) and the driver 32.0.101.9261. Another
version may want something that isn't here yet.

## With Windows on a disk already

```sh
tests/windows.sh windows.qcow2 gfx_win_101.9261.exe
```

The window that opens is the card's monitor. If the driver isn't installed in
Windows yet, install it there; if it is, the second file isn't needed, not even
the first time.

**Closing the window shuts Windows down**, which may take it a minute or two. Closing it
again cuts its power. What the card says goes to `windows.qcow2.b580/card.txt`.
The machine's TPM and UEFI's settings are kept in that folder, too. If the disk
comes from another virtual machine and is encrypted (BitLocker), it wants its
recovery key, as its TPM is another one.

## From nothing

```sh
tests/windows.sh windows.qcow2 windows.iso gfx_win_101.9261.exe
```

makes the disk (`windows.qcow2`, which grows to 80 GB at most) and starts Windows'
setup from the `.iso`: press a key when it asks for one. Later the `.iso` and the
driver can be left out. (Tried up to the setup's first page, not to its end.)

`tests/windows.sh` without anything says what else it takes: memory, processors, a
second screen.

## What it does

For whoever starts QEMU otherwise. The card is started with

```sh
./b580 --window --input /tmp/qmp.sock --power-button \
  --ucode=any --rom bmg_e20b_1100_config19.bin /tmp/b580.sock
```

- `--ucode=any`: the driver brings its own firmware for GuC, another one than
  Linux has. This runs it, translated to x86-64. That's code of the guest's
  choosing, so use it with a Windows you trust.
- `--rom`: Intel's driver looks into the card's option ROM for the card's data
  (what's connected where), and takes only data Intel has sealed. This file has
  them, 64 KiB. The card puts its own driver for UEFI behind it. Without the file
  the driver stops with Code 43.

The file is in Intel's driver, which updates real cards with it: in the `.exe` as
`Graphics/ifwi/bmg/opromdata/bmg_e20b_1100_config19.bin` (7-Zip opens it), and
where the driver is installed, in
`C:\Windows\System32\DriverStore\FileRepository\iigd_dch_d.inf_amd64_...\ifwi\bmg\opromdata\`.
`e20b` is the B580. It's Intel's, under the terms of its driver: don't pass it on.

Windows 11 wants UEFI with secure boot, and a TPM. The machine is

```sh
cp /usr/share/edk2/x64/OVMF_VARS.4m.fd vars.fd         # your own copy; the place differs
mkdir -p tpm && swtpm socket --tpm2 --tpmstate dir=tpm --ctrl type=unixio,path=/tmp/tpm.sock &

qemu-system-x86_64 \
  -machine q35,smm=on,memory-backend=ram -m 8G \
  -object memory-backend-memfd,id=ram,size=8G,share=on \
  -accel kvm,honor-guest-pat=on -smp 8 \
  -cpu host,hv_relaxed,hv_vapic,hv_spinlocks=0x1fff,hv_time,hv_vpindex,hv_synic,hv_stimer \
  -global driver=cfi.pflash01,property=secure,value=on \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/edk2/x64/OVMF_CODE.secboot.4m.fd \
  -drive if=pflash,format=raw,file=vars.fd \
  -chardev socket,id=tpm,path=/tmp/tpm.sock -tpmdev emulator,id=tpm0,chardev=tpm -device tpm-tis,tpmdev=tpm0 \
  -drive file=windows.qcow2,format=qcow2,if=none,id=disk -device nvme,drive=disk,serial=windows \
  -device pcie-root-port,id=port1,chassis=1 \
  -device '{"driver":"vfio-user-pci","bus":"port1","socket":{"type":"unix","path":"/tmp/b580.sock"}}' \
  -device qemu-xhci -device usb-kbd -device usb-tablet \
  -nic user,model=e1000e -vga none -display none \
  -qmp unix:/tmp/qmp.sock,server=on,wait=off
```

## What to expect

- It's slow: every pixel is computed by the host's processors.
- The card says a lot, thousands of lines: it's stricter than the real one about
  much of what this driver does.
- If a picture is wrong, or none comes: [running.md](running.md#finding-a-mistake).

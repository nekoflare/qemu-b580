# Windows, with Intel's own driver

Windows 11 comes up on this card with the driver Intel has for the real one: its
desktop is drawn by the card, and Task Manager shows an Intel Arc B580 with 12
GB. **You don't need a real card for that.** What's needed of Intel's is in its
driver's package, which you get from Intel anyway. None of it is in this
repository.

Tried with Windows 11 LTSC (build 26100) and the driver 32.0.101.9261. Another
version may want something that isn't here yet.

## What the card needs

```sh
./b580 --window --input /tmp/qmp.sock \
  --ucode=any --rom bmg_e20b_1100_config19.bin /tmp/b580.sock
```

- `--ucode=any`: the driver brings its own firmware for GuC, another one than
  Linux has. This runs it, translated to x86-64. That's code of the guest's
  choosing, so use it with a Windows you trust.
- `--rom`: Intel's driver looks into the card's option ROM for the card's data
  (what's connected where), and takes only data Intel has sealed. This file has
  them. The card puts its own driver for UEFI behind it.

Without the file the driver stops with Code 43.

## Where the file is

In the driver's package, as `ifwi/bmg/opromdata/bmg_e20b_1100_config19.bin`, 64
KiB. (Intel has it there to update real cards.) `e20b` is the B580.

Once the driver has been installed in the guest, whether it started or not, it's
in

```
C:\Windows\System32\DriverStore\FileRepository\iigd_dch_d.inf_amd64_...\ifwi\bmg\opromdata\
```

Copy it from there to the host. If there are several such folders, take the
newest. 7-Zip may get it out of the installer without Windows, but that wasn't
tried.

It's Intel's file, under the terms of its driver: don't pass it on.

If you have a real B580, the first 64 KiB of its option ROM do as well.

## The machine

Windows 11 wants UEFI with secure boot, and a TPM (`swtpm`, and OVMF from your
distribution: see [running.md](running.md#with-uefi)):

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

The card's window is the screen then. To install Windows, or as long as the card
shows nothing, give the machine a second one: `-device virtio-vga -display gtk`
in place of `-vga none -display none`.

In this order:

1. Install Windows, with the second screen, and start the card without `--rom`.
2. Install Intel's driver for Arc cards in it. The card has Code 43 at first.
3. Copy the file to the host, and shut Windows down.
4. Start the card with `--ucode=any --rom FILE`, and Windows with the card alone.

## What to expect

- It's slow: every pixel is computed by the host's processors.
- The card says a lot, thousands of lines: it's stricter than the real one about
  much of what this driver does. `2> card.txt` keeps the terminal clean.
- Shut Windows down by its menu. After it was cut off a few times it goes into
  its repair, which can't be got out of without a click.
- If a picture is wrong, or none comes: [running.md](running.md#finding-a-mistake).

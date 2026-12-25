#!/bin/bash
# windows.sh DISK [FILE]...: Windows 11 on the card, with Intel's own driver (docs/windows.md).
# DISK is Windows' disk, .qcow2 or raw. If there's none, one is made, and Windows is to be installed on it: that takes its .iso.
# FILEs are Windows' .iso, and Intel's driver as it's downloaded (gfx_win_....exe). The card needs a file that's in the driver: it's taken from
# there, or from DISK, if the driver is installed there. It's kept in DISK.b580/, with the machine's TPM and UEFI's settings.
# Closing the window shuts Windows down; closing it again cuts its power.
# From the environment: MEMORY (8G), CPUS (8, or as many as there are), NET=off (without a network), SCREEN=both (a second screen, QEMU's own,
# as there is until the card has its file), OVMF, the folder with UEFI's firmware, CARD_OPTIONS and QEMU_OPTIONS; PICTURE=FILE: no windows at all,
# and the card's picture in a file (its --picture).
[ $# -ge 1 ] || { sed -n '2,/^\[/s/^# //p' "$0"; exit 2; }
fail() { echo "windows.sh: $1" >&2; exit 1; }
DISK=$(realpath -m -- "$1") ISO= DRIVER=; shift
for f in "$@"; do
  f=$(realpath -e -- "$f") || exit 1
  case ${f,,} in *.iso) ISO=$f ;; *.exe | *.zip) DRIVER=$f ;; *) fail "$f is neither an .iso nor Intel's driver, an .exe" ;; esac
done
cd "$(dirname "$0")/.." || exit 1
[ -w /dev/kvm ] || fail "there's no KVM here (/dev/kvm), and without that Windows takes forever"
for p in qemu-system-x86_64 qemu-img swtpm; do command -v $p >/dev/null || fail "there's no $p"; done
SEVEN=$(command -v 7z || command -v 7zz)
make -s || fail "the card can't be made"
make -s rom || [ -e rom/b580.rom ] || fail "the option ROM can't be made (it takes lld-link), and without it the monitor stays as it is"

# UEFI's firmware: the one with secure boot, if there is one, as Windows' setup asks for it.
. tests/ovmf.sh
[ "$CODE" ] || fail "there's no UEFI firmware (the package edk2-ovmf, or ovmf): say OVMF=FOLDER"
SECURE=()
for f in "${CODE%/*}"/OVMF_CODE{.secboot.4m,_4M.secboot,.secboot}.fd; do
  [ -r "$f" ] && CODE=$f SECURE=(-global driver=cfi.pflash01,property=secure,value=on) && break
done
[ ${#SECURE[@]} -gt 0 ] || echo "windows.sh: this UEFI firmware has no secure boot ($CODE): Windows runs, but its setup may refuse" >&2

if [ ! -e "$DISK" ]; then
  [ "$ISO" ] || fail "there's no $DISK. To install Windows on a new one, give its .iso, too"
  qemu-img create -q -f qcow2 "$DISK" 80G || exit 1
fi
FORMAT=$(qemu-img info "$DISK" 2>/dev/null | sed -n 's/^file format: //p')
[ "$FORMAT" ] || fail "$DISK can't be read as a disk, or a machine is running from it"
KEPT=$DISK.b580
mkdir -p "$KEPT/tpm" || exit 1
[ -e "$KEPT/vars.fd" ] || { cp "$VARS" "$KEPT/vars.fd" && chmod u+w "$KEPT/vars.fd"; } || exit 1

ulimit -c 0
D=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/b580-windows.XXXXXX") || exit 1
CARD= QEMU= TPM= PICKER=
stops() { [ -z "$PICKER" ] || { kill "$PICKER" 2>/dev/null; while kill -0 "$PICKER" 2>/dev/null; do sleep 0.05; done; PICKER=; }; }
end() {
  trap - EXIT; trap '' INT TERM HUP
  stops
  [ -z "$QEMU$CARD$TPM" ] || kill $QEMU $CARD $TPM 2>/dev/null
  for _ in $(seq 30); do jobs -rp | grep -q . || break; sleep 0.1; done
  [ -z "$QEMU$CARD$TPM" ] || kill -KILL $QEMU $CARD $TPM 2>/dev/null
  wait; rm -rf "$D"
}
trap end EXIT; trap 'exit 130' INT TERM HUP

# ------------------------------------------------------------------ the card's data, which Windows' driver wants to find in its option ROM

DATA=$KEPT/card.rom
# Whether that's one: 64 KiB of images.
is_data() { [ "$(stat -c %s "$1" 2>/dev/null)" = 65536 ] && [ "$(head -c 2 "$1" | od -An -tx1)" = " 55 aa" ]; }
# The newest of them in that archive (or partition), wherever it is there.
take() {
  local at
  at=$("$SEVEN" l -r -- "$1" '*bmg_e20b_*.bin' </dev/null 2>/dev/null | grep -E '^20.*[/\\]opromdata[/\\]bmg_e20b_[^/\\]*$' | sort | tail -1 |
    sed -E 's/^([^ ]+ +){5}//')
  [ "$at" ] && "$SEVEN" e -y -o"$D/data" -- "$1" "$at" </dev/null >/dev/null 2>&1
  set -- "$D"/data/bmg_e20b_*.bin
  is_data "$1" && mv "$1" "$DATA"
}
# A part of the disk as a file, read-only: where it begins, and its size.
shows() {
  stops; : >"$D/part"
  qemu-storage-daemon --daemonize --pidfile "$D/pid" --blockdev "driver=file,node-name=file,read-only=on,filename=${DISK//,/,,}" \
    --blockdev "driver=$FORMAT,file=file,node-name=disk,read-only=on" --blockdev "driver=raw,file=disk,node-name=part,read-only=on,offset=$1${2:+,size=$2}" \
    --export "type=fuse,id=part,node-name=part,mountpoint=$D/part,writable=off" 2>"$D/why" && PICKER=$(cat "$D/pid")
}
from_disk() {
  command -v qemu-storage-daemon >/dev/null && command -v sfdisk >/dev/null && shows 0 || return
  local parts at size
  # (Windows' own partition is the largest.)
  parts=$(sfdisk --dump "$D/part" 2>/dev/null | sed -nE 's/.*start= *([0-9]+), size= *([0-9]+), type=EBD0A0A2-B9E5-4433-87C0-68B6B72699C7.*/\2 \1/p' | sort -rn)
  while read -r size at; do
    [ "$at" ] && shows $((at * 512)) $((size * 512)) && take "$D/part" && return
  done <<<"$parts"
  return 1
}
if [ "$DRIVER" ] || ! is_data "$DATA"; then
  if [ -z "$SEVEN" ]; then echo "windows.sh: there's no 7-Zip (7z), which would get the card's data out of Intel's driver" >&2
  elif [ "$DRIVER" ]; then take "$DRIVER" || fail "$DRIVER has no data for this card (ifwi/bmg/opromdata/bmg_e20b_*.bin), or 7-Zip can't read it"
  else from_disk; fi
  stops
fi
if is_data "$DATA"; then ROM=(--ucode=any --rom "$DATA")
else
  ROM=(--ucode=any) SCREEN=both
  cat >&2 <<END
windows.sh: Intel's driver isn't installed on this disk, as far as can be seen from here, and the card has no data for it.
  Give this script the driver, too: $0 DISK gfx_win_....exe
  (Or install it in Windows, now, shut Windows down, and start this again. Until then there's a second screen, QEMU's own.)
END
fi

# --------------------------------------------------------------------------------------------------------------------------- the machine

MEMORY=${MEMORY:-8G} CPUS=${CPUS:-$(n=$(nproc); echo $((n < 8 ? n : 8)))}
SEEN=(-vga none -display none) WINDOW=(--window --input "$D/qmp" --power-button)
[ "$SCREEN" = both ] && SEEN=(-device virtio-vga,edid=on,xres=1920,yres=1080 -display gtk,zoom-to-fit=off)
[ -z "$PICTURE" ] || { WINDOW=(--picture "$PICTURE"); [ "$SCREEN" = both ] && SEEN=(-device virtio-vga -display none); }
NIC=(-nic user,model=e1000e); [ "$NET" = off ] && NIC=(-nic none)
CD=(); [ -z "$ISO" ] || CD=(-drive "if=none,id=cd,media=cdrom,readonly=on,file.filename=${ISO//,/,,}" -device ide-cd,drive=cd,bootindex=1)
# What this QEMU, and this computer's KVM, have: the guest's say in how memory is cached (AMD's have it without being told).
KVM=kvm
printf '{"execute":"qmp_capabilities"}\n{"execute":"quit"}\n' |
  timeout 5 qemu-system-x86_64 -M none -accel kvm,honor-guest-pat=on -display none -nodefaults -qmp stdio >/dev/null 2>&1 && KVM+=,honor-guest-pat=on
qemu-system-x86_64 -help | grep -q exit-with-parent && CD+=(-run-with exit-with-parent=on)

# (In its folder, as its options can't have a comma in a name.)
(cd "$KEPT" && exec swtpm socket --tpm2 --tpmstate dir=tpm --ctrl "type=unixio,path=$D/tpm") & TPM=$!
./b580 "${WINDOW[@]}" "${ROM[@]}" $CARD_OPTIONS "$D/card" 2>"$KEPT/card.txt" & CARD=$!
for _ in $(seq 100); do [ -S "$D/card" ] && [ -S "$D/tpm" ] && break; kill -0 $CARD 2>/dev/null || { cat "$KEPT/card.txt" >&2; exit 1; }; sleep 0.05; done
echo "Windows starts. What the card says goes to $KEPT/card.txt"
"${AROUND[@]}" qemu-system-x86_64 -name "Windows with a B580" -nodefaults -accel $KVM -smp "$CPUS" -m "$MEMORY" \
  -cpu host,hv_relaxed,hv_vapic,hv_spinlocks=0x1fff,hv_time,hv_vpindex,hv_synic,hv_stimer \
  -machine q35,smm=on,memory-backend=ram -object "memory-backend-memfd,id=ram,size=$MEMORY,share=on" "${SECURE[@]}" \
  -drive "if=pflash,unit=0,format=raw,readonly=on,file.filename=$CODE" -drive "if=pflash,unit=1,format=raw,file.filename=${KEPT//,/,,}/vars.fd" \
  -chardev "socket,id=tpm,path=$D/tpm" -tpmdev emulator,id=tpm0,chardev=tpm -device tpm-tis,tpmdev=tpm0 \
  -drive "if=none,id=disk,format=$FORMAT,file.filename=${DISK//,/,,}" -device nvme,drive=disk,serial=windows,bootindex=0 "${CD[@]}" \
  -device pcie-root-port,id=port1,chassis=1 \
  -device "{\"driver\":\"vfio-user-pci\",\"bus\":\"port1\",\"socket\":{\"type\":\"unix\",\"path\":\"$D/card\"}}" \
  -device qemu-xhci,id=usb -device usb-kbd,bus=usb.0 -device usb-tablet,bus=usb.0 -audio none \
  -qmp "unix:$D/qmp,server=on,wait=off" "${NIC[@]}" "${SEEN[@]}" $QEMU_OPTIONS & QEMU=$!
wait -n $CARD $QEMU
exit 0

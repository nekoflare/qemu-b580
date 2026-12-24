#!/bin/bash
# live.sh IMAGE [CARD'S OPTIONS]: a computer with the card, to be used: its monitor is a window, where one types and clicks.
# IMAGE is a disk's or a USB stick's, or an .iso; it's booted by UEFI, and stays as it is: what's written to it is forgotten.
# Closing the window switches the computer off, as Ctrl+C here does; when it switches itself off, the window closes. Nothing is
# left then but tmp/live-serial.txt, what came out of the serial port. What the card says of the driver is written here.
# From the environment: MEMORY (6G: TypeScriptOS has too little for the card's driver with 4), OVMF, the folder with UEFI's firmware,
# if it isn't found, and QEMU_OPTIONS, more of those.
[ $# -ge 1 ] || { sed -n '2,/^\[/s/^# //p' "$0"; exit 2; }
IMAGE=$(realpath -e -- "$1") || exit 1; shift
cd "$(dirname "$0")/.." || exit 1; MEMORY=${MEMORY:-6G}
fail() { echo "live.sh: $1" >&2; exit 1; }
[ -w /dev/kvm ] || fail "there's no KVM here (/dev/kvm), and without that it's no fun"
make -s || fail "the card can't be made"
make -s rom || [ -e rom/b580.rom ] || fail "the option ROM can't be made (it takes lld-link), and without it the monitor stays as it is"

# UEFI's firmware, and where it keeps its settings: distributions have them in many places.
for pair in "$OVMF/ovmf-code-x86_64.fd ovmf-vars-x86_64.fd" "$OVMF/OVMF_CODE.4m.fd OVMF_VARS.4m.fd" "$OVMF/OVMF_CODE.fd OVMF_VARS.fd" \
  "$HOME/Desktop/Projects/JSOS/edk2-ovmf-bins/ovmf-code-x86_64.fd ovmf-vars-x86_64.fd" \
  "/usr/share/edk2/x64/OVMF_CODE.4m.fd OVMF_VARS.4m.fd" "/usr/share/edk2/ovmf/OVMF_CODE.fd OVMF_VARS.fd" \
  "/usr/share/OVMF/OVMF_CODE_4M.fd OVMF_VARS_4M.fd" "/usr/share/OVMF/OVMF_CODE.fd OVMF_VARS.fd"; do
  CODE=${pair% *} VARS=${pair% *}; VARS=${VARS%/*}/${pair##* }
  [ -r "$CODE" ] && [ -r "$VARS" ] && break
  CODE=
done
[ "$CODE" ] || fail "there's no UEFI firmware (the package edk2-ovmf, or ovmf): say OVMF=FOLDER"

IMAGE=${IMAGE//,/,,}
case $IMAGE in
*.iso) DISK=(-drive "if=none,id=disk,media=cdrom,readonly=on,file.filename=$IMAGE" -device ide-cd,drive=disk,bootindex=0) ;;
*.qcow2) DISK=(-drive "if=none,id=disk,snapshot=on,format=qcow2,file.filename=$IMAGE" -device usb-storage,bus=usb.0,drive=disk,bootindex=0) ;;
*) DISK=(-drive "if=none,id=disk,snapshot=on,format=raw,file.filename=$IMAGE" -device usb-storage,bus=usb.0,drive=disk,bootindex=0) ;;
esac
# (If this script is ended the hard way, QEMU ends too, where it can.)
qemu-system-x86_64 -help | grep -q exit-with-parent && DISK+=(-run-with exit-with-parent=on)

# Whichever ends, all of it does: asked first, and after three seconds not any more. (And a guest's
# memory isn't dumped to the disk if QEMU crashes, while everybody waits.)
ulimit -c 0
D=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/b580-live.XXXXXX") || exit 1
CARD= QEMU=
end() {
  trap - EXIT; trap '' INT TERM HUP
  [ -z "$QEMU$CARD" ] || kill $QEMU $CARD 2>/dev/null
  for _ in $(seq 30); do kill -0 $QEMU 2>/dev/null || kill -0 $CARD 2>/dev/null || break; sleep 0.1; done
  [ -z "$QEMU$CARD" ] || kill -KILL $QEMU $CARD 2>/dev/null
  wait; rm -rf "$D"
}
trap end EXIT; trap 'exit 130' INT TERM HUP

cp "$VARS" "$D/vars.fd" && chmod u+w "$D/vars.fd" || exit 1
./b580 --window --input "$D/qmp" "$@" "$D/card" & CARD=$!
for _ in $(seq 100); do [ -S "$D/card" ] && break; kill -0 $CARD 2>/dev/null || exit 1; sleep 0.05; done
mkdir -p tmp
# (No sound, and nobody's to look for a sound server.)
PULSE_SERVER=unix:/nonexistent PIPEWIRE_REMOTE=/nonexistent qemu-system-x86_64 -name B580 -nodefaults -enable-kvm -cpu host -smp 4 -m "$MEMORY" \
  -machine q35,memory-backend=ram -object "memory-backend-memfd,id=ram,size=$MEMORY,share=on" -vga none -display none -audio none \
  -drive "if=pflash,unit=0,format=raw,readonly=on,file.filename=$CODE" -drive "if=pflash,unit=1,format=raw,file.filename=$D/vars.fd" \
  -device pcie-root-port,id=port1,chassis=1 \
  -device "{\"driver\":\"vfio-user-pci\",\"bus\":\"port1\",\"socket\":{\"type\":\"unix\",\"path\":\"$D/card\"}}" \
  -device qemu-xhci,id=usb -device usb-kbd,bus=usb.0 -device usb-tablet,bus=usb.0 -serial file:tmp/live-serial.txt \
  -qmp "unix:$D/qmp,server=on,wait=off" "${DISK[@]}" $QEMU_OPTIONS & QEMU=$!
wait -n $CARD $QEMU
exit 0

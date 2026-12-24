#!/bin/bash
# uefi.sh NAME SECONDS [IMAGE [KEYS [QEMU...]]]: a machine with UEFI whose only screen is the card, by its option ROM (make rom).
# It boots IMAGE, a disk's or a USB stick's (-: none, which ends in the firmware's menu), of which a copy is used. KEYS are pressed
# after 15 s, one after another ("down down ret"; +3 waits for 3 s). What the monitor shows is in tmp/NAME-SECONDS.png, every 5 s (or $EVERY); what
# the card said in tmp/NAME-card.txt, the guest's serial port in tmp/NAME-serial.txt. The environment may have CARD_OPTIONS,
# OVMF: the folder with the firmware, LATER: how many seconds it has to switch itself off in the end, and CARD_QUEUE: a command that the card is
# given to, and waits for its turn.
cd "$(dirname "$0")/.." || exit 1
[ $# -ge 2 ] || { sed -n '2,/^cd /s/^# //p' "$0"; exit 2; }
# (VM_QUEUE, from the environment, is a command that lets few virtual machines run at once: it's given what to run.)
[ "$IN_VM" ] || [ ! "$VM_QUEUE" ] || IN_VM=1 exec "$VM_QUEUE" "$PWD/tests/uefi.sh" "$@"
N=$1 S=$2 IMAGE=${3:--} KEYS=$4; shift $(($# < 4 ? $# : 4)); mkdir -p tmp
[ -e rom/b580.rom ] || make -s rom || exit 1
. tests/ovmf.sh; [ "$CODE" ] || { echo "uefi.sh: there's no UEFI firmware (the package edk2-ovmf, or ovmf): say OVMF=FOLDER"; exit 1; }
cp "$VARS" "tmp/$N-vars.fd" && chmod u+w "tmp/$N-vars.fd" || exit 1
rm -f "tmp/$N.sock" "tmp/$N"-[0-9]*.png
DISK=()
if [ "$IMAGE" != - ]; then
  cp --reflink=auto "$IMAGE" "tmp/$N.img" || exit 1
  DISK=(-drive "if=none,id=stick,format=raw,file=tmp/$N.img" -device usb-storage,bus=x.0,drive=stick,bootindex=0)
fi
$CARD_QUEUE ./b580 --verbose --picture "tmp/$N-monitor.ppm" ${CARD_OPTIONS} "tmp/$N.sock" 2> "tmp/$N-card.txt" & CARD=$! JOB=$!
trap 'kill $CARD 2>/dev/null' EXIT
until [ -S "tmp/$N.sock" ]; do kill -0 $CARD 2>/dev/null || { cat "tmp/$N-card.txt"; exit 1; }; sleep 0.05; done
[ ! "$CARD_QUEUE" ] || CARD=$(pgrep -P $CARD || echo $CARD)

# What's typed at QEMU's monitor.
{
  pressed= every=${EVERY:-5}
  for ((t = every; t <= S; t += every)); do
    sleep "$every"; kill -USR1 $CARD; sleep 0.3
    [ ! -e "tmp/$N-monitor.ppm" ] || magick "tmp/$N-monitor.ppm" "tmp/$N-$t.png" >&2
    [ $t -lt 15 ] || [ "$pressed" ] || { pressed=1; for k in $KEYS; do [[ $k != +* ]] || { sleep "${k#+}"; continue; }; echo "sendkey $k"; sleep 0.4; done; }
  done
  # (It may go off by itself; then there's nobody to write to, and this ends.)
  echo system_powerdown
  for ((t = 0; t < ${LATER:-1}; t++)); do sleep 1; echo; done
  echo quit
} | timeout $((S + 60)) "${AROUND[@]}" qemu-system-x86_64 -M q35,memory-backend=ram -enable-kvm -cpu host -smp 2 -m 8G -nodefaults -no-reboot \
  -display none -audio none -vga none -serial "file:tmp/$N-serial.txt" -monitor stdio \
  -object memory-backend-memfd,id=ram,size=8G,share=on -device pcie-root-port,id=port1,chassis=1 \
  -device "{\"driver\":\"vfio-user-pci\",\"bus\":\"port1\",\"socket\":{\"type\":\"unix\",\"path\":\"$PWD/tmp/$N.sock\"}}" \
  -drive "if=pflash,unit=0,format=raw,readonly=on,file=$CODE" -drive "if=pflash,unit=1,format=raw,file=tmp/$N-vars.fd" \
  -device qemu-xhci,id=x "${DISK[@]}" -device usb-kbd,bus=x.0 -device usb-tablet,bus=x.0 "$@" > "tmp/$N-qemu.txt" 2>&1
kill $CARD 2>/dev/null; wait $JOB; trap - EXIT
grep -a "qemu-system" "tmp/$N-qemu.txt"; grep "said in all" "tmp/$N-card.txt"; ls "tmp/$N"-[0-9]*.png 2>/dev/null

#!/bin/bash
# stick.sh [BOOTS [QEMU...]]: whether a machine with UEFI and the card can read the USB stick it boots from: that many boots (10) of a
# small one, whose program (stick/stick.c) writes a UEFI variable and reads a file 60 times. Each takes two seconds, and is bad if
# it hasn't come to its end after 12. A mistake of QEMU's makes them so (docs/running.md, "With UEFI"), which tests/ovmf.sh has a way
# around. From the environment: PLAIN=1 leaves that out, to see whether a QEMU still has it; NO_CARD=1 leaves the card out; QEMU is
# another one than qemu-system-x86_64, OVMF the folder with the firmware, CARD_OPTIONS are the card's.
cd "$(dirname "$0")/.." || exit 1
[ "$IN_VM" ] || [ ! "$VM_QUEUE" ] || IN_VM=1 exec "$VM_QUEUE" "$PWD/tests/stick.sh" "$@"
BOOTS=${1:-10}; shift; mkdir -p tmp; T=tmp/stick
. tests/ovmf.sh; [ "$CODE" ] || { echo "stick.sh: there's no UEFI firmware (the package edk2-ovmf, or ovmf): say OVMF=FOLDER"; exit 1; }
[ "$PLAIN" ] && AROUND=()
clang --target=x86_64-unknown-windows -O2 -std=gnu17 -Wall -Wextra -ffreestanding -fshort-wchar -mno-red-zone -c -o $T.obj tests/stick/stick.c &&
  lld-link -nologo -subsystem:efi_application -entry:entry -nodefaultlib -timestamp:0 -out:$T.efi $T.obj &&
  rm -f $T.img && truncate -s 64M $T.img && mkfs.fat -F 32 $T.img > /dev/null && head -c 1M /dev/urandom > $T.data &&
  mmd -i $T.img ::/EFI ::/EFI/BOOT && mcopy -i $T.img $T.efi ::/EFI/BOOT/BOOTX64.EFI && mcopy -i $T.img $T.data ::/DATA.BIN || exit 1

CARD=; trap '[ -z "$CARD" ] || kill $CARD 2>/dev/null' EXIT
bad=0
for ((i = 1; i <= BOOTS; i++)); do
  rm -f $T.sock $T-serial.txt; cp "$VARS" $T-vars.fd && chmod u+w $T-vars.fd || exit 1
  WITH=()
  if [ ! "$NO_CARD" ]; then
    ./b580 $CARD_OPTIONS $T.sock 2> $T-card.txt & CARD=$!
    for _ in $(seq 100); do [ -S $T.sock ] && break; sleep 0.02; done
    WITH=(-device "{\"driver\":\"vfio-user-pci\",\"bus\":\"port1\",\"socket\":{\"type\":\"unix\",\"path\":\"$PWD/$T.sock\"}}")
  fi
  timeout 12 "${AROUND[@]}" "${QEMU:-qemu-system-x86_64}" -M q35,memory-backend=ram -enable-kvm -cpu host -smp 2 -m 1G -nodefaults -no-reboot \
    -display none -audio none -vga none -serial file:$T-serial.txt -monitor none \
    -object memory-backend-memfd,id=ram,size=1G,share=on -device pcie-root-port,id=port1,chassis=1 "${WITH[@]}" \
    -drive "if=pflash,unit=0,format=raw,readonly=on,file=$CODE" -drive if=pflash,unit=1,format=raw,file=$T-vars.fd \
    -drive if=none,id=stick,format=raw,snapshot=on,file=$T.img -device qemu-xhci,id=x \
    -device usb-storage,bus=x.0,drive=stick,bootindex=0 -device usb-kbd,bus=x.0 -device usb-tablet,bus=x.0 "$@" > $T-qemu.txt 2>&1
  [ -z "$CARD" ] || { kill $CARD 2>/dev/null; wait $CARD; CARD=; }
  grep -aq "stick: failed 0, slow 0" $T-serial.txt && continue
  bad=$((bad + 1)); cp $T-serial.txt $T-bad-$i.txt
  echo "boot $i: $(grep -ao "BdsDxe: failed to load\|stick: failed.*" $T-serial.txt || { grep -aq "stick: started" $T-serial.txt && echo "a read of the stick hangs" || echo "the firmware hangs"; })"
done
echo "$BOOTS boots, $bad of them bad"
[ $bad = 0 ]

#!/bin/bash
# qemu.sh: the card with QEMU itself, and a guest of one sector (qemu/boot.S) that writes the GGTT's table and reads registers for ever:
# a reset in the middle, QEMU killed in the middle and another one started, and the card ended in the middle, which QEMU has to survive.
# Takes KVM, and some seconds; CARD_OPTIONS are the card's.
cd "$(dirname "$0")/.." || exit 1; mkdir -p tmp
VM=~/.cache/jsos-staged/tools/vm.sh
[ "$IN_VM" ] || [ ! -x "$VM" ] || IN_VM=1 exec "$VM" "$PWD/tests/qemu.sh" "$@"
clang -target i386-none-elf -c -o tmp/qemu-boot.o tests/qemu/boot.S &&
  ld.lld -m elf_i386 --image-base=0 -Ttext=0x7c00 --oformat=binary -o tmp/qemu-boot.bin tmp/qemu-boot.o &&
  truncate -s 1M tmp/qemu-boot.bin || exit 1
S=tmp/qemu.sock; rm -f $S
bad() { echo "$1"; echo "see tmp/qemu-card.txt, tmp/qemu-qemu.txt"; exit 1; }
# (A small BAR 2, so that BAR 0 is below 4 GiB.)
./b580 --bar2 256M --verbose $CARD_OPTIONS $S 2> tmp/qemu-card.txt & CARD=$!
trap 'kill $CARD $QEMU 2>/dev/null' EXIT
for _ in $(seq 100); do [ -S $S ] && break; sleep 0.02; done
start() {
  rm -f tmp/qemu-said.txt tmp/qemu-monitor; mkfifo tmp/qemu-monitor
  qemu-system-x86_64 -enable-kvm -cpu host -m 512M -nodefaults -display none -audio none -monitor stdio \
    -object memory-backend-memfd,id=ram,size=512M,share=on -machine q35,memory-backend=ram -debugcon file:tmp/qemu-said.txt \
    -device "{\"driver\":\"vfio-user-pci\",\"bus\":\"pcie.0\",\"addr\":\"4\",\"socket\":{\"type\":\"unix\",\"path\":\"$S\"}}" \
    -drive if=ide,format=raw,file=tmp/qemu-boot.bin "$@" < tmp/qemu-monitor > tmp/qemu-qemu.txt 2>&1 & QEMU=$!
  exec 3> tmp/qemu-monitor
}
letters() { grep -ao "$1" tmp/qemu-said.txt 2>/dev/null | wc -l; }
# until LETTER N: that often, within so many seconds.
until_said() { for _ in $(seq $(($3 * 50))); do [ "$(letters "$1")" -ge "$2" ] && return; sleep 0.02; done; bad "the guest doesn't get to $1"; }
now() { date +%s%N; }

start
until_said s 1 10; A=$(now)
until_said g 1 120; B=$(now); until_said r 1 30; C=$(now)
echo "all of the GGTT's entries: $(((B - A) / 1000000)) ms; 16384 reads of a register: $(((C - B) / 1000000)) ms"

echo system_reset >&3
until_said s 2 10; until_said r 2 150
[ "$(letters '!')" = 0 ] || bad "a register wasn't what it should be"

kill -KILL $QEMU; wait $QEMU 2>/dev/null; exec 3>&-
start
until_said r 1 150
grep -q "it closed the socket" tmp/qemu-card.txt || bad "the card hasn't seen that QEMU was gone"

# The card goes, and the guest is still at it.
kill -TERM $CARD; wait $CARD || bad "the card ends with $?"
sleep 1
kill -0 $QEMU 2>/dev/null || bad "QEMU ended with the card"
echo "info status" >&3; sleep 0.5
grep -aq "VM status: running" tmp/qemu-qemu.txt || bad "QEMU doesn't answer after the card has gone"
until_said '!' 1 10
echo quit >&3; wait $QEMU || bad "QEMU ended with $?"
trap - EXIT
echo "a reset, another QEMU, and a card that goes: all went well"

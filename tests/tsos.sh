#!/bin/bash
# IMAGE=FILE tsos.sh ENTRY SECONDS NAME: boots TypeScriptOS (github.com/nekoflare/typescript-os), a disk's image of it, with the card as its only screen, from that entry of its menu, and presses the
# power button in the end. What the card said is in tmp/NAME-card.txt, the driver's log in tmp/NAME-arc.log, the guest's in
# tmp/NAME-serial.txt, what the monitor showed in tmp/NAME-SECONDS.png. KEYS, from the environment, are pressed after 15 s (uefi.sh).
cd "$(dirname "$0")/.." || exit 1; E=$1 S=$2 N=$3
[ -r "$IMAGE" ] && [ "$N" ] || { sed -n '2,/^cd /s/^# //p' "$0"; exit 2; }
# (The entry is said in the menu's own file, in a copy: keys get lost when the computer has much to do. The FAT partition is at 1 MiB.
# If UEFI or Limine can't read the stick now and then, "Failed to open executable", there's no `enosys` here: tests/ovmf.sh.)
mkdir -p tmp; cp --reflink=auto "$IMAGE" "tmp/$N-from.img"; trap 'rm -f "tmp/$N-from.img"' EXIT
mtype -i "tmp/$N-from.img@@1M" ::/limine/limine.conf | sed "s/^timeout:.*/timeout: 3\ndefault_entry: $E/" > "tmp/$N-limine.conf"
grep -q "^default_entry: $E\$" "tmp/$N-limine.conf" || { echo "tsos.sh: $IMAGE's menu has no timeout to put an entry beside"; exit 1; }
mcopy -o -i "tmp/$N-from.img@@1M" "tmp/$N-limine.conf" ::/limine/limine.conf
# (15 s for UEFI and the menu, and 25 to switch itself off.)
LATER=25 tests/uefi.sh "$N" $((S + 15)) "tmp/$N-from.img" "$KEYS"
debugfs -R 'cat /var/log/arc.log' "tmp/$N.img?offset=269484032" 2>/dev/null > "tmp/$N-arc.log"
tail -3 "tmp/$N-serial.txt"

#!/bin/bash
# tsos.sh ENTRY SECONDS NAME: boots TypeScriptOS with the card, and chooses that entry of its menu. What the card said is in
# tmp/NAME-card.txt, the driver's log in tmp/NAME-arc.log, the guest's in tmp/NAME-serial.txt.
cd "$(dirname "$0")/.." || exit 1; H=$PWD; E=$1 S=$2 N=$3
IMAGE=${IMAGE:-$HOME/.cache/jsos-staged/next-o2/tmp/stick6.img}; mkdir -p tmp
cp --reflink=auto "$IMAGE" "tmp/$N.img"
./b580 --verbose --picture "tmp/$N-monitor.ppm" "tmp/$N.sock" 2> "tmp/$N-card.txt" & CARD=$!
sleep 0.5
OUT=~/.cache/jsos-staged/next-o2/tmp
~/.cache/jsos-staged/next-o2/tmp/stickboot.sh "$H/tmp/$N.img" "$E" "$S" "$N" \
  -vga none -object memory-backend-memfd,id=ram,size=8G,share=on -machine memory-backend=ram \
  -device "{\"driver\":\"vfio-user-pci\",\"socket\":{\"type\":\"unix\",\"path\":\"$H/tmp/$N.sock\"}}"
kill $CARD; wait $CARD 2>/dev/null
mv $OUT/$N-* tmp/ 2>/dev/null
debugfs -R 'cat /var/log/arc.log' "tmp/$N.img?offset=269484032" 2>/dev/null > "tmp/$N-arc.log"

#!/bin/bash
# tsos.sh ENTRY SECONDS NAME: boots TypeScriptOS with the card as its only screen, chooses that entry of its menu, and presses the
# power button in the end. What the card said is in tmp/NAME-card.txt, the driver's log in tmp/NAME-arc.log, the guest's in
# tmp/NAME-serial.txt, what the monitor showed in tmp/NAME-SECONDS.png.
cd "$(dirname "$0")/.." || exit 1; E=$1 S=$2 N=$3
IMAGE=${IMAGE:-$HOME/.cache/jsos-staged/next-o2/tmp/stick6.img}
KEYS=; for ((i = 1; i < E; i++)); do KEYS+="down "; done
# (15 s until the menu's keys are pressed, and 25 to switch itself off.)
LATER=25 tests/uefi.sh "$N" $((S + 15)) "$IMAGE" "${KEYS}ret"
debugfs -R 'cat /var/log/arc.log' "tmp/$N.img?offset=269484032" 2>/dev/null > "tmp/$N-arc.log"
tail -3 "tmp/$N-serial.txt"

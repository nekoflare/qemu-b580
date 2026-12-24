#!/bin/bash
# The first driver, to its end, with nothing wrong said: without GuC, and with it if its firmware is installed.
O=$($T/first-driver --no-guc 2>&1) || { echo "$O"; exit 1; }
grep -q "^13\." <<< "$O" && grep -q "^11\. a gray" <<< "$O" || { echo "$O"; exit 1; }
! grep -E "WRONG |DANGER |unknown a" tmp/first-driver-card.txt || exit 1
# A card with less memory, and a small BAR 2.
S=$(mktemp -u); $B580 --bar2 256M --vram 2G "$S" 2> tmp/first-driver-small-card.txt & P=$!
for _ in $(seq 100); do [ -S "$S" ] && break; sleep 0.02; done
O=$($T/first-driver --no-guc "$S" 2>&1); E=$?
kill $P; wait $P
[ $E = 0 ] && grep -q "^13\." <<< "$O" || { echo "$O"; exit 1; }
# With GuC. (Without its firmware it says so, and goes on without it.)
O=$($T/first-driver 2>&1); E=$?
echo "$O"
[ $E = 0 ] && grep -q "^13\." <<< "$O" && ! grep -E "WRONG |DANGER |unknown a" tmp/first-driver-card.txt

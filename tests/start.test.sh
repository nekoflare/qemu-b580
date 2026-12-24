#!/bin/bash
# It starts, says where it is, and ends when it's told to.
S=$(mktemp -u); ${B580:-./b580} "$S" 2> "$S.txt" & P=$!
for _ in $(seq 50); do [ -S "$S" ] && break; sleep 0.05; done
[ -S "$S" ] || { cat "$S.txt"; echo "it has no socket"; exit 1; }
kill $P; wait $P || { echo "it ended with $?"; exit 1; }
[ ! -e "$S" ] || { echo "its socket is still there"; exit 1; }
rm -f "$S.txt"; echo "it starts and ends"

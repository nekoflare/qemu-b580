#!/bin/bash
# live.sh NAME SECONDS [ARGUMENT...]: a card whose batches another card carries out (--native), without having a real one: a VM with
# the card in it (tests/linux.sh, xe and all), and in that a second one, whose card is given the first VM's for it. ARGUMENTs are the
# inner one's, as linux.sh has them: "test=gl only=triangles". What came of it: tmp/NAME-files/{serial,card}.txt and what the tests
# left, tmp/NAME-files/files; of the outer VM what linux.sh leaves.
cd "$(dirname "$0")/../.." || exit 1
[ $# -ge 3 ] || { sed -n '2,/^cd /s/^# //p' "$0"; exit 2; }
N=$1 S=$2; shift 2
X=tmp/$N-extra; rm -rf "$X"; mkdir -p "$X/in"
PACK=$X/in MODULES= EXTRA= tests/linux.sh "$N-in" 0 loglevel=4 "$@" || exit 1
${CC:-clang} -O2 -g -std=gnu17 -Wall -Wextra -static -o "$X/live" tests/native/live.c || exit 1
own() { local f g; for f; do for g in $(ldd "$f" | grep -o '/[^ :]*'); do [ -e "$X$g" ] || install -Dm755 "$g" "$X$g" || exit 1; done; done; }
QEMU=$(command -v qemu-system-x86_64) || exit 1
cp "$QEMU" "$X/qemu"; cp "${B580:-./b580}" "$X/b580"; install -D rom/b580.rom "$X/rom/b580.rom"; own "$X/qemu" "$X/b580"
mkdir -p "$X/bios"; cp -L /usr/share/qemu/{bios-256k,kvmvapic,linuxboot_dma}.bin "$X/bios/" || exit 1
KVM=kvm-intel; grep -qw svm /proc/cpuinfo && KVM=kvm-amd
printf %s "${INNER_OPTIONS:---vram 1G}" > "$X/in/options"
VM_MEMORY=${VM_MEMORY:-8G} VM_CPUS=${VM_CPUS:-6} MODULES=$KVM EXTRA=$X tests/linux.sh "$N" "$S" drm.debug=0 loglevel=4 test=live "seconds=$((S - 12))"
rm -rf "$X"
F=tmp/$N-files; [ -s "$F/serial.txt" ] || { echo "the inner VM said nothing"; exit 1; }
mkdir -p "$F/files"; [ ! -s "$F/files.cpio" ] || (cd "$F/files" && cpio -i --quiet --no-absolute-filenames < ../files.cpio); rm -f "$F/files.cpio"
echo "-- in the inner one:"
grep -aE '\*ERROR\*|WARNING: |BUG: |Oops|Kernel panic|failed with error|timed? ?out' "$F/serial.txt" | sed 's/^\[ *[0-9.]*\] //' | grep -v clocksource: | awk '!s[$0]++' | head -20
grep -aE ' (WRONG|DANGER|unknown) |a bug of the card|host.s card|page tables took' "$F/card.txt" | sed 's/^ *[0-9.]* //' |
  awk '{k = $0; gsub(/[0-9a-f]*[0-9][0-9a-f]*/, "#", k); if (!(k in n)) {o[++m] = k; f[k] = $0} n[k]++}
       END {for (i = 1; i <= m && i <= 40; i++) print "card: " f[o[i]] (n[o[i]] > 1 ? " (and " n[o[i]] - 1 " more)" : "")}'
grep -aE '^(init|store|compute|restless|native): |pictures are|pixels are off|GL error|^Mesa|^llvmpipe|isn.t in both' "$F/serial.txt"

#!/bin/bash
# linux.sh NAME SECONDS [ARGUMENT...]: boots this computer's own kernel in a VM with the card, loads its xe driver, unmodified,
# and powers off. Nothing of the computer's is passed to it, and its kernel, modules and firmware are only read; what's made of
# them stays in tmp/. ARGUMENTs go on the kernel's command line ("xe.guc_log_level=5"; "drm.debug=0" to hear less);
# "configfs.gt_types_allowed=primary" has it leave the media GT alone;
# "test=store" runs tests/linux/store.c in the end, "again=1" binds xe a second time, "after=SECONDS" waits so long before it looks at what there is.
# EXTRA=FOLDER puts all that's in there into the guest's root (tests/render_linux.sh), so test=PROGRAM may be one of its.
# MODULES="mei-gsc mtd-intel-dg" loads more than xe. What came of it: tmp/NAME-serial.txt (the guest's log), tmp/NAME-card.txt
# (what the card said), tmp/NAME-monitor.ppm (what's on the monitor in the end).
cd "$(dirname "$0")/.." || exit 1
[ $# -ge 2 ] || { sed -n '2,/^cd /s/^# //p' "$0"; exit 2; }
H=$PWD N=$1 S=$2; shift 2
K=/usr/lib/modules/$(uname -r); [ -r "$K/vmlinuz" ] || { echo "there's no kernel in $K"; exit 1; }
R=tmp/$N-root; rm -rf "$R"; mkdir -p "$R"/{lib/firmware,modules,dev,proc,sys,tmp}

for p in init store; do
  [ -e "tests/linux/$p.c" ] || continue
  ${CC:-clang} -O2 -g -std=gnu17 -Wall -Wextra -static -o "$R/$p" "tests/linux/$p.c" $([ $p = store ] && echo -I/usr/include/libdrm) || exit 1
done
# xe and what it takes, in the order modprobe would load it. (The kernel unpacks them itself.)
for m in $MODULES xe; do modprobe --show-depends "$m" || exit 1; done | awk '$1 == "insmod" && !seen[$2]++ {print $2}' > "tmp/$N-modules.txt"
while read -r m; do cp "$m" "$R/modules/"; echo "${m##*/}"; done < "tmp/$N-modules.txt" > "$R/modules/order"
# What firmware there is for this card, "bmg" (GuC, HuC, DMC; GSC's is in the card's flash).
(cd /usr/lib/firmware && find -L . -name '*bmg*' -type f) | while read -r f; do install -Dm644 "/usr/lib/firmware/$f" "$R/lib/firmware/$f"; done
# What else is to be there: all of a folder's.
[ -z "$EXTRA" ] || cp -a "$EXTRA"/. "$R"/ || exit 1
(cd "$R" && find . | cpio -o -H newc --owner 0:0 --quiet) > "tmp/$N-initrd.img" || exit 1

rm -f "tmp/$N-serial.txt" "tmp/$N-monitor.ppm" "tmp/$N.sock"
NO_COLOR=1 ${B580:-./b580} --verbose --picture "tmp/$N-end.ppm" ${CARD_OPTIONS} "tmp/$N.sock" 2> "tmp/$N-card.txt" & CARD=$!
trap 'kill $CARD $WATCH 2>/dev/null' EXIT
for _ in $(seq 50); do [ -S "tmp/$N.sock" ] && break; sleep 0.05; done
# Before it powers off, and the display with it, init asks for a picture.
(until grep -qa 'init: a picture' "tmp/$N-serial.txt" 2>/dev/null; do sleep 0.1; done; kill -USR1 $CARD; sleep 0.5
 cp "tmp/$N-end.ppm" "tmp/$N-monitor.ppm") & WATCH=$!
VM=~/.cache/jsos-staged/tools/vm.sh; [ -x "$VM" ] || VM=
# On a port of its own, as cards are; nothing else that could be a screen.
$VM timeout "$S" qemu-system-x86_64 -M q35,memory-backend=ram -enable-kvm -cpu host -smp 2 -m 4G -no-reboot -nodefaults \
  -display none -audio none -vga none -serial "file:tmp/$N-serial.txt" \
  -object memory-backend-memfd,id=ram,size=4G,share=on -device pcie-root-port,id=port1,chassis=1 \
  -device "{\"driver\":\"vfio-user-pci\",\"bus\":\"port1\",\"socket\":{\"type\":\"unix\",\"path\":\"$H/tmp/$N.sock\"}}" \
  -kernel "$K/vmlinuz" -initrd "tmp/$N-initrd.img" \
  -append "console=tty0 console=ttyS0 loglevel=8 log_buf_len=8M drm.debug=0x6 panic=-1 $*"
E=$?; kill $WATCH 2>/dev/null; [ $E != 124 ] || echo "it hadn't ended after $S s"
kill $CARD 2>/dev/null; wait $CARD; trap - EXIT
rm -rf "$R" "tmp/$N-initrd.img" "tmp/$N-end.ppm"
# What went wrong, once each, by Linux and by the card.
grep -aE '\*ERROR\*|WARNING: |drm_WARN|BUG: |Oops|Kernel panic|failed with error|timed? ?out' "tmp/$N-serial.txt" | sed 's/^\[ *[0-9.]*\] //' |
  grep -v 'clocksource: ' | awk '!seen[$0]++' | head -40 | sed 's/^/linux: /'
# (Of lines that are alike but for their numbers, the first, and how many more there are.)
grep -aE ' (WRONG|DANGER|unknown) |a bug of the card' "tmp/$N-card.txt" | sed 's/^ *[0-9.]* //' |
  awk '{k = $0; gsub(/[0-9a-f]*[0-9][0-9a-f]*/, "#", k); if (!(k in n)) {o[++m] = k; f[k] = $0} n[k]++}
       END {for (i = 1; i <= m && i <= 60; i++) print "card: " f[o[i]] (n[o[i]] > 1 ? " (and " n[o[i]] - 1 " more)" : "")}'
grep -aE '^(init|store): ' "tmp/$N-serial.txt"

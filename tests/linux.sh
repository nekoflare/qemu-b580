#!/bin/bash
# linux.sh NAME SECONDS [ARGUMENT...]: boots this computer's own kernel in a VM with the card, loads its xe driver, unmodified,
# and powers off. Nothing of the computer's is passed to it, and its kernel, modules and firmware are only read; what's made of
# them stays in tmp/. ARGUMENTs go on the kernel's command line ("xe.guc_log_level=5"; "drm.debug=0" to hear less);
# "configfs.gt_types_allowed=primary" has it leave the media GT alone;
# "again=1" binds xe a second time, "after=SECONDS" waits so long before it looks at what there is; "cat=info,tile0/gt0/mocs"
# shows files of the card's folder in debugfs. What's run in the end:
#   test=store   tests/linux/store.c, which has only xe's own interface; hangs=1: with batches that never end, too;
#   test=gl      the pictures of tests/mesa/gl.c, by this computer's own Mesa: iris, and its rasterizer to compare with
#                ("only=clears,triangles,textures": those whose names begin so); test=zink: by OpenGL on Vulkan (anv);
#   test=vulkan  tests/linux/compute.c, a compute shader on anv.
#   test=frame   a frame as games have it, tests/mesa/frame.c, by iris; test=gl,frame,vulkan: one after the other;
#   test=restless  tests/linux/restless.c: memory that changes meanwhile, shaders that never end, programs that are killed;
#   test=native  tests/native: recordings (tests/render_replay's, and those of the folder $RECORDINGS) carried out by the card through
#                xe, as a real one would have them, and memory compared; with batches that hang, too;
#   test=live    tests/native/live.sh's;
#   test=PROGRAM another of the root's; EXTRA=FOLDER puts all that's in there into it (tests/render_linux.sh).
# What they leave in /tmp, pictures above all, is in tmp/NAME-files then.
# CARD_OPTIONS are the card's ("--record tmp/FOLDER"). VM_QUEUE and CARD_QUEUE, from the environment, are commands that are given the machine
# and the card to run, and wait for their turn ("gpu.sh", where the host's GPU is for one at a time).
# VM_MEMORY=8G, VM_CPUS=4: more than the usual; VM_OPTIONS: more of QEMU's options. PACK=FOLDER: nothing's run, but what would be is put there (kernel, initrd, append).
# MODULES="mei-gsc mtd-intel-dg" loads more than xe. What came of it: tmp/NAME-serial.txt (the guest's log), tmp/NAME-card.txt
# (what the card said), tmp/NAME-monitor.ppm (what's on the monitor in the end).
cd "$(dirname "$0")/.." || exit 1
[ $# -ge 2 ] || { sed -n '2,/^cd /s/^# //p' "$0"; exit 2; }
H=$PWD N=$1 S=$2; shift 2
K=/usr/lib/modules/$(uname -r); [ -r "$K/vmlinuz" ] || { echo "there's no kernel in $K"; exit 1; }
R=tmp/$N-root; rm -rf "$R" "tmp/$N-files"; mkdir -p "$R"/{lib/firmware,modules,dev,proc,sys,tmp} "tmp/$N-files"

cc() { ${CC:-clang} -O2 -g -std=gnu17 -Wall -Wextra "$@" || exit 1; }
cc -static -o "$R/init" tests/linux/init.c
# Files of this computer's, where they're there, too, and the libraries they take; of our own programs the libraries alone.
own() {
  local f g
  for f; do
    for g in "$f" $(ldd "$f" 2>/dev/null | grep -o '/[^ :]*'); do
      [[ $g != /* || -e $R$g ]] || install -Dm755 "$g" "$R$g" || exit 1
    done
  done
}
case " ${*//,/ test=} " in
*" test=store "*) cc -static -I/usr/include/libdrm -o "$R/store" tests/linux/store.c ;;&
*" test=native "*) cc -static -o "$R/native_replay" src/native.c tests/native/replay.c
  mkdir -p "$R/recordings"; cp -L tests/render_replay/*.b580 ${RECORDINGS:+"$RECORDINGS"/*.b580} "$R/recordings/" || exit 1 ;;&
*" test=restless "*) cc -o "$R/restless" tests/linux/restless.c -lEGL -lOpenGL; own "$R/restless" ;;&
*" test=gl "* | *" test=zink "* | *" test=frame "*) cc -Wno-unused-result -o "$R/gl" tests/mesa/gl.c -lEGL -lOpenGL -lm
  cc -o "$R/frame" tests/mesa/frame.c -lEGL -lOpenGL -lm
  own "$R/gl" ;;&
*" test=gl "* | *" test=zink "* | *" test=frame "* | *" test=restless "*)
  own /usr/lib/libEGL_mesa.so.0 /usr/lib/gbm/dri_gbm.so /usr/share/glvnd/egl_vendor.d/50_mesa.json ;;&
*" test=vulkan "*) glslc -mfmt=c -o "tmp/$N-files/compute.spv.h" tests/linux/compute.comp || exit 1
  cc "-Itmp/$N-files" -o "$R/compute" tests/linux/compute.c -lvulkan; own "$R/compute" ;;&
*" test=vulkan "* | *" test=zink "*)
  own /usr/lib/libvulkan.so.1 /usr/lib/libvulkan_intel.so /usr/share/vulkan/icd.d/intel_icd.json ;;
esac
# xe and what it takes, in the order modprobe would load it. (The kernel unpacks them itself.)
for m in $MODULES xe; do modprobe --show-depends "$m" || exit 1; done | awk '$1 == "insmod" && !seen[$2]++ {print $2}' > "tmp/$N-modules.txt"
while read -r m; do cp "$m" "$R/modules/"; echo "${m##*/}"; done < "tmp/$N-modules.txt" > "$R/modules/order"
# What firmware there is for this card, "bmg" (GuC, HuC, DMC; GSC's is in the card's flash).
(cd /usr/lib/firmware && find -L . -name '*bmg*' -type f) | while read -r f; do install -Dm644 "/usr/lib/firmware/$f" "$R/lib/firmware/$f"; done
# What else is to be there: all of a folder's.
[ -z "$EXTRA" ] || cp -a "$EXTRA"/. "$R"/ || exit 1
(cd "$R" && find . | cpio -o -H newc --owner 0:0 --quiet) > "tmp/$N-initrd.img" || exit 1

APPEND="console=tty0 console=ttyS0 loglevel=8 log_buf_len=8M drm.debug=0x6 panic=-1 $*"
if [ "$PACK" ]; then
  mkdir -p "$PACK" && cp "$K/vmlinuz" "$PACK/kernel" && mv "tmp/$N-initrd.img" "$PACK/initrd" && printf %s "$APPEND" > "$PACK/append"
  E=$?; rm -rf "$R" "tmp/$N-files" "tmp/$N-modules.txt"; exit $E
fi

# (A disk for what comes back: an archive, from its first byte on.)
truncate -s 0 "tmp/$N-files.img"; truncate -s 1G "tmp/$N-files.img"
rm -f "tmp/$N-serial.txt" "tmp/$N-monitor.ppm" "tmp/$N.sock"
NO_COLOR=1 $CARD_QUEUE ${B580:-./b580} --verbose --picture "tmp/$N-end.ppm" ${CARD_OPTIONS} "tmp/$N.sock" 2> "tmp/$N-card.txt" & CARD=$! JOB=$!
trap 'kill $CARD $WATCH 2>/dev/null' EXIT
until [ -S "tmp/$N.sock" ]; do kill -0 $CARD 2>/dev/null || { cat "tmp/$N-card.txt"; exit 1; }; sleep 0.05; done
# (What it was given to may still be there, and the card its child, whose signals aren't handed on.)
[ ! "$CARD_QUEUE" ] || CARD=$(pgrep -P $CARD || echo $CARD)
# Before it powers off, and the display with it, init asks for a picture.
(until grep -qa 'init: a picture' "tmp/$N-serial.txt" 2>/dev/null; do sleep 0.1; done; kill -USR1 $CARD; sleep 0.5
 cp "tmp/$N-end.ppm" "tmp/$N-monitor.ppm") & WATCH=$!
# On a port of its own, as cards are; nothing else that could be a screen.
$VM_QUEUE timeout "$S" qemu-system-x86_64 -M q35,memory-backend=ram -enable-kvm -cpu host -smp "${VM_CPUS:-2}" -m "${VM_MEMORY:-4G}" -no-reboot -nodefaults \
  -display none -audio none -vga none -serial "file:tmp/$N-serial.txt" \
  -object memory-backend-memfd,id=ram,size="${VM_MEMORY:-4G}",share=on -device pcie-root-port,id=port1,chassis=1 \
  -device "{\"driver\":\"vfio-user-pci\",\"bus\":\"port1\",\"socket\":{\"type\":\"unix\",\"path\":\"$H/tmp/$N.sock\"}}" \
  -drive "if=virtio,format=raw,file=tmp/$N-files.img" ${VM_OPTIONS} -kernel "$K/vmlinuz" -initrd "tmp/$N-initrd.img" \
  -append "$APPEND"
E=$?; kill $WATCH 2>/dev/null; [ $E != 124 ] || echo "it hadn't ended after $S s"
kill $CARD 2>/dev/null; wait $JOB; trap - EXIT
(cd "tmp/$N-files" && [ "$(head -c 6 "../$N-files.img" | tr -d '\0')" ] && cpio -i --quiet --no-absolute-filenames < "../$N-files.img")
rm -f "tmp/$N-files/compute.spv.h"
rm -rf "$R" "tmp/$N-initrd.img" "tmp/$N-end.ppm" "tmp/$N-files.img"; rmdir "tmp/$N-files" 2>/dev/null
# What went wrong, once each, by Linux and by the card.
grep -aE '\*ERROR\*|WARNING: |drm_WARN|BUG: |Oops|Kernel panic|failed with error|timed? ?out' "tmp/$N-serial.txt" | sed 's/^\[ *[0-9.]*\] //' |
  grep -v 'clocksource: ' | awk '!seen[$0]++' | head -40 | sed 's/^/linux: /'
# (Of lines that are alike but for their numbers, the first, and how many more there are.)
grep -aE ' (WRONG|DANGER|unknown) |a bug of the card' "tmp/$N-card.txt" | sed 's/^ *[0-9.]* //' |
  awk '{k = $0; gsub(/[0-9a-f]*[0-9][0-9a-f]*/, "#", k); if (!(k in n)) {o[++m] = k; f[k] = $0} n[k]++}
       END {for (i = 1; i <= m && i <= 60; i++) print "card: " f[o[i]] (n[o[i]] > 1 ? " (and " n[o[i]] - 1 " more)" : "")}'
grep -aE '^(init|store|compute|restless|native): |pictures are|pixels are off|GL error|^Mesa|^llvmpipe|^zink|isn.t in both' "tmp/$N-serial.txt"

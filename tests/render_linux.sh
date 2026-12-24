#!/bin/bash
# render_linux.sh NAME SECONDS [ARGUMENT...]: this computer's kernel and its Mesa in a VM with the card (tests/linux.sh): iris
# draws tests/mesa/gl.c's pictures through xe and GuC, and they're compared with llvmpipe's. ARGUMENTs are the pictures' names'
# beginnings (all, if there are none).
cd "$(dirname "$0")/.." || exit 1
[ $# -ge 2 ] || { sed -n '2,/^cd /s/^# //p' "$0"; exit 2; }
N=$1 S=$2; shift 2; R=$PWD/tmp/$N-extra
rm -rf "$R"; mkdir -p "$R"/usr/{bin,lib,share/glvnd/egl_vendor.d} "$R/lib64" "$R/tmp" obj/mesa
clang -O1 -g -std=gnu17 -Wall -o obj/mesa/gl tests/mesa/gl.c -lEGL -lOpenGL -lm || exit 1
GALLIVM_PERF=no_brilinear,no_rho_approx,no_aos_sampling,no_quad_lod LIBGL_ALWAYS_SOFTWARE=1 bwrap --ro-bind / / --bind "$PWD" "$PWD" \
  --dev /dev --proc /proc --tmpfs /sys obj/mesa/gl "$R/right" "$@" || exit 1
cp obj/mesa/gl /usr/bin/bash "$R/usr/bin/"
{ ldd /usr/bin/bash obj/mesa/gl /usr/lib/libEGL_mesa.so.0; echo "x => /usr/lib/libEGL_mesa.so.0"; } | awk '/=> \//{print $3}' | sort -u |
  while read -r l; do cp -L "$l" "$R/usr/lib/"; done
cp -L /lib64/ld-linux-x86-64.so.2 "$R/lib64/"
cp /usr/share/glvnd/egl_vendor.d/50_mesa.json "$R/usr/share/glvnd/egl_vendor.d/"
cat > "$R/pictures" <<M
#!/usr/bin/bash
export LD_LIBRARY_PATH=/usr/lib HOME=/tmp MESA_SHADER_CACHE_DISABLE=true
/usr/bin/gl /tmp/is $*
/usr/bin/gl -c /tmp/is /right
M
chmod +x "$R/pictures"
EXTRA=$R tests/linux.sh "$N" "$S" test=pictures "drm.debug=0"
grep -a "pictures are\|pixels are off\|Mesa\|GL error" "tmp/$N-serial.txt"
rm -rf "$R"

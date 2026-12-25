#!/bin/bash
# mesa.sh PROGRAM...: runs a program that draws by OpenGL or Vulkan, with this computer's Mesa (iris and anv) on the card's
# engines, without QEMU and without Linux's driver (tests/mesa/xe.c). The computer's own graphics can't be reached in there:
# /dev has no /dev/dri but ours, and /sys only what's of it. For programs without windows.
cd "$(dirname "$0")/.." || exit 1; R=$PWD O=obj/mesa
[ $# -ge 1 ] || { sed -n '2,/^cd /s/^# //p' "$0"; exit 2; }
mkdir -p $O/sys/226:128/device/drm/renderD128
[ "$NO_MAKE" ] || make -s -f - -j8 $O/xe.so <<'M' || exit 1
O = obj/mesa
CFLAGS = -O2 -g -pipe -fPIC -fvisibility=hidden -std=gnu17 -Wno-unused-parameter
OBJ = $(patsubst src/%.c,$(O)/%.o,$(filter-out src/main.c src/window.c,$(wildcard src/*.c)))
$(O)/xe.so: $(OBJ) $(O)/xe.o
	clang -shared -Wl,-Bsymbolic -Wl,--wrap=memfd_create -Wl,--wrap=guc_fault -Wl,--wrap=guc_page_fault -Wl,--wrap=guc_idle -Wl,--wrap=guc_off -o $@ $^ -lm -lpthread
$(O)/%.o: src/%.c
	clang $(CFLAGS) -MMD -MP -c -o $@ $<
$(O)/xe.o: tests/mesa/xe.c
	clang $(CFLAGS) -MMD -MP -c -o $@ $<
-include $(wildcard $(O)/*.d)
M
D=$O/sys/226:128/device
echo 0x8086 > $D/vendor; echo 0xe20b > $D/device; echo 0x1849 > $D/subsystem_vendor; echo 0x6020 > $D/subsystem_device; echo 0x00 > $D/revision
printf 'DRIVER=xe\nPCI_CLASS=30000\nPCI_ID=8086:E20B\nPCI_SUBSYS_ID=1849:6020\nPCI_SLOT_NAME=0000:0c:00.0\n' > $D/uevent
ln -sfn /sys/bus/pci $D/subsystem
exec bwrap --ro-bind / / --bind "$R" "$R" ${KEEP_IN:+--bind "$KEEP_IN" "$KEEP_IN"} --dev /dev --dir /dev/dri --file 9 /dev/dri/renderD128 \
  --tmpfs /sys --dir /sys/bus/pci --ro-bind "$R/$O/sys" /sys/dev/char --proc /proc --unshare-net --unshare-pid \
  --unsetenv WAYLAND_DISPLAY --unsetenv DISPLAY --setenv MESA_SHADER_CACHE_DISABLE "${SHADER_CACHE:-true}" --setenv LD_PRELOAD "$R/$O/xe.so" "$@" 9< /dev/null

#!/bin/bash
# The display by itself, with a monitor on HDMI, a smaller one, and one on DisplayPort (tests/display.c); then the window,
# which opens nowhere: SDL's dummy driver has no screen. It's never opened on whoever's desktop this runs on.
set -e
$T/display
$T/display 1080
$T/display dp
unset DISPLAY WAYLAND_DISPLAY
export SDL_VIDEO_DRIVER=dummy SDL_RENDER_DRIVER=software
rm -f tmp/window.png tmp/window.sock
$B580 --window --picture tmp/window.png tmp/window.sock 2> tmp/window.txt & card=$!
trap 'kill $card 2>/dev/null || true' EXIT
for _ in $(seq 100); do [ -S tmp/window.sock ] && break; sleep 0.05; done
sleep 0.3
kill -USR2 $card; sleep 0.2; kill -USR1 $card; sleep 0.3
grep -q "tmp/window.png: dark: " tmp/window.txt || { echo "the picture isn't dark without a cable:"; cat tmp/window.txt; exit 1; }
kill -USR2 $card; sleep 0.2; kill -USR1 $card; sleep 0.3
grep -q "tmp/window.png: 1920x1080 at 60 Hz on TC3" tmp/window.txt || { echo "no picture with the cable in again:"; cat tmp/window.txt; exit 1; }
kill -INT $card; trap - EXIT; wait $card || true
[ "$(head -c 8 tmp/window.png | od -An -tx1 | tr -d ' \n')" = 89504e470d0a1a0a ] || { echo "tmp/window.png is no PNG"; exit 1; }

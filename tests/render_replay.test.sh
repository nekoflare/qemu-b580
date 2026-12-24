#!/bin/bash
# Batches as TypeScriptOS's own graphics make them (its triangles, its windows, its rays), with the pictures
# its judge worked out from the shaders' text, not from what was compiled of them. And as Mesa's make them, recorded in Linux
# (tests/linux.sh, --record), with what this card drew then, which llvmpipe drew too: gl-*, of tests/mesa/gl.c's pictures, and
# vulkan-compute, tests/linux/compute.c.
set -e
export ASAN_OPTIONS=detect_leaks=0  # (The card is never taken apart.)
$T/render_replay tests/render_replay/*.b580
$T/render_replay -m tests/render_replay/windows.b580
# What the card records of them draws the same, and a context's state is all in the commands that say it again.
rm -rf tmp/recorded; mkdir -p tmp/recorded
RECORD=tmp/recorded $T/render_replay tests/render_replay/*.b580 2> tmp/recorded.txt
$T/render_replay tmp/recorded/*.b580
for f in tests/render_replay/*.b580; do $T/render_replay -r "$f"; done

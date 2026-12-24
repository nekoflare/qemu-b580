#!/bin/bash
# Batches as TypeScriptOS's own graphics make them (its triangles, its windows, its rays), with the pictures
# its judge worked out from the shaders' text, not from what was compiled of them.
set -e
export ASAN_OPTIONS=detect_leaks=0  # (The card is never taken apart.)
$T/render_replay tests/render_replay/*.b580
$T/render_replay -m tests/render_replay/windows.b580

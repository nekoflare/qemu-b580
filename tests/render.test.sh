#!/bin/bash
# The render engine's parts by themselves (tests/render.c).
set -e
$T/render tiles tests/render_tiles.txt
$T/render blocks tests/render_blocks.txt
$T/render texels

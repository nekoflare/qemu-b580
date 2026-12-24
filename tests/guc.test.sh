#!/bin/bash
# GuC with firmware made up by tests/guc.c, and with Intel's, if it's there to be unpacked (xe's bmg_guc_70.bin, bmg_huc.bin).
set -e
$T/guc
F=/usr/lib/firmware/xe/bmg_guc_70.bin.zst
if [ -r $F ] && command -v zstd > /dev/null; then
  zstd -dcqf $F -o tmp/bmg_guc_70.bin
  $T/guc tmp/bmg_guc_70.bin
  H=/usr/lib/firmware/xe/bmg_huc.bin.zst
  [ ! -r $H ] || zstd -dcqf $H -o tmp/bmg_huc.bin
  $T/guc tmp/bmg_guc_70.bin --ucode $([ ! -r $H ] || echo tmp/bmg_huc.bin)
fi

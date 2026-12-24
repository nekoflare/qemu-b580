#!/bin/bash
# Makes the words of tests/gpu/*.comp anew (*.spv.h), by glslc, after one was changed.
cd "$(dirname "$0")"
for f in *.comp; do glslc --target-env=vulkan1.3 -O -mfmt=num "$f" -o - | tr -d ' \n' | sed 's/,,*/,/g' | fold -w 132 > "${f%.comp}.spv.h"; done

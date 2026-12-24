#!/bin/bash
# The option ROM, if there's what makes it.
command -v lld-link > /dev/null || { echo "there's no lld-link, so no option ROM"; exit 0; }
make -s rom 2> tmp/rom-made.txt || { cat tmp/rom-made.txt; exit 1; }
exec "$T/rom"

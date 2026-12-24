#!/usr/bin/env python3
"""formats.py MESA/src/intel/isl > src/surface_formats.c

The surface formats of the hardware: their numbers and names (isl.h), and what's where in a texel (isl_format_layout.csv).
"""
import re
import sys
from pathlib import Path

HERE = Path(sys.argv[1])
numbers = dict(re.findall(r"ISL_FORMAT_(\w+)\s*=\s*(\d+)", (HERE / "isl.h").read_text()))
CODECS = ["", "dxt1", "dxt3", "dxt5", "rgtc1", "rgtc2", "bptc", "etc1", "etc2", "fxt1", "astc"]
print("""// The surface formats there are, by the hardware's numbers. Made by
// tools/formats.py from Mesa's isl: change that, not this.
#include "render.h"

const struct format FORMATS[] = {""")
TYPES = {"un": "UN", "sn": "SN", "sf": "SF", "uf": "UF", "ui": "UI", "si": "SI", "us": "US", "ss": "SS", "sx": "SX", "ux": "SX", "r": "RAW"}
rows = []
for line in (HERE / "isl_format_layout.csv").read_text().splitlines():
    line = line.split("#")[0].strip()
    if not line:
        continue
    f = [x.strip() for x in line.split(",")]
    name, bpb, bw, bh, bd, *channels = f[:12]
    order, space, codec = f[12:15]
    number = int(numbers.get(name, 9999))
    if number > 511 or name == "RAW" or name.startswith("PLANAR") or codec in ("hiz", "mcs", "ccs") or number in {r[0] for r in rows}:
        continue
    by = {k: re.fullmatch(r"([a-z]*)(\d*)", v) for k, v in zip("rgbalip", channels) if v}
    size = {k: int(m[2]) for k, m in by.items()}
    if name == "R64G64B64_FLOAT":
        bpb = "192"
    if name == "R16G16_SSCALED":
        size["g"] = 16
    at, start = 0, {}
    for k in order:
        if k in size:
            start[k] = at
            at += size[k]
    cells = []
    spread = "LUMINANCE" if "l" in by and by["l"][1] != "x" else "INTENSITY" if "i" in by and by["i"][1] != "x" else "NONE"
    for k in "rgba":
        if spread != "NONE" and k == "r":
            k = "l" if spread == "LUMINANCE" else "i"
        m = by.get(k)
        if m is None or m[1] == "x" or k not in start:
            cells.append("{0}")
        else:
            cells.append(f"{{CH_{TYPES[m[1]]}, {start[k]}, {size[k]}}}")
    if codec:
        t = by["r"][1]
        cells = [f"{{CH_{TYPES[t]}, 0, 0}}"] + ["{0}"] * 3
    while len(cells) > 1 and cells[-1] == "{0}":
        cells.pop()
    c = ["PLAIN", "BC1", "BC2", "BC3", "BC4", "BC5", "BC6_7", "ETC1", "ETC2", "FXT1", "ASTC"][CODECS.index(codec)]
    rows.append((number, f'  {{{number}, {bpb}, {bw}, {bh}, {c}, {int(space == "srgb")}, SPREAD_{spread}, {{{", ".join(cells)}}}, "{name}"}},'))
for _, row in sorted(rows):
    print(row)
print("};\nconst u32 FORMATS_COUNT = COUNT(FORMATS);")

#!/bin/bash
# Makes the words of library.comp anew (library.h), after it was changed: by glslc and spirv-opt (Khronos' SPIRV-Tools), and python3.
# Names stay for the functions that are called from outside, which begin with library_.
cd "$(dirname "$0")" || exit 1
T=$(mktemp -d); trap 'rm -r "$T"' EXIT
glslc --target-env=vulkan1.3 -O0 library.comp -o "$T/a.spv" || exit 1
spirv-opt --target-env=vulkan1.3 --preserve-interface --eliminate-local-single-block --eliminate-local-single-store --ssa-rewrite --ccp \
  --simplify-instructions --redundancy-elimination --eliminate-dead-branches --merge-blocks --eliminate-dead-code-aggressive --compact-ids "$T/a.spv" -o "$T/b.spv" || exit 1
spirv-val --target-env vulkan1.3 --scalar-block-layout "$T/b.spv" || exit 1
python3 - "$T/b.spv" > library.h <<'P'
import struct, sys
data = open(sys.argv[1], "rb").read()
words = struct.unpack("<%dI" % (len(data) // 4), data)
out, at = list(words[:5]), 5
while at < len(words):
    n, op = words[at] >> 16, words[at] & 0xffff
    keep = True
    if op in (3, 4, 7, 8, 317, 330):  # OpSource, OpSourceExtension, OpString, OpLine, OpNoLine, OpModuleProcessed
        keep = False
    if op == 6:  # OpMemberName
        keep = False
    if op == 5:  # OpName
        text = struct.pack("<%dI" % (n - 2), *words[at + 2:at + n]).split(b"\0")[0].decode()
        keep = text.startswith("library_")
        if keep:
            name = text.split("(")[0].encode()
            name += b"\0" * (4 - len(name) % 4)
            packed = struct.unpack("<%dI" % (len(name) // 4), name)
            out += [(2 + len(packed)) << 16 | op, words[at + 1], *packed]
            keep = False
    if keep:
        out += words[at:at + n]
    at += n
print("// The words of library.comp: src/gpu/make.sh makes them.")
line = ""
for w in out:
    one = "%d," % w if w < 100000 else "0x%x," % w
    if len(line) + len(one) > 138:
        print(line)
        line = ""
    line += one
print(line)
P

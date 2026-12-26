#!/usr/bin/env python3
"""packets.py MESA/src/intel/genxml: writes src/render_packets.h and src/render_packets.c

Where the fields of the render engine's commands and states are, on graphics 20.01, by Mesa's description of them (xe2.xml, and what it
inherits): a constant for each field, which render_state.h's functions take, and a table of the commands there are. Only names, places and
numbers come from there.
"""
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

HERE = Path(sys.argv[1])
OUT = Path(__file__).parent.parent / "src"
sys.stdout = (OUT / "render_packets.h").open("w")
# What's needed, and what its fields' names begin with here.
PACKETS = {
    "STATE_BASE_ADDRESS": "SBA", "STATE_COMPUTE_MODE": "SCM", "STATE_BYTE_STRIDE": "SBS", "PIPELINE_SELECT": "PSEL", "CFE_STATE": "CFE",
    "COMPUTE_WALKER": "CW", "EXECUTE_INDIRECT_DISPATCH": "EID", "EXECUTE_INDIRECT_DRAW": "EDR", "3DPRIMITIVE": "PRIM",
    "3DPRIMITIVE_EXTENDED": "PRIMX", "PIPE_CONTROL": "PC", "STATE_SYSTEM_MEM_FENCE_ADDRESS": "FENCE",
    "3DSTATE_3D_MODE": "MODE", "3DSTATE_AA_LINE_PARAMETERS": "AAL", "3DSTATE_BINDING_TABLE_POOL_ALLOC": "POOL",
    "3DSTATE_BINDING_TABLE_POINTERS_VS": "BTP", "3DSTATE_BLEND_STATE_POINTERS": "BSP", "3DSTATE_CC_STATE_POINTERS": "CCP",
    "3DSTATE_CLIP": "CLIP", "3DSTATE_CONSTANT_ALL": "CALL", "3DSTATE_CONSTANT_VS": "CON", "3DSTATE_DEPTH_BOUNDS": "DBT",
    "3DSTATE_DEPTH_BUFFER": "DB", "3DSTATE_DRAWING_RECTANGLE_FAST": "DR", "3DSTATE_DS": "DS", "3DSTATE_GS": "GS", "3DSTATE_HS": "HS",
    "3DSTATE_HIER_DEPTH_BUFFER": "HZ", "3DSTATE_INDEX_BUFFER": "IB", "3DSTATE_LINE_STIPPLE": "LST", "3DSTATE_MESH_CONTROL": "MESH",
    "3DSTATE_TASK_CONTROL": "TASK", "3DSTATE_MULTISAMPLE": "MS", "3DSTATE_POLY_STIPPLE_OFFSET": "PSO",
    "3DSTATE_PRIMITIVE_REPLICATION": "REP", "3DSTATE_PS": "PS", "3DSTATE_PS_BLEND": "PSB", "3DSTATE_PS_EXTRA": "PSX",
    "3DSTATE_PUSH_CONSTANT_ALLOC_VS": "PCA", "3DSTATE_RASTER": "RAS", "3DSTATE_SAMPLER_STATE_POINTERS_VS": "SSP",
    "3DSTATE_SAMPLE_MASK": "SM", "3DSTATE_SAMPLE_PATTERN": "PAT", "3DSTATE_SBE": "SBE", "3DSTATE_SBE_SWIZ": "SWIZ",
    "3DSTATE_SCISSOR_STATE_POINTERS": "SCP", "3DSTATE_SF": "SF", "3DSTATE_SO_BUFFER_INDEX_0": "SOB", "3DSTATE_SO_DECL_LIST": "SOD",
    "3DSTATE_STENCIL_BUFFER": "SB", "3DSTATE_STREAMOUT": "SO", "3DSTATE_TE": "TE", "3DSTATE_URB_ALLOC_VS": "URB",
    "3DSTATE_VERTEX_BUFFERS": "VBS", "3DSTATE_VERTEX_ELEMENTS": "VES", "3DSTATE_VF": "VF", "3DSTATE_VF_COMPONENT_PACKING": "VFC",
    "3DSTATE_VF_INSTANCING": "VFI", "3DSTATE_VF_SGVS": "SGVS", "3DSTATE_VF_SGVS_2": "SGVS2", "3DSTATE_VF_STATISTICS": "VFS",
    "3DSTATE_VF_TOPOLOGY": "VFT", "3DSTATE_VFG": "VFG", "3DSTATE_VIEWPORT_STATE_POINTERS_CC": "VCC",
    "3DSTATE_VIEWPORT_STATE_POINTERS_SF_CLIP": "VSF", "3DSTATE_VS": "VS", "3DSTATE_WM": "WM", "3DSTATE_WM_CHROMAKEY": "WMC",
    "3DSTATE_WM_DEPTH_STENCIL": "DST", "3DSTATE_WM_HZ_OP": "WMHZ",
}
STRUCTS = {
    "RENDER_SURFACE_STATE": "SS", "SAMPLER_STATE": "SAM", "SAMPLER_BORDER_COLOR_STATE": "BC", "BLEND_STATE": "BLEND",
    "BLEND_STATE_ENTRY": "BE", "COLOR_CALC_STATE": "CC", "CC_VIEWPORT": "CCV", "SF_CLIP_VIEWPORT": "VP", "SCISSOR_RECT": "SR",
    "VERTEX_BUFFER_STATE": "VB", "VERTEX_ELEMENT_STATE": "VE", "INTERFACE_DESCRIPTOR_DATA": "ID", "COMPUTE_WALKER_BODY": "CWB",
    "POSTSYNC_DATA": "SYNC", "SO_DECL": "SOE", "SO_DECL_ENTRY": "SOEN", "3DSTATE_CONSTANT_BODY": "CB", "3DSTATE_CONSTANT_ALL_DATA": "CAD",
    "SF_OUTPUT_ATTRIBUTE_DETAIL": "ATT", "3DSTATE_SO_BUFFER_INDEX_BODY": "SOBB",
}


def load(name):
    root = ET.parse(HERE / name).getroot()
    out = {}
    for i in root.findall("import"):
        without = {e.get("name") for e in i.findall("exclude")}
        out |= {k: v for k, v in load(i.get("name")).items() if k[1] not in without}
    for e in root:
        if e.tag != "import":
            out[(e.tag, e.get("name"))] = e
    return out


def camel(name):
    name = name.replace("[", "").replace("]", "").replace("/", " ").replace("&", " ")
    return "".join(w[0].upper() + w[1:] for w in re.split(r"[^A-Za-z0-9]+", name) if w)


KINDS = {"uint": 0, "bool": 0, "int": 1, "float": 2, "offset": 3, "address": 3}


def fields(e, dword=0, bit=0, suffix=""):
    """(name, first bit, how many, kind, fraction's bits)"""
    for f in e:
        if f.tag == "field":
            high, low = map(int, f.get("bits").split(":"))
            at = (dword + int(f.get("dword"))) * 32 + low + bit
            kind, fraction, n = f.get("type"), 0, high - low + 1
            if m := re.fullmatch(r"([us])(\d+)\.(\d+)", kind):
                kind, fraction = 4 if m[1] == "u" else 5, int(m[3])
            elif kind in KINDS:
                kind = KINDS[kind]
            elif ("struct", kind) in ALL:
                yield camel(f.get("name")) + suffix, at, 64, 6, 0
                continue
            else:
                kind = 0
            if n > 64:
                continue
            yield camel(f.get("name")) + suffix, at, n, kind, fraction
        elif f.tag == "group" and int(f.get("count")) > 0:
            size = int(f.get("size"))
            for i in range(min(int(f.get("count")), 32)):
                yield from fields(f, dword + int(f.get("dword")), bit + i * size, suffix + (f"_{i}"))


def pattern(e):
    """What the upper half of a command's first word is."""
    out = 0
    for f in e.findall("field"):
        low = int(f.get("bits").split(":")[1])
        if f.get("dword") == "0" and f.get("default") and low >= 15:
            out |= int(f.get("default"), 0) << low
    return out >> 16


ALL = load("xe2.xml")
print("""// Where the fields of the render engine's commands and states are. Made by
// tools/packets.py from Mesa's genxml (xe2.xml and what it inherits): change
// that, not this.
//
// A field's number is where its first bit is (12:0), how many bits it has less
// one (18:13), what it is (21:19: a number, one with a sign, a float, an address
// or offset, which stays where it is, fixed point, that with a sign, a
// structure) and the bits of its fraction (26:22): render.h's functions take it.
#pragma once
""")
print("/** The upper half of commands' first words. */\nenum {")
for name, prefix in PACKETS.items():
    print(f"  OP_{prefix} = 0x{pattern(ALL[('instruction', name)]):04x},")
print("};")
seen = set()
for tag, names in (("instruction", PACKETS), ("struct", STRUCTS)):
    for name, prefix in names.items():
        e = ALL.get((tag, name))
        if e is None:
            sys.exit(f"there's no {name}")
        lines = []
        for f, at, n, kind, fraction in fields(e):
            if tag == "instruction" and at < 32 and f in ("DWordLength", "3DCommandSubOpcode", "3DCommandOpcode", "CommandSubType",
                                                          "CommandType", "CFESubOpcode", "CFESubOpcodeVariant", "ComputeCommandOpcode",
                                                          "Pipeline"):
                continue
            c = f"{prefix}_{f}"
            if c in seen:
                continue
            seen.add(c)
            lines.append(f"  {c} = 0x{at | (n - 1) << 13 | kind << 19 | fraction << 22:x},")
        if lines:
            print(f"/** {name}: {e.get('length') or 'any number of'} words. */\nenum {{")
            print("\n".join(lines))
            print("};")
sys.stdout = (OUT / "render_packets.c").open("w")
print("""// The commands of client 3 there are. Made by tools/packets.py from Mesa's
// genxml: change that, not this.
#include "render.h"

const struct packet PACKETS[] = {""")
# (Of Intel's driver for Windows, which Mesa has no name for: part of a context's state, that's all that's known.)
rows = [(0x7873, 3, "3DSTATE 7873")]
for (tag, name), e in ALL.items():
    if tag != "instruction" or name == "3DPRIMITIVE_EXTENDED" or name.startswith("3DSTATE_SO_BUFFER_INDEX") and name[-1] not in "0123":
        continue
    if e.get("engine") and "render" not in e.get("engine") and "compute" not in e.get("engine"):
        continue
    p = pattern(e)
    if p >> 13 != 3:
        continue
    rows.append((p, 0 if name in ("3DPRIMITIVE",) else int(e.get("length") or 0), name))
rows.sort()
for p, n, name in rows:
    print(f'  {{0x{p:04x}, {n}, "{name}"}},')
print("};\nconst u32 PACKETS_COUNT = COUNT(PACKETS);")

#!/usr/bin/env python3
"""Assembles the shaders in eu_code.txt anew, after one was changed: writes their .code lines.

  GENTOOL=.../src/intel/compiler/gen/gentool tests/eu_code.py

(Or those in another file of that kind, if it's named.) GENTOOL is Mesa's assembler. A shader with .iga in it (for what Mesa never makes: calls) is for Intel's own, iga64.
"""
import os
import re
import subprocess
import sys
import tempfile

PATH = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "eu_code.txt")


def assembled(name, lines, iga):
    with tempfile.TemporaryDirectory() as d:
        source, made = os.path.join(d, "a.asm"), os.path.join(d, "a.bin")
        with open(source, "w") as f:
            f.write("\n".join(lines) + "\n")
        command = ["iga64", "-a", "-p=xe2", source, "-o", made] if iga else [os.environ["GENTOOL"], "asm", "-p", "bmg", source, "-o", made]
        ran = subprocess.run(command, capture_output=True, text=True)
        if ran.returncode != 0 or not os.path.exists(made):
            sys.exit(f"{name}: {ran.stdout}{ran.stderr}")
        with open(made, "rb") as f:
            return f.read()


def main():
    out, asm, name, iga = [], [], None, False

    def end():
        if asm:
            code = assembled(name, asm, iga)
            words = [code[n : n + 4][::-1].hex() for n in range(0, len(code), 4)]
            out.extend(".code " + " ".join(words[n : n + 8]) for n in range(0, len(words), 8))
        asm.clear()

    with open(PATH) as f:
        for line in f.read().splitlines():
            if line.startswith(".code"):
                continue
            if line.startswith("=="):
                end()
                name, iga = line[2:].strip(), False
            elif line == ".iga":
                iga = True
            elif line.startswith("#") or line == "":
                end()
            elif not line.startswith("."):
                asm.append(line)
            out.append(line)
    end()
    with open(PATH, "w") as f:
        f.write("\n".join(out) + "\n")


main()

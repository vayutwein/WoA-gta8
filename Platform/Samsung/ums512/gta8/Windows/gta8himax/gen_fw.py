#!/usr/bin/env python3
"""Generate himax_fw.c from the HX83102E firmware blob."""
import sys

if len(sys.argv) != 3:
    sys.exit("usage: gen_fw.py <firmware.bin> <out.c>")

data = open(sys.argv[1], "rb").read()
with open(sys.argv[2], "w", newline="\n") as f:
    f.write("/* Auto-generated from %s (do not edit). */\n" % sys.argv[1])
    f.write("#include <ntddk.h>\n\n")
    f.write("const UINT8 g_HimaxFwImage[] = {\n")
    for i in range(0, len(data), 16):
        chunk = data[i:i + 16]
        f.write("    " + ", ".join("0x%02X" % b for b in chunk) + ",\n")
    f.write("};\n")
    f.write("const SIZE_T g_HimaxFwImageSize = sizeof(g_HimaxFwImage);\n")

#!/usr/bin/env python3
"""Embed a file as a C byte array.

usage: embed.py <input> <symbol> <output.c>
defines: const unsigned char <symbol>[]; const size_t <symbol>_len;
"""
import sys


def main() -> None:
    src, sym, out = sys.argv[1:4]
    data = open(src, "rb").read()
    lines = [
        f"/* generated from {src} by tools/embed.py; do not edit */",
        "#include <stddef.h>",
        f"const unsigned char {sym}[] = {{",
    ]
    for i in range(0, len(data), 16):
        lines.append("  " + ", ".join(f"0x{b:02x}" for b in data[i:i + 16]) + ",")
    lines.append("};")
    lines.append(f"const size_t {sym}_len = {len(data)};")
    with open(out, "w") as f:
        f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Make a U-Boot env.img with a bigger rootfs partition.

The stock Luckfox SD image fixes the partition table in the U-Boot environment
(`blkdevparts=mmcblk1:...,6G(rootfs)`), so a 64 GB card uses only its first 6 GB. This reads the
stock env.img, replaces the size of the last partition (rootfs) and writes a new env.img with a
correct CRC. The board grows the ext4 filesystem to fill the partition by itself at boot
(/etc/init.d/S20linkmount runs resize2fs on the root partition).

env.img layout: 4-byte little-endian CRC32 of the rest, then NUL-separated NAME=value strings,
ended by an extra NUL, padded with NULs to 32768 bytes.

usage: make-env.py STOCK_ENV_IMG ROOTFS_SIZE OUT_ENV_IMG      e.g. ... 58G /tmp/env.img
"""
import re
import struct
import sys
import zlib

ENV_SIZE = 32768
SIZE_RE = re.compile(r"^[1-9][0-9]*[MG]$")


def parse(data):
    if len(data) != ENV_SIZE:
        raise SystemExit(f"env.img must be {ENV_SIZE} bytes, got {len(data)}")
    crc, body = struct.unpack("<I", data[:4])[0], data[4:]
    if zlib.crc32(body) & 0xFFFFFFFF != crc:
        raise SystemExit("stock env.img has a bad CRC; refusing to touch it")
    end = body.index(b"\0\0")
    return [e.decode() for e in body[:end].split(b"\0")]


def build(entries):
    body = b"\0".join(e.encode() for e in entries) + b"\0\0"
    body += b"\0" * (ENV_SIZE - 4 - len(body))
    return struct.pack("<I", zlib.crc32(body) & 0xFFFFFFFF) + body


def with_rootfs(entries, size):
    if not SIZE_RE.match(size):
        raise SystemExit(f"bad size '{size}': use a whole number of M or G, e.g. 58G")
    out, hits = [], 0
    for e in entries:
        if e.startswith("blkdevparts="):
            new, n = re.subn(r"[0-9]+[MGK]\(rootfs\)$", f"{size}(rootfs)", e)
            if n != 1:
                raise SystemExit("blkdevparts does not end with '<size>(rootfs)'; not the stock layout")
            e, hits = new, hits + 1
        out.append(e)
    if hits != 1:
        raise SystemExit("no blkdevparts entry found")
    return out


if __name__ == "__main__":
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    stock, size, out = sys.argv[1:]
    img = build(with_rootfs(parse(open(stock, "rb").read()), size))
    open(out, "wb").write(img)
    print(next(e for e in parse(img) if e.startswith("blkdevparts=")))

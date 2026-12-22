#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Minimal self-contained Android boot image packer (header v0/v1/v2).

Replaces host `mkbootimg` so builds do not depend on varying distro/AOSP
versions.  Supports the standard v0/v1/v2 options used across gki_world.
"""

import argparse
import hashlib
import os
import re
import struct
import sys


def parse_int(value):
    return int(value, 0)


def parse_os_version(version):
    if not version:
        return 0
    m = re.fullmatch(r"(\d{1,3})(?:\.(\d{1,3})(?:\.(\d{1,3}))?)?", version)
    if not m:
        raise ValueError(f"invalid --os_version: {version}")
    a = int(m.group(1))
    b = int(m.group(2) or 0)
    c = int(m.group(3) or 0)
    if a >= 128 or b >= 128 or c >= 128:
        raise ValueError(f"os_version component out of range: {version}")
    return (a << 25) | (b << 18) | (c << 11)


def parse_os_patch_level(level):
    if not level:
        return 0
    m = re.fullmatch(r"(\d{4})-(\d{2})", level)
    if not m:
        raise ValueError(f"invalid --os_patch_level: {level}")
    year = int(m.group(1)) - 2000
    month = int(m.group(2))
    if not (0 <= year < 128 and 1 <= month <= 12):
        raise ValueError(f"os_patch_level out of range: {level}")
    return (year << 4) | month


def read_optional(path):
    if not path:
        return b""
    with open(path, "rb") as f:
        return f.read()


def pad_to(data, page_size):
    rem = len(data) % page_size
    if rem:
        return data + b"\0" * (page_size - rem)
    return data


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--kernel", required=True)
    p.add_argument("--ramdisk", default="")
    p.add_argument("--second", default="")
    p.add_argument("--dtb", default="")
    p.add_argument("--base", type=parse_int, default=0x10000000)
    p.add_argument("--kernel_offset", type=parse_int, default=0x00008000)
    p.add_argument("--ramdisk_offset", type=parse_int, default=0x01000000)
    p.add_argument("--second_offset", type=parse_int, default=0x00F00000)
    p.add_argument("--tags_offset", type=parse_int, default=0x00000100)
    p.add_argument("--dtb_offset", type=parse_int, default=0x01F00000)
    p.add_argument("--pagesize", type=parse_int, default=2048)
    p.add_argument("--header_version", type=parse_int, default=0)
    p.add_argument("--board", default="")
    p.add_argument("--cmdline", default="")
    p.add_argument("--os_version", default="")
    p.add_argument("--os_patch_level", default="")
    p.add_argument("-o", "--output", required=True)
    args = p.parse_args()

    if args.header_version not in (0, 1, 2):
        sys.exit(f"mkbootimg.py: unsupported header_version {args.header_version}")
    if args.pagesize <= 0 or (args.pagesize & (args.pagesize - 1)):
        sys.exit(f"mkbootimg.py: invalid pagesize {args.pagesize}")

    kernel = read_optional(args.kernel)
    ramdisk = read_optional(args.ramdisk)
    second = read_optional(args.second)
    dtb = read_optional(args.dtb) if args.header_version >= 2 else b""

    board_bytes = args.board.encode("ascii")
    if len(board_bytes) > 15:
        sys.exit("mkbootimg.py: --board exceeds 15 bytes")

    cmdline_bytes = args.cmdline.encode("ascii")
    if len(cmdline_bytes) > 1535:
        sys.exit("mkbootimg.py: --cmdline exceeds 1535 bytes")
    cmdline = cmdline_bytes[:512]
    extra_cmdline = cmdline_bytes[512:]

    os_version = parse_os_version(args.os_version) | parse_os_patch_level(
        args.os_patch_level
    )

    sha = hashlib.sha1()
    for blob in (kernel, ramdisk, second):
        sha.update(blob)
        sha.update(struct.pack("<I", len(blob)))
    if args.header_version >= 1:
        # recovery_dtbo (empty)
        sha.update(struct.pack("<I", 0))
    if args.header_version >= 2:
        sha.update(dtb)
        sha.update(struct.pack("<I", len(dtb)))
    digest = sha.digest().ljust(32, b"\0")

    def addr(present, offset):
        return (args.base + offset) & 0xFFFFFFFF if present else 0

    header = bytearray()
    header += struct.pack(
        "<8s10I16s512s32s1024s",
        b"ANDROID!",
        len(kernel),
        addr(bool(kernel), args.kernel_offset),
        len(ramdisk),
        addr(bool(ramdisk), args.ramdisk_offset),
        len(second),
        addr(bool(second), args.second_offset),
        (args.base + args.tags_offset) & 0xFFFFFFFF,
        args.pagesize,
        args.header_version,
        os_version,
        board_bytes.ljust(16, b"\0"),
        cmdline.ljust(512, b"\0"),
        digest,
        extra_cmdline.ljust(1024, b"\0"),
    )

    if args.header_version >= 1:
        header_size = 1648 if args.header_version == 1 else 1660
        header += struct.pack("<IQI", 0, 0, header_size)
    if args.header_version >= 2:
        header += struct.pack("<IQ", len(dtb), args.base + args.dtb_offset)

    if len(header) > args.pagesize:
        sys.exit(f"mkbootimg.py: header ({len(header)}) exceeds pagesize ({args.pagesize})")

    out_dir = os.path.dirname(args.output)
    if out_dir:
        os.makedirs(out_dir, exist_ok=True)

    with open(args.output, "wb") as out:
        out.write(pad_to(bytes(header), args.pagesize))
        if kernel:
            out.write(pad_to(kernel, args.pagesize))
        if ramdisk:
            out.write(pad_to(ramdisk, args.pagesize))
        if second:
            out.write(pad_to(second, args.pagesize))
        if args.header_version >= 2 and dtb:
            out.write(pad_to(dtb, args.pagesize))


if __name__ == "__main__":
    main()

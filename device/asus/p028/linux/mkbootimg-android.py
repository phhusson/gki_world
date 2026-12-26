#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Pack a standard Android v2 boot image for U-Boot `bootm`."""

import argparse
import hashlib
import struct


def align(data: bytes, page: int) -> bytes:
    rem = len(data) % page
    return data if rem == 0 else data + b"\x00" * (page - rem)


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--ramdisk", required=True)
    ap.add_argument("--dtb", required=True)
    ap.add_argument("--base", type=lambda x: int(x, 0), default=0x40000000)
    ap.add_argument("--kernel-offset", type=lambda x: int(x, 0), default=0x08000000)
    ap.add_argument("--ramdisk-offset", type=lambda x: int(x, 0), default=0x05000000)
    ap.add_argument("--second-offset", type=lambda x: int(x, 0), default=0x00F00000)
    ap.add_argument("--tags-offset", type=lambda x: int(x, 0), default=0x0F000000)
    ap.add_argument("--dtb-offset", type=lambda x: int(x, 0), default=0x07880000)
    ap.add_argument("--pagesize", type=int, default=2048)
    ap.add_argument("--cmdline", default="")
    ap.add_argument("--output", required=True)
    args = ap.parse_args()

    kernel = open(args.kernel, "rb").read()
    ramdisk = open(args.ramdisk, "rb").read()
    dtb = open(args.dtb, "rb").read()

    kaddr = args.base + args.kernel_offset
    raddr = args.base + args.ramdisk_offset
    saddr = args.base + args.second_offset
    taddr = args.base + args.tags_offset
    daddr = args.base + args.dtb_offset

    h = hashlib.sha1()
    for blob in (kernel, ramdisk, b"", dtb):
        h.update(blob)
        h.update(struct.pack("<I", len(blob)))
    ident = h.digest() + b"\x00" * 12

    cmd = args.cmdline.encode("ascii")
    if len(cmd) > 511:
        raise SystemExit("cmdline too long")
    cmd = cmd.ljust(512, b"\x00")
    extra_cmd = b"\x00" * 1024
    name = b"\x00" * 16

    # Android boot image header v2 (1660 bytes).
    header_size = 1660
    hdr = struct.pack(
        "<8s10I16s512s32s1024sIQIIQ",
        b"ANDROID!",
        len(kernel), kaddr,
        len(ramdisk), raddr,
        0, saddr,
        taddr, args.pagesize,
        2,  # header_version = 2
        0,  # os_version
        name,
        cmd,
        ident,
        extra_cmd,
        0, 0,  # recovery_dtbo_size, recovery_dtbo_offset
        header_size,
        len(dtb), daddr,
    )
    assert len(hdr) == header_size

    img = (
        align(hdr, args.pagesize)
        + align(kernel, args.pagesize)
        + align(ramdisk, args.pagesize)
        + align(dtb, args.pagesize)
    )
    with open(args.output, "wb") as f:
        f.write(img)
    print(
        f"mkbootimg-android: wrote {args.output} ({len(img)} bytes, "
        f"kernel={len(kernel)}B@{kaddr:#x}, ramdisk={len(ramdisk)}B@{raddr:#x}, "
        f"dtb={len(dtb)}B@{daddr:#x})"
    )


if __name__ == "__main__":
    main()

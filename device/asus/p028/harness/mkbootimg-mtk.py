#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Wrap u-boot-dtb.bin into an Android boot.img matching the stock Asus P028
# (Z301M, MT8163) boot.img contract, including legacy 512-byte MTK KERNEL and
# ROOTFS headers, gzipped ARM64 Image header, and appended stock DTB.
#
# Usage: mkbootimg-mtk.py <u-boot-dtb.bin> <stock-boot-dtb.dtb> <output-boot.img>

import gzip
import hashlib
import struct
import sys

if len(sys.argv) != 4:
    print(f"usage: {sys.argv[0]} <u-boot-dtb.bin> <stock-boot-dtb.dtb> <output-boot.img>", file=sys.stderr)
    sys.exit(1)

uboot_path, dtb_path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]

BASE = 0x40078000
KADDR = 0x40080000
RADDR = 0x44000000
SADDR = 0x40f00000
TAGS_ADDR = 0x4e000000
PAGESIZE = 2048
HEADER_SIZE = 0x1000
OS_VERSION = 0x0e000126
BOARD_NAME = b"gkiw-p028"
CMDLINE = b"bootopt=64S3,32N2,64N2 build_version=3"


def mtk_hdr(name: bytes, data: bytes) -> bytes:
    hdr = bytearray(512)
    struct.pack_into("<II32s", hdr, 0, 0x58881688, len(data), name)
    hdr[40:512] = b"\xff" * (512 - 40)
    return bytes(hdr) + data


def pad_page(data: bytes, page: int = PAGESIZE) -> bytes:
    rem = len(data) % page
    return data if rem == 0 else data + b"\x00" * (page - rem)


# 1. ARM64 Image header (4 KiB) + u-boot-dtb.bin (linked at KADDR + 0x1000)
payload = open(uboot_path, "rb").read()
img_hdr = bytearray(HEADER_SIZE)
code0 = 0x14000000 | (HEADER_SIZE // 4)
struct.pack_into(
    "<IIQQQQQQII",
    img_hdr,
    0,
    code0,
    0xD503201F,
    0,
    HEADER_SIZE + len(payload),
    0x8,  # flags bit 3: do not relocate
    0,
    0,
    0,
    0x644D5241,  # "ARM\x64"
    0,
)
kernel_raw = bytes(img_hdr) + payload
kernel_gz = gzip.compress(kernel_raw, compresslevel=9, mtime=0)
dtb = open(dtb_path, "rb").read()
kernel_sec = mtk_hdr(b"KERNEL", kernel_gz + dtb)

# 2. Minimal valid gzipped empty cpio ramdisk wrapped with MTK ROOTFS header
cpio_trailer = b"070701" + b"0" * 48 + b"0000000b" + b"0" * 40 + b"TRAILER!!!\x00"
cpio_trailer += b"\x00" * ((-len(cpio_trailer)) % 4)
ramdisk_gz = gzip.compress(cpio_trailer, compresslevel=9, mtime=0)
ramdisk_sec = mtk_hdr(b"ROOTFS", ramdisk_gz)

# 3. Android boot image header v0 (matches stock boot.img)
hdr = bytearray(PAGESIZE)
sha = hashlib.sha1()
sha.update(kernel_sec)
sha.update(struct.pack("<I", len(kernel_sec)))
sha.update(ramdisk_sec)
sha.update(struct.pack("<I", len(ramdisk_sec)))
sha.update(b"")
sha.update(struct.pack("<I", 0))
digest = sha.digest()

struct.pack_into(
    "<8s10I16s512s32s",
    hdr,
    0,
    b"ANDROID!",
    len(kernel_sec),
    KADDR,
    len(ramdisk_sec),
    RADDR,
    0,
    SADDR,
    TAGS_ADDR,
    PAGESIZE,
    0,  # header_version
    OS_VERSION,
    BOARD_NAME,
    CMDLINE,
    digest,
)

out = bytes(hdr) + pad_page(kernel_sec) + pad_page(ramdisk_sec)
with open(out_path, "wb") as f:
    f.write(out)

print(
    f"mkbootimg-mtk: wrote {out_path} ({len(out)} bytes, "
    f"kernel={len(kernel_sec)}B, ramdisk={len(ramdisk_sec)}B, "
    f"kaddr=0x{KADDR:08x}, raddr=0x{RADDR:08x}, tags=0x{TAGS_ADDR:08x})"
)

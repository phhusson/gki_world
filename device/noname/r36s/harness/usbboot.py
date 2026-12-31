#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Direct Rockchip MaskROM (2207:330d) USB boot helper for R36S / RK3326.
#
# Sends stage-1 DDR init (extracted from stock idbloader.img, with offset 0
# restored from "RK33" to ARM64 `b +4`) via vendor control request 0x0471,
# then sends stage-2 via 0x0472 to DRAM at 0x00000000.
#
# When an open-source TF-A BL31 ELF (.bootloader/build-r36s/bl31.elf) is
# present, wraps BL31 + u-boot-dtb.bin behind a 224-byte AArch64 EL3 loader
# stub that installs BL31's DRAM + PMUSRAM segments, hands off bl_params_t v2
# (BL33 = U-Boot @ 0x00400000 in EL2h, no proprietary TEE), and boots U-Boot
# at EL2 with full 4-core PSCI 1.1.

import argparse
import ctypes
import ctypes.util
import os
import struct
import sys
import time


VID_ROCKCHIP = 0x2207
PID_PX30_MASKROM = 0x330D

# Assembled AArch64 EL3 loader stub (runs at 0x00000000 from MaskROM 0x0472):
#   - Resets GIC-400 active/pending/enable state and GICC_APR0/NSAPR0 (MaskROM
#     jumps into 0x0472 from inside its USB OTG SPI 62 ISR without EOIing it,
#     otherwise leaving GICC_RPR=0 and blocking all non-secure interrupts)
#   - Arms DesignWare WDT (0xff1e0000, ~21 s) and clears FW_DDR_CON (0xff534040)
#   - Copies u-boot-dtb.bin -> 0x00400000, BL31 .pmusram -> 0xff020000,
#     BL31 DRAM -> 0x00040000 (+ BSS zeroing), bl_params_t v2 -> 0x001f0000
#   - Flushes I-cache and branches to BL31(x0=0x001f0000, x1=0, x2=0, x3=0)
EL3_LOADER_STUB = struct.pack(
    "<76I",
    0x58000840, 0xB900001F, 0x12800001, 0x91060002,
    0x910A0003, 0x910E0004, 0x528000A5, 0xB8004441,
    0xB8004461, 0xB8004481, 0x710004A5, 0x54FFFF81,
    0x58000700, 0xB900001F, 0xB900D01F, 0xB900E01F,
    0x580006C0, 0xB9400001, 0x32000421, 0xB9000001,
    0x58000680, 0x52801FE1, 0xB9000401, 0x52800021,
    0xB9000001, 0x52800EC1, 0xB9000C01, 0x580005E0,
    0xB900001F, 0xD2803013, 0xA9400660, 0xF9400A62,
    0x9400001C, 0xA9418660, 0xF9401662, 0x94000019,
    0xA9430660, 0xA9440E62, 0xAA0103F4, 0x8B020035,
    0x8B030036, 0x94000013, 0xEB1602BF, 0x54000062,
    0xF80086BF, 0x17FFFFFD, 0xA9450660, 0xF9403262,
    0xAA0103F4, 0x9400000B, 0xD5033F9F, 0xD508751F,
    0xD5033F9F, 0xD5033FDF, 0xF9403664, 0xAA1403E0,
    0xAA1F03E1, 0xAA1F03E2, 0xAA1F03E3, 0xD61F0080,
    0xB40000A2, 0xF8408405, 0xF8008425, 0xF1002042,
    0x54FFFFA8, 0xD65F03C0, 0xFF131000, 0x00000000,
    0xFF132000, 0x00000000, 0xFF2B00BC, 0x00000000,
    0xFF1E0000, 0x00000000, 0xFF534040, 0x00000000,
)


def align8(n: int) -> int:
    return (n + 7) & ~7


def parse_elf64_loads(elf_path: str):
    data = open(elf_path, "rb").read()
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        sys.exit(f"usbboot: {elf_path} is not a little-endian ELF64")
    e_entry, e_phoff = struct.unpack_from("<QQ", data, 24)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    segs = []
    for i in range(e_phnum):
        p_type, p_flags, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, _ = (
            struct.unpack_from("<IIQQQQQQ", data, e_phoff + i * e_phentsize)
        )
        if p_type == 1 and p_filesz > 0:  # PT_LOAD
            segs.append((p_paddr, data[p_offset : p_offset + p_filesz], p_memsz))
    return e_entry, segs


def build_bl_params_v2(params_dst: int, bl33_entry: int) -> bytes:
    """Build TF-A v2 bl_params_t (BL32 absent, BL33 = AArch64 EL2h)."""
    # Layout at params_dst:
    #   +0x00 (16 B): bl_params_t
    #   +0x10 (32 B): bl_params_node_t (BL32, pc=0)
    #   +0x30 (32 B): bl_params_node_t (BL33, pc=bl33_entry)
    #   +0x50 (88 B): entry_point_info_t (BL32)
    #   +0xa8 (88 B): entry_point_info_t (BL33)
    node32 = params_dst + 0x10
    node33 = params_dst + 0x30
    ep32 = params_dst + 0x50
    ep33 = params_dst + 0xA8

    bl_params = struct.pack("<BBHIQ", 5, 2, 16, 0, node32)
    n32 = struct.pack("<IIQQQ", 4, 0, 0, ep32, node33)
    n33 = struct.pack("<IIQQQ", 5, 0, 0, ep33, 0)
    # entry_point_info_t: param_header(8) + pc(8) + spsr(4) + pad(4) + args(64)
    e32 = struct.pack("<BBHIQII8Q", 1, 2, 88, 0, 0, 0, 0, *([0] * 8))
    e33 = struct.pack("<BBHIQII8Q", 1, 2, 88, 1, bl33_entry, 0x3C9, 0, *([0] * 8))
    blob = bl_params + n32 + n33 + e32 + e33
    assert len(blob) == 0x100
    return blob


def wrap_with_bl31(bl31_elf: str, uboot_bin: bytes) -> bytes:
    entry, segs = parse_elf64_loads(bl31_elf)
    dram_seg = next((s for s in segs if s[0] < 0x10000000), None)
    pmu_seg = next((s for s in segs if s[0] >= 0xFF000000), None)
    if not dram_seg or not pmu_seg:
        sys.exit(f"usbboot: unexpected ELF segments in {bl31_elf}")

    bl31_dst, bl31_data, bl31_memsz = dram_seg
    pmu_dst, pmu_data, _ = pmu_seg
    uboot_dst = 0x00400000
    params_dst = 0x001F0000

    bl31_padded = bl31_data.ljust(align8(len(bl31_data)), b"\x00")
    pmu_padded = pmu_data.ljust(align8(len(pmu_data)), b"\x00")
    uboot_padded = uboot_bin.ljust(align8(len(uboot_bin)), b"\x00")
    params_blob = build_bl_params_v2(params_dst, uboot_dst)

    # Image layout in DRAM at 0x00000000:
    #   0x0000..0x017f: EL3_LOADER_STUB (304 B)
    #   0x0180..0x01ff: descriptor table (112 B)
    #   0x0200..0x02ff: bl_params_t v2 (256 B)
    #   0x0300..      : bl31_dram, bl31_pmusram, uboot
    params_src = 0x0200
    bl31_src = 0x0300
    pmu_src = bl31_src + len(bl31_padded)
    uboot_src = pmu_src + len(pmu_padded)

    if bl31_src + len(bl31_padded) > bl31_dst:
        sys.exit("usbboot: BL31 payload overlaps BL31 load address")

    desc = struct.pack(
        "<14Q",
        uboot_src, uboot_dst, len(uboot_padded),
        pmu_src, pmu_dst, len(pmu_padded),
        bl31_src, bl31_dst, len(bl31_padded), align8(bl31_memsz),
        params_src, params_dst, len(params_blob),
        entry,
    )

    out = bytearray(uboot_src + len(uboot_padded))
    out[0 : len(EL3_LOADER_STUB)] = EL3_LOADER_STUB
    out[0x0180 : 0x0180 + len(desc)] = desc
    out[params_src : params_src + len(params_blob)] = params_blob
    out[bl31_src : bl31_src + len(bl31_padded)] = bl31_padded
    out[pmu_src : pmu_src + len(pmu_padded)] = pmu_padded
    out[uboot_src : uboot_src + len(uboot_padded)] = uboot_padded
    print(
        f"BL31 wrapped: entry=0x{entry:x} dram=0x{bl31_dst:x}({len(bl31_data)}B) "
        f"pmu=0x{pmu_dst:x}({len(pmu_data)}B) u-boot=0x{uboot_dst:x}({len(uboot_bin)}B)"
    )
    return bytes(out)


def rc4_rk(data: bytes) -> bytes:
    key = bytes([
        0x7C, 0x4E, 0x03, 0x04, 0x55, 0x05, 0x09, 0x07,
        0x2D, 0x2C, 0x7B, 0x38, 0x17, 0x0D, 0x17, 0x11,
    ])
    s = list(range(256))
    j = 0
    for i in range(256):
        j = (j + s[i] + key[i % 16]) & 255
        s[i], s[j] = s[j], s[i]
    i = j = 0
    out = bytearray(len(data))
    for k, b in enumerate(data):
        i = (i + 1) & 255
        j = (j + s[i]) & 255
        s[i], s[j] = s[j], s[i]
        out[k] = b ^ s[(s[i] + s[j]) & 255]
    return bytes(out)


def crc16_ccitt(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        for shift in range(7, -1, -1):
            c15 = (crc >> 15) & 1
            crc = (crc << 1) & 0xFFFF
            if c15:
                crc ^= 0x1021
            if (b >> shift) & 1:
                crc ^= 0x1021
    return crc


def extract_ddr_from_stock(stock_path: str) -> bytes:
    with open(stock_path, "rb") as f:
        f.seek(68 * 512)
        ddr = bytearray(f.read(20 * 512))
    if ddr[:4] == b"RK33":
        # Restore ARM64 `b +4` overwritten by rksd magic on SD card.
        struct.pack_into("<I", ddr, 0, 0x14000001)
    return bytes(ddr)


class LibUSB:
    def __init__(self):
        name = ctypes.util.find_library("usb-1.0")
        if not name:
            sys.exit("usbboot: libusb-1.0 not found")
        self.lib = ctypes.CDLL(name)
        self.lib.libusb_init.argtypes = [ctypes.POINTER(ctypes.c_void_p)]
        self.lib.libusb_init.restype = ctypes.c_int
        self.lib.libusb_exit.argtypes = [ctypes.c_void_p]
        self.lib.libusb_open_device_with_vid_pid.argtypes = [
            ctypes.c_void_p, ctypes.c_uint16, ctypes.c_uint16
        ]
        self.lib.libusb_open_device_with_vid_pid.restype = ctypes.c_void_p
        self.lib.libusb_close.argtypes = [ctypes.c_void_p]
        self.lib.libusb_claim_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.lib.libusb_claim_interface.restype = ctypes.c_int
        self.lib.libusb_release_interface.argtypes = [ctypes.c_void_p, ctypes.c_int]
        self.lib.libusb_release_interface.restype = ctypes.c_int
        self.lib.libusb_control_transfer.argtypes = [
            ctypes.c_void_p,
            ctypes.c_uint8,
            ctypes.c_uint8,
            ctypes.c_uint16,
            ctypes.c_uint16,
            ctypes.c_char_p,
            ctypes.c_uint16,
            ctypes.c_uint,
        ]
        self.lib.libusb_control_transfer.restype = ctypes.c_int

        self.ctx = ctypes.c_void_p()
        rc = self.lib.libusb_init(ctypes.byref(self.ctx))
        if rc != 0:
            sys.exit(f"usbboot: libusb_init failed: {rc}")

    def open_maskrom(self, vid=VID_ROCKCHIP, pid=PID_PX30_MASKROM):
        handle = self.lib.libusb_open_device_with_vid_pid(self.ctx, vid, pid)
        if not handle:
            sys.exit(f"usbboot: no MaskROM device {vid:04x}:{pid:04x} found")
        rc = self.lib.libusb_claim_interface(handle, 0)
        if rc != 0:
            self.lib.libusb_close(handle)
            sys.exit(f"usbboot: claim interface 0 failed: {rc}")
        return handle

    def send_stage(self, handle, windex: int, payload: bytes, timeout_ms: int = 5000):
        crc = crc16_ccitt(payload)
        buf = payload + bytes([(crc >> 8) & 0xFF, crc & 0xFF])
        need_trailer = (len(buf) % 4096) == 0
        sent = 0
        while sent < len(buf):
            chunk = buf[sent : sent + 4096]
            rc = self.lib.libusb_control_transfer(
                handle, 0x40, 0x0C, 0x0000, windex, chunk, len(chunk), timeout_ms
            )
            if rc != len(chunk):
                return sent, rc
            sent += rc
        if need_trailer:
            rc = self.lib.libusb_control_transfer(
                handle, 0x40, 0x0C, 0x0000, windex, b"\x00", 1, timeout_ms
            )
            if rc != 1:
                return sent, rc
        return sent, 0

    def close(self, handle):
        self.lib.libusb_release_interface(handle, 0)
        self.lib.libusb_close(handle)
        self.lib.libusb_exit(self.ctx)


def main():
    root = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../../.."))
    default_bl31 = os.path.join(root, ".bootloader/build-r36s/bl31.elf")
    ap = argparse.ArgumentParser(description="Boot R36S/RK3326 over MaskROM USB")
    ap.add_argument(
        "--stock",
        default=os.path.expanduser("~/tmp/R36S/sdcard"),
        help="Stock SD card dump to extract DDR 471 blob from",
    )
    ap.add_argument(
        "--stage2",
        default=os.path.join(root, ".bootloader/build-r36s/u-boot-dtb.bin"),
        help="Raw AArch64 stage-2 payload for 0x0472 (default: u-boot-dtb.bin)",
    )
    ap.add_argument(
        "--bl31",
        default=default_bl31 if os.path.exists(default_bl31) else None,
        help="Optional open-source TF-A bl31.elf to boot before stage-2 (drops to EL2 + PSCI)",
    )
    ap.add_argument(
        "--no-bl31",
        action="store_true",
        help="Boot stage-2 directly at EL3 without BL31",
    )
    args = ap.parse_args()

    ddr = rc4_rk(extract_ddr_from_stock(args.stock))
    raw_stage2 = open(args.stage2, "rb").read()
    if args.bl31 and not args.no_bl31:
        raw_stage2 = wrap_with_bl31(args.bl31, raw_stage2)
    stage2 = rc4_rk(raw_stage2)
    print(f"471 (DDR, RC4):    {len(ddr)} bytes (crc16=0x{crc16_ccitt(ddr):04x})")
    print(f"472 (stage2, RC4): {len(stage2)} bytes (crc16=0x{crc16_ccitt(stage2):04x})")

    usb = LibUSB()
    handle = usb.open_maskrom()
    try:
        sent, rc = usb.send_stage(handle, 0x0471, ddr)
        if rc != 0:
            sys.exit(f"usbboot: 0x0471 failed after {sent} bytes (rc={rc})")
        print(f"0x0471 OK ({sent} bytes sent)")
        time.sleep(0.1)

        sent, rc = usb.send_stage(handle, 0x0472, stage2)
        if rc != 0:
            print(f"0x0472 ended after {sent}/{len(stage2)+2} bytes (rc={rc}; normal if stage2 reset USB immediately)")
        else:
            print(f"0x0472 OK ({sent} bytes sent)")
    finally:
        usb.close(handle)


if __name__ == "__main__":
    main()

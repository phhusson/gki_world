#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
#
# Direct Rockchip MaskROM (2207:330d) USB boot helper for R36S / RK3326.
#
# Sends stage-1 DDR init (extracted from stock idbloader.img, with offset 0
# restored from "RK33" to ARM64 `b +4`) via vendor control request 0x0471,
# then sends u-boot-dtb.bin (or any raw AArch64 stage-2 binary) directly into
# DRAM at 0x00000000 via 0x0472 — bypassing rkdeveloptool's RKBoot RC4 quirks.

import argparse
import ctypes
import ctypes.util
import os
import struct
import sys
import time


VID_ROCKCHIP = 0x2207
PID_PX30_MASKROM = 0x330D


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
    args = ap.parse_args()

    ddr = rc4_rk(extract_ddr_from_stock(args.stock))
    stage2 = rc4_rk(open(args.stage2, "rb").read())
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

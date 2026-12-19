#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Extract the 63,612-byte MT6765 CONSYS GPS DSP firmware from vendor libmnl.so.

Usage:
    extract-dsp-fw.py <path/to/libmnl.so> <out/mt6765_gps_dsp.bin>
"""

import hashlib
import struct
import sys

TAG = b"MT6765_DSP_0015_0134\x00"
HDR_MAGIC = bytes.fromhex("3e7c008004800c00")
FW_LEN = 0x7C3E * 2  # 63,612 bytes


def main() -> int:
    if len(sys.argv) != 3:
        sys.stderr.write(f"Usage: {sys.argv[0]} <libmnl.so> <out/mt6765_gps_dsp.bin>\n")
        return 1

    with open(sys.argv[1], "rb") as f:
        data = f.read()

    tag_off = data.find(TAG)
    if tag_off < 0:
        sys.stderr.write(f"ERROR: {TAG!r} not found in {sys.argv[1]}\n")
        return 1

    hdr_off = data.rfind(HDR_MAGIC, 0, tag_off)
    if hdr_off < 0:
        sys.stderr.write(f"ERROR: MT6765 DSP header not found before {tag_off:#x}\n")
        return 1

    wcnt = struct.unpack_from("<H", data, hdr_off)[0]
    fw_len = wcnt * 2
    if fw_len != FW_LEN:
        sys.stderr.write(f"ERROR: unexpected word count {wcnt:#x} ({fw_len} bytes)\n")
        return 1

    start = hdr_off + len(HDR_MAGIC)
    end = start + fw_len
    if end > len(data) or not data[start:end].endswith(TAG):
        sys.stderr.write("ERROR: extracted blob does not end with expected MT6765 tag\n")
        return 1

    blob = data[start:end]
    with open(sys.argv[2], "wb") as f:
        f.write(blob)

    digest = hashlib.sha256(blob).hexdigest()
    print(f"Wrote {sys.argv[2]} ({len(blob)} bytes, sha256={digest[:16]}...)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

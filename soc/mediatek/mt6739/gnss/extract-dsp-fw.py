#!/usr/bin/env python3
"""Extract the 61,440-byte MT6739 CONSYS GPS DSP firmware blob from vendor libmnl.so."""
import sys
import hashlib

MAGIC_SEG1 = bytes.fromhex("fb417bf3fb41cc82fb414981fb412981fb41b182fb41be82fb41d6ddfb41d6dd")
MAGIC_SEG2 = bytes.fromhex("9b00ae009b00ad00ab00ac00b2007b00")
SEG1_LEN = 60520
SEG2_LEN = 920

def main():
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <path/to/libmnl.so> <out/mt6739_gps_dsp.bin>")
        sys.exit(1)

    data = open(sys.argv[1], "rb").read()
    off1 = data.find(MAGIC_SEG1)
    if off1 < 0:
        sys.exit("ERROR: DSP firmware segment 1 signature not found in libmnl.so")

    # Segment 2 follows in .rodata; locate by signature or known relative offset
    off2 = data.find(MAGIC_SEG2, off1 + SEG1_LEN)
    if off2 < 0:
        off2 = 0x281a4f
        if off2 + SEG2_LEN > len(data):
            sys.exit("ERROR: DSP firmware segment 2 not found in libmnl.so")

    fw = data[off1:off1 + SEG1_LEN] + data[off2:off2 + SEG2_LEN]
    assert len(fw) == SEG1_LEN + SEG2_LEN == 61440
    open(sys.argv[2], "wb").write(fw)
    print(f"Wrote {sys.argv[2]} ({len(fw)} bytes, sha256={hashlib.sha256(fw).hexdigest()[:16]}...)")

if __name__ == "__main__":
    main()

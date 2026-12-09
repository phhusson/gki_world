#!/usr/bin/env python3
"""Convert a vendor <Key=Value> BCM47752 patch header to the driver's binary.

Usage: mkfirmware.py <bbd_patch_file_beyond.h> <output.bin>
"""
import os
import re
import struct
import sys


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    text = open(sys.argv[1], encoding="latin1").read()
    # The header is C string literals; concatenate and unescape them.
    blob_text = "".join(re.findall(r'"((?:\\.|[^"\\])*)"', text))
    blob_text = blob_text.encode("latin1").decode("unicode_escape")
    fields = {k.decode(): v.decode("ascii", "replace")
              for k, v in re.findall(rb"<(\w+)=([^>]*)>", blob_text.encode("latin1"))}
    blob = bytes.fromhex(re.sub(r"\s", "", fields["Blob"]))

    def num(s):
        return int(s, 16) if s.lower().startswith("0x") else int(s)

    hdr = struct.pack(
        "<IIIIIIIIIB3s32s32s",
        0x424D4342, 1,
        num(fields["AsicVersion"]),
        len(blob),
        num(fields["PatchAddress"]),
        num(fields["PatchLevel"]),
        num(fields["PostPatchLevel"]),
        num(fields["ChangeList"]),
        num(fields["Crc"]),
        ord(fields["Type"][0]),
        b"",
        fields.get("CustomerVersion", "").encode()[:32].ljust(32, b"\0"),
        fields["Name"].encode()[:32].ljust(32, b"\0"),
    )
    open(sys.argv[2], "wb").write(hdr + blob)
    print("wrote %s: %d bytes, asic %s" % (sys.argv[2], len(hdr) + len(blob),
                                           fields["AsicVersion"]))


if __name__ == "__main__":
    main()

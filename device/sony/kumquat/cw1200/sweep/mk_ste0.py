#!/usr/bin/env python3
"""Build an unsigned CW1200 Cut 2.2 STE0 spectrum-sweeper firmware image.

Patches wsm_22.bin at 0xFFF23C34 (called right after hardware/HIF init in
0xFFF23A88, before entering the ROM scheduler) with an 8-byte Thumb-1
trampoline jumping in ARM32 mode to sweep_fw.bin @ 0x0900C000, appends
board sdd_22.bin @ 0x0900C800, and updates the -sum32 STE0 checksum.
"""
import argparse
import struct


def build_ste0(wsm_path: str, sdd_path: str, code_path: str, out_path: str) -> None:
    orig = open(wsm_path, "rb").read()
    sdd = open(sdd_path, "rb").read()
    code = open(code_path, "rb").read()

    code += b"\x00" * ((4 - len(code) % 4) % 4)
    sdd += b"\x00" * ((4 - len(sdd) % 4) % 4)

    if orig[:4] != b"STE0":
        raise ValueError(f"{wsm_path}: missing STE0 magic")
    words = struct.unpack(f"<{len(orig) // 4}I", orig)
    if (sum(words) & 0xFFFFFFFF) != 0:
        raise ValueError(f"{wsm_path}: invalid STE0 checksum")

    off = 4
    segs = []
    entry = 0xFFF20000
    while off < len(orig) - 4:
        cmd = struct.unpack_from("<I", orig, off)[0]
        off += 4
        if cmd == 0:
            addr, length = struct.unpack_from("<II", orig, off)
            off += 8
            data = bytearray(orig[off:off + length])
            off += length
            segs.append((0, addr, data))
        elif cmd == 1:
            addr, val, length = struct.unpack_from("<III", orig, off)
            off += 12
            segs.append((1, addr, val, length))
        elif cmd == 2:
            length = struct.unpack_from("<I", orig, off)[0]
            off += 4
            data = orig[off:off + length]
            off += length
            segs.append((2, data))
        elif cmd == 4:
            entry = struct.unpack_from("<I", orig, off)[0]
            off += 4
            break
        else:
            raise ValueError(f"Unknown STE0 command {cmd}")

    # Patch segment 0 (0xFFF20000) at 0xFFF23C34 with Thumb-1 -> ARM32 trampoline:
    #   0xFFF23C34: 4800       ldr r0, [pc, #0]  ; loads 0x0900C000 from 0xFFF23C38
    #   0xFFF23C36: 4700       bx  r0            ; enters ARM32 sweep_entry()
    #   0xFFF23C38: 0900c000   .word 0x0900C000
    seg0 = segs[0]
    if seg0[0] != 0 or seg0[1] != 0xFFF20000:
        raise ValueError("Unexpected segment 0 base in wsm_22.bin")
    tramp_off = 0xFFF23C34 - 0xFFF20000
    tramp = struct.pack("<HHI", 0x4800, 0x4700, 0x0900C000)
    seg0[2][tramp_off:tramp_off + len(tramp)] = tramp

    if len(code) > 0x800:
        raise ValueError(f"sweep_fw.bin too large ({len(code)} B > 2048 B)")
    if len(sdd) > 0x400:
        raise ValueError(f"sdd_22.bin too large ({len(sdd)} B > 1024 B)")

    out = bytearray(b"STE0")
    for s in segs:
        if s[0] == 0:
            out += struct.pack("<III", 0, s[1], len(s[2])) + s[2]
        elif s[0] == 1:
            out += struct.pack("<IIII", 1, s[1], s[2], s[3])
        elif s[0] == 2:
            out += struct.pack("<II", 2, len(s[1])) + s[1]

    out += struct.pack("<III", 0, 0x0900C000, len(code)) + code
    out += struct.pack("<III", 0, 0x0900C800, len(sdd)) + sdd
    out += struct.pack("<II", 4, entry)

    w = struct.unpack(f"<{len(out) // 4}I", out)
    csum = (-sum(w)) & 0xFFFFFFFF
    out += struct.pack("<I", csum)

    wf = struct.unpack(f"<{len(out) // 4}I", out)
    assert (sum(wf) & 0xFFFFFFFF) == 0

    with open(out_path, "wb") as f:
        f.write(out)
    print(f"Built {out_path}: {len(out)} bytes "
          f"(code={len(code)} B @ 0x0900C000, sdd={len(sdd)} B @ 0x0900C800, csum={csum:#010x})")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--wsm", required=True, help="Path to stock CW1200 Cut 2.2 wsm_22.bin")
    ap.add_argument("--sdd", required=True, help="Path to board sdd_22.bin")
    ap.add_argument("--code", default="sweep_fw.bin", help="Path to compiled sweep_fw.bin")
    ap.add_argument("-o", "--out", default="cw1200_sweep.ste0", help="Output STE0 firmware path")
    args = ap.parse_args()
    build_ste0(args.wsm, args.sdd, args.code, args.out)


if __name__ == "__main__":
    main()

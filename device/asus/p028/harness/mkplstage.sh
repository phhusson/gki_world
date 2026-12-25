#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Wrap U-Boot's AArch64 u-boot-dtb.bin into an mtkclient preloader plstage
# payload for the MediaTek MT8163 (Asus P028).
#
# The MT8163 preloader (`usbdl_send_da`) enforces a 0x30000 (192 KiB) size
# limit and jumps to 0x40001000 in AArch32 Secure SVC mode with caches and
# MMU disabled.
#
# Layout of the output binary (loaded at 0x40001000):
#   0x0000..0x0fff  ARM32->AArch64 RMR trampoline (0x40001000)
#                   Writes 0x40002000 to MCUCFG MP0_MISC_CONFIG_BOOT_ADDR
#                   (0x10200038), sets RMR.AA64=1 then RMR.RR=1 to warm-reset
#                   CPU0 into AArch64 EL3 at 0x40002000.
#   0x1000..0x1fff  AArch64 LZ4 block decompressor stub (0x40002000)
#                   Decompresses the LZ4 stream at 0x40003000 -> 0x40200000
#                   (well above the payload, no overlap) and branches to
#                   0x40200000.  U-Boot is POSITION_INDEPENDENT and relocates
#                   itself to the top of the 512 MiB floor (~0x5ff00000).
#   0x2000..end     LZ4 block stream (raw, no frame header)
#   trailing 0x100  Zero padding (accounts for mtkclient send_da sig_len=0x100)
#
# Usage: mkplstage.sh <u-boot-dtb.bin> <output-plstage.bin>

set -eu

if [ $# -ne 2 ]; then
	echo "usage: $0 <u-boot-dtb.bin> <output-plstage.bin>" >&2
	exit 1
fi

INPUT=$1
OUTPUT=$2

[ -f "$INPUT" ] || {
	echo "mkplstage: missing input: $INPUT" >&2
	exit 1
}

TMPDIR=$(mktemp -d)
trap 'rm -rf "$TMPDIR"' EXIT

# 1. Compress u-boot-dtb.bin with a pure-Python LZ4 raw block compressor
#    and verify lossless decompression before embedding.
python3 - "$INPUT" "$TMPDIR/uboot.lz4" <<'PY'
import struct
import sys

def lz4_compress_block(src: bytes) -> bytes:
    n = len(src)
    if n == 0:
        return b""
    out = bytearray()
    ht = {}
    anchor = 0
    ip = 0
    limit = n - 12  # LZ4 last literals / match limit
    mf_limit = n - 5

    def emit_len(length: int):
        while length >= 255:
            out.append(255)
            length -= 255
        out.append(length)

    while ip < limit:
        key = src[ip:ip+4]
        ref = ht.get(key)
        ht[key] = ip
        if ref is not None and ip - ref < 65535 and src[ref:ref+4] == key:
            # Found a match!
            lit_len = ip - anchor
            match_len = 4
            while ip + match_len < mf_limit and src[ref + match_len] == src[ip + match_len]:
                match_len += 1
            tok_lit = 15 if lit_len >= 15 else lit_len
            tok_mat = 15 if (match_len - 4) >= 15 else (match_len - 4)
            out.append((tok_lit << 4) | tok_mat)
            if lit_len >= 15:
                emit_len(lit_len - 15)
            out.extend(src[anchor:ip])
            off = ip - ref
            out.append(off & 0xff)
            out.append((off >> 8) & 0xff)
            if match_len - 4 >= 15:
                emit_len(match_len - 4 - 15)
            ip += match_len
            anchor = ip
            if ip - 2 >= 0 and ip + 2 <= n:
                ht[src[ip-2:ip+2]] = ip - 2
        else:
            ip += 1

    # Last literals
    lit_len = n - anchor
    tok_lit = 15 if lit_len >= 15 else lit_len
    out.append(tok_lit << 4)
    if lit_len >= 15:
        emit_len(lit_len - 15)
    out.extend(src[anchor:n])
    return bytes(out)

def lz4_decompress_block(src: bytes, dst_len: int) -> bytes:
    dst = bytearray()
    ip = 0
    slen = len(src)
    while ip < slen:
        tok = src[ip]
        ip += 1
        lit = tok >> 4
        if lit == 15:
            while True:
                b = src[ip]
                ip += 1
                lit += b
                if b != 255:
                    break
        dst.extend(src[ip:ip+lit])
        ip += lit
        if ip >= slen:
            break
        off = src[ip] | (src[ip+1] << 8)
        ip += 2
        mlen = (tok & 0xf) + 4
        if mlen == 19:
            while True:
                b = src[ip]
                ip += 1
                mlen += b
                if b != 255:
                    break
        for _ in range(mlen):
            dst.append(dst[-off])
    assert len(dst) == dst_len, f"size mismatch: {len(dst)} != {dst_len}"
    return bytes(dst)

raw = open(sys.argv[1], "rb").read()
comp = lz4_compress_block(raw)
check = lz4_decompress_block(comp, len(raw))
assert check == raw, "LZ4 roundtrip mismatch!"
open(sys.argv[2], "wb").write(comp)
print(f"mkplstage: lz4 compressed {len(raw)} -> {len(comp)} bytes (verified)")
PY

COMP_SIZE=$(wc -c < "$TMPDIR/uboot.lz4")

# 2. Assemble tiny AArch64 LZ4 block decompressor stub linked at 0x40002000.
#    Decompresses [0x40003000, 0x40003000 + COMP_SIZE) -> 0x40200000
#    and branches to 0x40200000 (EL3, caches & MMU off).
cat > "$TMPDIR/stub.S" <<EOF
.section .text.start, "ax"
.globl _start
_start:
	// Save incoming args (unused, clean start)
	ldr	x0, =0x40003000		// src
	ldr	x1, =${COMP_SIZE}	// src_len
	add	x1, x0, x1		// src_end
	ldr	x2, =0x40200000		// dst

1:	cmp	x0, x1
	b.hs	done
	ldrb	w3, [x0], #1		// token
	lsr	w4, w3, #4		// lit_len
	cmp	w4, #15
	b.ne	2f
10:	ldrb	w5, [x0], #1
	add	w4, w4, w5
	cmp	w5, #255
	b.eq	10b
2:	cbz	w4, 3f
11:	ldrb	w5, [x0], #1
	strb	w5, [x2], #1
	subs	w4, w4, #1
	b.ne	11b
3:	cmp	x0, x1
	b.hs	done
	ldrb	w5, [x0], #1		// offset low
	ldrb	w6, [x0], #1		// offset high
	orr	w5, w5, w6, lsl #8	// offset (1..65535)
	sub	x6, x2, x5		// match src pointer
	and	w4, w3, #15		// match_len - 4
	add	w4, w4, #4
	cmp	w4, #19
	b.ne	4f
12:	ldrb	w5, [x0], #1
	add	w4, w4, w5
	cmp	w5, #255
	b.eq	12b
4:	ldrb	w5, [x6], #1		// byte-by-byte for overlapping matches
	strb	w5, [x2], #1
	subs	w4, w4, #1
	b.ne	4b
	b	1b

done:
	dsb	sy
	isb
	ldr	x0, =0x40200000
	br	x0
EOF

cat > "$TMPDIR/stub.ld" <<EOF
SECTIONS {
	. = 0x40002000;
	.text : { *(.text*) }
}
EOF

${CROSS_COMPILE:-aarch64-linux-gnu-}gcc -nostdlib -nostartfiles -ffreestanding \
	-Wl,-T,"$TMPDIR/stub.ld" -Wl,--build-id=none \
	"$TMPDIR/stub.S" -o "$TMPDIR/stub.elf"
${CROSS_COMPILE:-aarch64-linux-gnu-}objcopy -O binary -j .text "$TMPDIR/stub.elf" "$TMPDIR/stub.bin"

STUB_SIZE=$(wc -c < "$TMPDIR/stub.bin")
if [ "$STUB_SIZE" -gt 4096 ]; then
	echo "mkplstage: stub too large ($STUB_SIZE > 4096)" >&2
	exit 1
fi

# 3. Assemble final plstage binary:
#    0x0000..0x0fff  ARM32->AArch64 RMR trampoline (0x40001000)
#    0x1000..0x1fff  AArch64 LZ4 decompressor stub (0x40002000)
#    0x2000..        LZ4 stream (0x40003000)
#    trailing 0x100  Zero pad for send_da sig_len=0x100
python3 - "$TMPDIR/stub.bin" "$TMPDIR/uboot.lz4" "$OUTPUT" <<'PY'
import struct
import sys

stub_path, lz4_path, out_path = sys.argv[1], sys.argv[2], sys.argv[3]

ENTRY_ADDR = 0x40002000
BOOT_ADDR_REG = 0x10200038  # MT8163 MCUCFG MP0_MISC_CONFIG_BOOT_ADDR

# Exact ARM32->AArch64 warm-reset sequence verified against stock MT8163
# preloader jumparch64 (0x0020d5c4..0x0020d600):
trampoline_words = [
    0xe59f0038,  # 0x00: ldr r0, [pc, #0x38]  ; [0x40] = ENTRY_ADDR (0x40002000)
    0xe59f1038,  # 0x04: ldr r1, [pc, #0x38]  ; [0x44] = BOOT_ADDR_REG (0x10200038)
    0xe5810000,  # 0x08: str r0, [r1]         ; program RVBAR_EL3 for CPU0
    0xf57ff04f,  # 0x0c: dsb sy
    0xee1c0f50,  # 0x10: mrc p15, 0, r0, c12, c0, 2  ; read RMR
    0xe3800001,  # 0x14: orr r0, r0, #1              ; RMR.AA64 = 1
    0xee0c0f50,  # 0x18: mcr p15, 0, r0, c12, c0, 2  ; write RMR
    0xf57ff04f,  # 0x1c: dsb sy
    0xf57ff06f,  # 0x20: isb sy
    0xee1c0f50,  # 0x24: mrc p15, 0, r0, c12, c0, 2  ; read RMR
    0xe3800002,  # 0x28: orr r0, r0, #2              ; RMR.RR = 1 (warm reset)
    0xee0c0f50,  # 0x2c: mcr p15, 0, r0, c12, c0, 2  ; write RMR
    0xf57ff04f,  # 0x30: dsb sy
    0xf57ff06f,  # 0x34: isb sy
    0xe320f003,  # 0x38: wfi
    0xeafffffd,  # 0x3c: b 0x38
    ENTRY_ADDR,     # 0x40: AArch64 LZ4 stub entry
    BOOT_ADDR_REG,  # 0x44: MP0_MISC_CONFIG_BOOT_ADDR
]

header = bytearray(0x1000)
for i, word in enumerate(trampoline_words):
    struct.pack_into("<I", header, i * 4, word)

stub = open(stub_path, "rb").read()
assert len(stub) <= 0x1000
stub_block = stub + b"\x00" * (0x1000 - len(stub))

lz4_data = open(lz4_path, "rb").read()
pad = (-len(lz4_data)) & 3
out = bytes(header) + stub_block + lz4_data + (b"\x00" * (pad + 0x100))

with open(out_path, "wb") as f:
    f.write(out)

print(f"mkplstage: wrote {out_path} ({len(out)} bytes / 0x{len(out):x}, stub {len(stub)} bytes, lz4 {len(lz4_data)} bytes)")
if len(out) > 0x30000:
    print(f"mkplstage: ERROR: output exceeds MT8163 preloader send_da limit (0x30000 = 196608 bytes)!", file=sys.stderr)
    sys.exit(1)
PY

#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Assemble a bootable R36S (Rockchip RK3326) microSD image carrying gki_world's
# 2ndstage U-Boot alongside stock DDR/miniloader (idbloader.img) and upstream
# open-source TF-A BL31 (trust.img, no proprietary TEE).
#
# Layout (matches the stock R36S SD card contract):
#   sectors     0..33     Protective MBR + Primary GPT
#   sector         64     idbloader.img (stock DDR init + Rockchip miniloader)
#   sector      16384     uboot.img     (4x 1 MiB gki_world 2ndstage LOADER)
#   sector      24576     trust.img     (2x 2 MiB OSS TF-A BL31, no OP-TEE)
#   sector      32768..   GPT part 1    ("boot", FAT32 GKIWBOOT, /2ndstage/)
#   (optional)            GPT part 2    ("rootfs", ext4 gkiw-root)
#
# Usage:
#   mksdcard.sh [--stock <stock-sdcard.img>] [--uboot <uboot.img>]
#               [--bl31 <bl31.elf>] [--out <sdcard.img>] [--size-mb <MiB>]
#               [--boot-mb <MiB>] [--root-mb <MiB>]
#               [--kernel <Image|Image.gz>] [--dtb <dtb>] [--cmdline <str>]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
STOCK=${STOCK:-$HOME/tmp/R36S/sdcard}
UBOOT=${UBOOT:-$ROOT/.bootloader/build-r36s/gkiw-2ndstage-r36s-uboot.img}
BL31=${BL31:-$ROOT/.bootloader/build-r36s/bl31.elf}
OUT=${OUT:-$ROOT/.bootloader/out/noname-r36s/r36s-2ndstage-sdcard.img}
SIZE_MB=${SIZE_MB:-}
BOOT_MB=${BOOT_MB:-}
ROOT_MB=${ROOT_MB:-0}
KERNEL=${KERNEL:-}
DTB=${DTB:-}
CMDLINE=${CMDLINE:-}

while [ $# -gt 0 ]; do
	case "$1" in
	--stock) STOCK=$2; shift 2 ;;
	--uboot) UBOOT=$2; shift 2 ;;
	--bl31) BL31=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	--size-mb) SIZE_MB=$2; shift 2 ;;
	--boot-mb) BOOT_MB=$2; shift 2 ;;
	--root-mb) ROOT_MB=$2; shift 2 ;;
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) DTB=$2; shift 2 ;;
	--cmdline) CMDLINE=$2; shift 2 ;;
	-h|--help)
		sed -n '2,22p' "$0"
		exit 0
		;;
	*) echo "mksdcard.sh: unknown option: $1" >&2; exit 1 ;;
	esac
done

[ -f "$STOCK" ] || { echo "mksdcard.sh: missing stock dump: $STOCK" >&2; exit 1; }
[ -f "$UBOOT" ] || { echo "mksdcard.sh: missing 2ndstage uboot.img: $UBOOT" >&2; exit 1; }
[ -z "$KERNEL" ] || [ -f "$KERNEL" ] || { echo "mksdcard.sh: missing kernel: $KERNEL" >&2; exit 1; }
[ -z "$DTB" ] || [ -f "$DTB" ] || { echo "mksdcard.sh: missing dtb: $DTB" >&2; exit 1; }

mkdir -p "$(dirname "$OUT")"

FAT_TMP=$(mktemp)
EXT4_TMP=""
KERNEL_TMP=""
CMDLINE_TMP=""
cleanup() {
	rm -f "$FAT_TMP" ${EXT4_TMP:+"$EXT4_TMP"} ${KERNEL_TMP:+"$KERNEL_TMP"} ${CMDLINE_TMP:+"$CMDLINE_TMP"}
}
trap cleanup EXIT

# Partition 1 starts at sector 32768 (16 MiB).
PART1_START=32768
if [ "$ROOT_MB" -gt 0 ]; then
	BOOT_MB=${BOOT_MB:-256}
	MIN_SIZE_MB=$((16 + BOOT_MB + ROOT_MB + 2))
	SIZE_MB=${SIZE_MB:-$MIN_SIZE_MB}
	[ "$SIZE_MB" -ge "$MIN_SIZE_MB" ] || {
		echo "mksdcard.sh: --size-mb ($SIZE_MB) < required ($MIN_SIZE_MB MiB)" >&2
		exit 1
	}
	TOTAL_SECTORS=$((SIZE_MB * 1024 * 1024 / 512))
	PART1_SECTORS=$((BOOT_MB * 1024 * 1024 / 512))
	PART1_END=$((PART1_START + PART1_SECTORS - 1))
	PART2_START=$((PART1_END + 1))
	PART2_END=$((TOTAL_SECTORS - 35))
	PART2_SECTORS=$((PART2_END - PART2_START + 1))
else
	if [ -n "$BOOT_MB" ] && [ -z "$SIZE_MB" ]; then
		SIZE_MB=$((16 + BOOT_MB + 2))
	fi
	SIZE_MB=${SIZE_MB:-96}
	TOTAL_SECTORS=$((SIZE_MB * 1024 * 1024 / 512))
	PART1_END=$((TOTAL_SECTORS - 35))
	PART1_SECTORS=$((PART1_END - PART1_START + 1))
	PART2_START=0
	PART2_END=0
	PART2_SECTORS=0
fi

truncate -s "$((PART1_SECTORS * 512))" "$FAT_TMP"
mkfs.vfat -F 32 -n GKIWBOOT "$FAT_TMP" >/dev/null

if [ -n "$KERNEL" ] || [ -n "$DTB" ] || [ -n "$CMDLINE" ]; then
	command -v mcopy >/dev/null 2>&1 || {
		echo "mksdcard.sh: mtools (mmd/mcopy) required when populating /2ndstage/" >&2
		exit 1
	}
	mmd -i "$FAT_TMP" ::/2ndstage
	if [ -n "$KERNEL" ]; then
		case "$KERNEL" in
		*.gz)
			mcopy -i "$FAT_TMP" "$KERNEL" ::/2ndstage/Image.gz
			;;
		*)
			KERNEL_TMP=$(mktemp)
			gzip -9 -c "$KERNEL" > "$KERNEL_TMP"
			mcopy -i "$FAT_TMP" "$KERNEL_TMP" ::/2ndstage/Image.gz
			;;
		esac
	fi
	if [ -n "$DTB" ]; then
		mmd -i "$FAT_TMP" ::/2ndstage/dtbs
		mmd -i "$FAT_TMP" ::/2ndstage/dtbs/rockchip
		mcopy -i "$FAT_TMP" "$DTB" ::/2ndstage/dtbs/rockchip/rk3326-gkiw-r36s.dtb
	fi
	if [ -n "$CMDLINE" ]; then
		CMDLINE_TMP=$(mktemp)
		printf '%s\n' "$CMDLINE" > "$CMDLINE_TMP"
		mcopy -i "$FAT_TMP" "$CMDLINE_TMP" ::/2ndstage/cmdline
	fi
fi

if [ "$PART2_SECTORS" -gt 0 ]; then
	EXT4_TMP=$(mktemp)
	truncate -s "$((PART2_SECTORS * 512))" "$EXT4_TMP"
	mkfs.ext4 -q -F -L gkiw-root "$EXT4_TMP"
fi

python3 - "$STOCK" "$UBOOT" "$BL31" "$FAT_TMP" "${EXT4_TMP:-}" "$OUT" \
	"$TOTAL_SECTORS" "$PART1_START" "$PART1_END" "$PART2_START" "$PART2_END" <<'PY'
import hashlib
import os
import struct
import sys
import uuid
import zlib

stock_path, uboot_path, bl31_path, fat_path, ext4_path, out_path = sys.argv[1:7]
total_sectors = int(sys.argv[7])
part1_start = int(sys.argv[8])
part1_end = int(sys.argv[9])
part2_start = int(sys.argv[10])
part2_end = int(sys.argv[11])

def rc4_rk(data):
    key = bytes([0x7c,0x4e,0x03,0x04,0x55,0x05,0x09,0x07,0x2d,0x2c,0x7b,0x38,0x17,0x0d,0x17,0x11])
    S = list(range(256))
    j = 0
    for i in range(256):
        j = (j + S[i] + key[i % 16]) & 255
        S[i], S[j] = S[j], S[i]
    i = j = 0
    out = bytearray(len(data))
    for k, b in enumerate(data):
        i = (i + 1) & 255
        j = (j + S[i]) & 255
        S[i], S[j] = S[j], S[i]
        out[k] = b ^ S[(S[i] + S[j]) & 255]
    return bytes(out)

def rk_crc32(data):
    table = []
    for i in range(256):
        c = i << 24
        for _ in range(8):
            c = (((c << 1) ^ 0x04C10DB7) & 0xFFFFFFFF) if (c & 0x80000000) else ((c << 1) & 0xFFFFFFFF)
        table.append(c)
    crc = 0
    for b in data:
        crc = ((crc << 8) ^ table[((crc >> 24) ^ b) & 0xFF]) & 0xFFFFFFFF
    return crc

def rk_jshash(data):
    h = 0x47C6A7E6
    for b in data:
        h ^= ((h << 5) + b + (h >> 2)) & 0xFFFFFFFF
    return h

def pack_oss_trust_img(bl31_elf: str) -> bytes:
    """Pack an upstream TF-A bl31.elf into Rockchip's BL3X trust.img format (2x 2 MiB slots, no BL32/OP-TEE)."""
    raw = open(bl31_elf, "rb").read()
    if raw[:4] != b"\x7fELF" or raw[4] != 2 or raw[5] != 1:
        sys.exit(f"mksdcard: {bl31_elf} is not an ELF64 little-endian binary")
    _, e_phoff = struct.unpack_from("<QQ", raw, 24)
    e_phentsize, e_phnum = struct.unpack_from("<HH", raw, 54)
    comps = []
    for i in range(e_phnum):
        p_type, _, p_offset, _, p_paddr, p_filesz, _, _ = struct.unpack_from(
            "<IIQQQQQQ", raw, e_phoff + i * e_phentsize
        )
        if p_type == 1 and p_filesz > 0:
            seg = raw[p_offset : p_offset + p_filesz]
            padded = seg.ljust(((len(seg) + 511) // 512) * 512, b"\x00")
            comps.append((p_paddr, padded))
    if not comps or len(comps) > 11:
        sys.exit(f"mksdcard: unexpected PT_LOAD count ({len(comps)}) in {bl31_elf}")

    slot = bytearray(2 * 1024 * 1024)
    struct.pack_into("<4sIII", slot, 0, b"BL3X", 0x100, 0x33, (len(comps) << 16) | 0x0110)

    off_sec = 4
    for idx, (load_addr, padded) in enumerate(comps):
        sz_sec = len(padded) // 512
        sha = hashlib.sha256(padded).digest()
        slot[0x320 + idx * 48 : 0x320 + idx * 48 + 32] = sha
        struct.pack_into("<II", slot, 0x320 + idx * 48 + 32, load_addr & 0xFFFFFFFF, sz_sec)
        struct.pack_into("<4sIII", slot, 0x540 + idx * 16, b"BL31", off_sec, sz_sec, 0)
        slot[off_sec * 512 : (off_sec + sz_sec) * 512] = padded
        off_sec += sz_sec

    if off_sec * 512 > len(slot):
        sys.exit("mksdcard: BL31 exceeds 2 MiB trust.img slot")
    return bytes(slot) + bytes(slot)


# 1. Extract idbloader.img from stock dump, and pack OSS TF-A BL31 trust.img.
with open(stock_path, "rb") as sf:
    sf.seek(64 * 512)
    idb_sec0 = rc4_rk(sf.read(512))
    magic, = struct.unpack_from("<I", idb_sec0, 0)
    if magic != 0x0FF0AA55:
        sys.exit(f"mksdcard: invalid Rockchip IDB magic in {stock_path}: 0x{magic:08x}")
    init_size, init_boot_size = struct.unpack_from("<HH", idb_sec0, 506)
    idb_bytes = (4 + init_boot_size) * 512
    if 64 * 512 + idb_bytes > 16384 * 512:
        sys.exit(f"mksdcard: idbloader ({idb_bytes} B) overlaps uboot at sector 16384")
    sf.seek(64 * 512)
    idbloader = sf.read(idb_bytes)

if os.path.isfile(bl31_path):
    trust = pack_oss_trust_img(bl31_path)
    trust_desc = f"OSS TF-A BL31 ({os.path.basename(bl31_path)}, no OP-TEE)"
else:
    with open(stock_path, "rb") as sf:
        sf.seek(24576 * 512)
        trust = sf.read(4 * 1024 * 1024)
    if trust[:4] != b"BL3X":
        sys.exit(f"mksdcard: invalid BL3X trust.img magic in {stock_path}: {trust[:4]!r}")
    trust_desc = "stock trust.img"

# 2. Load and verify our 2ndstage uboot.img (Rockchip LOADER format).
uboot = open(uboot_path, "rb").read()
if len(uboot) > 4 * 1024 * 1024:
    sys.exit(f"mksdcard: uboot.img ({len(uboot)} B) exceeds 4 MiB slot")
l_magic, l_ver, l_r0, l_load, l_size, l_crc, l_hlen = struct.unpack_from("<8sIIIIII", uboot, 0)
if l_magic != b"LOADER  " or l_hlen != 32:
    sys.exit(f"mksdcard: invalid LOADER header in {uboot_path}")
payload = uboot[2048:2048 + l_size]
exp_sha = hashlib.sha256(payload + struct.pack("<III", l_load, l_size, l_hlen)).digest()
if uboot[32:64] != exp_sha:
    sys.exit("mksdcard: uboot.img SHA-256 verification failed")
if rk_crc32(payload) != l_crc:
    sys.exit("mksdcard: uboot.img rk_crc32 verification failed")
if struct.unpack_from("<I", uboot, 64)[0] != rk_jshash(payload):
    sys.exit("mksdcard: uboot.img js_hash verification failed")

# 3. Build Protective MBR + Primary/Backup GPT.
mbr = bytearray(512)
mbr_sectors = min(total_sectors - 1, 0xFFFFFFFF)
struct.pack_into("<BBBBBBBBII", mbr, 446, 0x00, 0x00, 0x02, 0x00, 0xEE, 0xFF, 0xFF, 0xFF, 1, mbr_sectors)
struct.pack_into("<H", mbr, 510, 0xAA55)

disk_guid = uuid.UUID("a1b2c3d4-e5f6-4701-89ab-012345678900").bytes_le
part1_type = uuid.UUID("EBD0A0A2-B9E5-4433-87C0-68B6B72699C7").bytes_le  # Microsoft Basic Data
part1_guid = uuid.UUID("a1b2c3d4-e5f6-4701-89ab-012345678901").bytes_le
part2_type = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le  # Linux filesystem
part2_guid = uuid.UUID("a1b2c3d4-e5f6-4701-89ab-012345678902").bytes_le

part_entries = bytearray(128 * 128)
pname1 = "boot".encode("utf-16le").ljust(72, b"\x00")
struct.pack_into("<16s16sQQQ72s", part_entries, 0, part1_type, part1_guid, part1_start, part1_end, 0, pname1)
if part2_start and part2_end:
    pname2 = "rootfs".encode("utf-16le").ljust(72, b"\x00")
    struct.pack_into("<16s16sQQQ72s", part_entries, 128, part2_type, part2_guid, part2_start, part2_end, 0, pname2)
entries_crc = zlib.crc32(part_entries) & 0xFFFFFFFF

def make_gpt_hdr(cur_lba, bak_lba, part_lba):
    hdr = bytearray(92)
    struct.pack_into(
        "<8sIIIIQQQQ16sQIII",
        hdr,
        0,
        b"EFI PART",
        0x00010000,
        92,
        0,
        0,
        cur_lba,
        bak_lba,
        34,
        total_sectors - 34,
        disk_guid,
        part_lba,
        128,
        128,
        entries_crc,
    )
    crc = zlib.crc32(hdr) & 0xFFFFFFFF
    struct.pack_into("<I", hdr, 16, crc)
    return bytes(hdr).ljust(512, b"\x00")

pri_gpt = make_gpt_hdr(1, total_sectors - 1, 2)
bak_gpt = make_gpt_hdr(total_sectors - 1, 1, total_sectors - 33)

# 4. Assemble the complete SD card image.
with open(out_path, "wb") as out:
    out.truncate(total_sectors * 512)
    out.seek(0)
    out.write(mbr)
    out.seek(1 * 512)
    out.write(pri_gpt)
    out.seek(2 * 512)
    out.write(part_entries)
    out.seek(64 * 512)
    out.write(idbloader)
    out.seek(16384 * 512)
    out.write(uboot)
    out.seek(24576 * 512)
    out.write(trust)
    out.seek(part1_start * 512)
    with open(fat_path, "rb") as ff:
        while chunk := ff.read(1 << 20):
            out.write(chunk)
    if ext4_path and part2_start:
        out.seek(part2_start * 512)
        with open(ext4_path, "rb") as ef:
            while chunk := ef.read(1 << 20):
                out.write(chunk)
    out.seek((total_sectors - 33) * 512)
    out.write(part_entries)
    out.seek((total_sectors - 1) * 512)
    out.write(bak_gpt)

print(f"idbloader: {len(idbloader)} B @ sector 64 (0x8000)")
print(f"uboot.img: {len(uboot)} B (payload {l_size} B @ 0x{l_load:08x}) @ sector 16384 (0x800000)")
print(f"trust.img: {len(trust)} B ({trust_desc}) @ sector 24576 (0xc00000)")
print(f"boot FAT32: {(part1_end - part1_start + 1) * 512 // (1024*1024)} MiB @ sector {part1_start}..{part1_end}")
if part2_start and part2_end:
    print(f"rootfs ext4: {(part2_end - part2_start + 1) * 512 // (1024*1024)} MiB @ sector {part2_start}..{part2_end}")
print(f"built SD card image: {out_path} ({total_sectors * 512 // (1024*1024)} MiB)")
PY

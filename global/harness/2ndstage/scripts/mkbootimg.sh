#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Wrap a U-Boot payload in an Android boot image that the stock first stage can
# chainload.
#
# With GKIW_BOOTIMG_HEADER_SIZE non-zero the kernel is:
#
#   0x0000 .. 0x0fff   ARM64 Linux Image header (code0 branches to 0x1000)
#   0x1000 ..          u-boot-dtb.bin, linked at GKIW_BOOTIMG_BASE +
#                      GKIW_BOOTIMG_KERNEL_OFFSET + 0x1000
#
# The first stage loads the image at base + kernel offset and executes the
# header, which branches to the U-Boot payload. `booti` sees a normal ARM64
# Image and does not relocate it because flags bit 3 is set.
#
# MTK LK expects the kernel at 0x40080000 (base 0x40078000 + offset 0x8000),
# a bootopt cmdline to select 64-bit mode, and an Image.gz kernel. Those are
# selected through the environment variables below.
#
# Usage: mkbootimg.sh <payload> <output.img> [dtb]

set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PAYLOAD=$1
OUTPUT=$2
DTB=${3:-}

[ -f "$PAYLOAD" ] || {
	echo "mkbootimg: missing payload: $PAYLOAD" >&2
	exit 1
}

KERNEL=$(mktemp)
KERNEL_IMAGE=$KERNEL
RAMDISK=$(mktemp)
trap 'rm -f "$KERNEL" "$KERNEL".gz "$RAMDISK"' EXIT

: "${GKIW_BOOTIMG_FORMAT:=android}"
: "${GKIW_BOOTIMG_HEADER_SIZE:=0x1000}"
: "${GKIW_BOOTIMG_IMAGE_TEXT_OFFSET:=0}"
: "${GKIW_BOOTIMG_IMAGE_FLAGS:=0x8}"
: "${GKIW_BOOTIMG_PAGESIZE:=2048}"
: "${GKIW_BOOTIMG_BASE:=0x01000000}"
: "${GKIW_BOOTIMG_HEADER_VERSION:=0}"
: "${GKIW_BOOTIMG_KERNEL_OFFSET:=0x0}"
: "${GKIW_BOOTIMG_OS_VERSION:=}"
: "${GKIW_BOOTIMG_OS_PATCH_LEVEL:=}"
: "${GKIW_BOOTIMG_COMPRESS:=none}"
: "${GKIW_BOOTIMG_DUMMY_RAMDISK:=0}"
: "${GKIW_BOOTIMG_DUMMY_RAMDISK_SIZE:=0}"
: "${GKIW_BOOTIMG_KERNEL_PAD_SIZE:=0}"
: "${GKIW_BOOTIMG_IMAGE_PAD_SIZE:=0}"
: "${GKIW_BOOTIMG_APPEND_DTB:=0}"
: "${GKIW_BOOTIMG_TRAILER:=}"
export GKIW_BOOTIMG_HEADER_SIZE
export GKIW_BOOTIMG_IMAGE_TEXT_OFFSET
export GKIW_BOOTIMG_IMAGE_FLAGS

python3 - "$PAYLOAD" "$KERNEL" <<'PY'
import os
import struct
import sys

payload_path, kernel_path = sys.argv[1], sys.argv[2]
header_size = int(os.environ["GKIW_BOOTIMG_HEADER_SIZE"], 0)
text_offset = int(os.environ.get("GKIW_BOOTIMG_IMAGE_TEXT_OFFSET", "0"), 0)
flags = int(os.environ.get("GKIW_BOOTIMG_IMAGE_FLAGS", "0x8"), 0)
payload_size = os.path.getsize(payload_path)
image_size = header_size + payload_size

if header_size:
    # code0 branches to the payload at header_size.
    code0 = 0x14000000 | (header_size // 4)

    header = bytearray(header_size)
    # code0, code1 (nop), text_offset, image_size, flags (bit 3: do not
    # relocate by default), res2, res3, res4, magic ("ARM\x64"), res5.
    struct.pack_into(
        "<IIQQQQQQII",
        header,
        0,
        code0,
        0xD503201F,
        text_offset,
        image_size,
        flags,
        0,
        0,
        0,
        0x644D5241,
        0,
    )
else:
    # Raw payload for a first stage that loads and jumps to it itself.
    header = b""

with open(kernel_path, "wb") as out:
    out.write(header)
    with open(payload_path, "rb") as payload:
        while chunk := payload.read(1 << 20):
            out.write(chunk)
PY

if [ "$GKIW_BOOTIMG_COMPRESS" = "gzip" ]; then
	if ! command -v gzip >/dev/null 2>&1; then
		echo "mkbootimg: gzip not found" >&2
		exit 1
	fi
	gzip -n -9 -c "$KERNEL" > "$KERNEL.gz"
	KERNEL_IMAGE=$KERNEL.gz
elif [ "$GKIW_BOOTIMG_COMPRESS" != "none" ]; then
	echo "mkbootimg: unknown compression: $GKIW_BOOTIMG_COMPRESS" >&2
	exit 1
fi

if [ "$GKIW_BOOTIMG_KERNEL_PAD_SIZE" != "0" ]; then
	CUR=$(wc -c < "$KERNEL_IMAGE")
	PAD=$((GKIW_BOOTIMG_KERNEL_PAD_SIZE))
	if [ "$CUR" -lt "$PAD" ]; then
		truncate -s "$PAD" "$KERNEL_IMAGE"
	fi
fi

if [ "$GKIW_BOOTIMG_APPEND_DTB" = "1" ]; then
	[ -n "$DTB" ] && [ -f "$DTB" ] || {
		echo "mkbootimg: missing appended DTB" >&2
		exit 1
	}
	# Stock Image.gz carries the DTB after the gzip stream; LK expects
	# to find and pass it.  Append U-Boot's own DTB as the payload DTB.
	cat "$DTB" >> "$KERNEL_IMAGE"
fi

if [ -n "${GKIW_BOOTIMG_RAMDISK:-}" ]; then
	[ -f "$GKIW_BOOTIMG_RAMDISK" ] || {
		echo "mkbootimg: missing ramdisk: $GKIW_BOOTIMG_RAMDISK" >&2
		exit 1
	}
	cp "$GKIW_BOOTIMG_RAMDISK" "$RAMDISK"
elif [ "$GKIW_BOOTIMG_DUMMY_RAMDISK" = "1" ]; then
	# Some LK versions reject a boot image with a zero-size ramdisk, or
	# compute a zero ramdisk address from it.  A minimal gzip cpio archive
	# keeps the section valid without affecting the 2ndstage payload.
	python3 - "$RAMDISK" <<'PYGEN'
import gzip
import sys

fields = [0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 11, 0]
header = b"070701" + b"".join(b"%08x" % f for f in fields)
body = header + b"TRAILER!!!\0"
body += b"\0" * ((4 - len(body) % 4) % 4)

with open(sys.argv[1], "wb") as out:
    out.write(gzip.compress(body, compresslevel=9, mtime=0))
PYGEN
	if [ "$GKIW_BOOTIMG_DUMMY_RAMDISK_SIZE" != "0" ]; then
		truncate -s "$((GKIW_BOOTIMG_DUMMY_RAMDISK_SIZE))" "$RAMDISK"
	fi
else
	: > "$RAMDISK"
fi

if [ "$GKIW_BOOTIMG_FORMAT" = "sony-elf" ]; then
	# Sony S1Boot (2012-2013 Xperia, e.g. NovaThor U8500 Rio Grande)
	# requires an ELF32 boot image rather than an ANDROID! boot image:
	#   PH[0]: PT_LOAD  kernel  @ base + kernel_offset   (flags 0)
	#   PH[1]: PT_LOAD  ramdisk @ base + ramdisk_offset  (flags 0x80000000)
	#   PH[2]: PT_NOTE  cmdline @ 0                      (flags 0x20000000)
	GKIW_BOOTIMG_BASE="$GKIW_BOOTIMG_BASE" \
	GKIW_BOOTIMG_KERNEL_OFFSET="$GKIW_BOOTIMG_KERNEL_OFFSET" \
	GKIW_BOOTIMG_RAMDISK_OFFSET="${GKIW_BOOTIMG_RAMDISK_OFFSET:-0x01000000}" \
	GKIW_BOOTIMG_CMDLINE="${GKIW_BOOTIMG_CMDLINE:-}" \
	python3 - "$KERNEL_IMAGE" "$RAMDISK" "$OUTPUT" <<'PYELF'
import os
import struct
import sys

kernel_path, ramdisk_path, output_path = sys.argv[1], sys.argv[2], sys.argv[3]
base = int(os.environ.get("GKIW_BOOTIMG_BASE", "0"), 0)
kernel_addr = base + int(os.environ.get("GKIW_BOOTIMG_KERNEL_OFFSET", "0x8000"), 0)
ramdisk_addr = base + int(os.environ.get("GKIW_BOOTIMG_RAMDISK_OFFSET", "0x01000000"), 0)
cmdline = os.environ.get("GKIW_BOOTIMG_CMDLINE", "").encode("ascii")

kernel = open(kernel_path, "rb").read()
ramdisk = open(ramdisk_path, "rb").read()

# (p_type, addr, flags, data)
segments = [(1, kernel_addr, 0x00000000, kernel)]
if ramdisk:
    segments.append((1, ramdisk_addr, 0x80000000, ramdisk))
if cmdline:
    segments.append((4, 0x00000000, 0x20000000, cmdline))

header_size = 0x1000
ehdr = struct.pack(
    "<16sHHIIIIIHHHHHH",
    b"\x7fELF\x01\x01\x01\x61" + b"\x00" * 8,  # ELF32, LE, v1, ARM OS/ABI
    2,            # ET_EXEC
    40,           # EM_ARM
    1,            # EV_CURRENT
    kernel_addr,  # e_entry
    52,           # e_phoff
    0,            # e_shoff
    0,            # e_flags
    52,           # e_ehsize
    32,           # e_phentsize
    len(segments),
    0,            # e_shentsize
    0,            # e_shnum
    0,            # e_shstrndx
)

phdrs = bytearray()
offset = header_size
for p_type, addr, flags, data in segments:
    size = len(data)
    phdrs.extend(struct.pack(
        "<IIIIIIII",
        p_type,
        offset,
        addr,
        addr,
        size,
        size,
        flags,
        0,
    ))
    offset += size

hdr = ehdr + phdrs
if len(hdr) > header_size:
    sys.exit("mkbootimg: ELF headers exceed 4096 bytes")

with open(output_path, "wb") as out:
    out.write(hdr)
    out.write(b"\x00" * (header_size - len(hdr)))
    for _, _, _, data in segments:
        out.write(data)
PYELF
	if [ "$GKIW_BOOTIMG_IMAGE_PAD_SIZE" != "0" ]; then
		PAD=$((GKIW_BOOTIMG_IMAGE_PAD_SIZE))
		CUR=$(wc -c < "$OUTPUT")
		if [ "$CUR" -gt "$PAD" ]; then
			echo "mkbootimg: image is $CUR bytes, larger than pad size $PAD" >&2
			exit 1
		fi
		truncate -s "$PAD" "$OUTPUT"
	fi
	echo "built: $OUTPUT"
	exit 0
elif [ "$GKIW_BOOTIMG_FORMAT" = "rockchip-loader" ]; then
	# Rockchip miniloader (idbloader.img + trust.img) loads uboot.img as a
	# 2048-byte `LOADER  ` second_loader_hdr followed by the raw U-Boot
	# payload at loader_load_addr (typically 0x00200000).  Verify-checked
	# fields: Rockchip MSB-first CRC32 (poly 0x04c10db7, init 0),
	# SHA-256(payload || load_addr || size || hash_len), and JS hash
	# (init 0x47c6a7e6) at header offset 64.  The 1 MiB slot is repeated
	# 4 times (4 MiB total) to match Rockchip's redundant uboot partition.
	GKIW_BOOTIMG_BASE="$GKIW_BOOTIMG_BASE" \
	GKIW_BOOTIMG_KERNEL_OFFSET="${GKIW_BOOTIMG_KERNEL_OFFSET:-0x0}" \
	python3 - "$KERNEL_IMAGE" "$OUTPUT" <<'PYRK'
import hashlib
import os
import struct
import sys

payload_path, output_path = sys.argv[1], sys.argv[2]
load_addr = (
    int(os.environ.get("GKIW_BOOTIMG_BASE", "0x00200000"), 0)
    + int(os.environ.get("GKIW_BOOTIMG_KERNEL_OFFSET", "0"), 0)
)
payload = open(payload_path, "rb").read()
size = len(payload)

slot_size = 0x100000  # 1 MiB per redundant copy
hdr_size = 2048
if hdr_size + size > slot_size:
    sys.exit(
        f"mkbootimg: rockchip-loader payload ({size} B) exceeds 1 MiB slot"
    )

# Rockchip MSB-first CRC32 (polynomial 0x04c10db7, init 0)
crc_table = []
for i in range(256):
    c = i << 24
    for _ in range(8):
        c = (((c << 1) ^ 0x04C10DB7) & 0xFFFFFFFF) if (c & 0x80000000) else ((c << 1) & 0xFFFFFFFF)
    crc_table.append(c)

crc = 0
for b in payload:
    crc = ((crc << 8) ^ crc_table[((crc >> 24) ^ b) & 0xFF]) & 0xFFFFFFFF

hash_len = 32
sha256 = hashlib.sha256(
    payload + struct.pack("<III", load_addr, size, hash_len)
).digest()

js_hash = 0x47C6A7E6
for b in payload:
    js_hash ^= ((js_hash << 5) + b + (js_hash >> 2)) & 0xFFFFFFFF

hdr = bytearray(hdr_size)
struct.pack_into(
    "<8sIIIIII",
    hdr,
    0,
    b"LOADER  ",
    0,          # version
    0,          # reserved0
    load_addr,
    size,
    crc,
    hash_len,
)
hdr[32:64] = sha256
struct.pack_into("<I", hdr, 64, js_hash)

slot = bytes(hdr) + payload + b"\x00" * (slot_size - hdr_size - size)
with open(output_path, "wb") as out:
    for _ in range(4):
        out.write(slot)
PYRK
	echo "built: $OUTPUT"
	exit 0
elif [ "$GKIW_BOOTIMG_FORMAT" != "android" ]; then
	echo "mkbootimg: unknown format: $GKIW_BOOTIMG_FORMAT" >&2
	exit 1
fi

set -- --kernel "$KERNEL_IMAGE" --ramdisk "$RAMDISK" \
	--base "$GKIW_BOOTIMG_BASE" \
	--kernel_offset "$GKIW_BOOTIMG_KERNEL_OFFSET" \
	--pagesize "$GKIW_BOOTIMG_PAGESIZE" \
	--header_version "$GKIW_BOOTIMG_HEADER_VERSION" \
	--output "$OUTPUT"
if [ -n "${GKIW_BOOTIMG_RAMDISK_OFFSET:-}" ]; then
	set -- "$@" --ramdisk_offset "$GKIW_BOOTIMG_RAMDISK_OFFSET"
fi
if [ -n "${GKIW_BOOTIMG_SECOND:-}" ]; then
	[ -f "$GKIW_BOOTIMG_SECOND" ] || {
		echo "mkbootimg: missing second payload: $GKIW_BOOTIMG_SECOND" >&2
		exit 1
	}
	set -- "$@" --second "$GKIW_BOOTIMG_SECOND"
fi
if [ -n "${GKIW_BOOTIMG_SECOND_OFFSET:-}" ]; then
	set -- "$@" --second_offset "$GKIW_BOOTIMG_SECOND_OFFSET"
fi
if [ -n "${GKIW_BOOTIMG_TAGS_OFFSET:-}" ]; then
	set -- "$@" --tags_offset "$GKIW_BOOTIMG_TAGS_OFFSET"
fi
# Header v2 has a separate dtb section.  MTK stock images carry the same
# device DTB both appended after Image.gz and in this section, so pass the
# third argument here when the target asks for v2.
if [ "${GKIW_BOOTIMG_HEADER_VERSION:-0}" -ge 2 ] 2>/dev/null &&
   [ -n "$DTB" ] && [ -f "$DTB" ]; then
	set -- "$@" --dtb "$DTB"
	if [ -n "${GKIW_BOOTIMG_DTB_OFFSET:-}" ]; then
		set -- "$@" --dtb_offset "$GKIW_BOOTIMG_DTB_OFFSET"
	fi
fi
if [ -n "${GKIW_BOOTIMG_CMDLINE:-}" ]; then
	set -- "$@" --cmdline "$GKIW_BOOTIMG_CMDLINE"
fi
if [ -n "${GKIW_BOOTIMG_OS_VERSION:-}" ]; then
	set -- "$@" --os_version "$GKIW_BOOTIMG_OS_VERSION"
fi
if [ -n "${GKIW_BOOTIMG_OS_PATCH_LEVEL:-}" ]; then
	set -- "$@" --os_patch_level "$GKIW_BOOTIMG_OS_PATCH_LEVEL"
fi

python3 "$HERE/mkbootimg.py" "$@"

# mkbootimg zeroes the address of an absent section even when the offset was
# supplied.  Some bootloaders validate those addresses anyway, so restore the
# stock values from the offsets.
python3 - "$OUTPUT" <<'PYPATCH'
import os
import struct
import sys

path = sys.argv[1]
base = int(os.environ.get("GKIW_BOOTIMG_BASE", "0"), 0)
data = bytearray(open(path, "rb").read())

def restore(addr_off, size_off, env):
    size = struct.unpack_from("<I", data, size_off)[0]
    addr = struct.unpack_from("<I", data, addr_off)[0]
    if size or addr:
        return
    if env in os.environ and os.environ[env]:
        value = base + int(os.environ[env], 0)
        # Header v0/v1 address fields are 32-bit.  Samsung's S10+ package
        # uses base 0x10000000 + second offset 0xf0000000, which does not
        # fit; leave the field zero rather than failing the whole build.
        if value <= 0xffffffff:
            struct.pack_into("<I", data, addr_off, value)

restore(20, 16, "GKIW_BOOTIMG_RAMDISK_OFFSET")
restore(28, 24, "GKIW_BOOTIMG_SECOND_OFFSET")
open(path, "wb").write(data)
PYPATCH

# Qualcomm LK can also take the device tree from a QCDT table inside the boot
# image (the old dt_size section), instead of an appended DTB.  The entry has
# to match the board IDs the stock LK reads from SMEM.  This is optional and
# only used when the target config provides the IDs.
if [ -n "${GKIW_QCDT_PLATFORM_ID:-}" ]; then
	[ -n "$DTB" ] && [ -f "$DTB" ] || {
		echo "mkbootimg: missing QCDT DTB" >&2
		exit 1
	}
	python3 - "$OUTPUT" "$DTB" <<'PYQCDT'
import os
import struct
import sys

path, dtb_path = sys.argv[1], sys.argv[2]
data = bytearray(open(path, "rb").read())
if data[:8] != b"ANDROID!":
    sys.exit("mkbootimg: not an Android image")

(_, kernel_size, _, ramdisk_size, _, second_size, _, _, page_size,
 _) = struct.unpack_from("<8s9I", data, 0)
page_size = page_size or 2048

def roundup(value, align):
    return (value + align - 1) // align * align

dtb = open(dtb_path, "rb").read()
dtb_offset = 0x100
table = bytearray(max(roundup(dtb_offset + len(dtb), page_size), page_size))

def env_u32(name, default=0):
    return int(os.environ.get(name, default), 0)

pmic = [env_u32("GKIW_QCDT_PMIC_REV_%d" % i) for i in range(4)]
struct.pack_into(
    "<III", table, 0,
    0x54444351,  # "QCDT"
    3,           # DEV_TREE_VERSION_V3
    1,
)
struct.pack_into(
    "<10I", table, 12,
    env_u32("GKIW_QCDT_PLATFORM_ID"),
    env_u32("GKIW_QCDT_VARIANT_ID"),
    env_u32("GKIW_QCDT_HW_SUBTYPE"),
    env_u32("GKIW_QCDT_SOC_REV"),
    *pmic,
    dtb_offset,
    len(dtb),
)
table[dtb_offset:dtb_offset + len(dtb)] = dtb

# The table starts after the kernel/ramdisk/second sections.
dt_image_offset = (
    page_size
    + roundup(kernel_size, page_size)
    + roundup(ramdisk_size, page_size)
    + roundup(second_size, page_size)
)
if len(data) > dt_image_offset:
    sys.exit("mkbootimg: image has data after the second section")
data.extend(b"\0" * (dt_image_offset - len(data)))
data.extend(table)

# Header v0's last field is dt_size on Qualcomm LK.  It points at the QCDT
# table and also makes LK use copy_dtb() instead of dev_tree_appended().
struct.pack_into("<I", data, 0x28, len(table))
open(path, "wb").write(data)
PYQCDT
fi

if [ -n "$GKIW_BOOTIMG_TRAILER" ]; then
	printf '%s' "$GKIW_BOOTIMG_TRAILER" >> "$OUTPUT"
fi

# Some first stages leave an AVB footer at the end of the boot partition.
# Writing a smaller image over it leaves the old footer behind, so the device
# verifies the old hash against the new payload and falls back to fastboot.
# Padding to the partition size overwrites that footer with zeros.  A device
# that still enforces AVB has to have verification disabled separately.
if [ "$GKIW_BOOTIMG_IMAGE_PAD_SIZE" != "0" ]; then
	PAD=$((GKIW_BOOTIMG_IMAGE_PAD_SIZE))
	CUR=$(wc -c < "$OUTPUT")
	if [ "$CUR" -gt "$PAD" ]; then
		echo "mkbootimg: image is $CUR bytes, larger than pad size $PAD" >&2
		exit 1
	fi
	truncate -s "$PAD" "$OUTPUT"
fi

echo "built: $OUTPUT"

#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Wrap the ARM64 Linux Image, its DTB and the ACM initramfs in the v0 Android
# boot image that the Archos MSM8937 second stage boots.
#
# The 2ndstage is ARCH_SNAPDRAGON, which selects
# ANDROID_BOOT_IMAGE_IGNORE_BLOB_ADDR: the boot image header load addresses
# are ignored, so a raw Image runs in place inside the fastboot buffer.  That
# spot (buffer+0x800) is not 2MB-aligned, so booti aligns it up and memmoves
# the kernel over the in-image DTB trailing it in the buffer -- the kernel
# then dies with "image is not a fdt".  Gzipping the Image makes U-Boot
# decompress it to kernel_addr_r instead (comp != NONE); the board env sets
# that to the 2MB-aligned 0x80200000, booti leaves the kernel in place, and
# the DTB in the `second` section survives.
#
# - Documentation/arch/arm64/booting.rst: the Image must start text_offset
#   bytes from a 2MB-aligned base.  0x80200000 satisfies that, sits in DRAM
#   bank1 below the 0x85b00000 reserved wall (TZ/SMEM/modem), and is clear of
#   the U-Boot relocation top (0x9d000000), ramoops, gkiw log and the
#   0xa0000000 fastboot buffer (2ndstage.conf).
# - The ramdisk (v0 + IGNORE_BLOB_ADDR) stays in the fastboot buffer and
#   boot_m relocates it below U-Boot; the DTB comes from the positional
#   `second` section (v0 has no separate dtb section).
#
# Keep in sync with device/archos/ac55diselfie/harness/2ndstage.conf and the
# gkiw-msm8937 board env (kernel_addr_r).
#
# Usage: mklinuximg.sh <Image> <dtb> <initramfs.cpio.gz> <output.img>

set -eu

if [ $# -ne 4 ]; then
	echo "usage: $0 <Image> <dtb> <initramfs.cpio.gz> <output.img>" >&2
	exit 1
fi

IMAGE=$1
DTB=$2
INITRAMFS=$3
OUTPUT=$4

for f in "$IMAGE" "$DTB" "$INITRAMFS"; do
	[ -f "$f" ] || {
		echo "mklinuximg: missing file: $f" >&2
		exit 1
	}
done

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
MKBOOTIMG=$HERE/../../../../global/harness/2ndstage/scripts/mkbootimg.sh

# The decompressed Image lands at kernel_addr_r (0x80200000).  Fail loudly if
# it would overflow the 0x80200000..0x82e00000 budget encoded here; the real
# ceiling is the 0x85b00000 reserved wall.
KERNEL_BUDGET=$((0x02e00000 - 0x00200000))
IMAGESZ=$(wc -c < "$IMAGE")
if [ "$IMAGESZ" -gt "$KERNEL_BUDGET" ]; then
	echo "mklinuximg: Image is $IMAGESZ bytes, over the $KERNEL_BUDGET" \
		"byte kernel budget (0x80200000..0x82e00000)" >&2
	exit 1
fi

CMDLINE=${GKIW_CMDLINE:-console=tty0 ignore_loglevel loglevel=8 log_buf_len=1M nokaslr clk_ignore_unused regulator_ignore_unused oops=panic panic=10}

GKIW_BOOTIMG_HEADER_SIZE=0 \
GKIW_BOOTIMG_COMPRESS=gzip \
GKIW_BOOTIMG_BASE=0x80000000 \
GKIW_BOOTIMG_PAGESIZE=2048 \
GKIW_BOOTIMG_KERNEL_OFFSET=0x00200000 \
GKIW_BOOTIMG_RAMDISK_OFFSET=0x02e00000 \
GKIW_BOOTIMG_SECOND_OFFSET=0x03600000 \
GKIW_BOOTIMG_TAGS_OFFSET=0x00000100 \
GKIW_BOOTIMG_RAMDISK="$INITRAMFS" \
GKIW_BOOTIMG_SECOND="$DTB" \
GKIW_BOOTIMG_CMDLINE="$CMDLINE" \
	"$MKBOOTIMG" "$IMAGE" "$OUTPUT"
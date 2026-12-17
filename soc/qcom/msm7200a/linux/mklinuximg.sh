#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Wrap the ARMv6 Linux zImage, its DTB and the ACM/ADB initramfs in an Android
# v0 boot image for the Rhodium U-Boot 2ndstage (`fastboot boot`).
#
# Usage: mklinuximg.sh <zImage> <dtb> <initramfs.cpio.gz> <output.img>

set -eu

if [ $# -ne 4 ]; then
	echo "usage: $0 <zImage> <dtb> <initramfs.cpio.gz> <output.img>" >&2
	exit 1
fi

ZIMAGE=$1
DTB=$2
INITRAMFS=$3
OUTPUT=$4

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
MKBOOTIMG=$HERE/../../../../global/harness/2ndstage/scripts/mkbootimg.sh

CMDLINE=${GKIW_CMDLINE:-ignore_loglevel loglevel=8 panic=10 oops=panic}

# NOTE: kernel_offset=0x00010000 (not 0x8000) because U-Boot treats
# 0x10008000 as ANDROID_IMAGE_DEFAULT_KERNEL_ADDR and executes the kernel
# XIP from the Bank 1 fastboot buffer (0x20000800), which breaks ARM
# AUTO_ZRELADDR / PHYS_OFFSET=0x10000000.  zImage at 0x10010000 still
# decompresses to 0x10008000.
GKIW_BOOTIMG_HEADER_SIZE=0 \
GKIW_BOOTIMG_COMPRESS=none \
GKIW_BOOTIMG_BASE=0x10000000 \
GKIW_BOOTIMG_PAGESIZE=2048 \
GKIW_BOOTIMG_KERNEL_OFFSET=0x00010000 \
GKIW_BOOTIMG_RAMDISK_OFFSET=0x02000000 \
GKIW_BOOTIMG_SECOND_OFFSET=0x01e00000 \
GKIW_BOOTIMG_TAGS_OFFSET=0x01e00000 \
GKIW_BOOTIMG_RAMDISK="$INITRAMFS" \
GKIW_BOOTIMG_SECOND="$DTB" \
GKIW_BOOTIMG_CMDLINE="$CMDLINE" \
	"$MKBOOTIMG" "$ZIMAGE" "$OUTPUT"

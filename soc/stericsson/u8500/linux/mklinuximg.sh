#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Wrap the ARM32 Linux zImage, board DTB, and initramfs in an Android v0 boot
# image for the U8500 gki_world 2ndstage (`fastboot boot`).
#
# All load addresses lie inside Bank 0 (0x00000000..0x05800000), below U-Boot
# relocated near 0x05f00000, avoiding modem/ISSW/hwmem and the fastboot
# download buffer at 0x10000000.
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

CMDLINE=${GKIW_CMDLINE:-console=ttyAMA2,115200n8 ignore_loglevel panic=10 oops=panic}

GKIW_BOOTIMG_FORMAT=android \
GKIW_BOOTIMG_HEADER_SIZE=0 \
GKIW_BOOTIMG_COMPRESS=none \
GKIW_BOOTIMG_BASE=0x00000000 \
GKIW_BOOTIMG_PAGESIZE=4096 \
GKIW_BOOTIMG_HEADER_VERSION=0 \
GKIW_BOOTIMG_KERNEL_OFFSET=0x00008000 \
GKIW_BOOTIMG_SECOND_OFFSET=0x02000000 \
GKIW_BOOTIMG_RAMDISK_OFFSET=0x02200000 \
GKIW_BOOTIMG_TAGS_OFFSET=0x00000100 \
GKIW_BOOTIMG_RAMDISK="$INITRAMFS" \
GKIW_BOOTIMG_SECOND="$DTB" \
GKIW_BOOTIMG_CMDLINE="$CMDLINE" \
	"$MKBOOTIMG" "$ZIMAGE" "$OUTPUT"

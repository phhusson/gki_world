#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the gki_world Linux image for the K-Touch i9.
#
# Usage:
#   device/ktouch/i9/build-linux.sh [--kernel <dir>] [--dtb <stock.dtb>]
#                                   [--dtb-overlay <overlay.dts>]
#
# Environment:
#   GKIW_BOOTIMG_DTB  use this DTB as the boot image second stage (the stock
#                     device DTB is required until the mainline DTS is complete)
#   TMPDIR            scratch directory (defaults to .bootloader/tmp)
#
# The first bringup uses the raw arm64 Image at 0x48000000.  Keep the ramdisk
# and DTB below the kernel (0x45000000 and 0x40f00000): the mainline Image is
# about 40 MiB, so a ramdisk at the stock 0x4a000000 address would be
# overwritten by the kernel load.  The second-stage U-Boot loads each piece at
# the address encoded in the boot image header.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
KERNEL=$ROOT/.kernel/linux-6.18.y
OUT=$ROOT/.bootloader/build-ktouch-i9
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-aarch64-linux-gnu-gcc}
DTB=${GKIW_BOOTIMG_DTB:-}
DTB_OVERLAY=
TMPDIR=${TMPDIR:-$ROOT/.bootloader/tmp}
export TMPDIR

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) DTB=$2; shift 2 ;;
	--dtb-overlay) DTB_OVERLAY=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

# Blind-bringup instrumentation: memory earlycon, breadcrumbs and the
# entry-point markers.  Apply this before configuring: the patch also
# adds Kconfig symbols (the VDEC driver), and olddefconfig would drop
# their fragment values if the Kconfig entries did not exist yet.
for patch in "$ROOT"/global/harness/linux/patches/00*.patch; do
	[ -e "$patch" ] || continue
	case "$(basename "$patch")" in
	*mt6739*|*mt6357*) ;;
	*) continue ;;
	esac
	if git -C "$KERNEL" apply --check "$patch" 2>/dev/null; then
		echo "applying $(basename "$patch")"
		git -C "$KERNEL" apply "$patch"
	fi
done

mkdir -p "$KERNEL/drivers/media/platform/mediatek/mediatek-vdec"
cp "$ROOT/global/drivers/media/platform/mediatek-vdec"/mtk-vdec*.c \
   "$ROOT/global/drivers/media/platform/mediatek-vdec/mtk-vdec.h" \
   "$ROOT/global/drivers/media/platform/mediatek-vdec/Kconfig" \
   "$ROOT/global/drivers/media/platform/mediatek-vdec/Makefile" \
   "$KERNEL/drivers/media/platform/mediatek/mediatek-vdec/"
if ! grep -q 'mediatek-vdec/Kconfig' "$KERNEL/drivers/media/platform/mediatek/Kconfig"; then
	echo 'source "drivers/media/platform/mediatek/mediatek-vdec/Kconfig"' \
		>> "$KERNEL/drivers/media/platform/mediatek/Kconfig"
fi
if ! grep -q mediatek-vdec "$KERNEL/drivers/media/platform/mediatek/Makefile"; then
	echo 'obj-$(CONFIG_VIDEO_MEDIATEK_VDEC) += mediatek-vdec/' \
		>> "$KERNEL/drivers/media/platform/mediatek/Makefile"
fi

$KBUILD defconfig
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$KERNEL" \
	"$KERNEL/.config" \
	"$ROOT/soc/mediatek/mt6739/config.fragment" \
	"$ROOT/device/ktouch/i9/config.fragment" >/dev/null
$KBUILD olddefconfig

cp "$ROOT/soc/mediatek/mt6739/mt6739.dtsi" \
   "$ROOT/device/ktouch/i9/mt6739-ktouch-i9.dts" \
   "$KERNEL/arch/arm64/boot/dts/mediatek/"
if ! grep -q mt6739-ktouch-i9 "$KERNEL/arch/arm64/boot/dts/mediatek/Makefile"; then
	echo 'dtb-$(CONFIG_ARCH_MEDIATEK) += mt6739-ktouch-i9.dtb' \
		>> "$KERNEL/arch/arm64/boot/dts/mediatek/Makefile"
fi

$KBUILD -j"$JOBS" Image dtbs modules_prepare
# Reuse vmlinux.symvers so out-of-tree modules resolve all built-in symbols
# without compiling hundreds of unused defconfig in-tree modules.
cp -f "$KERNEL/vmlinux.symvers" "$KERNEL/Module.symvers"

# Build reusable out-of-tree peripheral drivers from global/drivers/.
OOT_DRIVERS="
	global/drivers/power/supply/hl7005
	global/drivers/iio/accel/mc34x3
	global/drivers/iio/light/epl259x
	global/drivers/net/wireless/mediatek-consys
"
for drv in $OOT_DRIVERS; do
	$KBUILD -j"$JOBS" M="$ROOT/$drv" WIFI_MOD=mt6739-wifi modules
done

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
OVERLAY=$TMP/overlay
mkdir -p "$OVERLAY/bin" "$OVERLAY/etc/gkiw" "$OVERLAY/lib/modules"

for drv in $OOT_DRIVERS; do
	cp "$ROOT/$drv"/*.ko "$OVERLAY/lib/modules/"
done

# Device-specific test binaries staged into the overlay.
"$CC" -static -O2 -o "$OVERLAY/bin/gkiw-v4l2h264" \
	"$ROOT/global/harness/linux/gkiw-v4l2h264.c"
"$CC" -static -O2 -o "$OVERLAY/bin/gkiw-v4l2hevc" \
	"$ROOT/global/harness/linux/gkiw-v4l2hevc.c"
"$CC" -static -O2 -o "$OVERLAY/bin/gkiw-memdump" \
	"$ROOT/global/harness/linux/gkiw-memdump.c"

# Use the local Alpine aarch64 rootfs busybox and musl loader/libc (matching
# device/xiaomi/dandelion/build-linux.sh); global/harness/linux does not ship
# a busybox binary.  Override with BUSYBOX=/path/to/busybox MUSL=/path/to/ld.
BUSYBOX=${BUSYBOX:-$ROOT/.bootloader/alpine-root/bin/busybox}
MUSL=${MUSL:-$ROOT/.bootloader/alpine-root/lib/ld-musl-aarch64.so.1}
if [ -f "$MUSL" ]; then
	cp "$MUSL" "$OVERLAY/lib/ld-musl-aarch64.so.1"
	ln -sf ld-musl-aarch64.so.1 "$OVERLAY/lib/libc.musl-aarch64.so.1"
fi

cp "$ROOT/device/ktouch/i9/harness/boot.sh" "$OVERLAY/etc/gkiw/boot.sh"
cp "$ROOT/device/ktouch/i9/harness/early.sh" "$OVERLAY/etc/gkiw/early.sh"
chmod +x "$OVERLAY/etc/gkiw/boot.sh" "$OVERLAY/etc/gkiw/early.sh"

# Mainline PowerVR firmware for the GE8100 (BVNC 22.49.21.16).  Not
# committed to the repository; point POWERVR_FW at a directory containing
# rogue_22.49.21.16_v1.fw (normally /usr/lib/firmware/powervr).
PVR_FW=${POWERVR_FW:-/usr/lib/firmware/powervr}
PVR_FW_NAME=rogue_22.49.21.16_v1.fw
if [ -f "$PVR_FW/$PVR_FW_NAME" ]; then
	mkdir -p "$OVERLAY/lib/firmware/powervr"
	cp "$PVR_FW/$PVR_FW_NAME" "$OVERLAY/lib/firmware/powervr/"
elif [ -f "$PVR_FW/$PVR_FW_NAME.zst" ] && command -v zstd >/dev/null 2>&1; then
	mkdir -p "$OVERLAY/lib/firmware/powervr"
	zstd -d -q -o "$OVERLAY/lib/firmware/powervr/$PVR_FW_NAME" \
		"$PVR_FW/$PVR_FW_NAME.zst"
else
	echo "initramfs: $PVR_FW_NAME not found in $PVR_FW; GPU probe will defer" >&2
fi

BUSYBOX="$BUSYBOX" \
CC="$CC" \
CFLAGS="-DGKIW_WDT_TIMEOUT=30 -DGKIW_WDT_ATTACH_GRACE=30" \
INITRAMFS_OVERLAY="$OVERLAY" \
"$ROOT/global/harness/linux/build-initramfs.sh" "$TMP/initramfs.cpio.gz"

if [ -z "$DTB" ]; then
	DTB=$KERNEL/arch/arm64/boot/dts/mediatek/mt6739-ktouch-i9.dtb
fi
[ -f "$DTB" ] || { echo "missing DTB: $DTB" >&2; exit 1; }

if [ -n "$DTB_OVERLAY" ]; then
	case "$DTB_OVERLAY" in
	/*) ;;
	*) DTB_OVERLAY=$ROOT/$DTB_OVERLAY ;;
	esac
	[ -f "$DTB_OVERLAY" ] || {
		echo "missing DTB overlay: $DTB_OVERLAY" >&2
		exit 1
	}
	for tool in dtc fdtoverlay fdtput; do
		command -v "$tool" >/dev/null || {
			echo "missing $tool (device-tree-compiler)" >&2
			exit 1
		}
	done
	dtc -@ -I dts -O dtb -o "$TMP/overlay.dtbo" "$DTB_OVERLAY"
	fdtoverlay -i "$DTB" -o "$TMP/board.dtb" "$TMP/overlay.dtbo"
	# Boolean properties cannot be overridden by an overlay; drop HS400
	# until the pad tuning is ported.
	fdtput -d "$TMP/board.dtb" /msdc@11230000 mmc-hs400-1_8v
	# Requesting the TOPRGU pretimeout IRQ wedges in devm_request_irq on
	# this GIC/sysirq setup; run the watchdog in simple timeout mode.
	fdtput -d "$TMP/board.dtb" /toprgu@10007000 interrupts || true
	DTB=$TMP/board.dtb
fi

mkdir -p "$OUT"
mkbootimg \
	--kernel "$KERNEL/arch/arm64/boot/Image" \
	--ramdisk "$TMP/initramfs.cpio.gz" \
	--second "$DTB" \
	--base 0x40000000 \
	--kernel_offset 0x08000000 \
	--ramdisk_offset 0x05000000 \
	--second_offset 0x00f00000 \
	--tags_offset 0x0f000000 \
	--pagesize 2048 \
	--header_version 0 \
	--cmdline "nokaslr mem_sleep_default=deep earlycon=gkiw keep_bootcon ignore_loglevel loglevel=8 watchdog.stop_on_reboot=0" \
	--output "$OUT/boot-linux.img"

echo "built: $OUT/boot-linux.img"

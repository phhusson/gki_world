#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the K-Touch i9 setupper boot.img and ready-to-copy FAT32 boot
# partition tree:
#   .bootloader/setup-ktouch-i9/2ndstage/...
#   .bootloader/setup-ktouch-i9/gki_world/ktouch-i9/...
#   .bootloader/setup-ktouch-i9/setup-ktouch-i9.img
#
# Usage:
#   device/ktouch/i9/build-setup.sh [--kernel <dir>] [--dtb <board.dtb>] [--out <dir>]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/.kernel/linux-6.18.y}
DTB=${DTB:-}
OUT=${OUT:-$ROOT/.bootloader/setup-ktouch-i9}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
JOBS=${JOBS:-$(nproc)}
PVR_FW=${POWERVR_FW:-/usr/lib/firmware/powervr}
PVR_FW_NAME=rogue_22.49.21.16_v1.fw

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) DTB=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

# Auto-fetch, patch, and build the kernel if it isn't already built.
if [ ! -f "$KERNEL/arch/arm64/boot/Image" ]; then
	"$ROOT/global/harness/linux/scripts/fetch-kernel.sh" "$KERNEL"
	KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"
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
	cp -f "$KERNEL/vmlinux.symvers" "$KERNEL/Module.symvers"
fi

if [ -z "$DTB" ]; then
	DTB="$ROOT/.bootloader/build-ktouch-i9/stock-lk.dtb"
	if [ ! -f "$DTB" ]; then
		mkdir -p "$(dirname "$DTB")"
		dtc -q -I dts -O dtb -o "$DTB" "$ROOT/device/ktouch/i9/harness/stock-lk.dts"
	fi
	OVERLAY_DTB="$OUT/mt6739-ktouch-i9-overlay.dtbo"
	MERGED_DTB="$OUT/mt6739-ktouch-i9-board.dtb"
	mkdir -p "$OUT"
	dtc -q -@ -I dts -O dtb -o "$OVERLAY_DTB" "$ROOT/device/ktouch/i9/stock-msdc-overlay.dts"
	fdtoverlay -i "$DTB" -o "$MERGED_DTB" "$OVERLAY_DTB"
	fdtput -d "$MERGED_DTB" /msdc@11230000 mmc-hs400-1_8v || true
	fdtput -d "$MERGED_DTB" /mmsys_config@14000000 clocks || true
	fdtput -d "$MERGED_DTB" /mmsys_config@14000000 clock-names || true
	fdtput -d "$MERGED_DTB" /toprgu@10007000 interrupts || true
	fdtput -d "$MERGED_DTB" /disp_ovl0@1400a000 clocks || true
	fdtput -d "$MERGED_DTB" /disp_ovl0@1400a000 clock-names || true
	fdtput -d "$MERGED_DTB" /mdp_rdma0@14004000 clocks || true
	fdtput -d "$MERGED_DTB" /mdp_rdma0@14004000 clock-names || true
	DTB="$MERGED_DTB"
fi

FW_ARGS=""
if [ -f "$PVR_FW/$PVR_FW_NAME" ]; then
	FW_ARGS="--firmware-file $PVR_FW/$PVR_FW_NAME:powervr/$PVR_FW_NAME"
fi

# Build the dependency-free C GPS DSP firmware extractor for gkiw-install.
make -C "$ROOT/soc/mediatek/mt6739/gnss" extract-dsp-fw

# shellcheck disable=SC2086
exec "$ROOT/global/harness/linux/build-setup.sh" \
	--board ktouch-i9 \
	--dtb-name mt6739-ktouch-i9 \
	--kernel "$KERNEL" \
	--dtb "$DTB" \
	--modules "global/drivers/power/supply/hl7005 global/drivers/iio/accel/mc34x3 global/drivers/iio/light/epl259x" \
	--firmware-yaml "$ROOT/device/ktouch/i9/firmware.yaml" \
	--bin "$ROOT/soc/mediatek/mt6739/gnss/extract-dsp-fw" \
	--early-sh "$ROOT/device/ktouch/i9/harness/early.sh" \
	--cmdline "nokaslr mem_sleep_default=deep clk_ignore_unused regulator_ignore_unused loglevel=7" \
	--out "$OUT" \
	$FW_ARGS

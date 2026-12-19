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

[ -n "$DTB" ] || DTB="$KERNEL/arch/arm64/boot/dts/mediatek/mt6739-ktouch-i9.dtb"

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

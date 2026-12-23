#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the Archos 55 Diamond Selfie (ac55diselfie / MSM8937) setupper
# boot.img and ready-to-copy FAT32 boot partition tree:
#   .bootloader/setup-archos-ac55diselfie/2ndstage/...
#   .bootloader/setup-archos-ac55diselfie/gki_world/archos-ac55diselfie/...
#   .bootloader/setup-archos-ac55diselfie/setup-archos-ac55diselfie.img
#
# Usage:
#   device/archos/ac55diselfie/build-setup.sh [--kernel <dir>] [--dtb <board.dtb>] [--out <dir>]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/.kernel/v7.3.6}
DTB=${DTB:-}
OUT=${OUT:-$ROOT/.bootloader/setup-archos-ac55diselfie}

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) DTB=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

if [ ! -f "$KERNEL/arch/arm64/boot/Image" ]; then
	"$ROOT/device/archos/ac55diselfie/linux/build-linux.sh" --kernel "$KERNEL"
fi

if [ -z "$DTB" ]; then
	DTB="$KERNEL/arch/arm64/boot/dts/qcom/msm8937-ac55diselfie.dtb"
fi

[ -f "$DTB" ] || {
	echo "build-setup.sh: missing DTB: $DTB" >&2
	exit 1
}

CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
BIN_TMP=$(mktemp -d)
trap 'rm -rf "$BIN_TMP"' EXIT

"$CC" -static -O2 -s -o "$BIN_TMP/rmtfs" "$ROOT/soc/qcom/rmtfs.c"
"$CC" -static -O2 -s -o "$BIN_TMP/memshare" "$ROOT/soc/qcom/memshare.c"

"$ROOT/global/harness/linux/build-setup.sh" \
	--board archos-ac55diselfie \
	--dtb-name msm8937-ac55diselfie \
	--kernel "$KERNEL" \
	--dtb "$DTB" \
	--firmware-yaml "$ROOT/device/archos/ac55diselfie/firmware.yaml" \
	--bin "$BIN_TMP/rmtfs" \
	--bin "$BIN_TMP/memshare" \
	--cmdline "console=tty0 consoleblank=60 loglevel=7" \
	--out "$OUT"

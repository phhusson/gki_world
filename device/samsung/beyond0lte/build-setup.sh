#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the Samsung Galaxy S10e (beyond0lte / Exynos9820) setupper boot.img
# and ready-to-copy FAT32 boot partition tree:
#   .bootloader/setup-samsung-beyond0lte/2ndstage/...
#   .bootloader/setup-samsung-beyond0lte/gki_world/samsung-beyond0lte/...
#   .bootloader/setup-samsung-beyond0lte/setup-samsung-beyond0lte.img
#
# Usage:
#   device/samsung/beyond0lte/build-setup.sh [--kernel <dir>] [--dtb <board.dtb>] [--out <dir>]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/.kernel/linux-6.18.y}
DTB=${DTB:-}
OUT=${OUT:-$ROOT/.bootloader/setup-samsung-beyond0lte}

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) DTB=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

"$ROOT/device/samsung/beyond0lte/linux/build-linux.sh" --kernel "$KERNEL"

if [ -z "$DTB" ]; then
	DTB="$KERNEL/arch/arm64/boot/dts/exynos/exynos9820-beyond0lte.dtb"
fi

[ -f "$DTB" ] || {
	echo "build-setup.sh: missing DTB: $DTB" >&2
	exit 1
}

CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
BIN_TMP=$(mktemp -d)
trap 'rm -rf "$BIN_TMP"' EXIT

"$CC" -static -O2 -s -o "$BIN_TMP/extract-tzar" \
	"$ROOT/device/samsung/beyond0lte/linux/extract-tzar.c"

exec "$ROOT/global/harness/linux/build-setup.sh" \
	--board samsung-beyond0lte \
	--dtb-name exynos9820-beyond0lte \
	--kernel "$KERNEL" \
	--dtb "$DTB" \
	--modules "global/drivers/iio/imu/bcm47752 global/drivers/media/platform/fimc-is2" \
	--firmware-yaml "$ROOT/device/samsung/beyond0lte/firmware.yaml" \
	--bin "$BIN_TMP/extract-tzar" \
	--cmdline "console=tty0 earlycon keep_bootcon nokaslr clk_ignore_unused reserve-fimc= exynos_csis.otf=1 firmware_class.path=/vendor/firmware" \
	--out "$OUT"

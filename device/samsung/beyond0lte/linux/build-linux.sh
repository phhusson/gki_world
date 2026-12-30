#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the gki_world Linux 6.18.y kernel and DTB for Samsung Galaxy S10e
# (SM-G970F / beyond0lte, Exynos9820).
#
# Usage:
#   device/samsung/beyond0lte/linux/build-linux.sh [--kernel <dir>]
#
# Environment:
#   KERNEL         kernel checkout (default: .kernel/beyond0lte-6.18)
#   JOBS           parallel build jobs
#   CROSS_COMPILE  default: aarch64-linux-gnu-

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/.kernel/beyond0lte-6.18}
OUT=${OUT:-$ROOT/.bootloader/build-exynos9820-linux}
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

[ -f "$KERNEL/Makefile" ] || {
	echo "missing kernel tree: $KERNEL" >&2
	exit 1
}

if [ -d "$ROOT/.bootloader/host/usr/bin" ]; then
	PATH="$ROOT/.bootloader/host/usr/bin:$ROOT/.bootloader/host/bin:$PATH"
	export PATH
fi
if [ -d "$ROOT/.bootloader/host/usr/share/bison" ]; then
	export BISON_PKGDATADIR="$ROOT/.bootloader/host/usr/share/bison"
	export M4="$ROOT/.bootloader/host/usr/bin/m4"
fi

# Sync latest standalone board files and drivers.
cp "$ROOT/device/samsung/beyond0lte/linux/board.dts" \
	"$KERNEL/arch/arm64/boot/dts/exynos/exynos9820-beyond0lte.dts"
cp "$ROOT/global/drivers/usb/typec/max77705-usbc/max77705-usbc.c" \
	"$KERNEL/drivers/usb/typec/max77705-usbc.c"
cp "$ROOT/global/drivers/gpu/drm/exynos9820-dp/exynos9820_dp_aux.c" \
	"$KERNEL/drivers/phy/samsung/exynos9820_dp_aux.c"
cp "$ROOT/global/drivers/phy/samsung/exynos9820-usbdp-gen2/"* \
	"$KERNEL/drivers/phy/samsung/"

make -C "$KERNEL" ARCH=arm64 CROSS_COMPILE="$CROSS_COMPILE" -j"$JOBS" \
	Image exynos/exynos9820-beyond0lte.dtb

mkdir -p "$OUT"
cp "$KERNEL/arch/arm64/boot/Image" "$OUT/Image"
cp "$KERNEL/arch/arm64/boot/dts/exynos/exynos9820-beyond0lte.dtb" \
	"$OUT/exynos9820-beyond0lte.dtb"
echo "built $OUT/Image and $OUT/exynos9820-beyond0lte.dtb"

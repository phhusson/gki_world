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

# Apply Exynos9820 SoC kernel patches if not already applied.
for patch in "$ROOT"/soc/samsung/exynos9820/linux/patches/*.patch; do
	[ -e "$patch" ] || continue
	if git -C "$KERNEL" apply --check "$patch" 2>/dev/null; then
		echo "applying $(basename "$patch")"
		git -C "$KERNEL" apply "$patch"
	elif git -C "$KERNEL" apply --reverse --check "$patch" 2>/dev/null; then
		echo "already applied: $(basename "$patch")"
	else
		echo "warning: patch $(basename "$patch") did not check cleanly (assuming already patched)" >&2
	fi
done

# Sync latest standalone board DTS and global drivers into the kernel tree.
cp -f "$ROOT/device/samsung/beyond0lte/linux/board.dts" \
	"$KERNEL/arch/arm64/boot/dts/exynos/exynos9820-beyond0lte.dts"
cp -f "$ROOT/global/drivers/usb/typec/max77705-usbc/max77705-usbc.c" \
	"$KERNEL/drivers/usb/typec/max77705-usbc.c"
cp -f "$ROOT/global/drivers/gpu/drm/exynos9820-dp/exynos9820_dp_aux.c" \
	"$KERNEL/drivers/phy/samsung/exynos9820_dp_aux.c"
cp -f "$ROOT/global/drivers/phy/samsung/exynos9820-usbdp-gen2/"* \
	"$KERNEL/drivers/phy/samsung/"
cp -f "$ROOT/global/drivers/devfreq/event/exynos9820-ppc/exynos9820-ppc.c" \
	"$KERNEL/drivers/devfreq/event/exynos9820-ppc.c"
cp -f "$ROOT/global/drivers/dma-buf/heaps/exynos9820-secure-heap/exynos9820_secure_heap.c" \
	"$KERNEL/drivers/dma-buf/heaps/exynos9820_secure_heap.c"
cp -f "$ROOT/global/drivers/media/platform/exynos-csis/exynos-csis.c" \
	"$KERNEL/drivers/media/platform/exynos/exynos-csis.c"
cp -f "$ROOT/global/drivers/mfd/s2mpb02/s2mpb02.c" \
	"$KERNEL/drivers/mfd/s2mpb02.c"
cp -f "$ROOT/global/drivers/regulator/s2mpb03/s2mpb03.c" \
	"$KERNEL/drivers/regulator/s2mpb03.c"
cp -f "$ROOT/global/drivers/iio/light/tcs3407/tcs3407.c" \
	"$KERNEL/drivers/iio/light/tcs3407.c"
cp -f "$ROOT/global/drivers/net/wwan/exynos-s5000ap/exynos_s5000ap.c" \
	"$KERNEL/drivers/net/wwan/exynos_s5000ap.c"

mkdir -p "$KERNEL/drivers/accel/exynos-npu"
for f in exynos_npu.h exynos_npu_accel.h exynos_npu_drv.c exynos_npu_gem.c exynos_npu_hw.c exynos_npu_job.c; do
	cp -f "$ROOT/global/drivers/accel/exynos-npu/$f" "$KERNEL/drivers/accel/exynos-npu/$f"
done

mkdir -p "$KERNEL/drivers/tee/teegris"
cp -a "$ROOT/global/drivers/tee/teegris/." "$KERNEL/drivers/tee/teegris/"
rm -f "$KERNEL/drivers/tee/teegris/teegris-supplicant.c" \
	"$KERNEL/drivers/tee/teegris/teegris-tzdaemon.c"

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

if [ ! -f "$KERNEL/.config" ]; then
	$KBUILD defconfig
	"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$KERNEL" \
		"$KERNEL/.config" \
		"$ROOT/device/samsung/beyond0lte/linux/config.fragment" >/dev/null
	$KBUILD olddefconfig
fi

$KBUILD -j"$JOBS" Image exynos/exynos9820-beyond0lte.dtb modules_prepare
if [ -f "$KERNEL/vmlinux.symvers" ]; then
	cp -f "$KERNEL/vmlinux.symvers" "$KERNEL/Module.symvers"
fi

mkdir -p "$OUT"
cp -f "$KERNEL/arch/arm64/boot/Image" "$OUT/Image"
cp -f "$KERNEL/arch/arm64/boot/dts/exynos/exynos9820-beyond0lte.dtb" \
	"$OUT/exynos9820-beyond0lte.dtb"
echo "built $OUT/Image and $OUT/exynos9820-beyond0lte.dtb"

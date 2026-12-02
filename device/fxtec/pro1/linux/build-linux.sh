#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the F(x)tec Pro1 Linux kernel + DTB with the MSM8998 CPRh/OSM
# cpufreq series.
#
# Usage:
#   device/fxtec/pro1/linux/build-linux.sh [--kernel <dir>]
#
# Environment:
#   KERNEL         kernel checkout (default: .kernel/v7.3.6)
#   JOBS           parallel build jobs
#   CROSS_COMPILE  default: aarch64-linux-gnu-

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/.kernel/v7.3.6}
OUT=$ROOT/.bootloader/build-msm8998-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

[ -f "$KERNEL/Makefile" ] || {
	echo "missing kernel tree: $KERNEL" >&2
	exit 1
}

for patch in "$ROOT"/soc/qcom/msm8998/linux/patches/*.patch \
	     "$ROOT"/device/fxtec/pro1/linux/patches/*.patch; do
	[ -e "$patch" ] || continue
	if git -C "$KERNEL" apply --check "$patch" 2>/dev/null; then
		echo "applying $(basename "$patch")"
		git -C "$KERNEL" apply "$patch"
	elif git -C "$KERNEL" apply --reverse --check "$patch" 2>/dev/null; then
		echo "already applied $(basename "$patch")"
	else
		echo "cannot apply $patch" >&2
		exit 1
	fi
done

$KBUILD defconfig
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$KERNEL" \
	"$KERNEL/.config" \
	"$ROOT/soc/qcom/msm8998/linux/config.fragment" \
	"$ROOT/device/fxtec/pro1/linux/config.fragment" >/dev/null
$KBUILD olddefconfig

$KBUILD -j"$JOBS" Image dtbs

mkdir -p "$OUT"
cp "$KERNEL/arch/arm64/boot/Image" "$OUT/Image"
cp "$KERNEL/arch/arm64/boot/dts/qcom/msm8998-fxtec-pro1.dtb" \
   "$OUT/msm8998-fxtec-pro1.dtb"

echo "built: $OUT/Image"
echo "built: $OUT/msm8998-fxtec-pro1.dtb"

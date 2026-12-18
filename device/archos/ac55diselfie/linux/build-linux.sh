#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the gki_world mainline Linux image for the Archos 55 Diamond Selfie
# (AC55DISELFIE, MSM8937 / Snapdragon 430).
#
# Usage:
#   device/archos/ac55diselfie/linux/build-linux.sh [--kernel <dir>]
#
# Environment:
#   KERNEL    kernel checkout (default: .kernel/v7.3.6)
#   JOBS      parallel build jobs
#   CROSS_COMPILE  default: aarch64-linux-gnu-
#   SERIAL    factory USB serial for androidboot.serialno (default 341a366c)
#
# The result is an Android v0 boot image with the raw arm64 Image at
# 0x80200000, the initramfs at 0x82e00000, the board DTB in the `second`
# section at 0x83600000 and tags at 0x80000100 (see
# soc/qcom/msm8937/linux/mklinuximg.sh).  The 2ndstage U-Boot copies the
# kernel down and starts it from there.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/.kernel/v7.3.6}
OUT=$ROOT/.bootloader/build-msm8937-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
SERIAL=${SERIAL:-341a366c}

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

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

# SoC- and device-level kernel patches (git-apply, idempotent): the
# .kernel checkout is ignored by git, so the patches under
# soc/qcom/msm8937/linux/patches and
# device/archos/ac55diselfie/linux/patches are the recorded form of every
# local kernel change.
for patch in "$ROOT"/soc/qcom/msm8937/linux/patches/*.patch \
	     "$ROOT"/device/archos/ac55diselfie/linux/patches/*.patch; do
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
CONF_TMP=$(mktemp -d)
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$CONF_TMP" \
	"$KERNEL/.config" \
	"$ROOT/soc/qcom/msm8937/linux/config.fragment" \
	"$ROOT/device/archos/ac55diselfie/linux/config.fragment" >/dev/null
cp "$CONF_TMP/.config" "$KERNEL/.config"
rm -rf "$CONF_TMP"
$KBUILD olddefconfig

# Verify the loop-critical options survived dependency resolution; a silent
# kconfig regression here means no USB, no RPM clocks or no watchdog.
for sym in ARCH_QCOM MSM_GCC_8917 PINCTRL_MSM8917 \
	QCOM_SMEM QCOM_SMD_RPM QCOM_APCS_IPC QCOM_CLK_SMD_RPM QCOM_RPMPD \
	REGULATOR_QCOM_SMD_RPM REGULATOR_FIXED_VOLTAGE \
	SPMI SPMI_MSM_PMIC_ARB MFD_SPMI_PMIC INPUT_PM8941_PWRKEY \
	MMC MMC_SDHCI MMC_SDHCI_PLTFM MMC_SDHCI_MSM \
	PHY_QCOM_USB_HS_28NM USB_CHIPIDEA USB_CHIPIDEA_MSM \
	USB_GADGET USB_CONFIGFS USB_CONFIGFS_ACM USB_CONFIGFS_F_FS USB_F_FS \
	PSTORE PSTORE_RAM PSTORE_CONSOLE PSTORE_PMSG DEVTMPFS QCOM_WDT \
	DEVMEM RD_GZIP; do
	grep -q "^CONFIG_$sym=y" "$KERNEL/.config" || {
		echo "config check: CONFIG_$sym=y missing" >&2
		exit 1
	}
done
grep -q '^CONFIG_STRICT_DEVMEM=y' "$KERNEL/.config" && {
	echo "config check: CONFIG_STRICT_DEVMEM must stay off (init /dev/mem disarm)" >&2
	exit 1
}

# Board DTS into the kernel tree.
cp "$ROOT/device/archos/ac55diselfie/linux/board.dts" \
   "$KERNEL/arch/arm64/boot/dts/qcom/msm8937-ac55diselfie.dts"
if ! grep -q msm8937-ac55diselfie \
	"$KERNEL/arch/arm64/boot/dts/qcom/Makefile"; then
	echo 'dtb-$(CONFIG_ARCH_QCOM) += msm8937-ac55diselfie.dtb' \
		>> "$KERNEL/arch/arm64/boot/dts/qcom/Makefile"
fi

$KBUILD -j"$JOBS" Image qcom/msm8937-ac55diselfie.dtb

# initramfs: static init + gkiw-adbd, plus the dynamic musl busybox from the
# pro1 rootfs (same pattern as the berkeley/dandelion images).
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/root/bin" "$TMP/root/lib"
"$CC" -static -O2 -s -o "$TMP/root/init" \
	"$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-adbd" \
	"$ROOT/global/harness/linux/adbd.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/i2cscan" \
	"$ROOT/global/harness/linux/i2cscan.c"
BUSYBOX=${BUSYBOX:-$ROOT/.bootloader/pro1-rootfs/bin/busybox}
MUSL=${MUSL:-$ROOT/.bootloader/pro1-rootfs/lib/ld-musl-aarch64.so.1}
cp "$BUSYBOX" "$TMP/root/bin/busybox"
# busybox --install symlinks.  busybox's ash runs external commands
# through PATH and never consults the applet table (only the direct
# "busybox <applet>" dispatch does), so without these symlinks the
# shell cannot run touch/ls/stat/... and /bin/pet-wdt silently no-ops
# (its "touch ... || true" masks the 127), the watchdog daemon sees no
# heartbeat stamps and reboots the board ~12 s after boot.  The
# pro1-rootfs bin directory carries the symlink set for this exact
# busybox build; link every symlink found next to $BUSYBOX.
for link in "$(dirname "$BUSYBOX")"/*; do
	[ -L "$link" ] || continue
	ln -sf /bin/busybox "$TMP/root/bin/${link##*/}"
done
cp "$MUSL" "$TMP/root/lib/ld-musl-aarch64.so.1"
ln -sf ld-musl-aarch64.so.1 "$TMP/root/lib/libc.musl-aarch64.so.1"
cp "$ROOT/global/harness/linux/pet-wdt.sh" "$TMP/root/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$TMP/root/bin/logcat"
chmod +x "$TMP/root/init" "$TMP/root/bin/gkiw-adbd" \
	"$TMP/root/bin/busybox" "$TMP/root/bin/pet-wdt" \
	"$TMP/root/bin/logcat" "$TMP/root/bin/i2cscan"

mkdir -p "$OUT"
(cd "$TMP/root" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$OUT/initramfs.cpio.gz"

GKIW_CMDLINE="console=tty0 ignore_loglevel loglevel=8 log_buf_len=1M nokaslr clk_ignore_unused regulator_ignore_unused oops=panic panic=10 androidboot.serialno=$SERIAL" \
	"$ROOT/soc/qcom/msm8937/linux/mklinuximg.sh" \
	"$KERNEL/arch/arm64/boot/Image" \
	"$KERNEL/arch/arm64/boot/dts/qcom/msm8937-ac55diselfie.dtb" \
	"$OUT/initramfs.cpio.gz" \
	"$OUT/boot-linux.img"

echo "built: $OUT/boot-linux.img"
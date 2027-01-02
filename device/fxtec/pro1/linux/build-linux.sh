#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the F(x)tec Pro1 Linux kernel, DTB, and bootable development image.
#
# Usage:
#   device/fxtec/pro1/linux/build-linux.sh [--kernel <dir>]
#
# Environment:
#   KERNEL         kernel checkout (default: .kernel/pro1-6.18, a git
#                  worktree of .kernel/linux-6.18.y so other ports' local changes
#                  never leak into this build)
#   JOBS           parallel build jobs
#   CROSS_COMPILE  default: aarch64-linux-gnu-
#   SERIAL         USB serial for androidboot.serialno (default 530e1917)
#   ROOTFS         Alpine aarch64 tree providing busybox/musl/iw/wpa
#                  (default .bootloader/pro1-rootfs)
#   FW_INITRAMFS   initramfs archive supplying /lib/firmware/qcom/msm8998/fxtec
#                  and /lib/firmware/ath10k/WCN3990/hw1.0 (default
#                  .bootloader/pro1-initramfs.cpio.gz)

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
DEV=$ROOT/device/fxtec/pro1
KERNEL=${KERNEL:-$ROOT/.kernel/pro1-6.18}
OUT=$ROOT/.bootloader/build-msm8998-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
SERIAL=${SERIAL:-530e1917}
ROOTFS=${ROOTFS:-$ROOT/.bootloader/pro1-rootfs}
FW_INITRAMFS=${FW_INITRAMFS:-$ROOT/.bootloader/pro1-initramfs.cpio.gz}

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

if [ ! -f "$KERNEL/Makefile" ]; then
	echo "creating kernel worktree $KERNEL from .kernel/linux-6.18.y"
	git -C "$ROOT/.kernel/linux-6.18.y" worktree prune
	git -C "$ROOT/.kernel/linux-6.18.y" worktree add --detach "$KERNEL" HEAD
fi

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

for patch in "$ROOT"/soc/qcom/linux/patches/0008-firmware-qcom-scm-qseecom-transport.patch \
	     "$ROOT"/soc/qcom/msm8998/linux/patches/*.patch \
	     "$DEV"/linux/patches/*.patch; do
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

# Shared in-tree driver from global/drivers/iio/common/qcom_smgr.
mkdir -p "$KERNEL/drivers/iio/common/qcom_smgr"
cp "$ROOT"/global/drivers/iio/common/qcom_smgr/* \
   "$KERNEL/drivers/iio/common/qcom_smgr/"
if ! grep -q 'qcom_smgr/Kconfig' "$KERNEL/drivers/iio/common/Kconfig"; then
	sed -i '/ms_sensors\/Kconfig/a source "drivers/iio/common/qcom_smgr/Kconfig"' \
		"$KERNEL/drivers/iio/common/Kconfig"
fi
if ! grep -q 'qcom_smgr/' "$KERNEL/drivers/iio/common/Makefile"; then
	sed -i '/ms_sensors\//a obj-y += qcom_smgr/' \
		"$KERNEL/drivers/iio/common/Makefile"
fi

# MSM8998 NoC interconnect driver from global/drivers/interconnect/qcom/msm8998
# (copied in-tree so usb3/ufshc/mdss_mdp/adreno do not defer waiting for a module).
cp "$ROOT/global/drivers/interconnect/qcom/msm8998/msm8998.c" \
   "$KERNEL/drivers/interconnect/qcom/msm8998.c"

$KBUILD defconfig
CONF_TMP=$(mktemp -d)
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$CONF_TMP" \
	"$KERNEL/.config" \
	"$ROOT/soc/qcom/msm8998/linux/config.fragment" \
	"$DEV/linux/config.fragment" >/dev/null
cp "$CONF_TMP/.config" "$KERNEL/.config"
rm -rf "$CONF_TMP"
$KBUILD olddefconfig

$KBUILD -j"$JOBS" Image qcom/msm8998-fxtec-pro1.dtb

mkdir -p "$OUT"
cp "$KERNEL/arch/arm64/boot/Image" "$OUT/Image"
cp "$KERNEL/arch/arm64/boot/dts/qcom/msm8998-fxtec-pro1.dtb" \
   "$OUT/msm8998-fxtec-pro1.dtb"

echo "built: $OUT/Image"
echo "built: $OUT/msm8998-fxtec-pro1.dtb"

# Build out-of-tree Pro1 drivers from global/drivers/.
[ -f "$KERNEL/vmlinux.symvers" ] && [ ! -f "$KERNEL/Module.symvers" ] && \
	cp "$KERNEL/vmlinux.symvers" "$KERNEL/Module.symvers"
OOT_OUT=$OUT/modules
mkdir -p "$OOT_OUT"
OOT_SRC=/tmp/pro1-oot-src
for mod in \
	tee/qseecom \
	media/i2c/s5k4h7 \
	media/i2c/imx363 \
	media/i2c/gc5025 \
	media/i2c/lc898217xc \
	input/misc/qcom-spmi-haptics \
	power/supply/qcom_fg \
	power/supply/qcom_smb138x; do
	name=$(basename "$mod")
	rm -rf "$OOT_SRC/$name"
	mkdir -p "$OOT_SRC/$name"
	cp "$ROOT/global/drivers/$mod/"*.c "$OOT_SRC/$name/"
	if [ -f "$ROOT/global/drivers/$mod/Kbuild" ]; then
		cp "$ROOT/global/drivers/$mod/Kbuild" "$OOT_SRC/$name/"
	else
		printf 'obj-m += %s.o\n' "$name" > "$OOT_SRC/$name/Kbuild"
	fi
	$KBUILD M="$OOT_SRC/$name" modules
	cp "$OOT_SRC/$name/"*.ko "$OOT_OUT/"
	echo "built: $OOT_OUT/$(basename "$OOT_SRC/$name/"*.ko)"
done

# Build a self-contained ADB + WiFi boot image when ROOTFS is available.
[ -x "$ROOTFS/bin/busybox" ] || exit 0

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
R=$TMP/root
mkdir -p "$R/bin" "$R/sbin" "$R/usr/bin" "$R/usr/sbin" "$R/lib" "$R/usr/lib" \
	"$R/lib/modules" "$R/etc/gkiw" "$R/lib/firmware" "$R/tmp" "$R/run" "$R/var/run" "$R/mnt"

cp "$OOT_OUT/"*.ko "$R/lib/modules/"

"$CC" -static -O2 -s -o "$R/init" "$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-adbd" "$ROOT/global/harness/linux/adbd.c"
"$CC" -static -O2 -s -o "$R/bin/diag-router" "$ROOT/device/freebox/fbx7hd/linux/diag-router.c"
"$CC" -static -O2 -s -o "$R/bin/rmtfs" "$ROOT/soc/qcom/rmtfs.c"
"$CC" -static -O2 -s -o "$R/bin/tqftpserv" "$ROOT/device/freebox/fbx7hd/linux/tqftpserv.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-bt" "$ROOT/global/harness/linux/gkiw-bt.c"
cp "$ROOT/device/freebox/fbx7hd/linux/firmware/regulatory.db" "$R/lib/firmware/regulatory.db"
cp "$ROOT/device/freebox/fbx7hd/linux/firmware/regulatory.db.p7s" "$R/lib/firmware/regulatory.db.p7s"
cp "$ROOT/global/harness/linux/pet-wdt.sh" "$R/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$R/bin/logcat"
cp "$ROOT/global/harness/linux/gkiw-wifi-up.sh" "$R/bin/gkiw-wifi-up"
cp "$ROOT/global/harness/linux/gkiw-wifi-dhcpc.sh" "$R/bin/gkiw-wifi-dhcpc"
cp "$DEV/linux/boot.sh" "$R/etc/gkiw/boot.sh"

cp "$ROOTFS/bin/busybox" "$R/bin/busybox"
for d in bin sbin usr/bin usr/sbin; do
	[ -d "$ROOTFS/$d" ] || continue
	for link in "$ROOTFS/$d"/*; do
		[ -L "$link" ] || continue
		case "$(readlink "$link")" in
		*busybox) ln -sf /bin/busybox "$R/$d/${link##*/}" ;;
		esac
	done
done
cp "$ROOTFS/lib/ld-musl-aarch64.so.1" "$R/lib/"
ln -sf ld-musl-aarch64.so.1 "$R/lib/libc.musl-aarch64.so.1"

add_bin() {
	src=$ROOTFS/$1
	[ -e "$src" ] || return 0
	mkdir -p "$R/$(dirname "$1")"
	cp -L "$src" "$R/$1"
	"${CROSS_COMPILE}readelf" -d "$src" 2>/dev/null |
		sed -n 's/.*Shared library: \[\(.*\)\]/\1/p' |
		while read -r lib; do
			for dir in lib usr/lib; do
				if [ -e "$ROOTFS/$dir/$lib" ] && [ ! -e "$R/$dir/$lib" ]; then
					cp -L "$ROOTFS/$dir/$lib" "$R/$dir/$lib"
					add_bin "$dir/$lib"
				fi
			done
		done
}
for b in usr/sbin/iw sbin/iw usr/sbin/wpa_supplicant sbin/wpa_supplicant \
	usr/sbin/wpa_cli sbin/wpa_cli; do
	add_bin "$b"
done

if [ -f "$FW_INITRAMFS" ]; then
	(cd "$R" && zcat "$FW_INITRAMFS" | cpio -id \
		'lib/firmware/ath10k/*' \
		'lib/firmware/qcom/msm8998/fxtec/adsp.mbn' \
		'lib/firmware/qcom/msm8998/fxtec/adspr.jsn' \
		'lib/firmware/qcom/msm8998/fxtec/adspua.jsn' \
		'lib/firmware/qcom/msm8998/fxtec/slpi_v2.mbn' \
		'lib/firmware/qcom/msm8998/fxtec/slpir.jsn' \
		'lib/firmware/qcom/msm8998/fxtec/slpius.jsn' \
		'lib/firmware/qcom/msm8998/fxtec/a540_zap.mbn' \
		'lib/firmware/qcom/msm8998/fxtec/mba.mbn' \
		'lib/firmware/qcom/msm8998/fxtec/modem.mbn' \
		'lib/firmware/qcom/msm8998/fxtec/wlanmdsp.mbn' \
		'lib/firmware/qcom/msm8998/fxtec/modemuw.jsn' \
		'lib/firmware/qcom/msm8998/fxtec/modemr.jsn' \
		'lib/firmware/qcom/msm8998/fxtec/ipa_fws.*' \
		'lib/firmware/sns.reg' 2>/dev/null)
fi
if [ -f "$HOME/tmp/firmware-pro1/sns.reg" ]; then
	mkdir -p "$R/lib/firmware/qcom/msm8998/fxtec"
	cp "$HOME/tmp/firmware-pro1/sns.reg" "$R/lib/firmware/qcom/msm8998/fxtec/sns.reg"
fi

# Adreno 540 microcode/GPMU firmware (generic linux-firmware blobs).
if [ ! -e "$R/lib/firmware/qcom/a530_pm4.fw" ]; then
	if [ -f /lib/firmware/qcom/a530_pm4.fw ] &&
	   [ -f /lib/firmware/qcom/a530_pfp.fw ] &&
	   [ -f /lib/firmware/qcom/a540_gpmu.fw2 ]; then
		mkdir -p "$R/lib/firmware/qcom"
		cp -L /lib/firmware/qcom/a530_pm4.fw \
			/lib/firmware/qcom/a530_pfp.fw \
			/lib/firmware/qcom/a540_gpmu.fw2 \
			"$R/lib/firmware/qcom/"
	elif [ -f "$ROOT/.bootloader/build-fbx7hd-linux/initramfs.cpio.gz" ]; then
		(cd "$R" && zcat "$ROOT/.bootloader/build-fbx7hd-linux/initramfs.cpio.gz" | \
			cpio -id \
			'lib/firmware/qcom/a530_pm4.fw' \
			'lib/firmware/qcom/a530_pfp.fw' \
			'lib/firmware/qcom/a540_gpmu.fw2' 2>/dev/null)
	fi
fi

# WCN3990 Bluetooth firmware from host linux-firmware if not already present.
if [ ! -e "$R/lib/firmware/qca/crbtfw21.tlv" ] &&
   [ ! -e "$R/lib/firmware/qca/crbtfw21.tlv.zst" ] &&
   [ -d /lib/firmware/qca ]; then
	mkdir -p "$R/lib/firmware/qca"
	for f in /lib/firmware/qca/crbtfw*.tlv* /lib/firmware/qca/crnv*.bin*; do
		[ -e "$f" ] && cp -L "$f" "$R/lib/firmware/qca/"
	done
fi

WIFI_ENV=${WIFI_ENV:-$HOME/.config/gkiw/wifi.env}
if [ -f "$WIFI_ENV" ]; then
	# shellcheck disable=SC1090
	. "$WIFI_ENV"
	mkdir -p "$R/etc/wpa_supplicant"
	{
		echo "ctrl_interface=/run/wpa_supplicant"
		echo "update_config=0"
		wpa_passphrase "$WIFI_SSID" "$WIFI_PSK" | grep -v '#psk='
	} > "$R/etc/wpa_supplicant/wpa_supplicant.conf"
	chmod 600 "$R/etc/wpa_supplicant/wpa_supplicant.conf"
fi

chmod +x "$R/init" "$R/bin/busybox" "$R/bin/gkiw-adbd" "$R/bin/pet-wdt" \
	"$R/bin/logcat" "$R/bin/rmtfs" "$R/bin/tqftpserv" "$R/bin/gkiw-bt" \
	"$R/bin/gkiw-wifi-up" "$R/bin/gkiw-wifi-dhcpc" "$R/etc/gkiw/boot.sh"

(cd "$R" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$OUT/initramfs.cpio.gz"

CMDLINE="loglevel=4 nokaslr oops=panic panic=10 watchdog.open_timeout=60 androidboot.serialno=$SERIAL ${EXTRA_CMDLINE:-}"

GKIW_BOOTIMG_HEADER_SIZE=0 \
GKIW_BOOTIMG_COMPRESS=gzip \
GKIW_BOOTIMG_BASE=0x80000000 \
GKIW_BOOTIMG_PAGESIZE=4096 \
GKIW_BOOTIMG_KERNEL_OFFSET=0x08000000 \
GKIW_BOOTIMG_RAMDISK_OFFSET=0x10000000 \
GKIW_BOOTIMG_SECOND_OFFSET=0x0f000000 \
GKIW_BOOTIMG_TAGS_OFFSET=0x00000100 \
GKIW_BOOTIMG_RAMDISK="$OUT/initramfs.cpio.gz" \
GKIW_BOOTIMG_SECOND="$OUT/msm8998-fxtec-pro1.dtb" \
GKIW_BOOTIMG_CMDLINE="$CMDLINE" \
	"$ROOT/global/harness/2ndstage/scripts/mkbootimg.sh" \
	"$OUT/Image" "$OUT/boot-linux.img"

echo "built: $OUT/boot-linux.img"

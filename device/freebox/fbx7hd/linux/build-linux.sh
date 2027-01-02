#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the gki_world mainline Linux image for the Freebox fbx7hd module
# (APQ8098, "batfish") on its USB2-only carrier.
#
# Usage:
#   device/freebox/fbx7hd/linux/build-linux.sh [--kernel <dir>]
#
# Environment:
#   KERNEL         kernel checkout (default: .kernel/fbx7hd-6.18, a git
#                  worktree of .kernel/linux-6.18.y so other ports' local
#                  changes never leak into this build)
#   JOBS           parallel build jobs
#   CROSS_COMPILE  default: aarch64-linux-gnu-
#   SERIAL         USB serial for androidboot.serialno (default 2369662923)
#   FBX_FW         directory with the WiFi/remoteproc firmware tree to copy
#                  under /lib/firmware (default ~/tmp/fbx7hd-fw, optional)
#   ROOTFS         Alpine aarch64 tree providing busybox/musl/iw/wpa
#                  (default .bootloader/pro1-rootfs)
#
# Output: .bootloader/build-fbx7hd-linux/boot-linux.img, an Android v0 boot
# image (gzip Image, initramfs, DTB in `second`).  The kernel/ramdisk load
# addresses are the Android defaults, which makes the 2ndstage U-Boot place
# them at its own kernel_addr_r/ramdisk_addr_r.
#
#   fastboot -s 2369662923 boot .bootloader/build-fbx7hd-linux/boot-linux.img

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
DEV=$ROOT/device/freebox/fbx7hd
KERNEL=${KERNEL:-$ROOT/.kernel/fbx7hd-6.18}
OUT=$ROOT/.bootloader/build-fbx7hd-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
SERIAL=${SERIAL:-2369662923}
FBX_FW=${FBX_FW:-$HOME/tmp/firmware-fbx7hd}
ROOTFS=${ROOTFS:-$ROOT/.bootloader/pro1-rootfs}
DTB_NAME=apq8098-freebox-fbx7hd-batfish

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

for patch in "$ROOT"/soc/qcom/msm8998/linux/patches/*.patch \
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

$KBUILD defconfig
CONF_TMP=$(mktemp -d)
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$CONF_TMP" \
	"$KERNEL/.config" "$ROOT/soc/qcom/msm8998/linux/config.fragment" \
	"$DEV/linux/config.fragment" >/dev/null
cp "$CONF_TMP/.config" "$KERNEL/.config"
rm -rf "$CONF_TMP"
$KBUILD olddefconfig

# Loop-critical options must survive dependency resolution.
for sym in ARCH_QCOM USB_DWC3 USB_DWC3_QCOM PHY_QCOM_QUSB2 USB_CONFIGFS \
	USB_CONFIGFS_ACM USB_CONFIGFS_F_FS USB_F_FS QCOM_WDT PM8916_WATCHDOG \
	POWER_RESET_QCOM_PON SCSI_UFS_QCOM PSTORE_RAM DEVTMPFS DEVMEM RD_GZIP; do
	grep -q "^CONFIG_$sym=y" "$KERNEL/.config" || {
		echo "config check: CONFIG_$sym=y missing" >&2
		exit 1
	}
done
if grep -q '^CONFIG_STRICT_DEVMEM=y' "$KERNEL/.config"; then
	echo "config check: CONFIG_STRICT_DEVMEM must stay off" >&2
	exit 1
fi

# DTS_DEFINES="FBX_RPM_REGULATORS FBX_UFS FBX_PMICS FBX_I2C FBX_CPUFREQ FBX_BT FBX_HDMI" (+ FBX_WIFI, FBX_GPU when FW present)
FBX_MSS_FW_DIR=${FBX_MSS_FW_DIR:-qcom/apq8098/freebox}
FBX_MSS_FW_MODEM_FILE=${FBX_MSS_FW_MODEM_FILE:-modem.mdt}
if [ -z "${DTS_DEFINES+x}" ]; then
	DTS_DEFINES="FBX_RPM_REGULATORS FBX_UFS FBX_PMICS FBX_I2C FBX_CPUFREQ FBX_BT FBX_HDMI"
	if [ -f "$FBX_FW/firmware/image/mba.mbn" ] ||
	   [ -f "$FBX_FW/$FBX_MSS_FW_DIR/mba.mbn" ]; then
		DTS_DEFINES="$DTS_DEFINES FBX_WIFI"
	fi
	if [ -f "$FBX_FW/a540_zap.mdt" ] ||
	   [ -f "$FBX_FW/$FBX_MSS_FW_DIR/a540_zap.mdt" ]; then
		DTS_DEFINES="$DTS_DEFINES FBX_GPU"
	fi
	if [ -f "$FBX_FW/firmware/image/venus.mdt" ] ||
	   [ -f "$FBX_FW/$FBX_MSS_FW_DIR/venus.mdt" ]; then
		DTS_DEFINES="$DTS_DEFINES FBX_VENUS"
	fi
fi
{
	for d in $DTS_DEFINES; do
		echo "#define $d"
	done
	echo "#define FBX_MSS_FW_MBA \"$FBX_MSS_FW_DIR/mba.mbn\""
	echo "#define FBX_MSS_FW_MODEM \"$FBX_MSS_FW_DIR/$FBX_MSS_FW_MODEM_FILE\""
	echo "#define FBX_GPU_ZAP_FW \"$FBX_MSS_FW_DIR/a540_zap.mdt\""
	echo "#define FBX_VENUS_FW \"$FBX_MSS_FW_DIR/venus.mdt\""
	cat "$DEV/linux/board.dts"
} > "$KERNEL/arch/arm64/boot/dts/qcom/$DTB_NAME.dts"
grep -q "$DTB_NAME" "$KERNEL/arch/arm64/boot/dts/qcom/Makefile" ||
	echo "dtb-\$(CONFIG_ARCH_QCOM) += $DTB_NAME.dtb" \
		>> "$KERNEL/arch/arm64/boot/dts/qcom/Makefile"

$KBUILD -j"$JOBS" Image "qcom/$DTB_NAME.dtb"

# initramfs: static init + gkiw-adbd, the Alpine musl busybox and tools.
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
R=$TMP/root
mkdir -p "$R/bin" "$R/sbin" "$R/lib" "$R/usr/bin" "$R/usr/sbin" "$R/usr/lib" \
	"$R/etc/gkiw" "$R/lib/firmware" "$R/tmp" "$R/run" "$R/var/run" "$R/mnt"
"$CC" -static -O2 -s -o "$R/init" "$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-adbd" "$ROOT/global/harness/linux/adbd.c"
cp "$ROOTFS/bin/busybox" "$R/bin/busybox"
for d in bin sbin usr/bin usr/sbin; do
	for link in "$ROOTFS/$d"/*; do
		[ -L "$link" ] || continue
		case "$(readlink "$link")" in
		*busybox) ln -sf /bin/busybox "$R/$d/${link##*/}" ;;
		esac
	done
done
cp "$ROOTFS/lib/ld-musl-aarch64.so.1" "$R/lib/"
ln -sf ld-musl-aarch64.so.1 "$R/lib/libc.musl-aarch64.so.1"

# Copy a dynamic Alpine binary plus the libraries it needs.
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
for b in usr/sbin/iw sbin/wpa_supplicant usr/sbin/wpa_supplicant \
	sbin/wpa_cli usr/sbin/wpa_cli sbin/iw usr/bin/lspci usr/sbin/lspci; do
	add_bin "$b"
done

cp "$ROOT/global/harness/linux/pet-wdt.sh" "$R/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$R/bin/logcat"
"$CC" -static -O2 -s -o "$R/bin/i2cscan" "$ROOT/global/harness/linux/i2cscan.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-bt" "$ROOT/global/harness/linux/gkiw-bt.c"
"$CC" -static -O2 -s -o "$R/bin/rmtfs" "$DEV/linux/rmtfs.c"
"$CC" -static -O2 -s -o "$R/bin/tqftpserv" "$DEV/linux/tqftpserv.c"
cp "$DEV/linux/boot.sh" "$R/etc/gkiw/boot.sh"
cp "$ROOT/global/harness/linux/gkiw-wifi-up.sh" "$R/bin/gkiw-wifi-up"
cp "$ROOT/global/harness/linux/gkiw-wifi-dhcpc.sh" "$R/bin/gkiw-wifi-dhcpc"
chmod +x "$R/init" "$R/bin/busybox" "$R/bin/gkiw-adbd" "$R/bin/pet-wdt" \
	"$R/bin/logcat" "$R/bin/i2cscan" "$R/bin/gkiw-bt" "$R/bin/rmtfs" \
	"$R/bin/tqftpserv" "$R/bin/gkiw-wifi-up" "$R/bin/gkiw-wifi-dhcpc"

if [ -d "$FBX_FW/firmware/image" ]; then
	mkdir -p "$R/lib/firmware/$FBX_MSS_FW_DIR" \
		 "$R/lib/firmware/ath10k/WCN3990/hw1.0" \
		 "$R/lib/firmware/qcom"
	for f in mba.mbn modem.mdt modem.b* wlanmdsp.mbn modemuw.jsn data.msc venus.mdt venus.b* adsp.mdt adsp.b*; do
		for p in "$FBX_FW/firmware/image"/$f; do
			[ -e "$p" ] && cp -L "$p" "$R/lib/firmware/$FBX_MSS_FW_DIR/"
		done
	done
	for p in "$FBX_FW"/a540_zap.*; do
		[ -e "$p" ] && cp -L "$p" "$R/lib/firmware/$FBX_MSS_FW_DIR/"
	done
	for f in a530_pm4.fw a530_pfp.fw a540_gpmu.fw2; do
		[ -e "$FBX_FW/$f" ] && cp -L "$FBX_FW/$f" "$R/lib/firmware/qcom/"
	done
	[ -e "$FBX_FW/firmware/image/bdwlan.bin" ] &&
		cp -L "$FBX_FW/firmware/image/bdwlan.bin" \
		      "$R/lib/firmware/ath10k/WCN3990/hw1.0/board.bin"
	for f in /lib/firmware/ath10k/WCN3990/hw1.0/firmware-5.bin*; do
		[ -e "$f" ] && cp -L "$f" "$R/lib/firmware/ath10k/WCN3990/hw1.0/"
	done
elif [ -d "$FBX_FW" ]; then
	cp -a "$FBX_FW"/. "$R/lib/firmware/"
fi
# WCN3990 Bluetooth firmware from host linux-firmware if not already provided.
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

LOCAL_OVERLAY=${LOCAL_OVERLAY:-$HOME/.config/gkiw/overlay}
[ -d "$LOCAL_OVERLAY" ] && cp -a "$LOCAL_OVERLAY"/. "$R/"

mkdir -p "$OUT"
(cd "$R" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$OUT/initramfs.cpio.gz"
cp "$KERNEL/arch/arm64/boot/dts/qcom/$DTB_NAME.dtb" "$OUT/"

GPU_CMDLINE=
case " $DTS_DEFINES " in
*" FBX_GPU "*) GPU_CMDLINE="msm.separate_gpu_kms=1" ;;
esac
case " $DTS_DEFINES " in
*" FBX_HDMI "*) GPU_CMDLINE="${GPU_CMDLINE:+$GPU_CMDLINE }msm.dpu_use_virtual_planes=1" ;;
esac
CMDLINE="ignore_loglevel loglevel=8 nokaslr clk_ignore_unused pd_ignore_unused oops=panic panic=10 watchdog.open_timeout=60 androidboot.serialno=$SERIAL $GPU_CMDLINE ${EXTRA_CMDLINE:-}"

GKIW_BOOTIMG_HEADER_SIZE=0 \
GKIW_BOOTIMG_COMPRESS=gzip \
GKIW_BOOTIMG_BASE=0x10000000 \
GKIW_BOOTIMG_PAGESIZE=4096 \
GKIW_BOOTIMG_KERNEL_OFFSET=0x00008000 \
GKIW_BOOTIMG_RAMDISK_OFFSET=0x01000000 \
GKIW_BOOTIMG_SECOND_OFFSET=0x00f00000 \
GKIW_BOOTIMG_TAGS_OFFSET=0x00000100 \
GKIW_BOOTIMG_RAMDISK="$OUT/initramfs.cpio.gz" \
GKIW_BOOTIMG_SECOND="$OUT/$DTB_NAME.dtb" \
GKIW_BOOTIMG_CMDLINE="$CMDLINE" \
	"$ROOT/global/harness/2ndstage/scripts/mkbootimg.sh" \
	"$KERNEL/arch/arm64/boot/Image" "$OUT/boot-linux.img"

echo "built: $OUT/boot-linux.img"

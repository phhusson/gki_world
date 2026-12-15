#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the gki_world USB ACM shell initramfs (plus the unauthenticated
# gkiw-adbd daemon for adb shell/exec-out/push/pull over FunctionFS).
#
# Usage: BUSYBOX=/path/to/aarch64-static-busybox build-initramfs.sh [output]
#
# The busybox binary must be statically linked for aarch64. The result is a
# gzip-compressed cpio archive with /init and /bin/busybox.
#
# INITRAMFS_OVERLAY=/path/to/dir copies a device-specific root overlay
# (for example /etc/gkiw/boot.sh) into the initramfs.
#
# AC50FHE_FW=/path/to/fw (default ~/tmp/ac50fhe-fw) adds the WCNSS firmware
# from non-hlos/image/wcnss.* and WCNSS_qcom_wlan_nv.bin to
# /lib/firmware/qcom. The blobs are extracted from the stock ROM dump.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
OUT=${1:-$ROOT/.bootloader/build-g12a/gkiw-acm-initramfs.cpio.gz}
BUSYBOX=${BUSYBOX:-}
CC=${CC:-aarch64-linux-gnu-gcc}
CFLAGS=${CFLAGS:-}

[ -n "$BUSYBOX" ] || {
	echo "build-initramfs: set BUSYBOX to a static aarch64 busybox" >&2
	exit 1
}
[ -f "$BUSYBOX" ] || {
	echo "build-initramfs: no such busybox: $BUSYBOX" >&2
	exit 1
}

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/root/bin"

"$CC" -static -O2 $CFLAGS -o "$TMP/root/init" "$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-adbd" "$ROOT/global/harness/linux/adbd.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-i2c" "$ROOT/global/harness/linux/gkiw-i2c.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-drmtest" "$ROOT/global/harness/linux/gkiw-drmtest.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-refresh-demo" "$ROOT/global/harness/linux/gkiw-refresh-demo.c" -lm
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-gputest" "$ROOT/global/harness/linux/gkiw-gputest.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-vib" "$ROOT/global/harness/linux/gkiw-vib.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-vibtest" "$ROOT/global/harness/linux/gkiw-vibtest.c" -lm
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-aplay" "$ROOT/global/harness/linux/gkiw-aplay.c" -lm
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-amixer" "$ROOT/global/harness/linux/gkiw-amixer.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-jack" "$ROOT/global/harness/linux/gkiw-jack.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-arec" "$ROOT/global/harness/linux/gkiw-arec.c" -lm
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-audiotest" "$ROOT/global/harness/linux/gkiw-audiotest.c" -lm
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-vcm" "$ROOT/global/harness/linux/gkiw-vcm.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-bt" "$ROOT/global/harness/linux/gkiw-bt.c"

# QMI LOC GNSS helper (needs an armhf libqmi/libqrtr/glib dev sysroot).
if [ -n "${QMI_SYSROOT:-}" ]; then
	QMI_ROOTFS=${QMI_ROOTFS:-$QMI_SYSROOT}
	QMI_PC_LIBDIR=${QMI_PC_LIBDIR:-$QMI_SYSROOT/usr/lib/arm-linux-gnueabihf/pkgconfig:$QMI_SYSROOT/usr/share/pkgconfig}
	QMI_CFLAGS=$(PKG_CONFIG_SYSROOT_DIR=$QMI_SYSROOT PKG_CONFIG_LIBDIR=$QMI_PC_LIBDIR pkg-config --cflags qmi-glib qrtr-glib)
	QMI_LIBS=$(PKG_CONFIG_SYSROOT_DIR=$QMI_SYSROOT PKG_CONFIG_LIBDIR=$QMI_PC_LIBDIR pkg-config --libs qmi-glib qrtr-glib)
	"$CC" --sysroot=$QMI_SYSROOT -Wl,--sysroot=$QMI_SYSROOT $QMI_CFLAGS \
		-O2 -o "$TMP/root/bin/gkiw-gnss" "$ROOT/global/harness/linux/gkiw-gnss.c" \
		$QMI_LIBS -L"$QMI_ROOTFS/usr/lib/arm-linux-gnueabihf"
	echo "initramfs: added gkiw-gnss"
fi
# Optional out-of-tree modules: build the gki_world modules against KERNEL_DIR
# and install the .ko files for the boot hook (or insmod) to load.
if [ -n "${KERNEL_DIR:-}" ]; then
	KARCH=${KARCH:-arm}
	: "${CROSS_COMPILE:=arm-linux-gnueabihf-}"
	[ -f "$KERNEL_DIR/Module.symvers" ] || {
		echo "build-initramfs: $KERNEL_DIR/Module.symvers is missing;" >&2
		echo "  run 'make -C $KERNEL_DIR ARCH=$KARCH CROSS_COMPILE=$CROSS_COMPILE modules' once" >&2
		exit 1
	}
	make -C "$KERNEL_DIR" M="$ROOT" ARCH="$KARCH" \
	     CROSS_COMPILE="$CROSS_COMPILE" modules
	mkdir -p "$TMP/root/lib/modules"
	find "$ROOT/global" -name '*.ko' -exec cp {} "$TMP/root/lib/modules/" \;
	echo "initramfs: added modules from $ROOT/global"
fi

if [ -n "${INITRAMFS_OVERLAY:-}" ]; then
	[ -d "$INITRAMFS_OVERLAY" ] || {
		echo "build-initramfs: no such overlay: $INITRAMFS_OVERLAY" >&2
		exit 1
	}
	cp -a "$INITRAMFS_OVERLAY/." "$TMP/root/"
	echo "initramfs: added overlay $INITRAMFS_OVERLAY"
fi

# Optional armv7 userspace tree (Debian/Ubuntu armhf root with the dynamic
# loader and libraries).  Used for qmicli/rmtfs, which are not practical to
# build statically against glib.
if [ -n "${ARMV7_ROOT:-}" ]; then
	[ -d "$ARMV7_ROOT" ] || {
		echo "build-initramfs: no such armv7 root: $ARMV7_ROOT" >&2
		exit 1
	}
	cp -a "$ARMV7_ROOT/." "$TMP/root/"
	echo "initramfs: added armv7 root $ARMV7_ROOT"
fi

FW=${AC50FHE_FW:-$HOME/tmp/ac50fhe-fw}
if [ -d "$FW/non-hlos/image" ] && [ -f "$FW/WCNSS_qcom_wlan_nv.bin" ]; then
	mkdir -p "$TMP/root/lib/firmware/qcom"
	cp "$FW/non-hlos/image/wcnss.mdt" "$TMP/root/lib/firmware/qcom/"
	cp "$FW"/non-hlos/image/wcnss.b* "$TMP/root/lib/firmware/qcom/"
	cp "$FW/WCNSS_qcom_wlan_nv.bin" "$TMP/root/lib/firmware/qcom/"
	echo "initramfs: added WCNSS firmware from $FW"
fi

if [ -f "$FW/non-hlos/image/modem.mdt" ]; then
	mkdir -p "$TMP/root/lib/firmware/qcom/msm8909"
	cp "$FW/non-hlos/image/mba.mbn" "$TMP/root/lib/firmware/qcom/msm8909/"
	cp "$FW/non-hlos/image/modem.mdt" "$TMP/root/lib/firmware/qcom/msm8909/"
	cp "$FW"/non-hlos/image/modem.b* "$TMP/root/lib/firmware/qcom/msm8909/"
	echo "initramfs: added modem firmware from $FW"
fi

# Adreno a3xx firmware, needed for the GPU render node.
GPU_FW=${GPU_FW:-/usr/lib/firmware/qcom}
for f in a300_pfp.fw a300_pm4.fw; do
	if [ -f "$GPU_FW/$f" ]; then
		mkdir -p "$TMP/root/lib/firmware/qcom"
		cp "$GPU_FW/$f" "$TMP/root/lib/firmware/qcom/"
	elif [ -f "$GPU_FW/$f.zst" ] && command -v zstd >/dev/null 2>&1; then
		mkdir -p "$TMP/root/lib/firmware/qcom"
		zstd -d -q -o "$TMP/root/lib/firmware/qcom/$f" "$GPU_FW/$f.zst"
	else
		echo "initramfs: $f not found, GPU will not load" >&2
	fi
done

cp "$BUSYBOX" "$TMP/root/bin/busybox"
chmod +x "$TMP/root/init" "$TMP/root/bin/gkiw-i2c" "$TMP/root/bin/gkiw-adbd" "$TMP/root/bin/busybox"

cp "$ROOT/global/harness/linux/gkiw-modem-up.sh" "$TMP/root/bin/gkiw-modem-up"
cp "$ROOT/global/harness/linux/gkiw-modem-scan.sh" "$TMP/root/bin/gkiw-modem-scan"
cp "$ROOT/global/harness/linux/gkiw-smd-prealloc.sh" "$TMP/root/bin/gkiw-smd-prealloc"
cp "$ROOT/global/harness/linux/gkiw-mic-on.sh" "$TMP/root/bin/gkiw-mic-on"
cp "$ROOT/global/harness/linux/pet-wdt.sh" "$TMP/root/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$TMP/root/bin/logcat"
chmod +x "$TMP/root/bin/gkiw-modem-up" "$TMP/root/bin/gkiw-modem-scan" \
	"$TMP/root/bin/gkiw-smd-prealloc" "$TMP/root/bin/gkiw-mic-on" "$TMP/root/bin/pet-wdt" "$TMP/root/bin/logcat"

if [ -n "${RMTFS:-}" ] && [ -x "$RMTFS" ]; then
	cp "$RMTFS" "$TMP/root/bin/rmtfs"
	echo "initramfs: added rmtfs from $RMTFS"
fi

if [ -n "${IW:-}" ] && [ -x "$IW" ]; then
	cp "$IW" "$TMP/root/bin/iw"
	echo "initramfs: added iw from $IW"
fi

mkdir -p "$(dirname "$OUT")"
(cd "$TMP/root" && find . | cpio -o -H newc 2>/dev/null | gzip -9) > "$OUT"
echo "built: $OUT"

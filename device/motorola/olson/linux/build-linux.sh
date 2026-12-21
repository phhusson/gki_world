#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the Motorola Razr 2019 (olson) mainline Linux kernel, DTB, and boot
# image for the gki_world U-Boot second stage.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
DEV=$ROOT/device/motorola/olson
KERNEL=${KERNEL:-$ROOT/.kernel/olson-6.18}
OUT=$ROOT/.bootloader/build-olson-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
SERIAL=${SERIAL:-ZF6225P53D}
ROOTFS=${ROOTFS:-$ROOT/.bootloader/alpine-root}

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

# Install board DTS into kernel tree.
DTS_DIR=$KERNEL/arch/arm64/boot/dts/qcom
cp "$DEV/linux/board.dts" "$DTS_DIR/sdm670-motorola-olson.dts"
if ! grep -q "sdm670-motorola-olson.dtb" "$DTS_DIR/Makefile"; then
	sed -i '/sdm670-google-sargo.dtb/a dtb-$(CONFIG_ARCH_QCOM)\t+= sdm670-motorola-olson.dtb' \
		"$DTS_DIR/Makefile"
fi

if [ ! -f "$KERNEL/.config" ]; then
	$KBUILD defconfig
fi

CONF_TMP=$(mktemp -d)
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$CONF_TMP" \
	"$KERNEL/.config" \
	"$DEV/linux/config.fragment" >/dev/null
cp "$CONF_TMP/.config" "$KERNEL/.config"
rm -rf "$CONF_TMP"
$KBUILD olddefconfig

$KBUILD -j"$JOBS" Image qcom/sdm670-motorola-olson.dtb

mkdir -p "$OUT"
cp "$KERNEL/arch/arm64/boot/Image" "$OUT/Image"
cp "$KERNEL/arch/arm64/boot/dts/qcom/sdm670-motorola-olson.dtb" \
   "$OUT/sdm670-motorola-olson.dtb"

echo "built: $OUT/Image"
echo "built: $OUT/sdm670-motorola-olson.dtb"

[ -x "$ROOTFS/bin/busybox" ] || exit 0

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
R=$TMP/root
mkdir -p "$R/bin" "$R/sbin" "$R/usr/bin" "$R/usr/sbin" "$R/lib" "$R/usr/lib" \
	"$R/etc/gkiw" "$R/lib/firmware" "$R/tmp" "$R/run" "$R/var/run" "$R/mnt"

"$CC" -static -O2 -s -o "$R/init" "$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-adbd" "$ROOT/global/harness/linux/adbd.c"
"$CC" -static -O2 -s -o "$R/bin/i2cscan" "$ROOT/global/harness/linux/i2cscan.c"
"$CC" -static -O2 -s -o "$R/bin/rmtfs" "$ROOT/soc/qcom/rmtfs.c"
"$CC" -static -O2 -s -o "$R/bin/tqftpserv" "$ROOT/device/freebox/fbx7hd/linux/tqftpserv.c"
cp "$ROOT/global/harness/linux/pet-wdt.sh" "$R/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$R/bin/logcat"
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

# WCN3990 Bluetooth and Adreno 616 microcode firmware from host linux-firmware.
if [ -d /lib/firmware/qca ]; then
	mkdir -p "$R/lib/firmware/qca"
	for f in crbtfw21.tlv crnv21.bin; do
		if [ -f "/lib/firmware/qca/$f" ]; then
			cp -L "/lib/firmware/qca/$f" "$R/lib/firmware/qca/$f"
		elif [ -f "/lib/firmware/qca/$f.zst" ]; then
			zstd -dc "/lib/firmware/qca/$f.zst" > "$R/lib/firmware/qca/$f"
		fi
	done
fi
if [ -d /lib/firmware/qcom ]; then
	mkdir -p "$R/lib/firmware/qcom"
	for f in a630_sqe.fw a630_gmu.bin; do
		if [ -f "/lib/firmware/qcom/$f" ]; then
			cp -L "/lib/firmware/qcom/$f" "$R/lib/firmware/qcom/$f"
		elif [ -f "/lib/firmware/qcom/$f.zst" ]; then
			zstd -dc "/lib/firmware/qcom/$f.zst" > "$R/lib/firmware/qcom/$f"
		fi
	done
fi
if [ -d /lib/firmware/ath10k/WCN3990/hw1.0 ]; then
	mkdir -p "$R/lib/firmware/ath10k/WCN3990/hw1.0"
	for f in board-2.bin firmware-5.bin; do
		if [ -f "/lib/firmware/ath10k/WCN3990/hw1.0/$f" ]; then
			cp -L "/lib/firmware/ath10k/WCN3990/hw1.0/$f" "$R/lib/firmware/ath10k/WCN3990/hw1.0/$f"
		elif [ -f "/lib/firmware/ath10k/WCN3990/hw1.0/$f.zst" ]; then
			zstd -dc "/lib/firmware/ath10k/WCN3990/hw1.0/$f.zst" > "$R/lib/firmware/ath10k/WCN3990/hw1.0/$f"
		fi
	done
fi
if [ -d "$ROOT/.bootloader/stock-olson/fw" ]; then
	mkdir -p "$R/lib/firmware/qcom/sdm670/olson"
	cp -L "$ROOT/.bootloader/stock-olson/fw"/a615_zap.* "$R/lib/firmware/qcom/sdm670/olson/" 2>/dev/null || true
	cp -L "$ROOT/.bootloader/stock-olson/fw"/venus.* "$R/lib/firmware/qcom/sdm670/olson/" 2>/dev/null || true
	cp -L "$ROOT/.bootloader/stock-olson/fw/aw869x_haptic.bin" "$R/lib/firmware/" 2>/dev/null || true
fi
if [ -x "$ROOT/.bootloader/stock-olson/hexagonrpcd" ]; then
	cp -L "$ROOT/.bootloader/stock-olson/hexagonrpcd" "$R/bin/hexagonrpcd"
	chmod +x "$R/bin/hexagonrpcd"
fi

chmod +x "$R/init" "$R/bin/busybox" "$R/bin/gkiw-adbd" "$R/bin/i2cscan" \
	"$R/bin/rmtfs" "$R/bin/tqftpserv" \
	"$R/bin/pet-wdt" "$R/bin/logcat" "$R/etc/gkiw/boot.sh"

(cd "$R" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$OUT/initramfs.cpio.gz"

CMDLINE="ignore_loglevel loglevel=8 nokaslr clk_ignore_unused pd_ignore_unused cpuidle.off=1 mitigations=off oops=panic panic=10 watchdog.open_timeout=60 androidboot.serialno=$SERIAL ${EXTRA_CMDLINE:-}"

PATH="$ROOT/.bootloader/host/bin:$PATH" \
GKIW_BOOTIMG_HEADER_SIZE=0 \
GKIW_BOOTIMG_COMPRESS=gzip \
GKIW_BOOTIMG_BASE=0x80000000 \
GKIW_BOOTIMG_PAGESIZE=4096 \
GKIW_BOOTIMG_KERNEL_OFFSET=0x08000000 \
GKIW_BOOTIMG_RAMDISK_OFFSET=0x10000000 \
GKIW_BOOTIMG_SECOND_OFFSET=0x0f000000 \
GKIW_BOOTIMG_TAGS_OFFSET=0x00000100 \
GKIW_BOOTIMG_RAMDISK="$OUT/initramfs.cpio.gz" \
GKIW_BOOTIMG_SECOND="$OUT/sdm670-motorola-olson.dtb" \
GKIW_BOOTIMG_CMDLINE="$CMDLINE" \
	"$ROOT/global/harness/2ndstage/scripts/mkbootimg.sh" \
	"$OUT/Image" "$OUT/boot-linux.img"

echo "built: $OUT/boot-linux.img"

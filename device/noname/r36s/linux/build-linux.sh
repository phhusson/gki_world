#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the R36S (Rockchip RK3326 / PX30) mainline Linux 6.18 kernel, DTB,
# initramfs (gkiw-adbd + ACM + busybox), and Android boot image for 2ndstage.
#
# Usage:
#   device/noname/r36s/linux/build-linux.sh

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
DEV=$ROOT/device/noname/r36s
BASE_KERNEL=$ROOT/.kernel/linux-6.18.y
KERNEL=${KERNEL:-$ROOT/.kernel/r36s-6.18}
OUT=$ROOT/.bootloader/build-r36s-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
SERIAL=${SERIAL:-1e9d326c010be78f}
ROOTFS=${ROOTFS:-$ROOT/.bootloader/alpine-root}

if [ -d "$ROOT/.bootloader/host/usr/bin" ]; then
	PATH="$ROOT/.bootloader/host/usr/bin:$ROOT/.bootloader/host/bin:$PATH"
	export PATH
	export BISON_PKGDATADIR="$ROOT/.bootloader/host/usr/share/bison"
	export M4="$ROOT/.bootloader/host/usr/bin/m4"
fi

# Create a clean detached worktree for R36S if not already present.
if [ ! -d "$KERNEL" ]; then
	git -C "$BASE_KERNEL" worktree prune
	git -C "$BASE_KERNEL" worktree add --detach "$KERNEL" HEAD
fi

# Apply device kernel patches idempotently.
if [ -d "$DEV/linux/patches" ]; then
	for p in "$DEV/linux/patches"/*.patch; do
		[ -f "$p" ] || continue
		if ! patch -d "$KERNEL" -p1 -R --dry-run --silent < "$p" >/dev/null 2>&1; then
			patch -d "$KERNEL" -p1 < "$p"
		fi
	done
fi

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

# Sync shared standalone drivers from global/drivers/.
cp "$ROOT/global/drivers/crypto/rockchip-crypto-v2/rk_crypto_v2.c" \
	"$KERNEL/drivers/crypto/rockchip/rk_crypto_v2.c"

# Install board DTS into kernel tree.
DTS_DIR=$KERNEL/arch/arm64/boot/dts/rockchip
cp "$DEV/linux/board.dts" "$DTS_DIR/rk3326-noname-r36s.dts"
if ! grep -q "rk3326-noname-r36s.dtb" "$DTS_DIR/Makefile"; then
	sed -i '/rk3326-odroid-go2.dtb/a dtb-$(CONFIG_ARCH_ROCKCHIP) += rk3326-noname-r36s.dtb' \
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

$KBUILD -j"$JOBS" Image rockchip/rk3326-noname-r36s.dtb

mkdir -p "$OUT"
cp "$KERNEL/arch/arm64/boot/Image" "$OUT/Image"
cp "$KERNEL/arch/arm64/boot/dts/rockchip/rk3326-noname-r36s.dtb" \
   "$OUT/rk3326-noname-r36s.dtb"

echo "built: $OUT/Image"
echo "built: $OUT/rk3326-noname-r36s.dtb"

[ -x "$ROOTFS/bin/busybox" ] || exit 0

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
R=$TMP/root
mkdir -p "$R/bin" "$R/sbin" "$R/usr/bin" "$R/usr/sbin" "$R/lib" "$R/usr/lib" \
	"$R/etc/gkiw" "$R/tmp" "$R/run" "$R/var/run" "$R/mnt"

# dw_wdt has a ~21 s max HW timeout on RK3326: configure 15 s timeout / 4 s pet.
"$CC" -static -O2 -s \
	-DGKIW_MARKER_ADDR=0 \
	-DGKIW_WDT_TIMEOUT=15 \
	-DGKIW_WDT_HEARTBEAT=4 \
	-o "$R/init" "$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-adbd" "$ROOT/global/harness/linux/adbd.c"
"$CC" -static -O2 -s -o "$R/bin/i2cscan" "$ROOT/global/harness/linux/i2cscan.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-gpio" "$ROOT/global/harness/linux/gkiw-gpio.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-i2c" "$ROOT/global/harness/linux/gkiw-i2c.c"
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

chmod +x "$R/init" "$R/bin/busybox" "$R/bin/gkiw-adbd" "$R/bin/i2cscan" \
	"$R/bin/gkiw-gpio" "$R/bin/gkiw-i2c" "$R/bin/pet-wdt" \
	"$R/bin/logcat" "$R/etc/gkiw/boot.sh"

(cd "$R" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$OUT/initramfs.cpio.gz"

CMDLINE="console=tty0 ignore_loglevel loglevel=8 nokaslr oops=panic panic=10 watchdog.open_timeout=60 androidboot.serialno=$SERIAL ${EXTRA_CMDLINE:-}"

PATH="$ROOT/.bootloader/host/bin:$PATH" \
GKIW_BOOTIMG_HEADER_SIZE=0 \
GKIW_BOOTIMG_COMPRESS=gzip \
GKIW_BOOTIMG_BASE=0x00000000 \
GKIW_BOOTIMG_PAGESIZE=2048 \
GKIW_BOOTIMG_HEADER_VERSION=2 \
GKIW_BOOTIMG_KERNEL_OFFSET=0x02000000 \
GKIW_BOOTIMG_RAMDISK_OFFSET=0x06000000 \
GKIW_BOOTIMG_SECOND_OFFSET=0x01f00000 \
GKIW_BOOTIMG_TAGS_OFFSET=0x01e00000 \
GKIW_BOOTIMG_DTB_OFFSET=0x01e00000 \
GKIW_BOOTIMG_RAMDISK="$OUT/initramfs.cpio.gz" \
GKIW_BOOTIMG_SECOND="$OUT/rk3326-noname-r36s.dtb" \
GKIW_BOOTIMG_CMDLINE="$CMDLINE" \
	"$ROOT/global/harness/2ndstage/scripts/mkbootimg.sh" \
	"$OUT/Image" "$OUT/boot-linux.img" "$OUT/rk3326-noname-r36s.dtb"

echo "built: $OUT/boot-linux.img"

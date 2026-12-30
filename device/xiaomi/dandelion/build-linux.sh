#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the gki_world mainline Linux image for the Redmi 9A (dandelion).
#
# Usage:
#   device/xiaomi/dandelion/build-linux.sh [--kernel <dir>]
#
# The result is a standard Android v2 boot image with the raw arm64 Image at
# 0x48000000, the initramfs at 0x45000000, the board DTB at 0x47880000 and
# tags at 0x4f000000.  U-Boot's bootm copies the raw Image down and starts it
# from 0x48000000, leaving the ramdisk and DTB below it.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
KERNEL=$ROOT/.kernel/linux-6.18.y
OUT=$ROOT/.bootloader/build-dandelion-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-none-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
export PATH=$ROOT/.bootloader/host/usr/bin:$ROOT/.bootloader/toolchain/bin:$ROOT/.bootloader/host/bin:$PATH
export BISON_PKGDATADIR=$ROOT/.bootloader/host/usr/share/bison
export M4=$ROOT/.bootloader/host/usr/bin/m4
export CROSS_COMPILE

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

[ -x "$KERNEL/scripts/kconfig/merge_config.sh" ] || {
	echo "missing mainline tree: $KERNEL" >&2
	exit 1
}

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

$KBUILD defconfig
# Merge into a separate output: merge_config.sh -O on the same .config it
# uses as the base drops the fragment values on some kconfig versions.
CONF_TMP=$(mktemp -d)
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$CONF_TMP" \
	"$KERNEL/.config" \
	"$ROOT/soc/mediatek/mt6765/config.fragment" \
	"$ROOT/device/xiaomi/dandelion/linux/config.fragment" >/dev/null
cp "$CONF_TMP/.config" "$KERNEL/.config"
rm -rf "$CONF_TMP"
$KBUILD olddefconfig

# Generic early-boot breadcrumbs and the memory earlycon.  The MT6739 patch
# also carries that SoC's drivers; include only the arm64-generic files.
PATCH=$ROOT/global/harness/linux/patches/0001-arm64-mt6739-blind-bringup.patch
if git -C "$KERNEL" apply --check \
	--include='arch/arm64/kernel/Makefile' \
	--include='arch/arm64/kernel/gkiw_bringup.c' \
	--include='arch/arm64/kernel/head.S' \
	--include='arch/arm64/kernel/pi/map_kernel.c' \
	--include='arch/arm64/kernel/setup.c' \
	--include='init/main.c' \
	--include='drivers/tty/serial/Makefile' \
	--include='drivers/tty/serial/gkiw_earlycon.c' \
	"$PATCH" 2>/dev/null; then
	echo "applying arm64 gkiw bringup instrumentation"
	git -C "$KERNEL" apply \
		--include='arch/arm64/kernel/Makefile' \
		--include='arch/arm64/kernel/gkiw_bringup.c' \
		--include='arch/arm64/kernel/head.S' \
		--include='arch/arm64/kernel/pi/map_kernel.c' \
		--include='arch/arm64/kernel/setup.c' \
		--include='init/main.c' \
		--include='drivers/tty/serial/Makefile' \
		--include='drivers/tty/serial/gkiw_earlycon.c' \
		"$PATCH"
fi

# Dandelion-specific kernel bringup patches (preserved RAM markers).
for patch in "$ROOT"/device/xiaomi/dandelion/linux/patches/*.patch; do
	[ -e "$patch" ] || continue
	if git -C "$KERNEL" apply --check "$patch" 2>/dev/null; then
		echo "applying $(basename "$patch")"
		git -C "$KERNEL" apply "$patch"
	fi
done

cp "$ROOT/soc/mediatek/mt6765/mt6765.dtsi" \
   "$ROOT/device/xiaomi/dandelion/linux/mt6765-dandelion.dts" \
   "$KERNEL/arch/arm64/boot/dts/mediatek/"
if ! grep -q mt6765-dandelion "$KERNEL/arch/arm64/boot/dts/mediatek/Makefile"; then
	echo 'dtb-$(CONFIG_ARCH_MEDIATEK) += mt6765-dandelion.dtb' \
		>> "$KERNEL/arch/arm64/boot/dts/mediatek/Makefile"
fi

$KBUILD -j"$JOBS" Image dtbs modules_prepare
if [ -f "$KERNEL/vmlinux.symvers" ]; then
	cp -f "$KERNEL/vmlinux.symvers" "$KERNEL/Module.symvers"
fi

# Out-of-tree Novatek NT36xxx SPI touchscreen module (loaded by init).
NVT_MOD=$ROOT/global/drivers/input/touchscreen/novatek-nt36xxx-spi
if [ -d "$NVT_MOD" ]; then
	$KBUILD -j"$JOBS" M="$NVT_MOD" modules
fi

# Out-of-tree MT6765 CONNSYS/CONNAC1 Wi-Fi module (loaded by wifi-up.sh).
WIFI_MOD_DIR=$ROOT/global/drivers/net/wireless/mediatek-consys
if [ -d "$WIFI_MOD_DIR" ]; then
	$KBUILD -j"$JOBS" M="$WIFI_MOD_DIR" WIFI_MOD=mt6765-wifi modules
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/root/dev" "$TMP/root/proc" "$TMP/root/bin" "$TMP/root/sbin" \
	"$TMP/root/lib" "$TMP/root/usr/lib" "$TMP/root/usr/sbin" \
	"$TMP/root/tmp" "$TMP/root/etc" "$TMP/root/run" "$TMP/root/vendor"
# The 2ndstage bootm has a small initrd window, so keep everything in one
# stripped static init binary instead of a second 3 MB test executable.
"$CC" -static -O2 -s \
	-I"$KERNEL/arch/arm64/include/uapi" -I"$KERNEL/include/uapi" \
	-o "$TMP/root/init" \
	"$ROOT/device/xiaomi/dandelion/linux/init.c" \
	"$ROOT/device/xiaomi/dandelion/linux/sndtest.c"
# adb transport (global harness): gkiw-adbd daemon + busybox shell.
"$CC" -static -O2 -s \
	-o "$TMP/root/bin/gkiw-adbd" \
	"$ROOT/global/harness/linux/adbd.c"
cp "$ROOT/.bootloader/alpine-root/bin/busybox" "$TMP/root/bin/busybox"
cp "$ROOT/.bootloader/alpine-root/lib/ld-musl-aarch64.so.1" \
   "$ROOT/.bootloader/alpine-root/lib/libc.musl-aarch64.so.1" \
   "$TMP/root/lib/"
cp "$ROOT/global/harness/linux/pet-wdt.sh" "$TMP/root/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$TMP/root/bin/logcat"
cp "$ROOT/device/xiaomi/dandelion/linux/wifi-up.sh" "$TMP/root/bin/gkiw-wifi-up"
cp "$ROOT/global/harness/linux/gkiw-wifi-dhcpc.sh" "$TMP/root/bin/gkiw-wifi-dhcpc"
cp "$ROOT/device/xiaomi/dandelion/linux/gnss-field.sh" "$TMP/root/bin/gnss-field"
chmod +x "$TMP/root/bin/gkiw-adbd" "$TMP/root/bin/busybox" \
	"$TMP/root/bin/pet-wdt" "$TMP/root/bin/logcat" \
	"$TMP/root/bin/gkiw-wifi-up" "$TMP/root/bin/gkiw-wifi-dhcpc" \
	"$TMP/root/bin/gnss-field"
# Open-source CONSYS GNSS engine, DSP firmware extractor, and DRM field viewer.
GNSS_SRC=$ROOT/soc/mediatek/mt6739/gnss
"$CC" -static -O2 -s \
	-o "$TMP/root/bin/mt6765-extract-dsp-fw" \
	"$ROOT/soc/mediatek/mt6765/gnss/extract-dsp-fw.c"
"$CC" -static -O2 -s \
	-I"$ROOT/global/tools/gnss" \
	-o "$TMP/root/bin/mtk-gnss" \
	"$GNSS_SRC/mtk-gnss.c" \
	"$ROOT/global/tools/gnss/gkiw_gnss_pvt.c" -lm
if [ -f /usr/include/libdrm/drm.h ]; then
	"$CC" -static -O2 -s -I/usr/include/libdrm \
		-o "$TMP/root/bin/mtk-gnss-screen" \
		"$GNSS_SRC/mtk-gnss-screen.c" -lm
fi
# WiFi userspace (wpa_supplicant, wpa_cli, iw + musl shared libs) if fetched.
WIFI_ROOT=$ROOT/.bootloader/alpine-wifi-aarch64
if [ -x "$WIFI_ROOT/sbin/wpa_supplicant" ]; then
	cp "$WIFI_ROOT/sbin/wpa_supplicant" "$TMP/root/sbin/wpa_supplicant"
	cp "$WIFI_ROOT/sbin/wpa_cli" "$TMP/root/sbin/wpa_cli"
	cp "$WIFI_ROOT/usr/sbin/iw" "$TMP/root/usr/sbin/iw"
	cp -a "$WIFI_ROOT/usr/lib"/libnl-3.so* \
	      "$WIFI_ROOT/usr/lib"/libnl-genl-3.so* \
	      "$WIFI_ROOT/usr/lib"/libssl.so* \
	      "$WIFI_ROOT/usr/lib"/libcrypto.so* \
	      "$WIFI_ROOT/usr/lib"/libdbus-1.so* \
	      "$WIFI_ROOT/usr/lib"/libpcsclite*.so* \
	      "$TMP/root/usr/lib/"
	chmod +x "$TMP/root/sbin/wpa_supplicant" "$TMP/root/sbin/wpa_cli" \
		"$TMP/root/usr/sbin/iw"
fi
WIFI_ENV=${WIFI_ENV:-$HOME/.config/gkiw/wifi.env}
if [ -f "$WIFI_ENV" ]; then
	(
		unset WIFI_SSID WIFI_PSK
		. "$WIFI_ENV"
		mkdir -p "$TMP/root/etc/wpa_supplicant"
		WIFI_SSID="$WIFI_SSID" WIFI_PSK="$WIFI_PSK" \
			python3 - "$TMP/root/etc/wpa_supplicant/wpa_supplicant.conf" <<'PY'
import hashlib, os, sys
ssid = os.environ["WIFI_SSID"].encode("utf-8")
psk = os.environ["WIFI_PSK"].encode("utf-8")
if len(psk) == 64 and all(c in b"0123456789abcdefABCDEF" for c in psk):
    psk_field = psk.decode("ascii").lower()
else:
    psk_field = hashlib.pbkdf2_hmac("sha1", psk, ssid, 4096, 32).hex()
with open(sys.argv[1], "w", encoding="utf-8") as f:
    f.write("ctrl_interface=/run/wpa_supplicant\n")
    f.write("update_config=0\n")
    f.write("network={\n")
    f.write("\tssid=" + ssid.hex() + "\n")
    f.write("\tpsk=" + psk_field + "\n")
    f.write("}\n")
os.chmod(sys.argv[1], 0o600)
PY
	)
fi
# Busybox applet symlinks (also refreshed by init's --install at boot).
for app in sh uname cat ls dmesg head echo sleep date touch sync mount \
	umount ln mkdir rm cp mv grep stty awk sed tail wc hexdump od dd \
	printf test env kill ps top free df du ip ifconfig route udhcpc \
	ping losetup; do
	ln -sf busybox "$TMP/root/bin/$app"
done
# Initramfs command dispatch: /bin/<cmd> -> /init (argv[0] dispatch).
for cmd in batt clk cops deferred drm earpiece hp i2c i2cread i2crd i2cscan \
	i2cwr irq loopback mdalive mdbin mdboot mdbootmd mdbootmdonly \
	mdbootromonly mdcert mdconst mddump mdimg mdk mdpower mdramdump mdscan \
	mdsram mdstate mdstrings peek pinmux play poke power probe rec reg regs \
	sine sndlist sound scpstart dumpmem; do
	ln -s ../init "$TMP/root/bin/$cmd"
done
# PowerVR GE8320 GPU firmware (built from the sibling Imagination_Rogue
# tree); the powervr driver loads powervr/rogue_<bvnc>_v1.fw via
# firmware_class.path=/vendor/firmware on the cmdline.
GPU_FW=$ROOT/../Imagination_Rogue/build/free_rogue_22.87.104.18_v1.1.fw
if [ -f "$GPU_FW" ]; then
	mkdir -p "$TMP/root/vendor/firmware/powervr"
	cp "$GPU_FW" "$TMP/root/vendor/firmware/powervr/rogue_22.87.104.18_v1.fw"
else
	echo "warning: $GPU_FW not found; GPU firmware not packaged" >&2
fi
# Wireless regulatory database (cfg80211 loads regulatory.db + .p7s from
# /lib/firmware at boot).
REGDB_DIR=${REGDB_DIR:-/lib/firmware}
if [ -f "$REGDB_DIR/regulatory.db" ] && [ -f "$REGDB_DIR/regulatory.db.p7s" ]; then
	mkdir -p "$TMP/root/lib/firmware"
	cp "$REGDB_DIR/regulatory.db" "$REGDB_DIR/regulatory.db.p7s" \
		"$TMP/root/lib/firmware/"
else
	echo "warning: $REGDB_DIR/regulatory.db(.p7s) not found; regdb not packaged" >&2
fi
# Out-of-tree kernel modules.
if [ -f "$NVT_MOD/novatek-nt36xxx-spi.ko" ]; then
	mkdir -p "$TMP/root/lib/modules"
	cp "$NVT_MOD/novatek-nt36xxx-spi.ko" "$TMP/root/lib/modules/"
fi
if [ -f "$WIFI_MOD_DIR/mt6765-wifi.ko" ]; then
	mkdir -p "$TMP/root/lib/modules"
	cp "$WIFI_MOD_DIR/mt6765-wifi.ko" "$TMP/root/lib/modules/"
fi
(cd "$TMP/root" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$TMP/initramfs.cpio.gz"

mkdir -p "$OUT"
"$ROOT/.bootloader/host/bin/mkbootimg" \
	--kernel "$KERNEL/arch/arm64/boot/Image" \
	--ramdisk "$TMP/initramfs.cpio.gz" \
	--dtb "$KERNEL/arch/arm64/boot/dts/mediatek/mt6765-dandelion.dtb" \
	--base 0x40000000 \
	--kernel_offset 0x08000000 \
	--ramdisk_offset 0x05000000 \
	--tags_offset 0x0f000000 \
	--dtb_offset 0x07880000 \
	--pagesize 2048 \
	--header_version 2 \
	--cmdline "console=ttyS0,921600n1 earlycon=gkiw keep_bootcon ignore_loglevel loglevel=8 log_buf_len=1M nokaslr clk_ignore_unused regulator_ignore_unused firmware_class.path=/vendor/firmware" \
	--output "$OUT/boot-linux.img"

echo "built: $OUT/boot-linux.img"

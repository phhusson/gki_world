#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the gki_world mainline Linux boot image for Sony Xperia U (ST25i /
# kumquat, ST-Ericsson NovaThor U8500) with FunctionFS adbd initramfs.
#
# Usage:
#   device/sony/kumquat/linux/build-linux.sh [--kernel <dir>]
#
# Environment:
#   KERNEL         kernel checkout (default: .kernel/linux-6.18.y)
#   JOBS           parallel build jobs
#   CROSS_COMPILE  default: arm-linux-gnueabihf-
#   SERIAL         USB serial for androidboot.serialno (default: BX9030V0CX)
#   USB_VID        USB gadget idVendor (default: 0x18d1)
#   USB_PID        USB gadget idProduct (default: 0xd00d, reuses WinUSB binding)

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/.kernel/linux-6.18.y}
OUT=$ROOT/.bootloader/build-u8500-kumquat-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-arm-linux-gnueabihf-}
CC=${CC:-${CROSS_COMPILE}gcc}
SERIAL=${SERIAL:-BX9030V0CX}
USB_VID=${USB_VID:-0x18d1}
USB_PID=${USB_PID:-0xd00d}

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

[ -f "$KERNEL/Makefile" ] || {
	echo "missing kernel tree: $KERNEL (run global/harness/linux/scripts/fetch-kernel.sh)" >&2
	exit 1
}

KBUILD="make -C $KERNEL ARCH=arm CROSS_COMPILE=$CROSS_COMPILE"

# Apply SoC- and device-level kernel patches idempotently.
# Check forward first; if an earlier patch fails --reverse --check only because
# a later patch modifies adjacent lines (e.g. 0018 + 0019 in media/platform/st),
# verify the full stack in reverse order inside a scratch copy of touched files.
PATCH_LIST=""
for patch in "$ROOT"/soc/stericsson/u8500/linux/patches/*.patch \
	     "$ROOT"/device/sony/kumquat/linux/patches/*.patch; do
	[ -e "$patch" ] || continue
	PATCH_LIST="$PATCH_LIST
$patch"
done

# First pass: check if the full stack is already applied cleanly in reverse.
REV_TMP=$(mktemp -d)
ALL_APPLIED=1
for patch in $(printf '%s\n' "$PATCH_LIST" | sed '/^$/d' | tac); do
	git -C "$KERNEL" apply --numstat "$patch" | awk '{print $3}' | while read -r f; do
		[ -n "$f" ] || continue
		if [ ! -e "$REV_TMP/$f" ] && [ -e "$KERNEL/$f" ]; then
			mkdir -p "$REV_TMP/$(dirname "$f")"
			cp -a "$KERNEL/$f" "$REV_TMP/$f"
		fi
	done
	if ! git -C "$REV_TMP" apply --reverse --unsafe-paths "$patch" 2>/dev/null; then
		ALL_APPLIED=0
		break
	fi
done
rm -rf "$REV_TMP"

if [ "$ALL_APPLIED" -eq 1 ]; then
	echo "all patches already applied"
else
	for patch in $(printf '%s\n' "$PATCH_LIST" | sed '/^$/d'); do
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
fi

CONF_TMP=$(mktemp -d)
KCONFIG_CONFIG="$CONF_TMP/.config" $KBUILD u8500_defconfig >/dev/null
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$CONF_TMP" \
	"$CONF_TMP/.config" \
	"$ROOT/soc/stericsson/u8500/config.fragment" \
	"$ROOT/device/sony/kumquat/config.fragment" >/dev/null
KCONFIG_CONFIG="$CONF_TMP/.config" $KBUILD olddefconfig >/dev/null
if [ ! -f "$KERNEL/.config" ] || ! cmp -s "$CONF_TMP/.config" "$KERNEL/.config"; then
	cp "$CONF_TMP/.config" "$KERNEL/.config"
	$KBUILD olddefconfig
fi
rm -rf "$CONF_TMP"

# Verify critical loop options survived kconfig dependency resolution.
for sym in ARCH_U8500 SMP SERIAL_AMBA_PL011 SERIAL_AMBA_PL011_CONSOLE \
	MFD_DB8500_PRCMU AB8500_CORE REGULATOR_AB8500 AB8500_USB \
	USB_MUSB_HDRC USB_MUSB_DUAL_ROLE USB_MUSB_UX500 MUSB_PIO_ONLY \
	USB USB_HID USB_STORAGE \
	USB_GADGET USB_CONFIGFS USB_CONFIGFS_F_FS USB_F_FS UNIX98_PTYS \
	PSTORE PSTORE_RAM PSTORE_CONSOLE PSTORE_PMSG DEVTMPFS RD_GZIP \
	DB500_WATCHDOG ARM_ERRATA_764319 \
	AB8500_GPADC AB8500_BM GENERIC_ADC_THERMAL \
	STE_DMA40 MMC MMC_BLOCK MMC_ARMMMCI EXT4_FS \
	I2C_NOMADIK I2C_CHARDEV DRM_MCDE DRM_FBDEV_EMULATION \
	DRM_PANEL_RENESAS_R61408 BACKLIGHT_AS3676 \
	IIO_ST_ACCEL_I2C_3AXIS IIO_ST_MAGN_I2C_3AXIS \
	DRM_LIMA PM_DEVFREQ DEVFREQ_GOV_SIMPLE_ONDEMAND \
	DEVFREQ_GOV_PERFORMANCE DEVFREQ_GOV_POWERSAVE \
	DEVFREQ_GOV_USERSPACE DEVFREQ_THERMAL \
	ENERGY_MODEL THERMAL_GOV_POWER_ALLOCATOR \
	THERMAL_DEFAULT_GOV_POWER_ALLOCATOR THERMAL_STATISTICS \
	CPUFREQ_DT CPU_FREQ_STAT \
	PWRSEQ_SIMPLE CW1200 CW1200_WLAN_SDIO \
	SERIAL_DEV_BUS SERIAL_DEV_CTRL_TTYPORT \
	BT BT_HCIUART BT_HCIUART_H4 \
	INPUT_EVDEV INPUT_FF_MEMLESS INPUT_AB8500_PONKEY KEYBOARD_MATRIX \
	SPI_PL022 TOUCHSCREEN_CYTTSP_SPI \
	SND_SOC_UX500 SND_SOC_AB8500_CODEC SND_AUDIO_GRAPH_CARD2 \
	PHONET UX500_SHRM TEE UX500_TEE HW_RANDOM HW_RANDOM_UX500_TEE \
	TRUSTED_KEYS TRUSTED_KEYS_UX500_TEE ENCRYPTED_KEYS \
	CRYPTO_USER_API_HASH CRYPTO_USER_API_SKCIPHER CRYPTO_USER_API_AEAD \
	NVMEM_SONY_TRIM_AREA \
	LEDS_CLASS LEDS_CLASS_FLASH \
	LEDS_TRIGGER_TIMER LEDS_TRIGGER_HEARTBEAT \
	I2C_GPIO VIDEO_DEV VIDEO_CCS VIDEO_DW9714 \
	V4L_MEM2MEM_DRIVERS VIDEO_MEM2MEM_DEINTERLACE \
	VIDEOBUF2_DMA_CONTIG V4L2_MEM2MEM_DEV CMA DMA_CMA; do
	grep -q "^CONFIG_$sym=y" "$KERNEL/.config" || {
		echo "config check: CONFIG_$sym=y missing" >&2
		exit 1
	}
done
grep -q "^CONFIG_MMC_BLOCK_MINORS=32$" "$KERNEL/.config" || {
	echo "config check: CONFIG_MMC_BLOCK_MINORS=32 missing" >&2
	exit 1
}

# Install board DTS into kernel tree.
cp "$ROOT/device/sony/kumquat/linux/board.dts" \
   "$KERNEL/arch/arm/boot/dts/st/ste-ux500-sony-kumquat.dts"
if ! grep -q ste-ux500-sony-kumquat \
	"$KERNEL/arch/arm/boot/dts/st/Makefile"; then
	echo 'dtb-$(CONFIG_ARCH_U8500) += ste-ux500-sony-kumquat.dtb' \
		>> "$KERNEL/arch/arm/boot/dts/st/Makefile"
fi

$KBUILD -j"$JOBS" Image modules st/ste-ux500-sony-kumquat.dtb

# Build minimal ARMv7 initramfs: static init + gkiw-adbd + Alpine armv7 busybox.
ALPINE_DIR=${ALPINE_DIR:-$ROOT/.bootloader/alpine-armv7-root}
if [ ! -f "$ALPINE_DIR/bin/busybox" ]; then
	mkdir -p "$ALPINE_DIR"
	ALPINE_VER=${ALPINE_VER:-3.21.10}
	ALPINE_MAJOR=${ALPINE_VER%.*}
	URL="https://dl-cdn.alpinelinux.org/alpine/v${ALPINE_MAJOR}/releases/armv7/alpine-minirootfs-${ALPINE_VER}-armv7.tar.gz"
	echo "fetching Alpine armv7 minirootfs from $URL"
	curl -fsSL "$URL" | tar -xz -C "$ALPINE_DIR"
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/root/bin" "$TMP/root/sbin" "$TMP/root/lib/modules" \
	 "$TMP/root/usr/bin" "$TMP/root/usr/sbin"

# Build ST-Ericsson NMF Component Manager (u8500_cm.ko) out-of-tree into a
# scratch copy so soc/stericsson/u8500/linux/nmf-cm stays clean in git.
cp -a "$ROOT/soc/stericsson/u8500/linux/nmf-cm" "$TMP/nmf-cm"
$KBUILD -j"$JOBS" M="$TMP/nmf-cm" modules
cp "$TMP/nmf-cm/u8500_cm.ko" "$TMP/root/lib/modules/u8500_cm.ko"

# Build standalone global/drivers modules out-of-tree into scratch copies.
for moddir in \
	global/drivers/iio/proximity/apds9702 \
	global/drivers/leds/flash/lm3561 \
	global/drivers/media/i2c/mt9v115 \
	global/drivers/bluetooth/btcg2900 \
	global/drivers/gnss/ugnss \
	global/drivers/media/platform/u8500-sia \
	global/drivers/media/platform/u8500-b2r2; do
	modname=$(basename "$moddir")
	cp -a "$ROOT/$moddir" "$TMP/$modname"
	$KBUILD -j"$JOBS" M="$TMP/$modname" modules
	cp "$TMP/$modname"/*.ko "$TMP/root/lib/modules/"
done

# Build u8500-vdec V4L2 M2M H.264 decoder against u8500_cm.ko and u8500-b2r2.ko symbols.
cp -a "$ROOT/global/drivers/media/platform/u8500-vdec" "$TMP/u8500-vdec"
$KBUILD -j"$JOBS" M="$TMP/u8500-vdec" \
	U8500_CM_INC="$ROOT/soc/stericsson/u8500/linux/nmf-cm" \
	U8500_B2R2_INC="$ROOT/global/drivers/media/platform/u8500-b2r2" \
	KBUILD_EXTRA_SYMBOLS="$TMP/nmf-cm/Module.symvers $TMP/u8500-b2r2/Module.symvers" modules
cp "$TMP/u8500-vdec/u8500-vdec.ko" "$TMP/root/lib/modules/u8500-vdec.ko"

"$CC" -static -O2 -s \
	-DGKIW_MARKER_ADDR=0 \
	-DGKIW_USB_VID="\"$USB_VID\"" \
	-DGKIW_USB_PID="\"$USB_PID\"" \
	-o "$TMP/root/init" \
	"$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-adbd" \
	"$ROOT/global/harness/linux/adbd.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-i2c" \
	"$ROOT/global/harness/linux/gkiw-i2c.c"
"$CC" -static -O2 -Wall -Wextra -s -o "$TMP/root/bin/u8500-modem-data" \
	"$ROOT/soc/stericsson/u8500/linux/modem/u8500-modem-data.c"
"$CC" -static -O2 -Wall -Wextra -s -o "$TMP/root/bin/u8500-vpcd" \
	"$ROOT/soc/stericsson/u8500/linux/modem/u8500-vpcd.c"
"$CC" -static -O2 -Wall -Wextra -s -pthread \
	-I"$ROOT/soc/stericsson/u8500/linux/nmf-cm" \
	-o "$TMP/root/bin/sia-grab" \
	"$ROOT/soc/stericsson/u8500/linux/camera/sia-grab.c"
"$CC" -static -O2 -Wall -Wextra -s \
	-o "$TMP/root/bin/v4l2-grab" \
	"$ROOT/soc/stericsson/u8500/linux/camera/v4l2-grab.c"
"$CC" -static -O2 -Wall -Wextra -std=gnu11 -s \
	-I"$ROOT/global/tools/gnss" \
	-I"$ROOT/global/drivers/gnss/ugnss" \
	-o "$TMP/root/bin/cg2900-gnss" \
	"$ROOT/soc/stericsson/u8500/linux/gps/cg2900-gnss.c" \
	"$ROOT/global/tools/gnss/gkiw_gnss_pvt.c" -lm
"$CC" -static -O2 -Wall -Wextra -std=gnu11 -s \
	-o "$TMP/root/bin/cg2900-sdr" \
	"$ROOT/soc/stericsson/u8500/linux/fm/cg2900-sdr.c" -lm
"$CC" -static -O2 -Wall -Wextra -s \
	-o "$TMP/root/bin/u8500-msa" \
	"$ROOT/device/sony/kumquat/modem_daemons/u8500-msa.c"
"$CC" -static -O2 -Wall -Wextra -s \
	-o "$TMP/root/bin/u8500-copsd" \
	"$ROOT/device/sony/kumquat/modem_daemons/u8500-copsd.c"
"$CC" -static -O2 -Wall -Wextra -s \
	-o "$TMP/root/bin/extract-cg2900-gnss-patch" \
	"$ROOT/device/sony/kumquat/linux/extract-cg2900-gnss-patch.c"
cp "$ROOT/device/sony/kumquat/modem_daemons/u8500-modem-boot.sh" \
	"$TMP/root/bin/u8500-modem-boot"
chmod +x "$TMP/root/bin/u8500-modem-boot"

cp "$ALPINE_DIR/bin/busybox" "$TMP/root/bin/busybox"
cp "$ALPINE_DIR/lib/ld-musl-armhf.so.1" "$TMP/root/lib/ld-musl-armhf.so.1"
for link in "$ALPINE_DIR"/bin/*; do
	[ -L "$link" ] || continue
	ln -sf /bin/busybox "$TMP/root/bin/${link##*/}"
done
for link in "$ALPINE_DIR"/sbin/*; do
	[ -L "$link" ] || continue
	ln -sf /bin/busybox "$TMP/root/sbin/${link##*/}"
done
for link in "$ALPINE_DIR"/usr/bin/*; do
	[ -L "$link" ] || continue
	ln -sf /bin/busybox "$TMP/root/usr/bin/${link##*/}"
done
cp "$ROOT/global/harness/linux/pet-wdt.sh" "$TMP/root/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$TMP/root/bin/logcat"
chmod +x "$TMP/root/init" "$TMP/root/bin/gkiw-adbd" "$TMP/root/bin/gkiw-i2c" \
	 "$TMP/root/bin/busybox" "$TMP/root/bin/pet-wdt" "$TMP/root/bin/logcat"

if [ -d "$ROOT/device/sony/kumquat/linux/initramfs" ]; then
	cp -a "$ROOT/device/sony/kumquat/linux/initramfs/." "$TMP/root/"
fi

mkdir -p "$OUT"
(cd "$TMP/root" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$OUT/initramfs.cpio.gz"

CMDLINE="console=ttyAMA2,115200n8 ignore_loglevel panic=10 oops=panic androidboot.serialno=$SERIAL gkiw.usb_vid=$USB_VID gkiw.usb_pid=$USB_PID"
GKIW_CMDLINE="$CMDLINE" \
	"$ROOT/soc/stericsson/u8500/linux/mklinuximg.sh" \
	"$KERNEL/arch/arm/boot/Image" \
	"$KERNEL/arch/arm/boot/dts/st/ste-ux500-sony-kumquat.dtb" \
	"$OUT/initramfs.cpio.gz" \
	"$OUT/gkiw-linux-kumquat.img"

ls -lh "$KERNEL/arch/arm/boot/Image" \
       "$KERNEL/arch/arm/boot/dts/st/ste-ux500-sony-kumquat.dtb" \
       "$OUT/initramfs.cpio.gz" \
       "$OUT/gkiw-linux-kumquat.img"

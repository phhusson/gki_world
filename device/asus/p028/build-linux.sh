#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the gki_world mainline Linux image for the Asus ZenPad 10 (P028 / MT8163).
#
# Usage:
#   device/asus/p028/build-linux.sh [--kernel <dir>]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
KERNEL=$ROOT/.kernel/linux-6.18.y
OUT=$ROOT/.bootloader/build-p028-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
export CROSS_COMPILE

KERNEL_ONLY=0
while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	--kernel-only) KERNEL_ONLY=1; shift ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

[ -x "$KERNEL/scripts/kconfig/merge_config.sh" ] || {
	echo "missing mainline tree: $KERNEL" >&2
	exit 1
}

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

cp "$ROOT/soc/mediatek/mt8163/camera/mt8163-cam.c" \
   "$KERNEL/drivers/soc/mediatek/"
if ! grep -q VIDEO_MT8163_CAM "$KERNEL/drivers/soc/mediatek/Kconfig"; then
	sed -i '/^endmenu$/i\
config VIDEO_MT8163_CAM\
\tbool "MediaTek MT8163 V4L2 camera capture driver"\
\tdepends on VIDEO_DEV\
\tselect VIDEOBUF2_V4L2\
\tselect VIDEOBUF2_DMA_CONTIG\
\tselect V4L2_ASYNC\
\tselect V4L2_FWNODE\
' "$KERNEL/drivers/soc/mediatek/Kconfig"
fi
if ! grep -q mt8163-cam "$KERNEL/drivers/soc/mediatek/Makefile"; then
	echo 'obj-$(CONFIG_VIDEO_MT8163_CAM) += mt8163-cam.o' \
		>> "$KERNEL/drivers/soc/mediatek/Makefile"
else
	sed -i 's/obj-\$(CONFIG_ARCH_MEDIATEK) += mt8163-cam.o/obj-$(CONFIG_VIDEO_MT8163_CAM) += mt8163-cam.o/' \
		"$KERNEL/drivers/soc/mediatek/Makefile"
fi

rm -rf "$KERNEL/drivers/media/platform/mediatek/mt8163-vdec"
sed -i '/mt8163-vdec/d' "$KERNEL/drivers/media/platform/mediatek/Makefile"
mkdir -p "$KERNEL/drivers/media/platform/mediatek/mediatek-vdec"
cp "$ROOT/global/drivers/media/platform/mediatek-vdec"/mtk-vdec*.c \
   "$ROOT/global/drivers/media/platform/mediatek-vdec/mtk-vdec.h" \
   "$ROOT/global/drivers/media/platform/mediatek-vdec/Kconfig" \
   "$ROOT/global/drivers/media/platform/mediatek-vdec/Makefile" \
   "$KERNEL/drivers/media/platform/mediatek/mediatek-vdec/"
if ! grep -q 'mediatek-vdec/Kconfig' "$KERNEL/drivers/media/platform/mediatek/Kconfig"; then
	echo 'source "drivers/media/platform/mediatek/mediatek-vdec/Kconfig"' \
		>> "$KERNEL/drivers/media/platform/mediatek/Kconfig"
fi
if ! grep -q mediatek-vdec "$KERNEL/drivers/media/platform/mediatek/Makefile"; then
	echo 'obj-$(CONFIG_VIDEO_MEDIATEK_VDEC) += mediatek-vdec/' \
		>> "$KERNEL/drivers/media/platform/mediatek/Makefile"
fi

cp "$ROOT/soc/mediatek/mt8163/audio/mt8163-audio.c" \
   "$KERNEL/drivers/soc/mediatek/"
rm -f "$KERNEL/drivers/soc/mediatek/mt8163-mic.c"
sed -i '/mt8163-mic/d' "$KERNEL/drivers/soc/mediatek/Makefile"
if ! grep -q SND_MT8163_AUDIO "$KERNEL/drivers/soc/mediatek/Kconfig"; then
	cat >> "$KERNEL/drivers/soc/mediatek/Kconfig" <<'EOF'

config SND_MT8163_AUDIO
	bool "MediaTek MT8163 AFE + MT6323 ALSA audio"
	depends on ARCH_MEDIATEK && SND
	select SND_PCM
	select SND_JACK
	select SND_JACK_INPUT_DEV
EOF
elif ! grep -q SND_JACK "$KERNEL/drivers/soc/mediatek/Kconfig"; then
	sed -i '/select SND_PCM/a\\tselect SND_JACK\n\tselect SND_JACK_INPUT_DEV' \
		"$KERNEL/drivers/soc/mediatek/Kconfig"
fi
if ! grep -q mt8163-audio "$KERNEL/drivers/soc/mediatek/Makefile"; then
	echo 'obj-$(CONFIG_SND_MT8163_AUDIO) += mt8163-audio.o' \
		>> "$KERNEL/drivers/soc/mediatek/Makefile"
fi

$KBUILD allnoconfig
CONF_TMP=$(mktemp -d)
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$CONF_TMP" \
	"$KERNEL/.config" \
	"$ROOT/device/asus/p028/linux/config.fragment" \
	"$ROOT/soc/mediatek/mt8163/config.fragment" >/dev/null
cp "$CONF_TMP/.config" "$KERNEL/.config"
rm -rf "$CONF_TMP"
$KBUILD olddefconfig

for patch in "$ROOT"/soc/mediatek/mt8163/patches/*.patch; do
	[ -e "$patch" ] || continue
	if git -C "$KERNEL" apply --check "$patch" 2>/dev/null; then
		echo "applying $(basename "$patch")"
		git -C "$KERNEL" apply "$patch"
	fi
done

cp "$ROOT/soc/mediatek/mt8163/pinctrl/pinctrl-mt8163.c" \
   "$ROOT/soc/mediatek/mt8163/pinctrl/pinctrl-mtk-mt8163.h" \
   "$KERNEL/drivers/pinctrl/mediatek/"
if ! grep -q pinctrl-mt8163 "$KERNEL/drivers/pinctrl/mediatek/Makefile"; then
	echo 'obj-$(CONFIG_ARCH_MEDIATEK) += pinctrl-mt8163.o' \
		>> "$KERNEL/drivers/pinctrl/mediatek/Makefile"
fi

cp "$ROOT/soc/mediatek/mt8163/clk/mt8163-clk.h" \
   "$KERNEL/include/dt-bindings/clock/"
cp "$ROOT/soc/mediatek/mt8163/clk"/clk-mt8163-*.c \
   "$KERNEL/drivers/clk/mediatek/"
if ! grep -q clk-mt8163-topckgen "$KERNEL/drivers/clk/mediatek/Makefile"; then
	cat >> "$KERNEL/drivers/clk/mediatek/Makefile" <<'EOF'
obj-$(CONFIG_COMMON_CLK_MEDIATEK) += clk-mt8163-apmixedsys.o
obj-$(CONFIG_COMMON_CLK_MEDIATEK) += clk-mt8163-topckgen.o
obj-$(CONFIG_COMMON_CLK_MEDIATEK) += clk-mt8163-infracfg.o
obj-$(CONFIG_COMMON_CLK_MEDIATEK) += clk-mt8163-mm.o
obj-$(CONFIG_COMMON_CLK_MEDIATEK) += clk-mt8163-vdec.o
EOF
elif ! grep -q clk-mt8163-vdec "$KERNEL/drivers/clk/mediatek/Makefile"; then
	echo 'obj-$(CONFIG_COMMON_CLK_MEDIATEK) += clk-mt8163-vdec.o' \
		>> "$KERNEL/drivers/clk/mediatek/Makefile"
fi

cp "$ROOT/device/asus/p028/linux/panel-asus-p028.c" \
   "$KERNEL/drivers/gpu/drm/panel/"
if ! grep -q panel-asus-p028 "$KERNEL/drivers/gpu/drm/panel/Makefile"; then
	echo 'obj-$(CONFIG_DRM_PANEL) += panel-asus-p028.o' \
		>> "$KERNEL/drivers/gpu/drm/panel/Makefile"
fi

cp "$ROOT/soc/mediatek/mt8163/consys/mt8163-consys.c" \
   "$KERNEL/drivers/soc/mediatek/"
if ! grep -q mt8163-consys "$KERNEL/drivers/soc/mediatek/Makefile"; then
	echo 'obj-$(CONFIG_ARCH_MEDIATEK) += mt8163-consys.o' \
		>> "$KERNEL/drivers/soc/mediatek/Makefile"
fi

cp "$ROOT/global/drivers/gnss/ugnss/ugnss.c" \
   "$ROOT/global/drivers/gnss/ugnss/ugnss.h" \
   "$KERNEL/drivers/gnss/"
if ! grep -q 'ugnss.o' "$KERNEL/drivers/gnss/Makefile"; then
	echo 'obj-$(CONFIG_GNSS) += ugnss.o' \
		>> "$KERNEL/drivers/gnss/Makefile"
fi

cp "$ROOT/soc/mediatek/mt8163/spm/mt8163-spm.c" \
   "$KERNEL/drivers/soc/mediatek/"
if ! grep -q mt8163-spm "$KERNEL/drivers/soc/mediatek/Makefile"; then
	echo 'obj-$(CONFIG_SUSPEND) += mt8163-spm.o' \
		>> "$KERNEL/drivers/soc/mediatek/Makefile"
fi

cp "$ROOT/soc/mediatek/mt8163/power/mt6323-battery.c" \
   "$KERNEL/drivers/power/supply/"
if ! grep -q mt6323-battery "$KERNEL/drivers/power/supply/Makefile"; then
	echo 'obj-$(CONFIG_POWER_SUPPLY) += mt6323-battery.o' \
		>> "$KERNEL/drivers/power/supply/Makefile"
fi

cp "$ROOT/soc/mediatek/mt8163/input/mt8163-kpd.c" \
   "$KERNEL/drivers/input/keyboard/"
if ! grep -q mt8163-kpd "$KERNEL/drivers/input/keyboard/Makefile"; then
	echo 'obj-$(CONFIG_INPUT_KEYBOARD) += mt8163-kpd.o' \
		>> "$KERNEL/drivers/input/keyboard/Makefile"
fi

cp "$ROOT/global/drivers/net/wireless/mediatek-consys"/mt6739-wifi*.c \
   "$ROOT/global/drivers/net/wireless/mediatek-consys/mt6739-wifi.h" \
   "$KERNEL/drivers/net/wireless/mediatek/"
if ! grep -q mt6739-wifi "$KERNEL/drivers/net/wireless/mediatek/Makefile"; then
	cat >> "$KERNEL/drivers/net/wireless/mediatek/Makefile" <<'EOF'
mt6739-wifi-y := mt6739-wifi-main.o mt6739-wifi-hif.o mt6739-wifi-cfg80211.o
obj-$(CONFIG_CFG80211) += mt6739-wifi.o
EOF
fi

cp "$ROOT/soc/mediatek/mt8163/mt8163.dtsi" \
   "$ROOT/device/asus/p028/linux/mt8163-asus-p028.dts" \
   "$KERNEL/arch/arm64/boot/dts/mediatek/"
if ! grep -q mt8163-asus-p028 "$KERNEL/arch/arm64/boot/dts/mediatek/Makefile"; then
	echo 'dtb-$(CONFIG_ARCH_MEDIATEK) += mt8163-asus-p028.dtb' \
		>> "$KERNEL/arch/arm64/boot/dts/mediatek/Makefile"
fi

$KBUILD -j"$JOBS" Image mediatek/mt8163-asus-p028.dtb

if [ "$KERNEL_ONLY" -eq 1 ]; then
	exit 0
fi

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/root/dev" "$TMP/root/proc" "$TMP/root/sys" \
	"$TMP/root/bin" "$TMP/root/lib" "$TMP/root/tmp" "$TMP/root/run" \
	"$TMP/root/etc"
"$CC" -static -O2 -s -o "$TMP/root/init" "$ROOT/device/asus/p028/linux/init.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-adbd" \
	"$ROOT/global/harness/linux/adbd.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-i2c" \
	"$ROOT/global/harness/linux/gkiw-i2c.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-bt" \
	"$ROOT/global/harness/linux/gkiw-bt.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-gpio" \
	"$ROOT/global/harness/linux/gkiw-gpio.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-devmem" \
	"$ROOT/device/asus/p028/linux/devmem.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/mt8163-extract-dsp-fw" \
	"$ROOT/soc/mediatek/mt8163/gnss/extract-dsp-fw.c"
"$CC" -static -O2 -s \
	-I"$ROOT/global/tools/gnss" \
	-I"$ROOT/global/drivers/gnss/ugnss" \
	-o "$TMP/root/bin/mtk-gnss" \
	"$ROOT/soc/mediatek/mt6739/gnss/mtk-gnss.c" \
	"$ROOT/global/tools/gnss/gkiw_gnss_pvt.c" -lm
if [ -x "$ROOT/.bootloader/alpine-root/bin/busybox" ]; then
	cp "$ROOT/.bootloader/alpine-root/bin/busybox" "$TMP/root/bin/busybox"
	cp -a "$ROOT/.bootloader/alpine-root/lib/ld-musl-aarch64.so.1" \
	      "$ROOT/.bootloader/alpine-root/lib/libc.musl-aarch64.so.1" \
	      "$TMP/root/lib/"
	for cmd in sh ash ls cat echo sleep uname dmesg devmem mount umount mkdir \
		   rm cp mv ln chmod chown grep sed awk head tail cut tr wc \
		   find xargs ps kill top free df du id whoami hostname pwd \
		   env export test printf true false which readlink realpath \
		   xxd hexdump od dd tee sort uniq diff stat touch date \
		   ip ifconfig route ping udhcpc; do
		ln -sf busybox "$TMP/root/bin/$cmd"
	done
fi
if [ "${GKIW_WIFI:-0}" = "1" ] && [ -d "$ROOT/.bootloader/alpine-wifi-aarch64" ]; then
	WIFI_SYS="$ROOT/.bootloader/alpine-wifi-aarch64"
	mkdir -p "$TMP/root/sbin" "$TMP/root/usr/sbin" "$TMP/root/usr/lib" \
		 "$TMP/root/etc/wpa_supplicant" "$TMP/root/run/wpa_supplicant"
	cp -a "$WIFI_SYS/usr/sbin/iw" "$TMP/root/usr/sbin/"
	cp -a "$WIFI_SYS/sbin/wpa_supplicant" "$WIFI_SYS/sbin/wpa_cli" \
	      "$TMP/root/sbin/"
	cp -a "$WIFI_SYS/usr/lib/libnl-3.so"* \
	      "$WIFI_SYS/usr/lib/libnl-genl-3.so"* \
	      "$WIFI_SYS/usr/lib/libpcsclite"* \
	      "$WIFI_SYS/usr/lib/libssl.so"* \
	      "$WIFI_SYS/usr/lib/libcrypto.so"* \
	      "$WIFI_SYS/usr/lib/libdbus-1.so"* \
	      "$WIFI_SYS/usr/lib/libgcc_s.so"* \
	      "$TMP/root/usr/lib/"
	cp "$ROOT/global/harness/linux/gkiw-wifi-dhcpc.sh" "$TMP/root/bin/gkiw-wifi-dhcpc"
	cp "$ROOT/global/harness/linux/gkiw-wifi-up.sh" "$TMP/root/bin/gkiw-wifi-up"
	chmod +x "$TMP/root/bin/gkiw-wifi-dhcpc" "$TMP/root/bin/gkiw-wifi-up"
	if [ -f "$HOME/.config/gkiw/wifi.env" ]; then
		(
			. "$HOME/.config/gkiw/wifi.env"
			cat > "$TMP/root/etc/wpa_supplicant/wpa_supplicant.conf" <<EOF
ctrl_interface=/run/wpa_supplicant
network={
	ssid="$WIFI_SSID"
	psk="$WIFI_PSK"
}
EOF
		)
		chmod 600 "$TMP/root/etc/wpa_supplicant/wpa_supplicant.conf"
	fi
fi
"$CC" -static -O2 -s -o "$TMP/root/bin/pet" "$ROOT/device/asus/p028/linux/wdt.c"
ln -sf pet "$TMP/root/bin/wdt-reboot"
if [ -d "$ROOT/device/asus/p028/linux/initramfs/usr/share/alsa/ucm2" ]; then
	mkdir -p "$TMP/root/usr/share/alsa/ucm2"
	cp -a "$ROOT/device/asus/p028/linux/initramfs/usr/share/alsa/ucm2/." \
		"$TMP/root/usr/share/alsa/ucm2/"
fi
chmod +x "$TMP/root/init" "$TMP/root/bin/gkiw-adbd" "$TMP/root/bin/gkiw-i2c" "$TMP/root/bin/gkiw-devmem" "$TMP/root/bin/pet"
(cd "$TMP/root" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$TMP/initramfs.cpio.gz"

mkdir -p "$OUT"
python3 "$ROOT/device/asus/p028/linux/mkbootimg-android.py" \
	--kernel "$KERNEL/arch/arm64/boot/Image" \
	--ramdisk "$TMP/initramfs.cpio.gz" \
	--dtb "$KERNEL/arch/arm64/boot/dts/mediatek/mt8163-asus-p028.dtb" \
	--base 0x40000000 \
	--kernel-offset 0x08000000 \
	--ramdisk-offset 0x05000000 \
	--dtb-offset 0x07880000 \
	--tags-offset 0x0f000000 \
	--pagesize 2048 \
	--cmdline "console=ttyS0,921600n8 console=tty0 ignore_loglevel loglevel=8 nokaslr" \
	--output "$OUT/boot-linux.img"

echo "built: $OUT/boot-linux.img"

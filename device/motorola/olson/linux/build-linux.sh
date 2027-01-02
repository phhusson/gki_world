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

# Shared in-tree driver from global/drivers/iio/common/qcom_ssc.
mkdir -p "$KERNEL/drivers/iio/common/qcom_ssc"
cp "$ROOT"/global/drivers/iio/common/qcom_ssc/* \
   "$KERNEL/drivers/iio/common/qcom_ssc/"
if ! grep -q 'qcom_ssc/Kconfig' "$KERNEL/drivers/iio/common/Kconfig"; then
	sed -i '/ms_sensors\/Kconfig/a source "drivers/iio/common/qcom_ssc/Kconfig"' \
		"$KERNEL/drivers/iio/common/Kconfig"
fi
if ! grep -q 'qcom_ssc/' "$KERNEL/drivers/iio/common/Makefile"; then
	sed -i '/ms_sensors\//a obj-y += qcom_ssc/' \
		"$KERNEL/drivers/iio/common/Makefile"
fi

# Shared in-tree driver from global/drivers/gnss/qcom_qmi_loc.
mkdir -p "$KERNEL/drivers/gnss/qcom_qmi_loc"
cp "$ROOT"/global/drivers/gnss/qcom_qmi_loc/* \
   "$KERNEL/drivers/gnss/qcom_qmi_loc/"
if ! grep -q 'qcom_qmi_loc/Kconfig' "$KERNEL/drivers/gnss/Kconfig"; then
	sed -i '/endif # GNSS/i source "drivers/gnss/qcom_qmi_loc/Kconfig"' \
		"$KERNEL/drivers/gnss/Kconfig"
fi
if ! grep -q 'qcom_qmi_loc/' "$KERNEL/drivers/gnss/Makefile"; then
	echo 'obj-y += qcom_qmi_loc/' >> "$KERNEL/drivers/gnss/Makefile"
fi

# Shared in-tree driver from global/drivers/nfc/st21nfc_nci.
mkdir -p "$KERNEL/drivers/nfc/st21nfc_nci"
cp "$ROOT"/global/drivers/nfc/st21nfc_nci/* \
   "$KERNEL/drivers/nfc/st21nfc_nci/"
if ! grep -q 'st21nfc_nci/Kconfig' "$KERNEL/drivers/nfc/Kconfig"; then
	sed -i '/st-nci\/Kconfig/a source "drivers/nfc/st21nfc_nci/Kconfig"' \
		"$KERNEL/drivers/nfc/Kconfig"
fi
if ! grep -q 'st21nfc_nci/' "$KERNEL/drivers/nfc/Makefile"; then
	echo 'obj-y += st21nfc_nci/' >> "$KERNEL/drivers/nfc/Makefile"
fi

# Shared in-tree drivers from global/drivers/iio/proximity/{sx933x,stmvl53l1}.
for drv in sx933x stmvl53l1; do
	mkdir -p "$KERNEL/drivers/iio/proximity/$drv"
	cp "$ROOT"/global/drivers/iio/proximity/"$drv"/* \
	   "$KERNEL/drivers/iio/proximity/$drv/"
	if ! grep -q "proximity/$drv/Kconfig" "$KERNEL/drivers/iio/proximity/Kconfig"; then
		sed -i "/^endmenu/i source \"drivers/iio/proximity/$drv/Kconfig\"" \
			"$KERNEL/drivers/iio/proximity/Kconfig"
	fi
	if ! grep -q "$drv/" "$KERNEL/drivers/iio/proximity/Makefile"; then
		echo "obj-y += $drv/" >> "$KERNEL/drivers/iio/proximity/Makefile"
	fi
done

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

# Build the out-of-tree QSEECom TEE module against the patched kernel.
QSEECOM_DIR=$ROOT/global/drivers/tee/qseecom
cp -f "$KERNEL/vmlinux.symvers" "$KERNEL/Module.symvers"
$KBUILD M="$QSEECOM_DIR" modules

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
	"$R/etc/gkiw" "$R/lib/firmware" "$R/lib/modules" "$R/tmp" "$R/run" "$R/var/run" "$R/mnt"
cp "$QSEECOM_DIR/qseecom.ko" "$R/lib/modules/qseecom.ko"

"$CC" -static -O2 -s -DGKIW_WDT_TIMEOUT=30 -o "$R/init" "$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-adbd" "$ROOT/global/harness/linux/adbd.c"
"$CC" -static -O2 -s -o "$R/bin/i2cscan" "$ROOT/global/harness/linux/i2cscan.c"
"$CC" -static -O2 -s -o "$R/bin/rmtfs" "$ROOT/soc/qcom/rmtfs.c"
"$CC" -static -O2 -s -o "$R/bin/tqftpserv" "$ROOT/device/freebox/fbx7hd/linux/tqftpserv.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-ntp" "$ROOT/global/harness/linux/gkiw-ntp.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-gnss-xtra-raw" "$DEV/linux/gkiw-gnss-xtra-raw.c"
"$CC" -static -O2 -s -I"$ROOT/global/harness/linux" -o "$R/bin/gkiw-gnss-field" "$DEV/linux/gkiw-gnss-field.c"
"$CC" -static -O2 -s -o "$R/bin/uim_remote" "$ROOT/soc/qcom/uim_remote.c"
"$CC" -static -O2 -s -o "$R/bin/qmi_dpm_wds" "$ROOT/soc/qcom/qmi_dpm_wds.c"
cp "$DEV/linux/gkiw-gnss-agps.sh" "$R/bin/gkiw-gnss-agps"
cp "$DEV/linux/gkiw-modem-data.sh" "$R/bin/gkiw-modem-data"
cp "$ROOT/global/harness/linux/pet-wdt.sh" "$R/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$R/bin/logcat"
cp "$DEV/linux/boot.sh" "$R/etc/gkiw/boot.sh"
if [ "${GKIW_FIELD_MODE:-0}" = "1" ]; then
	: > "$R/etc/gkiw/field-heartbeat"
	: > "$R/etc/gkiw/gnss-auto"
fi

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

# WiFi runtime + hashed wpa_supplicant.conf + ADB-over-TCP opt-in.
WIFI_ROOT=$ROOT/.bootloader/alpine-wifi-aarch64
if [ -x "$WIFI_ROOT/sbin/wpa_supplicant" ]; then
	cp -L "$WIFI_ROOT/sbin/wpa_supplicant" "$WIFI_ROOT/sbin/wpa_cli" "$R/sbin/"
	chmod +x "$R/sbin/wpa_supplicant" "$R/sbin/wpa_cli"
	for lib in libcrypto.so.3 libssl.so.3 libdbus-1.so.3 libgcc_s.so.1 \
		   libnl-3.so.200 libnl-genl-3.so.200 libnl-route-3.so.200 \
		   libpcsclite.so.1; do
		[ -e "$WIFI_ROOT/usr/lib/$lib" ] && cp -L "$WIFI_ROOT/usr/lib/$lib" "$R/usr/lib/$lib"
	done
	cp "$ROOT/global/harness/linux/gkiw-wifi-up.sh" "$R/bin/gkiw-wifi-up"
	cp "$ROOT/global/harness/linux/gkiw-wifi-dhcpc.sh" "$R/bin/gkiw-wifi-dhcpc"
	chmod +x "$R/bin/gkiw-wifi-up" "$R/bin/gkiw-wifi-dhcpc"
fi
WIFI_ENV=${WIFI_ENV:-$HOME/.config/gkiw/wifi.env}
if [ -f "$WIFI_ENV" ]; then
	(
		unset WIFI_SSID WIFI_PSK
		. "$WIFI_ENV"
		mkdir -p "$R/etc/wpa_supplicant"
		WIFI_SSID="$WIFI_SSID" WIFI_PSK="$WIFI_PSK" \
			python3 - "$R/etc/wpa_supplicant/wpa_supplicant.conf" <<'PY'
import hashlib, os, sys
ssid = os.environ["WIFI_SSID"].strip().encode("utf-8")
psk = os.environ["WIFI_PSK"].strip().encode("utf-8")
if len(psk) == 64 and all(c in b"0123456789abcdefABCDEF" for c in psk):
    psk_field = psk.decode("ascii").lower()
else:
    psk_field = hashlib.pbkdf2_hmac("sha1", psk, ssid, 4096, 32).hex()
fd = os.open(sys.argv[1], os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w", encoding="utf-8") as f:
    f.write("ctrl_interface=/run/wpa_supplicant\nupdate_config=0\nnetwork={\n")
    f.write(f"\tssid={ssid.hex()}\n\tpsk={psk_field}\n}}\n")
PY
	)
	: > "$R/etc/gkiw/adb-tcp"
fi

chmod +x "$R/init" "$R/bin/busybox" "$R/bin/gkiw-adbd" "$R/bin/i2cscan" \
	"$R/bin/rmtfs" "$R/bin/tqftpserv" \
	"$R/bin/gkiw-ntp" "$R/bin/gkiw-gnss-xtra-raw" \
	"$R/bin/gkiw-gnss-agps" "$R/bin/gkiw-gnss-field" \
	"$R/bin/uim_remote" "$R/bin/qmi_dpm_wds" "$R/bin/gkiw-modem-data" \
	"$R/bin/pet-wdt" "$R/bin/logcat" "$R/etc/gkiw/boot.sh"

(cd "$R" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$OUT/initramfs.cpio.gz"

CMDLINE="ignore_loglevel loglevel=8 nokaslr mitigations=off oops=panic panic=10 watchdog.open_timeout=60 androidboot.serialno=$SERIAL ${EXTRA_CMDLINE:-}"

# OLSON's boot partition is 64 MiB with AVB disabled. Use header v2 and pad
# the image so the stock first-stage download overwrites the old AVB footer.
PATH="$ROOT/.bootloader/host/bin:$PATH" \
GKIW_BOOTIMG_HEADER_SIZE=0 \
GKIW_BOOTIMG_COMPRESS=gzip \
GKIW_BOOTIMG_BASE=0x80000000 \
GKIW_BOOTIMG_PAGESIZE=4096 \
GKIW_BOOTIMG_HEADER_VERSION=2 \
GKIW_BOOTIMG_KERNEL_OFFSET=0x08000000 \
GKIW_BOOTIMG_RAMDISK_OFFSET=0x10000000 \
GKIW_BOOTIMG_SECOND_OFFSET=0x0f000000 \
GKIW_BOOTIMG_TAGS_OFFSET=0x00000100 \
GKIW_BOOTIMG_DTB_OFFSET=0x01f00000 \
GKIW_BOOTIMG_OS_VERSION=10.0.0 \
GKIW_BOOTIMG_OS_PATCH_LEVEL=2020-12 \
GKIW_BOOTIMG_IMAGE_PAD_SIZE=0x4000000 \
GKIW_BOOTIMG_RAMDISK="$OUT/initramfs.cpio.gz" \
GKIW_BOOTIMG_SECOND="$OUT/sdm670-motorola-olson.dtb" \
GKIW_BOOTIMG_CMDLINE="$CMDLINE" \
	"$ROOT/global/harness/2ndstage/scripts/mkbootimg.sh" \
	"$OUT/Image" "$OUT/boot-linux.img" "$OUT/sdm670-motorola-olson.dtb"

echo "built: $OUT/boot-linux.img"

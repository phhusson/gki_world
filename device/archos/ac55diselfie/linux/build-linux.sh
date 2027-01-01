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
for patch in "$ROOT"/soc/qcom/linux/patches/*.patch \
	     "$ROOT"/soc/qcom/msm8937/linux/patches/*.patch \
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

# Shared in-tree driver from global/drivers/thermal/qcom_ts.
mkdir -p "$KERNEL/drivers/thermal/qcom_ts"
cp "$ROOT"/global/drivers/thermal/qcom_ts/* \
   "$KERNEL/drivers/thermal/qcom_ts/"
if ! grep -q 'qcom_ts/Kconfig' "$KERNEL/drivers/thermal/Kconfig"; then
	sed -i '/endif # THERMAL/i source "drivers/thermal/qcom_ts/Kconfig"' \
		"$KERNEL/drivers/thermal/Kconfig"
fi
if ! grep -q 'qcom_ts/' "$KERNEL/drivers/thermal/Makefile"; then
	echo 'obj-y += qcom_ts/' >> "$KERNEL/drivers/thermal/Makefile"
fi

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
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-bt" \
	"$ROOT/global/harness/linux/gkiw-bt.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-arec" \
	"$ROOT/global/harness/linux/gkiw-arec.c" -lm
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-amixer" \
	"$ROOT/global/harness/linux/gkiw-amixer.c"
if [ -z "${BUSYBOX:-}" ]; then
	if [ -f "$ROOT/.bootloader/pro1-rootfs/bin/busybox" ]; then
		BUSYBOX="$ROOT/.bootloader/pro1-rootfs/bin/busybox"
	else
		"$ROOT/global/harness/linux/scripts/fetch-alpine-root.sh" \
			"$ROOT/.bootloader/alpine-root"
		BUSYBOX="$ROOT/.bootloader/alpine-root/bin/busybox"
	fi
fi
MUSL=${MUSL:-$(dirname "$(dirname "$BUSYBOX")")/lib/ld-musl-aarch64.so.1}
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
mkdir -p "$TMP/root/sbin" "$TMP/root/usr/sbin" "$TMP/root/usr/lib"
for app in ip ifconfig route udhcpc arp; do
	ln -sf /bin/busybox "$TMP/root/sbin/$app"
done
cp "$MUSL" "$TMP/root/lib/ld-musl-aarch64.so.1"
ln -sf ld-musl-aarch64.so.1 "$TMP/root/lib/libc.musl-aarch64.so.1"

# WiFi runtime: iw + libnl from pro1-rootfs, and wpa_supplicant + deps
# from $OUT/wifi-root (Alpine 3.20 aarch64) when present.
PRO1_ROOT=$(dirname "$(dirname "$BUSYBOX")")
if [ -x "$PRO1_ROOT/usr/sbin/iw" ]; then
	cp "$PRO1_ROOT/usr/sbin/iw" "$TMP/root/usr/sbin/iw"
	cp -a "$PRO1_ROOT"/usr/lib/libnl-3.so.200* \
	      "$PRO1_ROOT"/usr/lib/libnl-genl-3.so.200* \
	      "$TMP/root/usr/lib/"
fi
WIFI_ROOT=${WIFI_ROOT:-$OUT/wifi-root}
if [ -x "$WIFI_ROOT/sbin/wpa_supplicant" ]; then
	cp -a "$WIFI_ROOT"/sbin/wpa_supplicant "$WIFI_ROOT"/sbin/wpa_cli \
	      "$TMP/root/sbin/"
	cp -a "$WIFI_ROOT"/lib/libcrypto.so.3 "$WIFI_ROOT"/lib/libssl.so.3 \
	      "$TMP/root/lib/"
	cp -a "$WIFI_ROOT"/usr/lib/libdbus-1.so.3* \
	      "$WIFI_ROOT"/usr/lib/libpcsclite* \
	      "$WIFI_ROOT"/usr/lib/libcrypto.so.3 \
	      "$WIFI_ROOT"/usr/lib/libssl.so.3 \
	      "$TMP/root/usr/lib/"
fi

# Generate /etc/wpa_supplicant/wpa_supplicant.conf (mode 0600, hashed PSK)
# from ~/.config/gkiw/wifi.env when present.
WIFI_ENV=${WIFI_ENV:-$HOME/.config/gkiw/wifi.env}
if [ -f "$WIFI_ENV" ]; then
	(
		unset WIFI_SSID WIFI_PSK
		# shellcheck disable=SC1090
		. "$WIFI_ENV"
		[ -n "${WIFI_SSID:-}" ] && [ -n "${WIFI_PSK:-}" ] || {
			echo "build-linux: $WIFI_ENV must define WIFI_SSID and WIFI_PSK" >&2
			exit 1
		}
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
path = sys.argv[1]
fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
with os.fdopen(fd, "w", encoding="utf-8") as f:
    f.write("ctrl_interface=/run/wpa_supplicant\n")
    f.write("update_config=0\n")
    f.write("network={\n")
    f.write("\tssid=" + ssid.hex() + "\n")
    f.write("\tpsk=" + psk_field + "\n")
    f.write("}\n")
os.chmod(path, 0o600)
PY
		echo "initramfs: added WiFi configuration from $WIFI_ENV"
	)
fi

cat > "$TMP/root/bin/gkiw-wcnss-up" <<'SH'
#!/bin/sh
set -eu
mkdir -p /tmp/modem /tmp/persist /tmp/system /lib/firmware/wlan/prima /lib/firmware/qcom /lib/firmware/qcom/venus-3.0
mountpoint -q /tmp/modem 2>/dev/null || mount -t vfat -o ro /dev/mmcblk0p1 /tmp/modem
mountpoint -q /tmp/persist 2>/dev/null || mount -t ext4 -o ro /dev/mmcblk0p26 /tmp/persist
mountpoint -q /tmp/system 2>/dev/null || mount -t ext4 -o ro /dev/mmcblk0p24 /tmp/system
for f in /tmp/modem/image/wcnss.* /tmp/modem/image/adsp.* \
	 /tmp/modem/image/mba.mbn /tmp/modem/image/modem.*; do
	[ -e "$f" ] && ln -sf "$f" /lib/firmware/
done
for f in /tmp/modem/image/venus.*; do
	[ -e "$f" ] && ln -sf "$f" /lib/firmware/qcom/venus-3.0/
done
if [ -d /sys/bus/platform/drivers/qcom-venus ] && \
   [ ! -e /sys/bus/platform/drivers/qcom-venus/1d00000.video-codec ] && \
   [ -e /lib/firmware/qcom/venus-3.0/venus.mdt ]; then
	echo 1d00000.video-codec > /sys/bus/platform/drivers/qcom-venus/bind 2>/dev/null || true
fi
ln -sf /tmp/persist/WCNSS_qcom_wlan_nv.bin /lib/firmware/wlan/prima/WCNSS_qcom_wlan_nv.bin
if [ -e /tmp/persist/sensors/sns.reg ]; then
	ln -sf /tmp/persist/sensors/sns.reg /lib/firmware/sns.reg
fi
for fw in a530_pfp.fw a530_pm4.fw; do
	if [ -e "/tmp/system/etc/firmware/$fw" ]; then
		ln -sf "/tmp/system/etc/firmware/$fw" "/lib/firmware/$fw"
		ln -sf "/tmp/system/etc/firmware/$fw" "/lib/firmware/qcom/$fw"
	fi
done
if [ -x /bin/rmtfs ] && [ -c /dev/qcom_rmtfs_mem1 ]; then
	pidof rmtfs >/dev/null 2>&1 || (/bin/rmtfs >/tmp/rmtfs.log 2>&1 </dev/null &)
fi
if [ -x /bin/memshare ]; then
	pidof memshare >/dev/null 2>&1 || (/bin/memshare >/tmp/memshare.log 2>&1 </dev/null &)
fi
sleep 1
for rp in /sys/class/remoteproc/remoteproc*; do
	[ -d "$rp" ] || continue
	if [ "$(cat "$rp/state" 2>/dev/null)" != "running" ]; then
		echo start > "$rp/state"
	fi
done
i=0
while [ ! -e /sys/class/net/wlan0 ] && [ "$i" -lt 150 ]; do
	usleep 100000
	i=$((i + 1))
done
if [ -e /sys/bus/rpmsg/devices/remoteproc2:smd-edge.APPS_FM.-1.-1/driver_override ] && \
   [ ! -e /sys/bus/rpmsg/drivers/rpmsg_chrdev/remoteproc2:smd-edge.APPS_FM.-1.-1 ]; then
	echo rpmsg_chrdev > /sys/bus/rpmsg/devices/remoteproc2:smd-edge.APPS_FM.-1.-1/driver_override 2>/dev/null || true
	echo remoteproc2:smd-edge.APPS_FM.-1.-1 > /sys/bus/rpmsg/drivers/rpmsg_chrdev/bind 2>/dev/null || true
fi
if [ -x /bin/gkiw-wifi-up ] && [ -f /etc/wpa_supplicant/wpa_supplicant.conf ]; then
	/bin/gkiw-wifi-up
fi
SH

"$CC" -static -O2 -s -o "$TMP/root/bin/rmtfs" "$ROOT/soc/qcom/rmtfs.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/memshare" "$ROOT/soc/qcom/memshare.c"
"$CC" -static -O2 -s -I"$ROOT/global/harness/linux" \
	-o "$TMP/root/bin/gkiw-gnss-screen" \
	"$ROOT/device/archos/ac55diselfie/linux/gkiw-gnss-field.c"
"$CC" -static -O2 -s -o "$TMP/root/bin/gkiw-fm-bridge" \
	"$ROOT/device/archos/ac55diselfie/linux/fm_audio_bridge.c"

mkdir -p "$TMP/root/etc/gkiw"
if [ -d "$ROOT/device/archos/ac55diselfie/linux/initramfs/usr/share/alsa/ucm2" ]; then
	mkdir -p "$TMP/root/usr/share/alsa/ucm2"
	cp -a "$ROOT/device/archos/ac55diselfie/linux/initramfs/usr/share/alsa/ucm2/." \
		"$TMP/root/usr/share/alsa/ucm2/"
fi
echo 5555 > "$TMP/root/etc/gkiw/adb-tcp"
: > "$TMP/root/etc/gkiw/field-heartbeat"
cat > "$TMP/root/etc/gkiw/boot.sh" <<'SH'
#!/bin/sh
mkdir -p /tmp /run
/bin/gkiw-wcnss-up >/tmp/wcnss-up.log 2>&1 || true
if [ -x /bin/gkiw-adbd ] && [ -e /etc/gkiw/adb-tcp ]; then
	/bin/gkiw-adbd --tcp >/tmp/adbd-tcp.log 2>&1 </dev/null &
fi
if [ -x /bin/gkiw-gnss-screen ] && [ -e /etc/gkiw/gnss-screen-autostart ]; then
	/bin/gkiw-gnss-screen >/tmp/gnss-screen.log 2>&1 </dev/null &
fi
SH
chmod +x "$TMP/root/etc/gkiw/boot.sh"

cp "$ROOT/global/harness/linux/pet-wdt.sh" "$TMP/root/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$TMP/root/bin/logcat"
cp "$ROOT/global/harness/linux/gkiw-wifi-up.sh" "$TMP/root/bin/gkiw-wifi-up"
cp "$ROOT/global/harness/linux/gkiw-wifi-dhcpc.sh" "$TMP/root/bin/gkiw-wifi-dhcpc"
chmod +x "$TMP/root/init" "$TMP/root/bin/gkiw-adbd" \
	"$TMP/root/bin/busybox" "$TMP/root/bin/pet-wdt" \
	"$TMP/root/bin/logcat" "$TMP/root/bin/i2cscan" \
	"$TMP/root/bin/gkiw-bt" "$TMP/root/bin/gkiw-wcnss-up" \
	"$TMP/root/bin/gkiw-wifi-up" "$TMP/root/bin/gkiw-wifi-dhcpc" \
	"$TMP/root/bin/rmtfs" "$TMP/root/bin/memshare" "$TMP/root/bin/gkiw-gnss-screen" \
	"$TMP/root/bin/gkiw-fm-bridge"

mkdir -p "$OUT"
(cd "$TMP/root" && find . | cpio -o -H newc 2>/dev/null | gzip -9) \
	> "$OUT/initramfs.cpio.gz"

GKIW_CMDLINE="console=tty0 consoleblank=60 ignore_loglevel loglevel=8 log_buf_len=8M oops=panic panic=10 spidev.bufsiz=16384 androidboot.serialno=$SERIAL" \
	"$ROOT/soc/qcom/msm8937/linux/mklinuximg.sh" \
	"$KERNEL/arch/arm64/boot/Image" \
	"$KERNEL/arch/arm64/boot/dts/qcom/msm8937-ac55diselfie.dtb" \
	"$OUT/initramfs.cpio.gz" \
	"$OUT/boot-linux.img"

echo "built: $OUT/boot-linux.img"
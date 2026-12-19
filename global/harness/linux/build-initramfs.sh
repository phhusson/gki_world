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
# LOCAL_OVERLAY=/path/to/dir (default ~/.config/gkiw/overlay) copies an
# optional per-user root overlay on top of everything else.  It lives
# outside the repository so local/secret files never end up in git.
#
# WIFI_ENV=/path/to/file (default ~/.config/gkiw/wifi.env) if present defines
# WIFI_SSID and WIFI_PSK; the builder generates
# /etc/wpa_supplicant/wpa_supplicant.conf with a hashed PSK (mode 0600)
# directly, not through the local overlay.  gkiw-wifi-up starts
# wpa_supplicant and DHCP at boot when the config is present; the runtime
# (wpa_supplicant, wpa_cli, libnl, libssl, ...) comes from ARMV7_ROOT
# (fetch-armv7-root.sh installs it).
#
# gkiw-modem-data-up brings up an IPv4 cellular data call on wwan0 when the
# local overlay provides /etc/gkiw/modem-apn.
#
# AC50FHE_FW=/path/to/fw (opt-in) adds the WCNSS and modem firmware from
# non-hlos/image/{wcnss,modem}.* and WCNSS_qcom_wlan_nv.bin to /lib/firmware/qcom.
#
# GPU_FW=/path/to/qcom-fw (opt-in, e.g. /usr/lib/firmware/qcom) adds Adreno
# a300_pfp.fw and a300_pm4.fw to /lib/firmware/qcom.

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
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-touch" "$ROOT/global/harness/linux/gkiw-touch.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-arec" "$ROOT/global/harness/linux/gkiw-arec.c" -lm
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-audiotest" "$ROOT/global/harness/linux/gkiw-audiotest.c" -lm
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-vcm" "$ROOT/global/harness/linux/gkiw-vcm.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-bt" "$ROOT/global/harness/linux/gkiw-bt.c"
"$CC" -static -O2 -o "$TMP/root/bin/gkiw-ntp" "$ROOT/global/harness/linux/gkiw-ntp.c"

# QMI LOC GNSS helper (needs an armhf libqmi/libqrtr/glib dev sysroot).
if [ -n "${QMI_SYSROOT:-}" ]; then
	QMI_ROOTFS=${QMI_ROOTFS:-$QMI_SYSROOT}
	QMI_PC_LIBDIR=${QMI_PC_LIBDIR:-$QMI_SYSROOT/usr/lib/arm-linux-gnueabihf/pkgconfig:$QMI_SYSROOT/usr/share/pkgconfig}
	QMI_CFLAGS=$(PKG_CONFIG_SYSROOT_DIR=$QMI_SYSROOT PKG_CONFIG_LIBDIR=$QMI_PC_LIBDIR pkg-config --cflags qmi-glib qrtr-glib)
	QMI_LIBS=$(PKG_CONFIG_SYSROOT_DIR=$QMI_SYSROOT PKG_CONFIG_LIBDIR=$QMI_PC_LIBDIR pkg-config --libs qmi-glib qrtr-glib)
	# Prefer the target sysroot headers over the cross compiler's host
	# glibc headers so dynamic tools only reference the target libc ABI.
	QMI_SYSINC="-isystem $QMI_SYSROOT/usr/include/arm-linux-gnueabihf -isystem $QMI_SYSROOT/usr/include"
	"$CC" --sysroot=$QMI_SYSROOT -Wl,--sysroot=$QMI_SYSROOT $QMI_SYSINC $QMI_CFLAGS \
		-O2 -o "$TMP/root/bin/gkiw-gnss" "$ROOT/global/harness/linux/gkiw-gnss.c" \
		$QMI_LIBS -L"$QMI_ROOTFS/usr/lib/arm-linux-gnueabihf"
	echo "initramfs: added gkiw-gnss"
	"$CC" --sysroot=$QMI_SYSROOT -Wl,--sysroot=$QMI_SYSROOT $QMI_SYSINC $QMI_CFLAGS \
		-O2 -o "$TMP/root/bin/gkiw-gnss-screen" "$ROOT/global/harness/linux/gkiw-gnss-screen.c" \
		$QMI_LIBS -L"$QMI_ROOTFS/usr/lib/arm-linux-gnueabihf"
	echo "initramfs: added gkiw-gnss-screen"
	"$CC" --sysroot=$QMI_SYSROOT -Wl,--sysroot=$QMI_SYSROOT $QMI_SYSINC $QMI_CFLAGS \
		-O2 -o "$TMP/root/bin/gkiw-gnss-xtra" "$ROOT/global/harness/linux/gkiw-gnss-xtra.c" \
		$QMI_LIBS -L"$QMI_ROOTFS/usr/lib/arm-linux-gnueabihf"
	echo "initramfs: added gkiw-gnss-xtra"
	cp "$ROOT/global/harness/linux/gkiw-gnss-agps.sh" "$TMP/root/bin/gkiw-gnss-agps"
	chmod 755 "$TMP/root/bin/gkiw-gnss-agps"
	echo "initramfs: added gkiw-gnss-agps"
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

if [ -n "${AC50FHE_FW:-}" ]; then
	FW=$AC50FHE_FW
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
fi

# Adreno a3xx firmware (opt-in via GPU_FW=/usr/lib/firmware/qcom).
if [ -n "${GPU_FW:-}" ]; then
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
fi

cp "$BUSYBOX" "$TMP/root/bin/busybox"
chmod +x "$TMP/root/init" "$TMP/root/bin/gkiw-i2c" "$TMP/root/bin/gkiw-adbd" "$TMP/root/bin/busybox"

cp "$ROOT/global/harness/linux/gkiw-modem-up.sh" "$TMP/root/bin/gkiw-modem-up"
cp "$ROOT/global/harness/linux/gkiw-modem-scan.sh" "$TMP/root/bin/gkiw-modem-scan"
cp "$ROOT/global/harness/linux/gkiw-modem-data-up.sh" "$TMP/root/bin/gkiw-modem-data-up"
if [ -f "$ROOT/global/harness/linux/gkiw-smd-prealloc.sh" ]; then
	cp "$ROOT/global/harness/linux/gkiw-smd-prealloc.sh" "$TMP/root/bin/gkiw-smd-prealloc"
	chmod +x "$TMP/root/bin/gkiw-smd-prealloc"
fi
cp "$ROOT/global/harness/linux/gkiw-mic-on.sh" "$TMP/root/bin/gkiw-mic-on"
cp "$ROOT/global/harness/linux/pet-wdt.sh" "$TMP/root/bin/pet-wdt"
cp "$ROOT/global/harness/linux/logcat.sh" "$TMP/root/bin/logcat"
cp "$ROOT/global/harness/linux/gkiw-wifi-up.sh" "$TMP/root/bin/gkiw-wifi-up"
cp "$ROOT/global/harness/linux/gkiw-wifi-dhcpc.sh" "$TMP/root/bin/gkiw-wifi-dhcpc"
chmod +x "$TMP/root/bin/gkiw-modem-up" "$TMP/root/bin/gkiw-modem-scan" \
	"$TMP/root/bin/gkiw-modem-data-up" \
	"$TMP/root/bin/gkiw-mic-on" "$TMP/root/bin/pet-wdt" \
	"$TMP/root/bin/logcat" "$TMP/root/bin/gkiw-wifi-up" "$TMP/root/bin/gkiw-wifi-dhcpc"

if [ -n "${RMTFS:-}" ] && [ -x "$RMTFS" ]; then
	cp "$RMTFS" "$TMP/root/bin/rmtfs"
	echo "initramfs: added rmtfs from $RMTFS"
fi

if [ -n "${IW:-}" ] && [ -x "$IW" ]; then
	cp "$IW" "$TMP/root/bin/iw"
	echo "initramfs: added iw from $IW"
fi

# Optional per-user overlay, outside the repository.  Applied late so local
# files take precedence over the device and armv7 overlays.
LOCAL_OVERLAY=${LOCAL_OVERLAY:-$HOME/.config/gkiw/overlay}
if [ -e "$LOCAL_OVERLAY" ]; then
	[ -d "$LOCAL_OVERLAY" ] || {
		echo "build-initramfs: local overlay is not a directory: $LOCAL_OVERLAY" >&2
		exit 1
	}
	cp -a "$LOCAL_OVERLAY/." "$TMP/root/"
	echo "initramfs: added local overlay $LOCAL_OVERLAY"
fi

# Generate the wpa_supplicant config from the per-user credentials file.
# Keep the plaintext passphrase out of the config: store the PBKDF2 hash and
# the SSID as hex (handles spaces/quotes/UTF-8) with mode 0600.
WIFI_ENV=${WIFI_ENV:-$HOME/.config/gkiw/wifi.env}
if [ -e "$WIFI_ENV" ]; then
	[ -f "$WIFI_ENV" ] || {
		echo "build-initramfs: WiFi env file is not a file: $WIFI_ENV" >&2
		exit 1
	}
	(
		unset WIFI_SSID WIFI_PSK
		# shellcheck disable=SC1090
		. "$WIFI_ENV"
		[ -n "${WIFI_SSID:-}" ] || {
			echo "build-initramfs: $WIFI_ENV must define WIFI_SSID" >&2
			exit 1
		}
		[ -n "${WIFI_PSK:-}" ] || {
			echo "build-initramfs: $WIFI_ENV must define WIFI_PSK" >&2
			exit 1
		}
		mkdir -p "$TMP/root/etc/wpa_supplicant"
		WIFI_SSID="$WIFI_SSID" WIFI_PSK="$WIFI_PSK" \
			python3 - "$TMP/root/etc/wpa_supplicant/wpa_supplicant.conf" <<'PY'
import hashlib
import os
import sys

ssid = os.environ["WIFI_SSID"].encode("utf-8")
psk = os.environ["WIFI_PSK"].encode("utf-8")
if not ssid:
    sys.exit("build-initramfs: empty WIFI_SSID")
if len(psk) == 64 and all(c in b"0123456789abcdefABCDEF" for c in psk):
    psk_field = psk.decode("ascii").lower()
else:
    if not 8 <= len(psk) <= 63:
        sys.exit("build-initramfs: WIFI_PSK must be 8..63 bytes or 64 hex digits")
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
	if [ ! -x "$TMP/root/sbin/wpa_supplicant" ] &&
	   [ ! -x "$TMP/root/usr/sbin/wpa_supplicant" ] &&
	   [ ! -x "$TMP/root/bin/wpa_supplicant" ]; then
		echo "initramfs: warning: WiFi config added but wpa_supplicant is not in the rootfs (see fetch-armv7-root.sh / ARMV7_ROOT)" >&2
	fi
fi

mkdir -p "$(dirname "$OUT")"
(cd "$TMP/root" && find . | cpio -o -H newc 2>/dev/null | gzip -9) > "$OUT"
echo "built: $OUT"

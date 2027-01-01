#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the Lenovo ThinkPad T14s Gen 6 (X1E78100/X1E80100) Linux kernel, DTB,
# initramfs, and U-Boot FIT image (boot-linux.itb) for RAM-only fastboot boot.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
DEV=$ROOT/device/lenovo/t14s-gen6
KERNEL=${KERNEL:-$ROOT/.kernel/t14s-gen6-6.18}
OUT=$ROOT/.bootloader/build-t14s-gen6-linux
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
CC=${CC:-${CROSS_COMPILE}gcc}
SERIAL=${SERIAL:-1884945774}
ROOTFS=${ROOTFS:-$ROOT/.bootloader/alpine-root}
MKIMAGE=${MKIMAGE:-$ROOT/.bootloader/build-olson/tools/mkimage}

if [ ! -d "$KERNEL" ]; then
	echo "error: kernel worktree missing at $KERNEL" >&2
	exit 1
fi

if [ ! -x "$MKIMAGE" ]; then
	echo "error: mkimage not found at $MKIMAGE" >&2
	exit 1
fi

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

# Install board DTS into kernel tree.
DTS_DIR=$KERNEL/arch/arm64/boot/dts/qcom
cp "$DEV/linux/board.dts" "$DTS_DIR/x1e78100-lenovo-thinkpad-t14s-gkiw.dts"
if ! grep -q "x1e78100-lenovo-thinkpad-t14s-gkiw.dtb" "$DTS_DIR/Makefile"; then
	sed -i '/x1e78100-lenovo-thinkpad-t14s.dtb/a dtb-$(CONFIG_ARCH_QCOM)\t+= x1e78100-lenovo-thinkpad-t14s-gkiw.dtb' \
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

$KBUILD -j"$JOBS" Image Image.gz qcom/x1e78100-lenovo-thinkpad-t14s-gkiw.dtb

mkdir -p "$OUT"
cp "$KERNEL/arch/arm64/boot/Image" "$OUT/Image"
cp "$KERNEL/arch/arm64/boot/Image.gz" "$OUT/Image.gz"
cp "$KERNEL/arch/arm64/boot/dts/qcom/x1e78100-lenovo-thinkpad-t14s-gkiw.dtb" \
   "$OUT/x1e78100-lenovo-thinkpad-t14s-gkiw.dtb"

ls -lh "$OUT/Image" "$OUT/Image.gz" "$OUT/x1e78100-lenovo-thinkpad-t14s-gkiw.dtb"

[ -x "$ROOTFS/bin/busybox" ] || {
	echo "warn: $ROOTFS/bin/busybox missing, skipping initramfs and FIT" >&2
	exit 0
}

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
R=$TMP/root
mkdir -p "$R/bin" "$R/sbin" "$R/usr/bin" "$R/usr/sbin" "$R/lib" "$R/usr/lib" \
	"$R/etc/gkiw" "$R/tmp" "$R/run" "$R/var/run" "$R/mnt" \
	"$R/dev" "$R/proc" "$R/sys" "$R/sys/kernel/config"

"$CC" -static -O2 -s -o "$R/init.gkiw" "$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-adbd" "$ROOT/global/harness/linux/adbd.c"
"$CC" -static -O2 -s -o "$R/bin/i2cscan" "$ROOT/global/harness/linux/i2cscan.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-drmtest" "$ROOT/global/harness/linux/gkiw-drmtest.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-camtest" "$DEV/linux/gkiw-camtest.c"
"$CC" -static -O2 -s -o "$R/bin/gkiw-vdec-test" "$DEV/linux/gkiw-vdec-test.c"

cat > "$R/init" <<'INITEOF'
#!/bin/sh
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export HOME=/
export TERM=linux
mount -t proc proc /proc 2>/dev/null || true
mount -t sysfs sysfs /sys 2>/dev/null || true
mount -t devtmpfs devtmpfs /dev 2>/dev/null || true
mkdir -p /dev/pts /dev/usb-ffs/adb /sys/kernel/config /mnt /tmp
mount -t devpts devpts /dev/pts 2>/dev/null || true
mount -t configfs configfs /sys/kernel/config 2>/dev/null || true

# Bring up ConfigFS USB gadget: FunctionFS adbd + ACM serial.
G=/sys/kernel/config/usb_gadget/g1
mkdir -p "$G/strings/0x409" "$G/configs/c.1/strings/0x409" "$G/functions/ffs.adb" "$G/functions/acm.gs0"
echo 0x18d1 > "$G/idVendor"
echo 0x4ee7 > "$G/idProduct"
echo 1884945774 > "$G/strings/0x409/serialnumber"
echo Lenovo > "$G/strings/0x409/manufacturer"
echo "ThinkPad T14s Gen 6" > "$G/strings/0x409/product"
echo "adb_acm" > "$G/configs/c.1/strings/0x409/configuration"
mount -t functionfs adb /dev/usb-ffs/adb
ln -sf "$G/functions/ffs.adb" "$G/configs/c.1/ffs.adb"
ln -sf "$G/functions/acm.gs0" "$G/configs/c.1/acm.gs0"

# Start adbd and let it write FunctionFS descriptors before binding UDC.
/bin/gkiw-adbd > /tmp/adbd.log 2>&1 &
sleep 1
echo a800000.usb > "$G/UDC"

# Host-pet SBSA watchdog: auto-pet during first 45s of boot, then only while
# /dev/ttyGS0 or /tmp/gkiw-pet has been touched/active within the last 120s.
# If the host stops talking or the tty wedges, the SoC resets back to fastboot.
(
	exec 3>/dev/watchdog
	boot_t=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
	touch /tmp/gkiw-pet
	while true; do
		now=$(date +%s)
		up=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 999)
		last_pet=$(stat -c %Y /tmp/gkiw-pet 2>/dev/null || echo 0)
		last_tty=$(stat -c %X /dev/ttyGS0 2>/dev/null || echo 0)
		last_ttym=$(stat -c %Y /dev/ttyGS0 2>/dev/null || echo 0)
		last=$last_pet
		[ "$last_tty" -gt "$last" ] && last=$last_tty
		[ "$last_ttym" -gt "$last" ] && last=$last_ttym
		if [ $((up - boot_t)) -lt 45 ] || [ $((now - last)) -lt 120 ]; then
			printf '1' >&3
		fi
		sleep 5
	done
) &

# Log status to USB stick once for diagnostics.
(
	i=0
	while [ $i -lt 15 ]; do
		for dev in /dev/sda1 /dev/sdb1 /dev/sda /dev/sdb; do
			[ -b "$dev" ] || continue
			if mount -t vfat "$dev" /mnt 2>/dev/null; then
				{
					echo "=== UNAME ==="
					uname -a
					echo "=== UDC ==="
					cat "$G/UDC" 2>&1
					cat /sys/class/udc/a800000.usb/state 2>&1
					echo "=== ADBD.LOG ==="
					cat /tmp/adbd.log 2>&1
					echo "=== PS ==="
					ps 2>&1
					echo "=== DMESG TAIL ==="
					dmesg | tail -n 80
				} > /mnt/gkiw-live.txt 2>&1
				sync
				umount /mnt 2>/dev/null || true
				exit 0
			fi
		done
		sleep 1
		i=$((i + 1))
	done
) &

# Allow unused usb_mp host controller stack to runtime-suspend when idle.
for _d in \
	/sys/devices/platform/soc@0/a4f8800.usb/a400000.usb/xhci-hcd.*.auto \
	/sys/devices/platform/soc@0/a4f8800.usb/a400000.usb \
	/sys/devices/platform/soc@0/a4f8800.usb; do
	[ -w "$_d/power/control" ] && echo auto > "$_d/power/control"
done

# Run interactive shell on /dev/ttyGS0 if opened, otherwise stay alive.
while true; do
	if [ -c /dev/ttyGS0 ]; then
		/bin/sh < /dev/ttyGS0 > /dev/ttyGS0 2>&1
	fi
	sleep 1
done
INITEOF
chmod 755 "$R/init" "$R/init.gkiw"

cp "$ROOTFS/bin/busybox" "$R/bin/busybox"
cp -a "$ROOTFS/lib/ld-musl-aarch64.so.1" "$R/lib/"
cp -a "$ROOTFS/lib/libc.musl-aarch64.so.1" "$R/lib/" 2>/dev/null || true
chmod 755 "$R/bin/busybox" "$R/init" "$R/init.gkiw" "$R/bin/gkiw-adbd"
for cmd in sh ash ls cat echo cp mv rm mkdir rmdir ln chmod chown mount umount \
	grep egrep sed awk cut head tail wc sort uniq tr ps kill killall sleep \
	dmesg uname id whoami env export pwd cd df free top date uptime \
	find xargs readlink basename dirname tee sync reboot poweroff \
	hexdump strings od stat dd gzip gunzip tar vi less more clear \
	ip ifconfig route ping udhcpc netstat lsmod insmod rmmod modprobe \
	mknod ln touch which diff cmp test seq true false yes; do
	[ -e "$R/bin/$cmd" ] || ln -s busybox "$R/bin/$cmd"
done

printf '%s\n' "$SERIAL" > "$R/etc/gkiw/serial"

# Bundle optional X1E80100 / T14s Gen 6 firmware (zstd-compressed) if present on host.
FW_T14S=${FW_T14S:-/lib/firmware/qcom/x1e80100/LENOVO/21N1}
if [ -d "$FW_T14S" ]; then
	mkdir -p "$R/lib/firmware/qcom/x1e80100/LENOVO/21N1"
	for f in adsp_dtbs.elf.zst adspr.jsn adsps.jsn adspua.jsn battmgr.jsn \
		cdsp_dtbs.elf.zst cdspr.jsn qcadsp8380.mbn.zst qccdsp8380.mbn.zst \
		qcdxkmsuc8380.mbn.zst qcvss8380.mbn.zst \
		X1E80100-LENOVO-Thinkpad-T14s-tplg.bin.zst; do
		[ -f "$FW_T14S/$f" ] && cp -L "$FW_T14S/$f" "$R/lib/firmware/qcom/x1e80100/LENOVO/21N1/"
	done
	if [ -f "$FW_T14S/X1E80100-LENOVO-Thinkpad-T14s-tplg.bin.zst" ]; then
		cp -L "$FW_T14S/X1E80100-LENOVO-Thinkpad-T14s-tplg.bin.zst" "$R/lib/firmware/qcom/x1e80100/"
	fi
	for f in gen70500_gmu.bin.zst gen70500_sqe.fw.zst; do
		[ -f "/lib/firmware/qcom/$f" ] && cp -L "/lib/firmware/qcom/$f" "$R/lib/firmware/qcom/"
	done
fi

FW_ATH12K=${FW_ATH12K:-/lib/firmware/ath12k/WCN7850/hw2.0}
if [ -d "$FW_ATH12K" ]; then
	mkdir -p "$R/lib/firmware/ath12k/WCN7850/hw2.0"
	for f in amss.bin.zst board-2.bin.zst m3.bin.zst; do
		[ -f "$FW_ATH12K/$f" ] && cp -L "$FW_ATH12K/$f" "$R/lib/firmware/ath12k/WCN7850/hw2.0/"
	done
fi

FW_QCA_BT=${FW_QCA_BT:-/lib/firmware/qca}
if [ -d "$FW_QCA_BT" ]; then
	mkdir -p "$R/lib/firmware/qca"
	for f in "$FW_QCA_BT"/hmtbtfw20.tlv.zst "$FW_QCA_BT"/hmtnv20*.zst; do
		[ -f "$f" ] && cp -L "$f" "$R/lib/firmware/qca/"
	done
fi

# Bundle regulatory database if present on host.
for f in /lib/firmware/regulatory.db /lib/firmware/regulatory.db.p7s; do
	[ -f "$f" ] && cp -L "$f" "$R/lib/firmware/"
done

# Bundle wpa_supplicant / wpa_cli / wpa_passphrase + libs from alpine-wifi-aarch64.
WIFI_ROOT=${WIFI_ROOT:-$ROOT/.bootloader/alpine-wifi-aarch64}
if [ -x "$WIFI_ROOT/sbin/wpa_supplicant" ]; then
	cp -a "$WIFI_ROOT/sbin/wpa_supplicant" "$WIFI_ROOT/sbin/wpa_cli" "$WIFI_ROOT/sbin/wpa_passphrase" "$R/sbin/"
	cp -a "$WIFI_ROOT"/usr/lib/*.so* "$R/usr/lib/"
	mkdir -p "$R/usr/share/udhcpc"
	cat > "$R/usr/share/udhcpc/default.script" <<'DHCPEOF'
#!/bin/sh
case "$1" in
	deconfig)
		ip addr flush dev "$interface"
		;;
	bound|renew)
		ip addr add "$ip/${mask:-24}" dev "$interface" 2>/dev/null || ip addr replace "$ip/${mask:-24}" dev "$interface"
		if [ -n "$router" ]; then
			ip route del default dev "$interface" 2>/dev/null || true
			for i in $router; do
				ip route add default via "$i" dev "$interface"
			done
		fi
		if [ -n "$dns" ]; then
			: > /etc/resolv.conf
			for i in $dns; do
				echo "nameserver $i" >> /etc/resolv.conf
			done
		fi
		;;
esac
DHCPEOF
	chmod 755 "$R/usr/share/udhcpc/default.script"
fi

(cd "$R" && find . | cpio -o -H newc --quiet | gzip -9 > "$OUT/initramfs.cpio.gz")
ls -lh "$OUT/initramfs.cpio.gz"

cat > "$OUT/boot-linux.its" <<'EOF'
/dts-v1/;

/ {
	description = "gki_world Linux bringup FIT for Lenovo ThinkPad T14s Gen 6";
	#address-cells = <1>;

	images {
		kernel {
			description = "Linux 6.18.67 arm64 (gzip)";
			data = /incbin/("Image.gz");
			type = "kernel";
			arch = "arm64";
			os = "linux";
			compression = "gzip";
			load = <0xb0000000>;
			entry = <0xb0000000>;
		};

		ramdisk {
			description = "gki_world initramfs";
			data = /incbin/("initramfs.cpio.gz");
			type = "ramdisk";
			arch = "arm64";
			os = "linux";
			compression = "none";
		};

		fdt {
			description = "x1e78100-lenovo-thinkpad-t14s-gkiw.dtb";
			data = /incbin/("x1e78100-lenovo-thinkpad-t14s-gkiw.dtb");
			type = "flat_dt";
			arch = "arm64";
			compression = "none";
		};
	};

	configurations {
		default = "conf";
		conf {
			description = "ThinkPad T14s Gen 6 LCD";
			kernel = "kernel";
			ramdisk = "ramdisk";
			fdt = "fdt";
		};
	};
};
EOF

"$MKIMAGE" -f "$OUT/boot-linux.its" "$OUT/boot-linux.itb"
ls -lh "$OUT/boot-linux.itb"

ITB_SZ=$(stat -c%s "$OUT/boot-linux.itb")
MAX_SZ=$((64 * 1024 * 1024))
if [ "$ITB_SZ" -gt "$MAX_SZ" ]; then
	echo "ERROR: $OUT/boot-linux.itb ($ITB_SZ bytes) exceeds 64 MiB fastboot limit!" >&2
	exit 1
fi
echo "OK: $OUT/boot-linux.itb ($ITB_SZ bytes, limit $MAX_SZ)"

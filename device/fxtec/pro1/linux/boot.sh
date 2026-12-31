#!/bin/busybox sh
# F(x)tec Pro1 boot hook (run by init after the USB gadget is up).
PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

mkdir -p /sys/kernel/debug
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null

# Load out-of-tree Pro1 drivers packed into /lib/modules/.
for ko in \
	qseecom.ko \
	qcom_fg.ko \
	qcom_smb138x.ko \
	qcom-spmi-haptics.ko \
	s5k4h7.ko \
	imx363.ko \
	gc5025.ko \
	lc898217xc.ko; do
	[ -f "/lib/modules/$ko" ] && insmod "/lib/modules/$ko" >/dev/kmsg 2>&1 || true
done

FW_DIR=/lib/firmware/qcom/msm8998/fxtec
if [ -b /dev/sde5 ]; then
	mkdir -p /mnt/modem
	mount -o ro /dev/sde5 /mnt/modem 2>/dev/null
	if [ ! -f "$FW_DIR/wlanmdsp.mbn" ] && [ -d /mnt/modem/image ]; then
		FW_DIR=/mnt/modem/image
	fi
fi

# The MSS firmware needs a DIAG router on QRTR; without it its DIAG task
# starves and the modem watchdog reports a DOG_HB fatal error shortly after
# wlan0 comes up.  Start it before rmtfs/tqftpserv and the MSS.
if [ -x /bin/diag-router ]; then
	/bin/diag-router >/tmp/diag-router.log 2>&1 &
fi

if [ -x /bin/rmtfs ] && [ -c /dev/qcom_rmtfs_mem1 ]; then
	/bin/rmtfs &
fi

if [ -x /bin/tqftpserv ] && [ -d "$FW_DIR" ]; then
	/bin/tqftpserv "$FW_DIR" &
fi

# Start the MSM8998 MSS (hosting WCN3990 WiFi firmware) once diag-router,
# rmtfs, and tqftpserv have published their QRTR services.
for r in /sys/class/remoteproc/remoteproc*; do
	[ -e "$r/name" ] || continue
	if [ "$(cat "$r/name" 2>/dev/null)" = "4080000.remoteproc" ]; then
		(
			i=0
			while [ "$i" -lt 20 ]; do
				if grep -q "diag-router: ready" /tmp/diag-router.log 2>/dev/null; then
					break
				fi
				sleep 0.2
				i=$((i + 1))
			done
			sleep 1
			[ "$(cat "$r/state" 2>/dev/null)" = "offline" ] &&
				echo start > "$r/state" 2>/dev/null
		) &
		break
	fi
done

if [ -b /dev/sda2 ]; then
	mkdir -p /mnt/persist
	if mount -o ro /dev/sda2 /mnt/persist 2>/dev/null; then
		if [ -r /mnt/persist/wlan_mac.bin ]; then
			RAW_MAC=$(sed -n 's/^Intf0MacAddress=\([0-9A-Fa-f]\{12\}\).*/\1/p' /mnt/persist/wlan_mac.bin | head -n 1)
			if [ -n "$RAW_MAC" ]; then
				GKIW_WIFI_MAC=$(echo "$RAW_MAC" | sed 's/\(..\)\(..\)\(..\)\(..\)\(..\)\(..\)/\1:\2:\3:\4:\5:\6/')
				export GKIW_WIFI_MAC
				# Derive persistent BT BD_ADDR as WLAN MAC + 1 (persist/bluetooth is empty
				# and QMI DMS_GET_MAC_ADDRESS returns err=58 on Pro1).
				BT_MAC=$(printf '%012x' $((0x$RAW_MAC + 1)) | sed 's/\(..\)\(..\)\(..\)\(..\)\(..\)\(..\)/\1:\2:\3:\4:\5:\6/')
				if [ -x /bin/gkiw-bt ] && [ -d /sys/class/bluetooth/hci0 ]; then
					/bin/gkiw-bt set-addr "$BT_MAC" >/dev/kmsg 2>&1 || true
				fi
			fi
		fi
		if [ ! -f /lib/firmware/sns.reg ] && [ -r /mnt/persist/sensors/sns.reg ]; then
			cp /mnt/persist/sensors/sns.reg /lib/firmware/sns.reg
			for r in /sys/class/remoteproc/remoteproc*; do
				[ -e "$r/name" ] || continue
				if [ "$(cat "$r/name" 2>/dev/null)" = "slpi" ]; then
					echo stop > "$r/state" 2>/dev/null || true
					sleep 1
					echo start > "$r/state" 2>/dev/null || true
					break
				fi
			done
		fi
		umount /mnt/persist 2>/dev/null || true
	fi
fi

if [ -x /bin/gkiw-wifi-up ] && [ -f /etc/wpa_supplicant/wpa_supplicant.conf ]; then
	/bin/gkiw-wifi-up &
fi

echo "gkiw-pro1: boot hook done" > /dev/kmsg

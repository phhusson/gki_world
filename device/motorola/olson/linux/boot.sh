#!/bin/busybox sh
# Motorola Razr 2019 (olson) boot hook.
PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

if [ -f /lib/modules/qseecom.ko ]; then
	insmod /lib/modules/qseecom.ko && echo "gkiw-olson: loaded qseecom.ko" > /dev/kmsg
fi

echo "gkiw-olson: boot hook start" > /dev/kmsg
mkdir -p /sys/kernel/debug
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null

FW_DIR=/mnt/modem/image
if [ -b /dev/sdf14 ]; then
	mkdir -p /mnt/modem /lib/firmware/qcom/sdm670/olson
	if mount -o ro /dev/sdf14 /mnt/modem 2>/dev/null && [ -d "$FW_DIR" ]; then
		echo "gkiw-olson: mounted sdf14" > /dev/kmsg
		for f in "$FW_DIR"/*; do
			[ -e "$f" ] || continue
			base=${f##*/}
			ln -sf "$f" "/lib/firmware/qcom/sdm670/olson/$base"
			case "$base" in
			mba.mbn|modem.*|wlanmdsp.mbn|bdwlan.*)
				ln -sf "$f" "/lib/firmware/$base"
				;;
			esac
		done
		echo "gkiw-olson: symlinks done" > /dev/kmsg
		if [ -f "$FW_DIR/ipa_fws.mdt" ] && [ -e /sys/bus/platform/drivers/ipa/bind ] && [ ! -d /sys/bus/platform/drivers/ipa/1e40000.ipa ]; then
			echo 1e40000.ipa > /sys/bus/platform/drivers/ipa/bind 2>/dev/null &&
				echo "gkiw-olson: bound 1e40000.ipa" > /dev/kmsg || true
		fi
		if [ -f "$FW_DIR/bdwlan.bin" ]; then
			mkdir -p /lib/firmware/ath10k/WCN3990/hw1.0
			ln -sf "$FW_DIR/bdwlan.bin" /lib/firmware/ath10k/WCN3990/hw1.0/board.bin
		fi
	fi
fi

if [ -x /bin/rmtfs ] && [ -c /dev/qcom_rmtfs_mem1 ]; then
	mkdir -p /tmp/rmtfs
	ln -sf /dev/sdb13 /tmp/rmtfs/modem_fs1
	ln -sf /dev/sdb14 /tmp/rmtfs/modem_fs2
	ln -sf /dev/sdb15 /tmp/rmtfs/modem_fsc
	if [ -b /dev/sdf13 ]; then
		ln -sf /dev/sdf13 /tmp/rmtfs/modem_fsg
	elif [ -b /dev/sde13 ]; then
		ln -sf /dev/sde13 /tmp/rmtfs/modem_fsg
	fi
	/bin/rmtfs -o /tmp/rmtfs &
	echo "gkiw-olson: started rmtfs" > /dev/kmsg
fi

# Mount persist (sdb2) read-only early so both tqftpserv (HOB/DHOB) and
# hexagonrpcd (sensors registry) can read device calibration files.
mkdir -p /mnt/persist
[ -b /dev/sdb2 ] && mount -o ro /dev/sdb2 /mnt/persist 2>/dev/null || true

if [ -x /bin/tqftpserv ] && [ -d "$FW_DIR" ]; then
	mkdir -p /tmp/tftp-rw
	for f in shob.bin dhob.bin ticf.bin server_check.txt datablock/id_00 mot_rfs/imei_sv; do
		if [ -f "/mnt/persist/rfs/msm/mpss/$f" ]; then
			cp -f "/mnt/persist/rfs/msm/mpss/$f" "/tmp/tftp-rw/${f##*/}"
		fi
	done
	/bin/tqftpserv "$FW_DIR" &
	echo "gkiw-olson: started tqftpserv" > /dev/kmsg
fi

# Prepare hexagonrpcd virtual rootfs from persist (sdb2) and vendor_b (sdf20)
# so SENSORS_PD on ADSP receives registry/config files immediately on attach.
if [ -x /bin/hexagonrpcd ]; then
	mkdir -p /mnt/vendor_part
	if [ -b /dev/sdf20 ]; then
		mount -o ro /dev/sdf20 /mnt/vendor_part 2>/dev/null || true
	elif [ -b /dev/sde20 ]; then
		mount -o ro /dev/sde20 /mnt/vendor_part 2>/dev/null || true
	fi
	if [ -d /mnt/persist/sensors/registry ] && [ -d /mnt/vendor_part/etc/sensors/config ]; then
		mkdir -p /tmp/hrpc/sensors /tmp/hrpc/socinfo /tmp/hrpc/acdb /tmp/hrpc/dsp/adsp
		ln -sfn /mnt/vendor_part/etc/sensors/config /tmp/hrpc/sensors/config
		ln -sfn /mnt/persist/sensors/registry /tmp/hrpc/sensors/registry
		cp /mnt/vendor_part/etc/sensors/sns_reg_config /tmp/hrpc/sensors/sns_reg.conf 2>/dev/null || true
		cp /sys/devices/soc0/soc_id /tmp/hrpc/socinfo/soc_id 2>/dev/null || true
		cp /sys/devices/soc0/revision /tmp/hrpc/socinfo/revision 2>/dev/null || true
		echo -n MTP > /tmp/hrpc/socinfo/hw_platform
		echo -n Unknown > /tmp/hrpc/socinfo/platform_subtype
		echo -n 0 > /tmp/hrpc/socinfo/platform_subtype_id
		echo -n 65536 > /tmp/hrpc/socinfo/platform_version
		(
			for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
				[ -c /dev/fastrpc-adsp ] && break
				sleep 0.5
			done
			if [ -c /dev/fastrpc-adsp ]; then
				(
					sleep 1
					for _ in 1 2 3 4 5; do
						/bin/hexagonrpcd -f /dev/fastrpc-adsp -d adsp -s -R /tmp/hrpc > /tmp/hrpc.log 2>&1
						sleep 1
					done
				) &
				echo "gkiw-olson: started hexagonrpcd (sensorspd)" > /dev/kmsg
			fi
		) &
	fi
fi

# Start TCP ADB listener when opted in via /etc/gkiw/adb-tcp.
if [ -e /etc/gkiw/adb-tcp ] && [ -x /bin/gkiw-adbd ]; then
	(while true; do /bin/gkiw-adbd --tcp 5555; sleep 1; done) &
	echo "gkiw-olson: started gkiw-adbd --tcp 5555" > /dev/kmsg
fi

# Apply factory Wi-Fi MAC from Motorola utags (sdb6) once wlan0 appears.
if [ -b /dev/sdb6 ]; then
	WIFI_MAC=$(dd if=/dev/sdb6 bs=1 count=4096 2>/dev/null |
		strings | grep -A1 '^wifi_mac:str$' | tail -n1 | cut -d, -f1)
	case "$WIFI_MAC" in
	??:??:??:??:??:??)
		(
			for _ in $(seq 1 150); do
				[ -e /sys/class/net/wlan0 ] && break
				sleep 0.2
			done
			if [ -e /sys/class/net/wlan0 ]; then
				cur=$(cat /sys/class/net/wlan0/address 2>/dev/null | tr 'A-F' 'a-f')
				want=$(echo "$WIFI_MAC" | tr 'A-F' 'a-f')
				if [ "$cur" != "$want" ]; then
					if ! ip link set dev wlan0 address "$want" 2>/dev/null; then
						ip link set dev wlan0 down 2>/dev/null || true
						ip link set dev wlan0 address "$want" 2>/dev/null || true
						ip link set dev wlan0 up 2>/dev/null || true
					fi
					echo "gkiw-olson: set wlan0 MAC to $want (was $cur)" > /dev/kmsg
				fi
			fi
		) &
		;;
	esac
fi

# Start SDM710 MSS (hosting WCN3990 WiFi firmware) and ADSP/SSC once rmtfs
# and tqftpserv have published their QRTR services.
for r in /sys/class/remoteproc/remoteproc*; do
	[ -e "$r/name" ] || continue
	name=$(cat "$r/name" 2>/dev/null)
	case "$name" in
	4080000.remoteproc|adsp)
		(sleep 1; [ "$(cat "$r/state" 2>/dev/null)" = "offline" ] &&
			echo start > "$r/state" 2>/dev/null) &
		;;
	esac
done

# Reduce idle schedutil -> qcom_icc_bcm_voter_commit (apps_rsc) churn.
for p in /sys/devices/system/cpu/cpufreq/policy*; do
	if [ -w "$p/schedutil/rate_limit_us" ]; then
		echo 50000 > "$p/schedutil/rate_limit_us" 2>/dev/null || true
	fi
done

# Start AGPS (NTP + QMI_LOC UTC + XTRA3 xtra3grcej.bin) in the background.
if [ -x /bin/gkiw-gnss-agps ]; then
	/bin/gkiw-gnss-agps > /tmp/agps.log 2>&1 &
	echo "gkiw-olson: started gkiw-gnss-agps" > /dev/kmsg
fi

# Auto-start standalone GNSS field-test display when opted in (e.g. GKIW_FIELD_MODE=1).
if [ -e /etc/gkiw/gnss-auto ] && [ -x /bin/gkiw-gnss-field ]; then
	(
		if [ -x /bin/gkiw-gnss-agps ]; then
			i=0
			while [ ! -e /run/gkiw-agps-ready ] && [ "$i" -lt 30 ]; do
				sleep 1
				i=$((i + 1))
			done
		fi
		/bin/gkiw-gnss-field > /tmp/gnss-field.log 2>&1
	) &
	echo "gkiw-olson: started gkiw-gnss-field" > /dev/kmsg
fi

echo "gkiw-olson: boot hook done" > /dev/kmsg

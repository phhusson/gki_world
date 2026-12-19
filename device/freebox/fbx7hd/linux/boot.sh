#!/bin/busybox sh
# Freebox fbx7hd boot hook (run by init after the gadget is up).
PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

mkdir -p /sys/kernel/debug
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null

if [ -x /bin/rmtfs ] && [ -c /dev/qcom_rmtfs_mem1 ]; then
	/bin/rmtfs &
fi

if [ -x /bin/tqftpserv ] && [ -d /lib/firmware/qcom/apq8098/freebox ]; then
	/bin/tqftpserv /lib/firmware/qcom/apq8098/freebox &
fi

# Start the APQ8098 MSS (which hosts WCN3990 WiFi firmware) once rmtfs and
# tqftpserv have published their QRTR services.
for r in /sys/class/remoteproc/remoteproc*; do
	[ -e "$r/name" ] || continue
	if [ "$(cat "$r/name" 2>/dev/null)" = "4080000.remoteproc" ] &&
	   [ -f /lib/firmware/qcom/apq8098/freebox/mba.mbn ]; then
		(sleep 1; echo start > "$r/state" 2>/dev/null) &
		break
	fi
done

if [ -x /bin/gkiw-wifi-up ] && [ -f /etc/wpa_supplicant/wpa_supplicant.conf ]; then
	/bin/gkiw-wifi-up &
fi

echo "gkiw-fbx7hd: boot hook done" > /dev/kmsg

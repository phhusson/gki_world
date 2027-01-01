#!/bin/busybox sh
# One-command cellular data bring-up helper for olson (QMAPv4 IPA rmnet_data0).
#
# Usage:
#   gkiw-modem-data [apn] [4|6] [--vpcd <ip> <port>]
#
# Examples:
#   gkiw-modem-data free 4
#   gkiw-modem-data free 4 --vpcd 192.168.1.219 35963

PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

APN=${1:-free}
FAM=${2:-4}
shift 2 2>/dev/null || shift $# 2>/dev/null

VPCD_IP=""
VPCD_PORT=""
if [ "$1" = "--vpcd" ] && [ -n "$2" ] && [ -n "$3" ]; then
	VPCD_IP=$2
	VPCD_PORT=$3
fi

if [ -n "$VPCD_IP" ] && [ -x /bin/uim_remote ]; then
	killall uim_remote 2>/dev/null || true
	sleep 1
	/bin/uim_remote --vpcd "$VPCD_IP" "$VPCD_PORT" > /tmp/uim_remote.log 2>&1 &
	echo "gkiw-modem-data: started uim_remote -> $VPCD_IP:$VPCD_PORT (log: /tmp/uim_remote.log)"
	sleep 3
fi

if [ ! -x /bin/qmi_dpm_wds ]; then
	echo "gkiw-modem-data: /bin/qmi_dpm_wds not found" >&2
	exit 1
fi

killall qmi_dpm_wds 2>/dev/null || true
sleep 2
rm -f /tmp/qmi_dpm_wds.log
/bin/qmi_dpm_wds "$APN" "$FAM" > /tmp/qmi_dpm_wds.log 2>&1 &
PID=$!
echo "gkiw-modem-data: started qmi_dpm_wds $APN $FAM (pid=$PID, log: /tmp/qmi_dpm_wds.log)"

i=0
while [ "$i" -lt 30 ]; do
	if grep -q "holding WDS+DPM open" /tmp/qmi_dpm_wds.log 2>/dev/null; then
		break
	fi
	if ! kill -0 "$PID" 2>/dev/null; then
		break
	fi
	sleep 1
	i=$((i + 1))
done

if [ -e /sys/class/net/rmnet_data0 ]; then
	ip link set dev rmnet_data0 mtu 1420 up 2>/dev/null || true
fi

cat /tmp/qmi_dpm_wds.log

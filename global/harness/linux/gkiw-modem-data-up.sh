#!/bin/sh
# Bring up an IPv4 cellular data call over the MSM8909 modem.
#
# The modem exposes QMI over QRTR and, after a DPM Open Port request, also
# creates the DATA5_CNTL SMD channel for QMUX and opens the BAM-DMUX data
# channel (wwan0).  This script:
#   1. brings the modem online over QRTR;
#   2. asks DPM to map DATA5_CNTL to BAM-DMUX channel 0;
#   3. waits for registration/packet attach;
#   4. binds a WDS client to BAM-DMUX and starts an IPv4 data call;
#   5. configures the bearer address, route and DNS on wwan0.
#
# The APN is read from /etc/gkiw/modem-apn (supplied through the per-user
# initramfs overlay, e.g. ~/.config/gkiw/overlay/etc/gkiw/modem-apn).
# Without that file the script is a no-op.

PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

APN_FILE=${GKIW_MODEM_APN_FILE:-/etc/gkiw/modem-apn}
QMI=${GKIW_QMICLI:-/usr/bin/qmicli}
QRTR_DEV=${GKIW_QRTR_DEV:-qrtr://0}
IFACE=${GKIW_WWAN_IFACE:-wwan0}

[ -x "$QMI" ] || exit 0
[ -r "$APN_FILE" ] || exit 0
APN=$(tr -d ' \t\r\n' < "$APN_FILE")
[ -n "$APN" ] || exit 0

log() {
	echo "gkiw-modem-data: $*" > /dev/kmsg 2>/dev/null || echo "gkiw-modem-data: $*"
}

field() {
	awk -v key="$1" '
	{
		line = $0
		sub(/^[ \t]+/, "", line)
		if (index(line, key ":") == 1) {
			v = substr(line, length(key) + 2)
			sub(/^[ \t]+/, "", v)
			print v
			exit
		}
	}' <<EOF
$settings
EOF
}

mask_to_prefix() {
	p=0
	oldifs=$IFS
	IFS=.
	for o in $1; do
		b=128
		while [ "$b" -gt 0 ] && [ $((o & b)) -ne 0 ]; do
			p=$((p + 1))
			b=$((b / 2))
		done
	done
	IFS=$oldifs
	echo "$p"
}

find_qmi_dev() {
	for d in /sys/class/rpmsg/rpmsg[0-9]*; do
		[ -r "$d/name" ] || continue
		[ "$(cat "$d/name" 2>/dev/null)" = "DATA5_CNTL" ] || continue
		n=${d##*/}
		[ -c "/dev/$n" ] && { echo "/dev/$n"; return 0; }
	done
	return 1
}

# Wait for QMI services over QRTR, then bring the modem online.
i=0
while [ "$i" -lt 90 ]; do
	"$QMI" -d "$QRTR_DEV" --dms-get-operating-mode >/dev/null 2>&1 && break
	sleep 1
	i=$((i + 1))
done
if [ "$i" -ge 90 ]; then
	log "QMI services did not appear on $QRTR_DEV"
	exit 0
fi
"$QMI" -d "$QRTR_DEV" --dms-set-operating-mode=online >/dev/null 2>&1 || true

# Ask DPM to open DATA5_CNTL -> BAM-DMUX channel 0.  This is the trigger that
# makes the MSM8909 modem allocate DATA5_CNTL and start the data service.
QMI_DEV=$(find_qmi_dev 2>/dev/null || true)
if [ -z "$QMI_DEV" ]; then
	i=0
	while [ "$i" -lt 60 ]; do
		"$QMI" -d "$QRTR_DEV" --dpm-open-port="ctrl-ep-type=embedded,ctrl-ep-iface-number=0,ctrl-port-name=DATA5_CNTL,hw-data-ep-type=bam-dmux,hw-data-ep-iface-number=0,hw-data-rx-id=5,hw-data-tx-id=4" >/dev/null 2>&1 || true
		sleep 1
		QMI_DEV=$(find_qmi_dev 2>/dev/null || true)
		[ -n "$QMI_DEV" ] && break
		i=$((i + 1))
	done
fi
if [ -z "$QMI_DEV" ]; then
	log "DATA5_CNTL did not appear after DPM Open Port"
	exit 0
fi

i=0
while [ ! -e "/sys/class/net/$IFACE" ] && [ "$i" -lt 150 ]; do
	sleep 0.2
	i=$((i + 1))
done
if [ ! -e "/sys/class/net/$IFACE" ]; then
	log "$IFACE did not appear after DPM Open Port"
	exit 0
fi
ip link set "$IFACE" up

# Wait for LTE registration and packet-switched attach.
i=0
while [ "$i" -lt 120 ]; do
	nas=$("$QMI" -d "$QMI_DEV" --nas-get-serving-system 2>/dev/null || true)
	if printf '%s\n' "$nas" | grep -q "Registration state: 'registered'" &&
	   printf '%s\n' "$nas" | grep -q "PS: 'attached'"; then
		break
	fi
	sleep 1
	i=$((i + 1))
done
if [ "$i" -ge 120 ]; then
	log "modem did not register and attach PS"
	exit 0
fi

# Bind a WDS client to BAM-DMUX and start the IPv4 call on that same client.
started=0
cid=
attempt=0
while [ "$attempt" -lt 15 ]; do
	out=$("$QMI" -d "$QMI_DEV" --wds-bind-mux-data-port="mux-id=0,ep-type=bam-dmux,ep-iface-number=0" --client-no-release-cid 2>&1)
	cid=$(printf '%s\n' "$out" | sed -n "s/.*CID: '\([0-9]*\)'.*/\1/p" | tail -n 1)
	if [ -n "$cid" ]; then
		out=$("$QMI" -d "$QMI_DEV" --wds-start-network="apn=$APN,ip-type=ipv4" --client-cid="$cid" --client-no-release-cid 2>&1)
		case "$out" in
		*"Network started"*)
			started=1
			break
			;;
		esac
	fi
	attempt=$((attempt + 1))
	sleep 2
done
if [ "$started" -ne 1 ]; then
	log "failed to start data call"
	exit 0
fi

settings=
addr=
i=0
while [ "$i" -lt 10 ]; do
	settings=$("$QMI" -d "$QMI_DEV" --wds-get-current-settings --client-cid="$cid" --client-no-release-cid 2>/dev/null || true)
	addr=$(field "IPv4 address")
	[ -n "$addr" ] && break
	sleep 1
	i=$((i + 1))
done
if [ -z "$addr" ]; then
	log "data call started but no IPv4 settings were returned"
	exit 0
fi

mask=$(field "IPv4 subnet mask")
gw=$(field "IPv4 gateway address")
mtu=$(field "MTU")
dns1=$(field "IPv4 primary DNS")
dns2=$(field "IPv4 secondary DNS")
prefix=$(mask_to_prefix "${mask:-255.255.255.255}")
case "$prefix" in ''|*[!0-9]*|0) prefix=32 ;; esac

[ -n "$mtu" ] && ip link set "$IFACE" mtu "$mtu" 2>/dev/null || true
ip link set "$IFACE" up
ip addr flush dev "$IFACE" 2>/dev/null || true
ip addr replace "$addr/$prefix" dev "$IFACE"
if [ -n "$gw" ]; then
	ip route replace "$gw/32" dev "$IFACE"
	ip route replace default via "$gw" dev "$IFACE" metric 700
fi

tmp=/tmp/resolv.conf.$$
if [ -f /etc/resolv.conf ]; then
	cat /etc/resolv.conf > "$tmp"
else
	: > "$tmp"
fi
for d in "$dns1" "$dns2"; do
	[ -n "$d" ] || continue
	grep -q "^nameserver[[:space:]]*$d\$" "$tmp" || echo "nameserver $d" >> "$tmp"
done
cp "$tmp" /etc/resolv.conf
rm -f "$tmp"

log "$IFACE connected IPv4 $addr/$prefix gw $gw cid $cid"

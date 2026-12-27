#!/bin/sh
# Bring up WiFi when the initramfs carries a generated wpa_supplicant config.
#
# The initramfs builder writes /etc/wpa_supplicant/wpa_supplicant.conf from
# ~/.config/gkiw/wifi.env (when present).  This hook waits for the WLAN
# interface, starts wpa_supplicant, waits for association and runs DHCP.
# Without a config it is a no-op.

PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

CONF=/etc/wpa_supplicant/wpa_supplicant.conf
IFACE=${GKIW_WIFI_IFACE:-wlan0}

[ -f "$CONF" ] || exit 0

log() {
	echo "gkiw-wifi: $*" > /dev/kmsg 2>/dev/null || echo "gkiw-wifi: $*"
}

i=0
while [ ! -e "/sys/class/net/$IFACE" ] && [ "$i" -lt 300 ]; do
	sleep 0.2
	i=$((i + 1))
done
if [ ! -e "/sys/class/net/$IFACE" ]; then
	log "$IFACE did not appear"
	exit 0
fi

for r in /sys/class/rfkill/rfkill*; do
	[ -e "$r/type" ] || continue
	[ "$(cat "$r/type" 2>/dev/null)" = "wlan" ] || continue
	echo 0 > "$r/soft" 2>/dev/null
done

if [ -n "$GKIW_WIFI_MAC" ]; then
	if ip link set "$IFACE" address "$GKIW_WIFI_MAC" 2>/dev/null ||
	   busybox ifconfig "$IFACE" hw ether "$GKIW_WIFI_MAC" 2>/dev/null; then
		log "set $IFACE MAC to $GKIW_WIFI_MAC"
	else
		log "failed to set $IFACE MAC to $GKIW_WIFI_MAC"
	fi
fi

ip link set "$IFACE" up 2>/dev/null || busybox ifconfig "$IFACE" up

WPA=
for p in /sbin/wpa_supplicant /usr/sbin/wpa_supplicant /bin/wpa_supplicant; do
	if [ -x "$p" ]; then
		WPA=$p
		break
	fi
done
if [ -z "$WPA" ]; then
	log "no wpa_supplicant binary in initramfs"
	exit 0
fi

WPA_CLI=
for p in /sbin/wpa_cli /usr/sbin/wpa_cli /bin/wpa_cli; do
	if [ -x "$p" ]; then
		WPA_CLI=$p
		break
	fi
done

mkdir -p /run/wpa_supplicant
if [ -f /run/wpa_supplicant.pid ] &&
   kill -0 "$(cat /run/wpa_supplicant.pid 2>/dev/null)" 2>/dev/null; then
	:
else
	if "$WPA" -h 2>&1 | grep -q -- '  -f ='; then
		"$WPA" -B -P /run/wpa_supplicant.pid -D nl80211 -i "$IFACE" \
			-c "$CONF" -f /tmp/wpa_supplicant.log
	else
		"$WPA" -B -P /run/wpa_supplicant.pid -D nl80211 -i "$IFACE" \
			-c "$CONF"
	fi
fi

if [ -n "$WPA_CLI" ]; then
	i=0
	while [ "$i" -lt 300 ]; do
		st=$("$WPA_CLI" -p /run/wpa_supplicant -i "$IFACE" status 2>/dev/null |
			sed -n 's/^wpa_state=//p')
		[ "$st" = "COMPLETED" ] && break
		sleep 0.2
		i=$((i + 1))
	done
	if [ "$st" != "COMPLETED" ]; then
		log "association not complete (state=${st:-unknown})"
		exit 0
	fi
else
	sleep 5
fi

if [ -x /bin/gkiw-wifi-dhcpc ]; then
	DHCP_ARG="-s /bin/gkiw-wifi-dhcpc"
else
	DHCP_ARG=
fi

if busybox udhcpc -i "$IFACE" -n -q -t 10 -T 3 $DHCP_ARG; then
	log "$IFACE connected"
else
	log "$IFACE DHCP failed"
fi

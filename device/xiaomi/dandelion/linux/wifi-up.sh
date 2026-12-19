#!/bin/sh
# Bring up WiFi + ADB-over-TCP on Redmi 9A (dandelion).
# Mounts the stock read-only vendor partition (inside super /dev/mmcblk0p38)
# for CONNSYS/CONNAC firmware, associates via wpa_supplicant, runs DHCP,
# enables WoWLAN wakeup, and starts gkiw-adbd --tcp 5555.

PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

CONF=/etc/wpa_supplicant/wpa_supplicant.conf
IFACE=${GKIW_WIFI_IFACE:-wlan0}
VENDOR_DEV=/dev/mmcblk0p38
VENDOR_OFF=3360686080

[ -f "$CONF" ] || exit 0

log() {
	echo "gkiw-wifi: $*" > /dev/kmsg 2>/dev/null || echo "gkiw-wifi: $*"
}

if [ ! -f /vendor/firmware/WIFI_RAM_CODE_soc1_0_1_1.bin ]; then
	mkdir -p /vendor
	i=0
	while [ ! -b "$VENDOR_DEV" ] && [ "$i" -lt 50 ]; do
		sleep 0.2
		i=$((i + 1))
	done
	if [ -b "$VENDOR_DEV" ]; then
		busybox losetup -r -o "$VENDOR_OFF" /dev/loop0 "$VENDOR_DEV" 2>/dev/null || true
		busybox mount -t ext4 -o ro /dev/loop0 /vendor 2>/dev/null || true
	fi
fi

if [ ! -e "/sys/class/net/$IFACE" ] && [ -f /lib/modules/mt6765-wifi.ko ]; then
	busybox insmod /lib/modules/mt6765-wifi.ko 2>/dev/null || true
fi

i=0
while [ ! -e "/sys/class/net/$IFACE" ] && [ "$i" -lt 100 ]; do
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
	echo 0 > "$r/soft" 2>/dev/null || true
done

ip link set "$IFACE" up || exit 1
[ -x /usr/sbin/iw ] && /usr/sbin/iw phy mt6765 wowlan enable any 2>/dev/null || true

mkdir -p /run/wpa_supplicant
if ! [ -f /run/wpa_supplicant.pid ] ||
   ! kill -0 "$(cat /run/wpa_supplicant.pid 2>/dev/null)" 2>/dev/null; then
	/sbin/wpa_supplicant -B -P /run/wpa_supplicant.pid -D nl80211 \
		-i "$IFACE" -c "$CONF" </dev/null >/tmp/wpa_supplicant.log 2>&1
fi

i=0
st=
while [ "$i" -lt 150 ]; do
	st=$(/sbin/wpa_cli -p /run/wpa_supplicant -i "$IFACE" status 2>/dev/null |
		sed -n 's/^wpa_state=//p')
	[ "$st" = "COMPLETED" ] && break
	sleep 0.2
	i=$((i + 1))
done
if [ "$st" != "COMPLETED" ]; then
	log "association not complete (state=${st:-unknown})"
	exit 0
fi

if busybox udhcpc -i "$IFACE" -n -q -t 10 -T 3 -s /bin/gkiw-wifi-dhcpc; then
	ip_addr=$(ip -4 addr show "$IFACE" 2>/dev/null | awk '/inet /{print $2; exit}')
	log "$IFACE connected ($ip_addr)"
	if [ -x /bin/gkiw-adbd ] && ! ps 2>/dev/null | grep -q '[g]kiw-adbd --tcp'; then
		/bin/gkiw-adbd --tcp 5555 </dev/null >/tmp/adbd-tcp.log 2>&1 &
		log "gkiw-adbd --tcp 5555 started"
	fi
else
	log "$IFACE DHCP failed"
fi

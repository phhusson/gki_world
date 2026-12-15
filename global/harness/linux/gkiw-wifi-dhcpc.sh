#!/bin/sh
# Minimal busybox udhcpc hook for the gkiw initramfs.
PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

case "$1" in
bound|renew)
	busybox ifconfig "$interface" "$ip" netmask "$subnet"
	if [ -n "$router" ]; then
		busybox route add default gw "$router" dev "$interface" 2>/dev/null
	fi
	tmp=/tmp/resolv.conf.$$
	if [ -f /etc/resolv.conf ]; then
		cat /etc/resolv.conf > "$tmp"
	else
		: > "$tmp"
	fi
	for d in $dns; do
		[ -n "$d" ] || continue
		grep -q "^nameserver[[:space:]]*$d\$" "$tmp" ||
			echo "nameserver $d" >> "$tmp"
	done
	cp "$tmp" /etc/resolv.conf
	rm -f "$tmp"
	;;
deconfig)
	busybox ifconfig "$interface" 0.0.0.0 2>/dev/null
	;;
esac

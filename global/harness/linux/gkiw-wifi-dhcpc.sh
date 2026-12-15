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
	: > /etc/resolv.conf
	for d in $dns; do
		echo "nameserver $d" >> /etc/resolv.conf
	done
	;;
deconfig)
	busybox ifconfig "$interface" 0.0.0.0 2>/dev/null
	;;
esac

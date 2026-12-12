#!/bin/sh
# i9 boot-time diagnostics.  Writes are spaced: a burst to /dev/kmsg gets
# printk-ratelimited and the interesting lines vanish from pstore.
# NOTE: the pro1 busybox has no ls/head/tail applets; use echo globs.
say() { echo "DIAG: $*" > /dev/kmsg; sleep 0.3; }
# Bringup crutch: stamp the watchdog heartbeat for ~30s so the generic
# init's watchdog daemon does not reboot the phone mid-diag; afterwards
# it reboots into the 2ndstage and pstore stays readable.  Remove once
# the host holder pets properly.
( for i in $(seq 1 10); do touch /gkiw-heartbeat; sleep 3; done ) &
say "start"
for d in /sys/bus/platform/devices/*; do
	case "$d" in *10007000*|*11200000*|*11cc*) say "plat: $d";; esac
done
say "dev-wdt: $(echo /dev/watchdog*)"
grep watchdog /proc/devices 2>/dev/null | while read -r l; do say "procdev: $l"; done
for d in /sys/class/watchdog/*; do say "wdtclass: $d"; done
say "dev-ttyGS: $(echo /dev/ttyGS*)"
for f in /sys/class/watchdog/watchdog0/identity /sys/class/watchdog/watchdog0/state /sys/class/watchdog/watchdog0/timeout /sys/class/watchdog/watchdog1/identity; do
	say "wdt-sys: $f = $(cat $f 2>/dev/null)"
done
grep -iE "musb|wdt" /proc/interrupts 2>/dev/null | while read -r l; do say "irq: $l"; done
say "udc-state: $(cat /sys/class/udc/musb-hdrc.1.auto/state 2>/dev/null)"
say "udc-bound: $(cat /sys/kernel/config/usb_gadget/g1/UDC 2>/dev/null)"
mount -t debugfs none /sys/kernel/debug 2>/dev/null
for f in /sys/kernel/debug/musb-hdrc.1.auto/*; do
	case "$f" in *registers*|*mode*|*session*|*a_peripheral*|*qhdlist*) say "musbdb: $f: $(cat $f 2>/dev/null)";; esac
done
n=0
cat /adbd.log 2>/dev/null | while read -r l; do
	n=$((n+1)); [ $n -gt 40 ] && break
	say "adbdlog: $l"
done
say "done"
/bin/gkiw-v4l2hevc > /dev/kmsg 2>&1
say "boot.sh done"

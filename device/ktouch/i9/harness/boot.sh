#!/bin/sh
# i9 boot-time diagnostics.  Writes are spaced: a burst to /dev/kmsg gets
# printk-ratelimited and the interesting lines vanish from pstore.
say() { echo "DIAG: $*" > /dev/kmsg; sleep 0.3; }
# Bringup crutch: stamp the watchdog heartbeat for ~10 minutes so the
# generic init's watchdog daemon does not reboot the phone at +14s while
# we debug the adb transport.  Remove once the host holder pets properly.
( for i in $(seq 1 200); do touch /gkiw-heartbeat; sleep 3; done ) &
say "start"
ls /sys/bus/platform/devices/ 2>/dev/null | grep -iE "10007000|11200000|11cc" | while read -r l; do say "plat: $l"; done
ls -l /dev/watchdog* /dev/ttyGS* 2>&1 | while read -r l; do say "dev: $l"; done
grep -iE "musb|wdt|10007000" /proc/interrupts 2>/dev/null | while read -r l; do say "irq: $l"; done
say "udc-state: $(cat /sys/class/udc/musb-hdrc.1.auto/state 2>/dev/null)"
say "udc-bound: $(cat /sys/kernel/config/usb_gadget/g1/UDC 2>/dev/null)"
mount -t debugfs none /sys/kernel/debug 2>/dev/null
ls /sys/kernel/debug/musb-hdrc.1.auto/ 2>/dev/null | while read -r l; do say "musb-dbg: $l"; done
tail -40 /adbd.log 2>/dev/null | while read -r l; do say "adbdlog: $l"; done
say "done"
/bin/gkiw-v4l2hevc > /dev/kmsg 2>&1
say "boot.sh done"

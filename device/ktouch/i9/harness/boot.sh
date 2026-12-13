#!/bin/sh
# i9 boot-time diagnostics.  Writes are spaced: a burst to /dev/kmsg gets
# printk-ratelimited and the interesting lines vanish from pstore.
# NOTE: the pro1 busybox has no cat/ls/seq applets; use shell redirection.
# Daemon owns the watchdog (driver on, HANDLE_BOOT_ENABLED off): it
# pets during the 30s attach grace, then reboots into the 2ndstage.
# The musb regdump goes first so it always fits in the window.
say() { echo "DIAG: $*" > /dev/kmsg; sleep 0.1; }
say "start"
mount -t debugfs none /sys/kernel/debug 2>/dev/null
say "dbg-root: $(echo /sys/kernel/debug/*)"
say "dbg-usb: $(echo /sys/kernel/debug/usb/*)"
grep debugfs /proc/mounts 2>/dev/null | while read -r l; do say "mounts: $l"; done
say "regdump-exists: $([ -e /sys/kernel/debug/usb/musb-hdrc.1.auto/regdump ] && echo yes || echo no)"
say "usbdev-exists: $([ -e /sys/kernel/debug/usb/devices ] && echo yes || echo no)"
n=0
while read -r l; do n=$((n+1)); [ $n -gt 80 ] && break; say "regdump: $l"; done < /sys/kernel/debug/usb/musb-hdrc.1.auto/regdump
n=0
while read -r l; do n=$((n+1)); [ $n -gt 80 ] && break; say "usbdev: $l"; done < /sys/kernel/debug/usb/devices
read -r v < /sys/kernel/debug/usb/musb-hdrc.1.auto/testmode 2>/dev/null; say "musbdb-testmode: $v"
read -r v < /sys/kernel/debug/usb/musb-hdrc.1.auto/softconnect 2>/dev/null; say "musbdb-softconnect: $v"
for d in /sys/bus/platform/devices/*; do
	case "$d" in *10007000*|*11200000*|*11cc*) say "plat: $d";; esac
done
for f in /sys/block/mmcblk0p*/uevent; do grep PARTNAME $f 2>/dev/null | while read -r l; do say "part: $f $l"; done; done
say "dev-wdt: $(echo /dev/watchdog*)"
say "dev-ttyGS: $(echo /dev/ttyGS*)"
grep -iE "musb|wdt|11200000" /proc/interrupts 2>/dev/null | while read -r l; do say "irq: $l"; done
for f in /sys/class/udc/*/state; do read -r v < "$f" 2>/dev/null; say "udc-state $f: $v"; done
read -r v < /sys/kernel/config/usb_gadget/g1/UDC 2>/dev/null; say "udc-bound: $v"
n=0
n=0
while read -r l; do
	n=$((n+1)); [ $n -gt 40 ] && break
	say "adbdlog: $l"
done < /adbd.log
say "done"
/bin/gkiw-v4l2hevc > /dev/kmsg 2>&1
say "boot.sh done"

#!/bin/sh
# Load out-of-tree peripheral drivers before USB gadget setup (hl7005 provides
# the OTG VBUS regulator that MUSB depends on).
for mod in /lib/modules/hl7005_charger.ko /lib/modules/mc34x3.ko /lib/modules/epl259x.ko; do
	[ -f "$mod" ] && /bin/busybox insmod "$mod" 2>/dev/null || true
done

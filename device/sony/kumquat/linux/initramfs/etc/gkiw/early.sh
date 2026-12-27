#!/bin/sh
# Load out-of-tree global/drivers modules for Sony Xperia U (kumquat).
# Executed by /init before USB gadget setup.
for m in apds9702.ko leds-lm3561.ko btcg2900.ko mt9v115.ko \
	 u8500-sia-csi2.ko u8500-b2r2.ko; do
	[ -f "/lib/modules/$m" ] && insmod "/lib/modules/$m"
done
exit 0

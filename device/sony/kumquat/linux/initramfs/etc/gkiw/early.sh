#!/bin/sh
# Load out-of-tree global/drivers modules for Sony Xperia U (kumquat).
# Executed by /init before USB gadget setup.
for m in apds9702.ko leds-lm3561.ko btcg2900.ko ugnss.ko mt9v115.ko \
	 u8500-sia-csi2.ko u8500-b2r2.ko u8500_cm.ko u8500-vdec.ko; do
	[ -f "/lib/modules/$m" ] && insmod "/lib/modules/$m"
done
# Avoid 30 us schedutil churn over DB8500 PRCMU mailbox during idle.
[ -w /sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us ] && \
	echo 50000 > /sys/devices/system/cpu/cpufreq/schedutil/rate_limit_us
exit 0

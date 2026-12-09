#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Power the S5K3J1 through its V4L2 subdev driver and read the chip ID.
# The S2MPB02 rails are enabled by the s2mpb02 module at boot; the sensor
# driver owns the reset GPIO.

set -e

SENSOR=
for d in /sys/bus/i2c/devices/*-0010; do
	[ -e "$d/power_state" ] || continue
	SENSOR=$d
	break
done

if [ -z "$SENSOR" ]; then
	echo "S5K3J1 driver not bound (is s5k3j1.ko loaded?)" >&2
	exit 1
fi

# Power cycle and read the cached chip ID.
echo 0 > "$SENSOR/power_state"
echo 1 > "$SENSOR/power_state"
echo "3J1 ID: $(cat "$SENSOR/chip_id")"

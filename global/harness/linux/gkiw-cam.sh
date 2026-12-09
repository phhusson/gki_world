#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Power the S5K3J1 front camera through the S2MPB02 and read its sensor ID.
# Run inside the bringup initramfs; needs gkiw-i2c and the cam-rst LED.

set -e

bus_of() {
	for n in /sys/class/i2c-dev/i2c-*; do
		[ -e "$n" ] || continue
		o=$(readlink -f "$n/device/of_node" 2>/dev/null) || continue
		case "$o" in
		*"$1"*) echo "${n##*-}"; return 0 ;;
		esac
	done
	return 1
}

PMIC=$(bus_of 10920000)
CAM=$(bus_of 10880000)

echo "S2MPB02 on i2c-$PMIC, front camera on i2c-$CAM"

# The s2mpb02 module normally enables these rails at boot; rewriting them is
# harmless and keeps this script usable without the module.

# VDDAF 2.8 V, VDDA 2.95 V, VDDIO 1.8 V, VDDD 1.05 V
# (S2MPB02 LDO16/LDO13/LDO6/LDO5: 0x80 | voltage selector).
gkiw-i2c "$PMIC" 0x59 w 0x2d 0xd8
gkiw-i2c "$PMIC" 0x59 w 0x2a 0xde
gkiw-i2c "$PMIC" 0x59 w 0x23 0xb0
gkiw-i2c "$PMIC" 0x59 w 0x22 0xa4
sleep 0.1

# Reset low, then release.
echo 0 > /sys/class/leds/cam-rst/brightness
sleep 0.02
echo 1 > /sys/class/leds/cam-rst/brightness
sleep 0.05

echo -n "3J1 ID: "
gkiw-i2c "$CAM" 0x10 r16 0x0002 2

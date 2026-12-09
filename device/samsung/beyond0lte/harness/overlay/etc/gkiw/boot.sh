#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Board boot hook: bring up the S2MPB02 camera PMIC so the front-camera
# S5K3J1 rails are powered.  The module is installed in /lib/modules by the
# initramfs build.

if [ -f /lib/modules/s2mpb02.ko ]; then
	insmod /lib/modules/s2mpb02.ko
fi

if [ -f /lib/modules/s5k3j1.ko ]; then
	insmod /lib/modules/s5k3j1.ko
fi

if [ -f /lib/modules/exynos-csis.ko ]; then
	insmod /lib/modules/exynos-csis.ko
fi

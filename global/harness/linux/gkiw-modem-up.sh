#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Bring up the MSM8909 modem Q6 and its APR audio services.
#
# The modem firmware lives on the "modem" partition and its EFS lives on the
# modemst1/modemst2/fsc/fsg partitions.  rmtfs serves those to the Q6; without
# it the modem watchdog reports "stalled initialization" and resets.
#
# Run after boot from the initramfs shell: gkiw-modem-up

set -u

mkdir -p /dev/disk/by-partlabel /tmp

# Linux partition numbering follows the GPT entry order.
for spec in modemst1:11 modemst2:12 fsc:14 fsg:18; do
	name=${spec%%:*}
	part=${spec##*:}

	if [ -e "/dev/mmcblk0p$part" ]; then
		ln -sf "../../mmcblk0p$part" "/dev/disk/by-partlabel/$name"
	fi
done

if [ -c /dev/qcom_rmtfs_mem1 ]; then
	setsid /bin/rmtfs -P >/dev/null 2>&1 &
	sleep 1
fi

if [ -w /sys/class/remoteproc/remoteproc0/state ]; then
	echo start > /sys/class/remoteproc/remoteproc0/state
fi

#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Bring up the MSM8909 modem Q6.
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

RMTFS_BIN=
for b in /usr/bin/rmtfs /bin/rmtfs; do
	[ -x "$b" ] && { RMTFS_BIN=$b; break; }
done

if [ -n "$RMTFS_BIN" ] && [ -c /dev/qcom_rmtfs_mem1 ]; then
	setsid "$RMTFS_BIN" -P >/dev/null 2>&1 &
	sleep 1
fi

# Find the modem by name: the WCNSS is another remoteproc and the enumeration
# order is not fixed.
for r in /sys/class/remoteproc/remoteproc*; do
	[ -e "$r/name" ] || continue
	if [ "$(cat "$r/name")" = "4080000.remoteproc" ]; then
		echo start > "$r/state"
		exit 0
	fi
done

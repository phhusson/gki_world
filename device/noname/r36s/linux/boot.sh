#!/bin/busybox sh
# R36S (Rockchip RK3326) Linux boot hook.
PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

mkdir -p /sys/kernel/debug
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null || true

echo "gkiw-r36s: boot hook ready ($(uname -r), $(nproc) CPUs)" > /dev/kmsg

#!/bin/busybox sh
# Freebox fbx7hd boot hook (run by init after the gadget is up).
PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

mkdir -p /sys/kernel/debug
mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null

echo "gkiw-fbx7hd: boot hook done" > /dev/kmsg

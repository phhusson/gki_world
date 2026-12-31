#!/bin/sh
# boot-mce-local.sh - Boot U8500 modem into MCE_LOCAL (0x01) strictly from RAM copies.
#
# Zero writes to eMMC (/system and /modemfs are mounted read-only; /modemfs,
# TA, mmcblk0boot0, and mmcblk0 headers are copied into tmpfs under /run/modem).
#
# Prerequisites on device:
#   - Mainline Linux with u8500-shrm (shrm0 netdev) and AF_PHONET enabled
#   - Stock Sony /system (mmcblk0p10) and /modemfs (mmcblk0p6) partitions
#   - /tmp/u8500-modem-data (with --patch-cops) and /tmp/sock-exec
set -eu

RUNDIR=/run/modem
U8500_MODEM_DATA="${U8500_MODEM_DATA:-/tmp/u8500-modem-data}"
SOCK_EXEC="${SOCK_EXEC:-/tmp/sock-exec}"

mkdir -p "$RUNDIR" /system /modemfs /tmp/000000000000000000 /data/misc /dev/socket /dev/block /etc

# 1. Mount stock /system read-only for msa, tad, copsdaemon, and libraries
[ -x /system/bin/msa ] || mount -t ext4 -o ro /dev/mmcblk0p10 /system

# 2. Copy /modemfs into RAM (tmpfs) and flip MCE.CFG -> 0x01 (MCE_LOCAL)
if [ ! -d /modemfs/PERM ]; then
	mkdir -p /mnt/mfs
	mount -t ext4 -o ro /dev/mmcblk0p6 /mnt/mfs
	cp -a /mnt/mfs/. /modemfs/
	umount /mnt/mfs
fi
python3 -c 'open("/modemfs/CONF/MCE/MCE.CFG","wb").write(b"\x01")'

# 3. Copy TA / boot0 / mmc0 headers into RAM so tad & copsdaemon never touch eMMC
dd if=/dev/mmcblk0p2 of="$RUNDIR/ta.img" bs=131072 count=4 2>/dev/null
dd if=/dev/mmcblk0boot0 of="$RUNDIR/boot0.img" bs=65536 2>/dev/null
dd if=/dev/mmcblk0 of="$RUNDIR/mmc0.img" bs=65536 count=64 2>/dev/null
ln -sf "$RUNDIR/mmc0.img" /dev/block/mmcblk0
ln -sf "$RUNDIR/boot0.img" /dev/block/mmcblk0boot0
printf "pwr_ro\n" > /tmp/000000000000000000/ro_lock
printf "1\n" > /tmp/000000000000000000/force_ro

# 4. Patch copsdaemon in RAM (bypasses Android/SELinux path checks)
"$U8500_MODEM_DATA" --patch-cops /system/bin/copsdaemon "$RUNDIR/copsdaemon"
chmod +x "$RUNDIR/copsdaemon"

# 5. Bring up shrm0 with PhoNet local address 0x00 (PN_DEV_HOST)
ip link set shrm0 up
python3 -c '
import socket, struct
s = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, socket.NETLINK_ROUTE)
s.bind((0, 0))
idx = socket.if_nametoindex("shrm0")
rta = struct.pack("<HHBxxx", 5, 2, 0x00)
ifa = struct.pack("<BBBBI", 35, 0, 0, 0, idx)
nlh = struct.pack("<IHHII", 16 + len(ifa) + len(rta), 20, 0x405, 1, 0)
s.send(nlh + ifa + rta)
'

# 6. Start tad -> msa -> copsdaemon
export LD_LIBRARY_PATH=/system/lib
"$SOCK_EXEC" tad /system/bin/tad "$RUNDIR/ta.img" 0,4,256 >"$RUNDIR/tad.log" 2>&1 &
sleep 1
/system/bin/msa -l stdout >"$RUNDIR/msa.log" 2>&1 &
sleep 3
"$RUNDIR/copsdaemon" >"$RUNDIR/cops.log" 2>&1 &
sleep 5

echo "=== U8500 modem booted in MCE_LOCAL (0x01) ==="
head -n 2 /sys/devices/platform/soc/b7c00040.shrm/status

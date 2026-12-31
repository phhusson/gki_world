#!/bin/sh
# u8500-modem-boot.sh - Boot U8500 modem purely with open-source u8500-msa and u8500-copsd.
#
# Zero writes to eMMC (/modemfs is copied read-only into RAM tmpfs; Sony Trim
# Area /dev/mmcblk0p2 is read strictly O_RDONLY; /system is NOT mounted at all).
#
# Usage:
#   u8500-modem-boot.sh [--local] [--cops-data /path/to/COPS_DATA_0.csd]
#
# Environment overrides:
#   BINDIR   Directory containing u8500-msa and u8500-copsd (default: /tmp)
#   TA_PATH  Path to signed cops_ta.ssw TrustZone TA (default: /lib/firmware/tee/cops_ta.ssw,
#            falling back to /tmp/cops_ta.ssw)
#   TA_DEV   Sony Trim Area device (default: /dev/mmcblk0p2)
set -eu

MODE=normal
CSD_ARG=""
while [ $# -gt 0 ]; do
	case "$1" in
	--local) MODE=local; shift ;;
	--normal) MODE=normal; shift ;;
	--cops-data) CSD_ARG="-c $2"; shift 2 ;;
	*) echo "Usage: $0 [--normal|--local] [--cops-data FILE]" >&2; exit 1 ;;
	esac
done

SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
if [ -z "${BINDIR:-}" ]; then
	if [ -x "$SCRIPT_DIR/u8500-msa" ]; then
		BINDIR=$SCRIPT_DIR
	elif [ -x /usr/bin/u8500-msa ]; then
		BINDIR=/usr/bin
	else
		BINDIR=/tmp
	fi
fi
TA_DEV="${TA_DEV:-/dev/mmcblk0p2}"
TA_PATH="${TA_PATH:-/lib/firmware/tee/cops_ta.ssw}"
[ -f "$TA_PATH" ] || TA_PATH=/tmp/cops_ta.ssw

RUNDIR=/run/u8500-modem
MODEMFS="$RUNDIR/modemfs"
mkdir -p "$RUNDIR" "$MODEMFS"

# 1. Copy /modemfs into RAM (tmpfs) strictly read-only
if [ ! -d "$MODEMFS/PERM" ]; then
	mkdir -p /mnt/mfs
	mount -t ext4 -o ro /dev/mmcblk0p6 /mnt/mfs
	cp -a /mnt/mfs/. "$MODEMFS/"
	umount /mnt/mfs
fi

# Optionally select MCE_LOCAL (0x01) or MCE_NORMAL (0x00) in RAM copy
if [ "$MODE" = local ]; then
	printf '\001' > "$MODEMFS/CONF/MCE/MCE.CFG"
else
	printf '\000' > "$MODEMFS/CONF/MCE/MCE.CFG"
fi

# 2. Bring up shrm0 and assign PhoNet local address 0x00 (PN_DEV_HOST) if python3 is present
ip link set shrm0 up
if command -v python3 >/dev/null 2>&1; then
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
fi

# 3. Start open-source u8500-msa (/dev/rpc) and u8500-copsd (/dev/sec + /dev/tee)
"$BINDIR/u8500-msa" -r "$MODEMFS" -v >"$RUNDIR/msa.log" 2>&1 &
echo $! >"$RUNDIR/msa.pid"
sleep 1

# shellcheck disable=SC2086
"$BINDIR/u8500-copsd" -t "$TA_PATH" -T "$TA_DEV" $CSD_ARG -v >"$RUNDIR/copsd.log" 2>&1 &
echo $! >"$RUNDIR/copsd.pid"

# Wait up to 15s for boot_state=2 and initial COPS SIPC handshake
i=0
while [ $i -lt 30 ]; do
	if grep -q "boot_state=2" /sys/devices/platform/soc/b7c00040.shrm/status 2>/dev/null &&
	   grep -q "TX SIPC reply" "$RUNDIR/copsd.log" 2>/dev/null; then
		sleep 2
		break
	fi
	sleep 0.5
	i=$((i + 1))
done

echo "=== U8500 modem booted (mode=$MODE) with open-source u8500-msa + u8500-copsd ==="
head -n 3 /sys/devices/platform/soc/b7c00040.shrm/status

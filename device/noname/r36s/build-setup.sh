#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the R36S (Rockchip RK3326 / PX30) setupper boot.img and ready-to-copy
# FAT32 boot partition tree:
#   .bootloader/setup-noname-r36s/2ndstage/...
#   .bootloader/setup-noname-r36s/gki_world/noname-r36s/...
#   .bootloader/setup-noname-r36s/setup-noname-r36s.img
#
# Usage:
#   device/noname/r36s/build-setup.sh [--kernel <dir>] [--dtb <board.dtb>] [--out <dir>]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/.kernel/r36s-6.18}
DTB=${DTB:-}
OUT=${OUT:-$ROOT/.bootloader/setup-noname-r36s}

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) DTB=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

KERNEL="$KERNEL" "$ROOT/device/noname/r36s/linux/build-linux.sh"

if [ -z "$DTB" ]; then
	DTB="$KERNEL/arch/arm64/boot/dts/rockchip/rk3326-noname-r36s.dtb"
fi

[ -f "$DTB" ] || {
	echo "build-setup.sh: missing DTB: $DTB" >&2
	exit 1
}

exec "$ROOT/global/harness/linux/build-setup.sh" \
	--board noname-r36s \
	--dtb-name rockchip/rk3326-gkiw-r36s \
	--kernel "$KERNEL" \
	--dtb "$DTB" \
	--cmdline "console=tty0 root=/dev/mmcblk0p2 rootwait rw loglevel=7" \
	--out "$OUT"

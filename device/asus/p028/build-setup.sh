#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the Asus ZenPad 10 (P028 / MT8163) setupper boot.img and ready-to-copy
# FAT32 boot partition tree:
#   .bootloader/setup-asus-p028/2ndstage/...
#   .bootloader/setup-asus-p028/gki_world/asus-p028/...
#   .bootloader/setup-asus-p028/setup-asus-p028.img
#
# Usage:
#   device/asus/p028/build-setup.sh [--kernel <dir>] [--dtb <board.dtb>] [--out <dir>]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
KERNEL=${KERNEL:-$ROOT/.kernel/linux-6.18.y}
DTB=${DTB:-}
OUT=${OUT:-$ROOT/.bootloader/setup-asus-p028}

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) DTB=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

"$ROOT/device/asus/p028/build-linux.sh" --kernel "$KERNEL" --kernel-only

if [ -z "$DTB" ]; then
	DTB="$KERNEL/arch/arm64/boot/dts/mediatek/mt8163-asus-p028.dtb"
fi

[ -f "$DTB" ] || {
	echo "build-setup.sh: missing DTB: $DTB" >&2
	exit 1
}

exec "$ROOT/global/harness/linux/build-setup.sh" \
	--board asus-p028 \
	--dtb-name mt8163-asus-p028 \
	--kernel "$KERNEL" \
	--dtb "$DTB" \
	--firmware-yaml "$ROOT/device/asus/p028/firmware.yaml" \
	--cmdline "console=ttyS0,921600n8 console=tty0 nokaslr regulator_ignore_unused loglevel=7" \
	--out "$OUT"

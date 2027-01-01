#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Boot the Lenovo ThinkPad T14s Gen 6 Linux FIT image via fastboot RAM boot.
# Never flashes or touches internal NVMe storage.

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
OUT=$ROOT/.bootloader/build-t14s-gen6-linux
ITB=${1:-$OUT/boot-linux.itb}
SERIAL=${SERIAL:-1884945774}

[ -f "$ITB" ] || {
	echo "error: FIT image not found: $ITB" >&2
	exit 1
}

echo "Arming SBSA watchdog on $SERIAL..."
fastboot -s "$SERIAL" getvar gkiw-pet

echo "Booting $ITB on fastboot device $SERIAL..."
python3 "$ROOT/device/lenovo/t14s-gen6/linux/fb-raw-boot.py" "$ITB" "$SERIAL"

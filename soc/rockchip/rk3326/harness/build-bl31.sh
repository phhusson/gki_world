#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build upstream open-source Trusted Firmware-A (TF-A) BL31 for Rockchip
# PX30 / RK3326 (no proprietary BL31, no proprietary OP-TEE).
#
# Output: .bootloader/build-r36s/bl31.elf

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
TFA_DIR=${TFA_DIR:-$ROOT/.bootloader/trusted-firmware-a}
TFA_REPO=${TFA_REPO:-https://git.trustedfirmware.org/TF-A/trusted-firmware-a.git}
TFA_REF=${TFA_REF:-v2.12.0}
OUT=${OUT:-$ROOT/.bootloader/build-r36s/bl31.elf}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
JOBS=${JOBS:-$(nproc)}

if [ ! -d "$TFA_DIR/.git" ]; then
	git clone --depth 1 --branch "$TFA_REF" "$TFA_REPO" "$TFA_DIR"
fi

make -C "$TFA_DIR" \
	CROSS_COMPILE="$CROSS_COMPILE" \
	PLAT=px30 \
	DEBUG=0 \
	LOG_LEVEL=0 \
	CRASH_REPORTING=0 \
	-j"$JOBS" bl31

mkdir -p "$(dirname -- "$OUT")"
cp "$TFA_DIR/build/px30/release/bl31/bl31.elf" "$OUT"
echo "built OSS TF-A BL31: $OUT"

#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build the Motorola Razr 2019 (olson / SDM710) setupper boot.img and
# ready-to-copy boot partition tree:
#   .bootloader/setup-motorola-olson/2ndstage/...
#   .bootloader/setup-motorola-olson/gki_world/motorola-olson/...
#   .bootloader/setup-motorola-olson/setup-motorola-olson.img
#
# Usage:
#   device/motorola/olson/build-setup.sh [--kernel <dir>] [--dtb <board.dtb>] [--out <dir>]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
DEV=$ROOT/device/motorola/olson
KERNEL=${KERNEL:-$ROOT/.kernel/linux-6.18.y}
DTB=${DTB:-}
OUT=${OUT:-$ROOT/.bootloader/setup-motorola-olson}
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) DTB=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	*) echo "unknown argument: $1" >&2; exit 1 ;;
	esac
done

[ -f "$KERNEL/Makefile" ] || {
	echo "build-setup.sh: missing kernel tree: $KERNEL" >&2
	exit 1
}

# Apply SoC + device patches idempotently onto the kernel tree.
if [ -d "$KERNEL/.git" ]; then
	for p in \
		"$ROOT/soc/qcom/linux/patches/0008-firmware-qcom-scm-qseecom-transport.patch" \
		"$ROOT/soc/qcom/linux/patches/0009-power-qcom-smbx-charge-behaviour.patch" \
		"$DEV/linux/patches"/*.patch; do
		[ -f "$p" ] || continue
		if git -C "$KERNEL" apply --reverse --check "$p" >/dev/null 2>&1; then
			continue
		fi
		echo "applying $(basename "$p")"
		if ! git -C "$KERNEL" apply "$p"; then
			# Handle stale CI-cached kernel trees where an older 0018 patch
			# already modified qcom_smbx.c before 0009 was extracted.
			if [ "$(basename "$p")" = "0009-power-qcom-smbx-charge-behaviour.patch" ]; then
				echo "resetting stale drivers/power/supply/qcom_smbx.c and retrying $(basename "$p")"
				git -C "$KERNEL" checkout -- drivers/power/supply/qcom_smbx.c
				git -C "$KERNEL" apply "$p"
			else
				exit 1
			fi
		fi
	done
fi

# Shared in-tree driver from global/drivers/iio/common/qcom_ssc.
mkdir -p "$KERNEL/drivers/iio/common/qcom_ssc"
cp "$ROOT"/global/drivers/iio/common/qcom_ssc/* \
   "$KERNEL/drivers/iio/common/qcom_ssc/"
if ! grep -q 'qcom_ssc/Kconfig' "$KERNEL/drivers/iio/common/Kconfig"; then
	sed -i '/ms_sensors\/Kconfig/a source "drivers/iio/common/qcom_ssc/Kconfig"' \
		"$KERNEL/drivers/iio/common/Kconfig"
fi
if ! grep -q 'qcom_ssc/' "$KERNEL/drivers/iio/common/Makefile"; then
	sed -i '/ms_sensors\//a obj-y += qcom_ssc/' \
		"$KERNEL/drivers/iio/common/Makefile"
fi

# Shared in-tree driver from global/drivers/gnss/qcom_qmi_loc.
mkdir -p "$KERNEL/drivers/gnss/qcom_qmi_loc"
cp "$ROOT"/global/drivers/gnss/qcom_qmi_loc/* \
   "$KERNEL/drivers/gnss/qcom_qmi_loc/"
if ! grep -q 'qcom_qmi_loc/Kconfig' "$KERNEL/drivers/gnss/Kconfig"; then
	sed -i '/endif # GNSS/i source "drivers/gnss/qcom_qmi_loc/Kconfig"' \
		"$KERNEL/drivers/gnss/Kconfig"
fi
if ! grep -q 'qcom_qmi_loc/' "$KERNEL/drivers/gnss/Makefile"; then
	echo 'obj-y += qcom_qmi_loc/' >> "$KERNEL/drivers/gnss/Makefile"
fi

# Shared in-tree driver from global/drivers/nfc/st21nfc_nci.
mkdir -p "$KERNEL/drivers/nfc/st21nfc_nci"
cp "$ROOT"/global/drivers/nfc/st21nfc_nci/* \
   "$KERNEL/drivers/nfc/st21nfc_nci/"
if ! grep -q 'st21nfc_nci/Kconfig' "$KERNEL/drivers/nfc/Kconfig"; then
	sed -i '/st-nci\/Kconfig/a source "drivers/nfc/st21nfc_nci/Kconfig"' \
		"$KERNEL/drivers/nfc/Kconfig"
fi
if ! grep -q 'st21nfc_nci/' "$KERNEL/drivers/nfc/Makefile"; then
	echo 'obj-y += st21nfc_nci/' >> "$KERNEL/drivers/nfc/Makefile"
fi

DTS_DIR=$KERNEL/arch/arm64/boot/dts/qcom
cp "$DEV/linux/board.dts" "$DTS_DIR/sdm670-motorola-olson.dts"
if ! grep -q "sdm670-motorola-olson.dtb" "$DTS_DIR/Makefile"; then
	sed -i '/sdm670-google-sargo.dtb/a dtb-$(CONFIG_ARCH_QCOM)\t+= sdm670-motorola-olson.dtb' \
		"$DTS_DIR/Makefile"
fi

KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"
if [ ! -f "$KERNEL/.config" ]; then
	$KBUILD defconfig
fi
CONF_TMP=$(mktemp -d)
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$CONF_TMP" \
	"$KERNEL/.config" \
	"$DEV/linux/config.fragment" >/dev/null
cp "$CONF_TMP/.config" "$KERNEL/.config"
rm -rf "$CONF_TMP"
$KBUILD olddefconfig

$KBUILD -j"$JOBS" Image qcom/sdm670-motorola-olson.dtb modules_prepare

if [ -z "$DTB" ]; then
	DTB="$KERNEL/arch/arm64/boot/dts/qcom/sdm670-motorola-olson.dtb"
fi

[ -f "$DTB" ] || {
	echo "build-setup.sh: missing DTB: $DTB" >&2
	exit 1
}

exec "$ROOT/global/harness/linux/build-setup.sh" \
	--board motorola-olson \
	--dtb-name sdm670-motorola-olson \
	--kernel "$KERNEL" \
	--dtb "$DTB" \
	--modules "global/drivers/tee/qseecom" \
	--firmware-yaml "$DEV/firmware.yaml" \
	--cmdline "ignore_loglevel loglevel=8 nokaslr mitigations=off oops=panic panic=10 watchdog.open_timeout=60" \
	--out "$OUT"

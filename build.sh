#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Top-level gki_world bundle builder for real-usage / WebUSB installation.
#
# For a target <vendor>/<device> (e.g. ktouch/i9), builds into <out>/:
#   2ndstage.img               # flashable 2ndstage bootloader
#   setup-<board>.img          # setupper boot.img (`fastboot boot`)
#   gkiw-boot-<board>.tar.gz   # /2ndstage + /gki_world/<board> for FAT32 /boot
#
# Usage:
#   ./build.sh <vendor/device> [--kernel <dir>] [--dtb <board.dtb>]
#                              [--2ndstage-dtb <stock.dtb>] [--out <dir>]
#                              [--skip-2ndstage] [--skip-setup]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)

if [ $# -lt 1 ] || [ "$1" = "-h" ] || [ "$1" = "--help" ]; then
	cat <<'EOF'
Usage: ./build.sh <vendor/device> [options]

Options:
  --kernel <dir>          Built Linux kernel directory (passed to build-setup.sh)
  --dtb <board.dtb>       Board DTB for /2ndstage/dtbs/ (passed to build-setup.sh)
  --2ndstage-dtb <dtb>    Stock DTB for 2ndstage wrapping (GKIW_BOOTIMG_DTB)
  --out <dir>             Output directory (default .bootloader/out/<board>)
  --skip-2ndstage         Reuse existing 2ndstage image if present
  --skip-setup            Reuse existing setup tree if present
EOF
	exit 0
fi

TARGET=$1
shift
DEV_DIR="$ROOT/device/$TARGET"
[ -d "$DEV_DIR" ] || { echo "build.sh: unknown target: $TARGET ($DEV_DIR missing)" >&2; exit 1; }

BOARD=$(echo "$TARGET" | tr '/' '-')
CONF="$DEV_DIR/harness/2ndstage.conf"
SETUP_SCRIPT="$DEV_DIR/build-setup.sh"
KERNEL=""
BOARD_DTB=""
SECONDSTAGE_DTB=${GKIW_BOOTIMG_DTB:-}
OUT=""
SKIP_2NDSTAGE=0
SKIP_SETUP=0

while [ $# -gt 0 ]; do
	case "$1" in
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) BOARD_DTB=$2; shift 2 ;;
	--2ndstage-dtb) SECONDSTAGE_DTB=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	--skip-2ndstage) SKIP_2NDSTAGE=1; shift ;;
	--skip-setup) SKIP_SETUP=1; shift ;;
	*) echo "build.sh: unknown option: $1" >&2; exit 1 ;;
	esac
done

OUT=${OUT:-$ROOT/.bootloader/out/$BOARD}
SETUP_OUT="$ROOT/.bootloader/setup-$BOARD"
mkdir -p "$OUT"

# 1. Build 2ndstage bootloader image.
if [ "$SKIP_2NDSTAGE" -eq 0 ]; then
	[ -f "$CONF" ] || { echo "build.sh: missing $CONF" >&2; exit 1; }
	echo "=== [1/3] Building 2ndstage for $TARGET ==="
	if [ -n "$SECONDSTAGE_DTB" ]; then
		GKIW_BOOTIMG_DTB="$SECONDSTAGE_DTB" \
			"$ROOT/global/harness/2ndstage/scripts/build.sh" --soc "$CONF"
	else
		"$ROOT/global/harness/2ndstage/scripts/build.sh" --soc "$CONF"
	fi
fi

# Locate built 2ndstage image from UBOOT_PLATFORM / GKIW_FLASH_IMAGE in 2ndstage.conf.
if [ -f "$CONF" ]; then
	PLAT=$(sed -n 's/^UBOOT_PLATFORM=//p' "$CONF" | head -n 1)
	FLASH_IMG=$(sed -n 's/^GKIW_FLASH_IMAGE=//p' "$CONF" | head -n 1)
	FLASH_IMG=${FLASH_IMG:-gkiw-2ndstage-flash.img}
	SECONDSTAGE_IMG="$ROOT/.bootloader/build-$PLAT/$FLASH_IMG"
	if [ -f "$SECONDSTAGE_IMG" ]; then
		cp -f "$SECONDSTAGE_IMG" "$OUT/2ndstage.img"
	else
		echo "build.sh: warning: 2ndstage image not found: $SECONDSTAGE_IMG" >&2
	fi
fi

# 2. Build setupper image and /boot partition tree.
if [ "$SKIP_SETUP" -eq 0 ]; then
	[ -x "$SETUP_SCRIPT" ] || { echo "build.sh: missing executable $SETUP_SCRIPT" >&2; exit 1; }
	echo "=== [2/3] Building setupper + /boot tree for $TARGET ==="
	set -- --out "$SETUP_OUT"
	[ -n "$KERNEL" ] && set -- "$@" --kernel "$KERNEL"
	[ -n "$BOARD_DTB" ] && set -- "$@" --dtb "$BOARD_DTB"
	"$SETUP_SCRIPT" "$@"
fi

if [ -f "$SETUP_OUT/setup-$BOARD.img" ]; then
	cp -f "$SETUP_OUT/setup-$BOARD.img" "$OUT/setup-$BOARD.img"
fi

# 3. Package /2ndstage + /gki_world/<board> into gkiw-boot-<board>.tar.gz.
echo "=== [3/3] Packaging gkiw-boot-$BOARD.tar.gz ==="
[ -d "$SETUP_OUT/2ndstage" ] || { echo "build.sh: missing $SETUP_OUT/2ndstage" >&2; exit 1; }
[ -d "$SETUP_OUT/gki_world/$BOARD" ] || { echo "build.sh: missing $SETUP_OUT/gki_world/$BOARD" >&2; exit 1; }

# Include the built kernel config alongside Image.gz when available.
KCFG_SRC=""
if [ -n "$KERNEL" ] && [ -f "$KERNEL/.config" ]; then
	KCFG_SRC="$KERNEL/.config"
elif [ "$TARGET" = "archos/ac55diselfie" ] && [ -f "$ROOT/.kernel/v7.3.6/.config" ]; then
	KCFG_SRC="$ROOT/.kernel/v7.3.6/.config"
elif [ -f "$ROOT/.kernel/linux-6.18.y/.config" ]; then
	KCFG_SRC="$ROOT/.kernel/linux-6.18.y/.config"
fi
if [ -n "$KCFG_SRC" ]; then
	cp -f "$KCFG_SRC" "$SETUP_OUT/2ndstage/Image.gz-config"
fi

# Include firmware.yaml, ALSA UCM2 profiles, distro overlay, and gkiw-install
# in the board tarball for downstream installers.
if [ -f "$ROOT/device/$TARGET/firmware.yaml" ]; then
	cp -f "$ROOT/device/$TARGET/firmware.yaml" "$SETUP_OUT/gki_world/$BOARD/firmware.yaml"
fi
if [ -d "$ROOT/device/$TARGET/linux/initramfs/usr/share/alsa/ucm2" ]; then
	mkdir -p "$SETUP_OUT/gki_world/$BOARD/usr/share/alsa/ucm2"
	cp -a "$ROOT/device/$TARGET/linux/initramfs/usr/share/alsa/ucm2/." \
		"$SETUP_OUT/gki_world/$BOARD/usr/share/alsa/ucm2/"
fi
if [ -d "$ROOT/device/$TARGET/linux/overlay" ]; then
	cp -a "$ROOT/device/$TARGET/linux/overlay/." "$SETUP_OUT/gki_world/$BOARD/"
fi
if [ -f "$ROOT/global/harness/linux/gkiw-install" ]; then
	mkdir -p "$SETUP_OUT/gki_world/$BOARD/usr/bin"
	cp -f "$ROOT/global/harness/linux/gkiw-install" "$SETUP_OUT/gki_world/$BOARD/usr/bin/gkiw-install"
	chmod +x "$SETUP_OUT/gki_world/$BOARD/usr/bin/gkiw-install"
fi

tar -C "$SETUP_OUT" -czf "$OUT/gkiw-boot-$BOARD.tar.gz" 2ndstage "gki_world/$BOARD"

echo "=== Bundle ready in $OUT ==="
ls -lh "$OUT"

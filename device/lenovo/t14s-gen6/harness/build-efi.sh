#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build a standalone UEFI-bootable U-Boot (BOOTAA64.EFI) for the
# Lenovo ThinkPad T14s Gen 6 (21N1, X1E78100, LCD).
#
# Output:
#   .bootloader/build-t14s-gen6/u-boot-nodtb.bin
#   .bootloader/build-t14s-gen6/x1e78100-lenovo-thinkpad-t14s.dtb
#   .bootloader/build-t14s-gen6/BOOTAA64.EFI
#
# Copy BOOTAA64.EFI to a FAT32 USB flash drive at:
#   \EFI\BOOT\BOOTAA64.EFI
# and boot via F12 (Secure Boot disabled, BitLocker suspended/key saved).

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../../.." && pwd)
. "$ROOT/global/harness/2ndstage/uboot.conf"
. "$ROOT/device/lenovo/t14s-gen6/harness/2ndstage.conf"

UBOOT_SRC=${UBOOT_SRC:-$ROOT/.bootloader/u-boot}
BUILD=${BUILD:-$ROOT/.bootloader/build-$UBOOT_PLATFORM}
STUB_DIR=$ROOT/device/lenovo/t14s-gen6/harness/efi-stub
JOBS=${JOBS:-$(nproc)}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}

if [ ! -d "$UBOOT_SRC/.git" ]; then
	mkdir -p "$UBOOT_SRC"
	git -C "$UBOOT_SRC" init -q
	git -C "$UBOOT_SRC" remote add origin "$UBOOT_REPO"
fi

if ! git -C "$UBOOT_SRC" cat-file -e "${UBOOT_REF}^{commit}" 2>/dev/null; then
	echo "error: pinned U-Boot commit $UBOOT_REF not found in $UBOOT_SRC" >&2
	exit 1
fi

# Clean U-Boot tree at pinned commit, then apply any device patches.
git -C "$UBOOT_SRC" checkout -q -f --detach "$UBOOT_REF"
git -C "$UBOOT_SRC" reset -q --hard "$UBOOT_REF"
git -C "$UBOOT_SRC" clean -qfd

GLOBAL_DWC3_PATCH=$ROOT/global/harness/2ndstage/patches/0120-dwc3-gadget-version-macros.patch
if [ -f "$GLOBAL_DWC3_PATCH" ]; then
	echo "applying $(basename "$GLOBAL_DWC3_PATCH")"
	git -C "$UBOOT_SRC" apply "$GLOBAL_DWC3_PATCH"
fi

PATCH_DIR=$ROOT/device/lenovo/t14s-gen6/harness/patches
if [ -d "$PATCH_DIR" ]; then
	for patch in "$PATCH_DIR"/*.patch; do
		[ -e "$patch" ] || continue
		echo "applying $(basename "$patch")"
		git -C "$UBOOT_SRC" apply "$patch"
	done
fi

mkdir -p "$BUILD"
make -C "$UBOOT_SRC" O="$BUILD" "$UBOOT_BASE_DEFCONFIG"
"$UBOOT_SRC/scripts/kconfig/merge_config.sh" -m -O "$BUILD" \
	"$BUILD/.config" "$ROOT/$UBOOT_FRAGMENT"
make -C "$UBOOT_SRC" O="$BUILD" olddefconfig
make -C "$UBOOT_SRC" O="$BUILD" -j"$JOBS" CROSS_COMPILE="$CROSS_COMPILE"

UBOOT_BIN="$BUILD/$UBOOT_PAYLOAD"
DTB_BIN="$BUILD/dts/upstream/src/arm64/$UBOOT_BOARD_DTS.dtb"
[ -f "$UBOOT_BIN" ] || { echo "missing payload: $UBOOT_BIN" >&2; exit 1; }
[ -f "$DTB_BIN" ] || { echo "missing DTB: $DTB_BIN" >&2; exit 1; }

cp -f "$DTB_BIN" "$BUILD/$(basename "$DTB_BIN")"

echo "building EFI stub wrapper..."
"${CROSS_COMPILE}gcc" -c \
	-ffreestanding -fno-stack-protector -fno-plt -fno-pic -fno-pie \
	-mstrict-align -mgeneral-regs-only -O2 -Wall -Wextra \
	-o "$BUILD/efi_stub_c.o" "$STUB_DIR/efi_stub.c"

"${CROSS_COMPILE}gcc" -c \
	-DUBOOT_PAYLOAD_BIN="\"$UBOOT_BIN\"" \
	-DDTB_PAYLOAD_BIN="\"$DTB_BIN\"" \
	-o "$BUILD/efi_stub_s.o" "$STUB_DIR/efi_stub.S"

"${CROSS_COMPILE}ld" -T "$STUB_DIR/efi_stub.lds" \
	-o "$BUILD/efi_stub.elf" \
	"$BUILD/efi_stub_s.o" "$BUILD/efi_stub_c.o"

"${CROSS_COMPILE}objcopy" -O binary \
	"$BUILD/efi_stub.elf" "$BUILD/$GKIW_EFI_IMAGE"

# Pad to the 4 KiB-aligned SizeOfImage so .data's SizeOfRawData never exceeds EOF.
sz=$(wc -c < "$BUILD/$GKIW_EFI_IMAGE")
padded=$(( (sz + 4095) / 4096 * 4096 ))
truncate -s "$padded" "$BUILD/$GKIW_EFI_IMAGE"

ls -lh "$BUILD/$GKIW_EFI_IMAGE" "$UBOOT_BIN" "$BUILD/$(basename "$DTB_BIN")"
echo "built: $BUILD/$GKIW_EFI_IMAGE"

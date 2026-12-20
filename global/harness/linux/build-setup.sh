#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build a gki_world setupper boot.img and a ready-to-copy FAT32 boot partition
# tree supporting multiple devices:
#
#   <out>/
#     2ndstage/
#       dtbs/<board>.dtb
#       Image.gz
#       initramfs
#       cmdline
#     gki_world/
#       <board>/
#         lib/modules/<kver>/extra/*.ko
#         lib/firmware/...
#         firmware.yaml
#         etc/...
#     setup-<board>.img          # Android boot.img for direct `fastboot boot`
#
# Usage:
#   global/harness/linux/build-setup.sh \
#       --board ktouch-i9 \
#       --kernel /path/to/built-linux \
#       --dtb /path/to/board.dtb \
#       [--dtb-name <name>] \
#       [--modules "global/drivers/... ..."] \
#       [--firmware-file <src>:<rel-dst>]... \
#       [--firmware-yaml /path/to/firmware.yaml] \
#       [--bin /path/to/helper]... \
#       [--overlay /path/to/board-etc-overlay] \
#       [--cmdline "console=tty0 ..."] \
#       [--wifi-root /path/to/alpine-wifi-aarch64] \
#       [--busybox /path/to/busybox] \
#       [--musl /path/to/ld-musl-aarch64.so.1] \
#       [--out /path/to/output]

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
BOARD=""
DTB_NAME=""
KERNEL=""
DTB=""
MODULES=""
FW_FILES=""
FW_YAML=""
EXTRA_BINS=""
BOARD_OVERLAY=""
CMDLINE="nokaslr mem_sleep_default=deep clk_ignore_unused regulator_ignore_unused loglevel=7"
OUT=""
BUSYBOX=${BUSYBOX:-$ROOT/.bootloader/alpine-root/bin/busybox}
MUSL=${MUSL:-$ROOT/.bootloader/alpine-root/lib/ld-musl-aarch64.so.1}
WIFI_ROOT=${WIFI_ROOT:-$ROOT/.bootloader/alpine-wifi-aarch64}
CA_CERT=${CA_CERT:-$ROOT/.bootloader/alpine-root/etc/ssl/certs/ca-certificates.crt}
SSL_CLIENT=${SSL_CLIENT:-$ROOT/.bootloader/alpine-root/usr/bin/ssl_client}
SSL_LIB_DIR=${SSL_LIB_DIR:-$ROOT/.bootloader/alpine-root/usr/lib}
CC=${CC:-aarch64-linux-gnu-gcc}
CROSS_COMPILE=${CROSS_COMPILE:-aarch64-linux-gnu-}
JOBS=${JOBS:-$(nproc)}
EARLY_SH=""

while [ $# -gt 0 ]; do
	case "$1" in
	--board) BOARD=$2; shift 2 ;;
	--dtb-name) DTB_NAME=$2; shift 2 ;;
	--kernel) KERNEL=$2; shift 2 ;;
	--dtb) DTB=$2; shift 2 ;;
	--modules) MODULES=$2; shift 2 ;;
	--firmware-file) FW_FILES="$FW_FILES $2"; shift 2 ;;
	--firmware-yaml) FW_YAML=$2; shift 2 ;;
	--bin) EXTRA_BINS="$EXTRA_BINS $2"; shift 2 ;;
	--overlay) BOARD_OVERLAY=$2; shift 2 ;;
	--early-sh) EARLY_SH=$2; shift 2 ;;
	--cmdline) CMDLINE=$2; shift 2 ;;
	--out) OUT=$2; shift 2 ;;
	--wifi-root) WIFI_ROOT=$2; shift 2 ;;
	--busybox) BUSYBOX=$2; shift 2 ;;
	--musl) MUSL=$2; shift 2 ;;
	*) echo "build-setup: unknown argument: $1" >&2; exit 1 ;;
	esac
done

[ -n "$BOARD" ] || { echo "build-setup: --board is required" >&2; exit 1; }
[ -n "$KERNEL" ] || { echo "build-setup: --kernel is required" >&2; exit 1; }
[ -n "$DTB" ] || { echo "build-setup: --dtb is required" >&2; exit 1; }
[ -f "$KERNEL/arch/arm64/boot/Image" ] || {
	echo "build-setup: missing $KERNEL/arch/arm64/boot/Image" >&2
	exit 1
}
[ -f "$DTB" ] || { echo "build-setup: missing DTB: $DTB" >&2; exit 1; }
if [ ! -f "$BUSYBOX" ] && [ "$BUSYBOX" = "$ROOT/.bootloader/alpine-root/bin/busybox" ]; then
	"$ROOT/global/harness/linux/scripts/fetch-alpine-root.sh" "$ROOT/.bootloader/alpine-root"
fi
[ -f "$BUSYBOX" ] || { echo "build-setup: missing busybox: $BUSYBOX" >&2; exit 1; }

OUT=${OUT:-$ROOT/.bootloader/setup-$BOARD}
DTB_NAME=${DTB_NAME:-$BOARD}
KVER=$(cat "$KERNEL/include/config/kernel.release" 2>/dev/null || echo "unknown")
KBUILD="make -C $KERNEL ARCH=arm64 CROSS_COMPILE=$CROSS_COMPILE"

rm -rf "$OUT/2ndstage" "$OUT/gki_world/$BOARD"
mkdir -p "$OUT/2ndstage/dtbs" "$OUT/gki_world/$BOARD/lib/modules/$KVER/extra"

# 1. Copy kernel + DTB + cmdline for /2ndstage FAT32 boot.
cp "$DTB" "$OUT/2ndstage/dtbs/$DTB_NAME.dtb"
gzip -9 -c "$KERNEL/arch/arm64/boot/Image" > "$OUT/2ndstage/Image.gz"
printf '%s\n' "$CMDLINE" > "$OUT/2ndstage/cmdline"

# 2. Build requested out-of-tree modules into /gki_world/<board>/lib/modules/<kver>/extra/.
if [ -n "$MODULES" ]; then
	if [ -f "$KERNEL/vmlinux.symvers" ] && [ ! -f "$KERNEL/Module.symvers" ]; then
		cp -f "$KERNEL/vmlinux.symvers" "$KERNEL/Module.symvers"
	fi
	for drv in $MODULES; do
		case "$drv" in
		/*) drv_path=$drv ;;
		*) drv_path=$ROOT/$drv ;;
		esac
		$KBUILD -j"$JOBS" M="$drv_path" modules
		cp "$drv_path"/*.ko "$OUT/gki_world/$BOARD/lib/modules/$KVER/extra/"
	done
fi

# 3. Stage optional firmware blobs and manifest into /gki_world/<board>/.
for spec in $FW_FILES; do
	src=${spec%%:*}
	rel=${spec#*:}
	[ -f "$src" ] || { echo "build-setup: missing firmware file: $src" >&2; exit 1; }
	dst="$OUT/gki_world/$BOARD/lib/firmware/$rel"
	mkdir -p "$(dirname "$dst")"
	cp "$src" "$dst"
done

if [ -n "$FW_YAML" ]; then
	[ -f "$FW_YAML" ] || { echo "build-setup: missing firmware yaml: $FW_YAML" >&2; exit 1; }
	cp "$FW_YAML" "$OUT/gki_world/$BOARD/firmware.yaml"
fi

if [ -n "$BOARD_OVERLAY" ]; then
	[ -d "$BOARD_OVERLAY" ] || { echo "build-setup: missing overlay dir: $BOARD_OVERLAY" >&2; exit 1; }
	cp -a "$BOARD_OVERLAY/." "$OUT/gki_world/$BOARD/"
fi

# 4. Build the minimal setupper initramfs.
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
RD=$TMP/root
mkdir -p "$RD/bin" "$RD/sbin" "$RD/usr/bin" "$RD/usr/sbin" "$RD/lib/modules" \
	 "$RD/usr/lib" "$RD/etc/gkiw" "$RD/etc/ssl/certs" "$RD/boot"

# Dynamic musl loader/libc for alpine-root busybox & WiFi tools.
if [ -f "$MUSL" ]; then
	cp "$MUSL" "$RD/lib/ld-musl-aarch64.so.1"
	ln -sf ld-musl-aarch64.so.1 "$RD/lib/libc.musl-aarch64.so.1"
fi

# HTTPS support: CA certs + busybox ssl_client (+ libcrypto/libssl if present).
if [ -f "$CA_CERT" ]; then
	cp "$CA_CERT" "$RD/etc/ssl/certs/ca-certificates.crt"
fi
if [ -x "$SSL_CLIENT" ]; then
	cp "$SSL_CLIENT" "$RD/usr/bin/ssl_client"
	for lib in "$SSL_LIB_DIR"/libssl.so.3 "$SSL_LIB_DIR"/libcrypto.so.3; do
		[ -f "$lib" ] && cp -a "$lib" "$RD/usr/lib/"
	done
fi

# Optional WiFi userspace (wpa_supplicant, wpa_cli, iw + shared libs).
if [ -d "$WIFI_ROOT" ]; then
	for p in sbin/wpa_supplicant sbin/wpa_cli usr/sbin/iw; do
		[ -x "$WIFI_ROOT/$p" ] && cp "$WIFI_ROOT/$p" "$RD/$p"
	done
	if [ -d "$WIFI_ROOT/usr/lib" ]; then
		cp -a "$WIFI_ROOT/usr/lib/." "$RD/usr/lib/"
	fi
fi

# Bundle board OOT modules into the setupper ramdisk so early.sh can load them
# before the boot partition is mounted.
if ls "$OUT/gki_world/$BOARD/lib/modules/$KVER/extra/"*.ko >/dev/null 2>&1; then
	cp "$OUT/gki_world/$BOARD/lib/modules/$KVER/extra/"*.ko "$RD/lib/modules/"
fi

# Generic initramfs init (USB gadget fallback) + gkiw-adbd + setup helpers.
"$CC" -static -O2 -DGKIW_WDT_TIMEOUT=60 -DGKIW_WDT_ATTACH_GRACE=60 \
	-o "$RD/init" "$ROOT/global/harness/linux/init.c"
"$CC" -static -O2 -o "$RD/bin/gkiw-adbd" "$ROOT/global/harness/linux/adbd.c"

cp "$BUSYBOX" "$RD/bin/busybox"
cp "$ROOT/global/harness/linux/gkiw-install" "$RD/usr/bin/gkiw-install"
for bin in $EXTRA_BINS; do
	[ -x "$bin" ] || { echo "build-setup: missing executable helper: $bin" >&2; exit 1; }
	mkdir -p "$OUT/gki_world/$BOARD/usr/bin"
	cp "$bin" "$RD/usr/bin/"
	cp "$bin" "$OUT/gki_world/$BOARD/usr/bin/"
done
cp "$ROOT/global/harness/linux/gkiw-wifi-up.sh" "$RD/bin/gkiw-wifi-up"
cp "$ROOT/global/harness/linux/gkiw-wifi-dhcpc.sh" "$RD/bin/gkiw-wifi-dhcpc"
cp "$ROOT/global/harness/linux/pet-wdt.sh" "$RD/bin/pet-wdt"
chmod +x "$RD/init" "$RD/bin/busybox" "$RD/bin/gkiw-adbd" \
	 "$RD/usr/bin/gkiw-install" "$RD/bin/gkiw-wifi-up" \
	 "$RD/bin/gkiw-wifi-dhcpc" "$RD/bin/pet-wdt"

if [ -n "$EARLY_SH" ] && [ -f "$EARLY_SH" ]; then
	cp "$EARLY_SH" "$RD/etc/gkiw/early.sh"
	chmod +x "$RD/etc/gkiw/early.sh"
fi

# Symlink /bin/sh and common tools to busybox.
for app in sh ash mount umount mkdir rmdir cp mv rm ls cat echo grep sed awk tar \
	   gzip gunzip wget chmod chown ln find tr cut head tail df du dmesg \
	   ps kill sleep sync touch uname ip ifconfig route udhcpc sha256sum \
	   fdisk mkfs.vfat chroot depmod insmod rmmod lsmod mktemp dirname \
	   basename which; do
	ln -sf /bin/busybox "$RD/bin/$app"
done

(cd "$RD" && find . | cpio -o -H newc 2>/dev/null | gzip -9) > "$OUT/2ndstage/initramfs"

# 5. Also wrap an Android boot.img for direct `fastboot boot` testing.
if command -v mkbootimg >/dev/null 2>&1; then
	mkbootimg \
		--kernel "$KERNEL/arch/arm64/boot/Image" \
		--ramdisk "$OUT/2ndstage/initramfs" \
		--second "$DTB" \
		--base 0x40000000 \
		--kernel_offset 0x08000000 \
		--ramdisk_offset 0x05000000 \
		--second_offset 0x00f00000 \
		--tags_offset 0x0f000000 \
		--pagesize 2048 \
		--header_version 0 \
		--cmdline "$CMDLINE" \
		--output "$OUT/setup-$BOARD.img"
else
	python3 - "$KERNEL/arch/arm64/boot/Image" "$OUT/2ndstage/initramfs" "$DTB" "$CMDLINE" "$OUT/setup-$BOARD.img" <<'PYEOF'
import struct, sys
kern = open(sys.argv[1], "rb").read()
ramd = open(sys.argv[2], "rb").read()
sec = open(sys.argv[3], "rb").read()
cmdline = sys.argv[4].encode("ascii")[:511]
pagesz = 2048
base = 0x40000000
hdr = struct.pack(
    "<8s10I16s512s32s1024s",
    b"ANDROID!",
    len(kern), base + 0x08000000,
    len(ramd), base + 0x05000000,
    len(sec), base + 0x00f00000,
    base + 0x0f000000, pagesz,
    0, 0,
    b"", cmdline, b"\x00" * 32, b"",
)
def pad(b):
    r = len(b) % pagesz
    return b + (b"\x00" * (pagesz - r) if r else b"")
with open(sys.argv[5], "wb") as f:
    f.write(pad(hdr))
    f.write(pad(kern))
    f.write(pad(ramd))
    f.write(pad(sec))
PYEOF
fi

echo "built setup tree: $OUT"
echo "  2ndstage:  $OUT/2ndstage/"
echo "  gki_world: $OUT/gki_world/$BOARD/ (kver=$KVER)"
[ -f "$OUT/setup-$BOARD.img" ] && echo "  boot.img:  $OUT/setup-$BOARD.img"

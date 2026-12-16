#!/bin/sh
# Build the FINGER demo against the stock Android userspace libraries.
#
# The source is compiled with the host aarch64 cross compiler but linked as a
# bionic PIE (no AOSP sysroot required).  Libraries are taken from the running
# S10e; /vendor is bind-mounted from the stock vendor partition by the TEEgris
# bring-up stack.  Override SERIAL / ANDROID_LIBS / CROSS_COMPILE as needed.
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
SERIAL=${SERIAL:-RF8M40550Q}
CC=${CROSS_COMPILE:-aarch64-linux-gnu-}gcc
ANDROID_LIBS=${ANDROID_LIBS:-/tmp/opencode/android64}
OUT=${OUT:-$HERE/fp_demo}
BUILD_DIR=${BUILD_DIR:-/tmp/fp-demo-build}

mkdir -p "$ANDROID_LIBS" "$BUILD_DIR"

pull() { # remote path, local name
	[ -f "$ANDROID_LIBS/$2" ] && return 0
	adb -s "$SERIAL" exec-out cat "$1" > "$ANDROID_LIBS/$2"
}

pull /vendor/lib64/libbauthtzcommon.so libbauthtzcommon.so
pull /vendor/lib64/libteecl.so libteecl.so
for f in libc.so libdl.so libm.so; do
	pull "/apex/com.android.runtime/lib64/bionic/$f" "$f"
done
for f in liblog.so libcutils.so libutils.so libc++.so ld-android.so; do
	pull "/system/lib64/$f" "$f"
done

"$CC" -O2 -fPIE -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
	-c "$HERE/fp_demo.c" -o "$BUILD_DIR/fp_demo.o"
"$CC" -O2 -fPIE -c "$HERE/start.S" -o "$BUILD_DIR/start.o"
"$CC" -nostdlib -nostartfiles -pie \
	-Wl,--dynamic-linker=/system/bin/linker64 \
	-Wl,--allow-shlib-undefined \
	-Wl,-rpath-link,"$ANDROID_LIBS" \
	-o "$OUT" "$BUILD_DIR/start.o" "$BUILD_DIR/fp_demo.o" \
	"$ANDROID_LIBS/libbauthtzcommon.so" \
	"$ANDROID_LIBS/libteecl.so" \
	"$ANDROID_LIBS/libcutils.so" \
	"$ANDROID_LIBS/libutils.so" \
	"$ANDROID_LIBS/libc++.so" \
	"$ANDROID_LIBS/liblog.so" \
	"$ANDROID_LIBS/libm.so" \
	"$ANDROID_LIBS/libdl.so" \
	"$ANDROID_LIBS/libc.so"
echo "built $OUT"

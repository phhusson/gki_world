#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Build gkiw-eglgears dynamically against the armhf Mesa/GLVND runtime.
#
# The toolchain's target headers can be newer than the sysroot libc, and
# its default link path finds the toolchain's own libc.so script first, so
# link explicitly against the sysroot startup objects and libc (and use
# -std=gnu17 to avoid C23 strtol redirection symbols missing from glibc
# 2.36).
#
# Usage:
#   MESA_ROOT=~/armhf-root-mesa MESA_SRC=~/Other-Git/mesa \
#     global/harness/linux/build-eglgears.sh [output]
#
# The output binary expects the Mesa runtime on the target, either under
# /usr/ and /etc/glvnd/egl_vendor.d/ or via:
#   LD_LIBRARY_PATH=<mesa>/lib
#   LIBGL_DRIVERS_PATH=<mesa>/dri
#   __EGL_VENDOR_LIBRARY_DIRS=<mesa>/egl_vendor.d

set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
OUT=${1:-/tmp/gkiw-eglgears}
CC=${CC:-arm-linux-gnueabihf-gcc}
SYSROOT=${SYSROOT:-$HOME/armhf-sysroot}
MESA_ROOT=${MESA_ROOT:-$HOME/armhf-root-mesa}
MESA_SRC=${MESA_SRC:-$HOME/Other-Git/mesa}
MESA_LIB=${MESA_LIB:-$MESA_ROOT/usr/lib/arm-linux-gnueabihf}

[ -x "$(command -v "$CC")" ] || {
	echo "build-eglgears: compiler not found: $CC" >&2
	exit 1
}
[ -f "$MESA_SRC/include/EGL/egl.h" ] || {
	echo "build-eglgears: no Mesa headers in $MESA_SRC" >&2
	exit 1
}
[ -f "$MESA_LIB/libEGL.so.1" ] || {
	echo "build-eglgears: no Mesa runtime in $MESA_LIB" >&2
	exit 1
}

GCCLIB=$("$CC" --sysroot="$SYSROOT" -print-libgcc-file-name | sed 's#/[^/]*$##')
OBJ=$(mktemp "${TMPDIR:-/tmp}/gkiw-eglgears.XXXXXX.o")
trap 'rm -f "$OBJ"' EXIT

"$CC" --sysroot="$SYSROOT" -idirafter /usr/include \
	-I"$MESA_SRC/include" \
	-std=gnu17 -O2 -Wall -Wextra -march=armv7-a -mfpu=neon -mfloat-abi=hard \
	-c -o "$OBJ" "$ROOT/global/harness/linux/gkiw-eglgears.c"

"$CC" --sysroot="$SYSROOT" -nostdlib -pie \
	-Wl,-dynamic-linker,/lib/ld-linux-armhf.so.3 \
	-Wl,-rpath-link,"$MESA_LIB" \
	"$SYSROOT/usr/lib/arm-linux-gnueabihf/Scrt1.o" \
	"$SYSROOT/usr/lib/arm-linux-gnueabihf/crti.o" \
	"$GCCLIB/crtbeginS.o" \
	"$OBJ" \
	"$MESA_LIB/libEGL.so.1" "$MESA_LIB/libGLESv2.so.2" \
	"$MESA_LIB/libGLdispatch.so.0" "$MESA_LIB/libglapi.so.0" \
	"$SYSROOT/lib/arm-linux-gnueabihf/libm.so.6" \
	"$SYSROOT/usr/lib/arm-linux-gnueabihf/libc_nonshared.a" \
	"$SYSROOT/lib/arm-linux-gnueabihf/libc.so.6" \
	"$SYSROOT/lib/arm-linux-gnueabihf/ld-linux-armhf.so.3" \
	"$GCCLIB/libgcc.a" "$GCCLIB/libgcc_s.so" \
	"$GCCLIB/crtendS.o" "$SYSROOT/usr/lib/arm-linux-gnueabihf/crtn.o" \
	-o "$OUT"

echo "built: $OUT"

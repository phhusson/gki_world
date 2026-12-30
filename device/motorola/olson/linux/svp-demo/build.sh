#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build the OLSON SVP copy-to-secure demo against libqcom_wv.so.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CC=${CC:-aarch64-linux-musl-gcc}
OSS_WV=${OSS_WV:-/home/phh/Git/oss_wv}
LIBQCOM_DIR=${LIBQCOM_DIR:-/tmp}

"$CC" -O2 -Wall -Wextra -I"$OSS_WV/include" "$DIR/svp_copy_demo.c" \
	-L"$LIBQCOM_DIR" -lqcom_wv -Wl,-rpath,'$ORIGIN' -pthread \
	-o "$DIR/svp_copy_demo"
ls -lh "$DIR/svp_copy_demo"

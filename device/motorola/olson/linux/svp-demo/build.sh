#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Build the OLSON SVP copy-to-secure demo against libqcom_wv.so.
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CC=${CC:-aarch64-none-linux-gnu-gcc}
OSS_WV=${OSS_WV:-/home/phh/Git/oss_wv}

# Embed the Qualcomm backend directly: the demo is static and does not need
# a separate libqcom_wv.so or a musl compiler on the target.
"$CC" -static -O2 -Wall -Wextra -I"$OSS_WV/include" \
	"$DIR/svp_copy_demo.c" "$OSS_WV/src/qcom_wv.c" -pthread \
	-o "$DIR/svp_copy_demo"
ls -lh "$DIR/svp_copy_demo"

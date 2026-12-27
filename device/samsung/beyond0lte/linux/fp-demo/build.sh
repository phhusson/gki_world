#!/bin/sh
# Build the standalone FLOSS FINGER demo (static aarch64 Linux binary, no
# Android bionic or proprietary userspace libraries required).
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CC=${CROSS_COMPILE:-aarch64-linux-gnu-}gcc
OUT=${OUT:-$HERE/fp_demo}

"$CC" -march=armv8-a -O2 -Wall -Wextra -static "$HERE/fp_demo.c" -o "$OUT"
echo "built $OUT"

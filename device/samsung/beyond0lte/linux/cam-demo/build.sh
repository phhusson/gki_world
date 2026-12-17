#!/bin/sh
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
ROOT=$(CDPATH= cd -- "$DIR/../../../../.." && pwd)
INC="$ROOT/.bootloader/linux-exynos9820/drivers/media/platform/exynos/fimc-is2/include"
TMPINC=$(mktemp -d)
trap 'rm -rf "$TMPINC"' EXIT
printf '#define CAPTURE_NODE_MAX 12\n' > "$TMPINC/fimc-is-config.h"
printf '#define FIMC_IS_MAX_PLANES 17\n' > "$TMPINC/fimc-is-framemgr.h"

aarch64-linux-gnu-gcc -O2 -static \
	-I "$TMPINC" -I "$INC" \
	"$DIR/cam_demo.c" -o "$DIR/cam_demo"
ls -lh "$DIR/cam_demo"

#!/bin/sh
set -eu
DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
CC=${CC:-aarch64-linux-gnu-gcc}

"$CC" -march=armv8-a -O2 -Wall -static "$DIR/tee_wvdrm_test.c" -o "$DIR/tee_wvdrm_test"
"$CC" -march=armv8-a -O2 -Wall -static "$DIR/check_keybox.c" -o "$DIR/check_keybox"
"$CC" -march=armv8-a -O2 -Wall -static "$DIR/svp_play_tee.c" -o "$DIR/svp_play_tee"
ls -lh "$DIR/tee_wvdrm_test" "$DIR/check_keybox" "$DIR/svp_play_tee"

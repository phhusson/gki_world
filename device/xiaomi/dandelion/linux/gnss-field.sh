#!/bin/sh
# Standalone GNSS field-mode launcher for Xiaomi Redmi 9A (dandelion, MT6765).
#
# Runs mtk-gnss piped into mtk-gnss-screen (DRM/KMS live viewer) and tees raw
# NMEA-0183 sentences to a log file.  Automatically extracts the 63,612-byte
# MT6765_DSP_0015_0134 blob from /vendor/lib/libmnl.so if not already cached.

set -eu

DSP_FW=""
LOG="/tmp/gnss.nmea"
EXTRA_ARGS=""

for cand in /lib/firmware/mt6765_gps_dsp.bin /vendor/firmware/mt6765_gps_dsp.bin /tmp/mt6765_gps_dsp.bin; do
	if [ -s "$cand" ]; then
		DSP_FW="$cand"
		break
	fi
done

if [ -z "$DSP_FW" ]; then
	if [ -f /vendor/lib/libmnl.so ] && [ -x /bin/mt6765-extract-dsp-fw ]; then
		DSP_FW="/tmp/mt6765_gps_dsp.bin"
		/bin/mt6765-extract-dsp-fw /vendor/lib/libmnl.so "$DSP_FW"
	else
		echo "ERROR: mt6765_gps_dsp.bin not found and /vendor/lib/libmnl.so unavailable" >&2
		exit 1
	fi
fi

while [ $# -gt 0 ]; do
	case "$1" in
	--log)
		LOG="$2"
		shift 2
		;;
	*)
		EXTRA_ARGS="$EXTRA_ARGS $1"
		shift
		;;
	esac
done

# Keep the panel readable outdoors.
for bl in /sys/class/backlight/*; do
	if [ -f "$bl/max_brightness" ] && [ -w "$bl/brightness" ]; then
		cat "$bl/max_brightness" > "$bl/brightness" 2>/dev/null || true
	fi
done

# Prefer a persistent microSD log when mounted.
if [ "$LOG" = "/tmp/gnss.nmea" ] && [ -d /mnt/sd ] && [ -w /mnt/sd ]; then
	LOG="/mnt/sd/gnss.nmea"
fi

# Auto-use cached MediaTek EPO orbit file when present (unless caller passed --epo).
case " $EXTRA_ARGS " in
*" --epo "*) ;;
*)
	for epo in /mnt/sd/EPO_GR_3_1.DAT /lib/firmware/EPO_GR_3_1.DAT /tmp/EPO_GR_3_1.DAT; do
		if [ -s "$epo" ]; then
			EXTRA_ARGS="$EXTRA_ARGS --epo $epo"
			break
		fi
	done
	;;
esac

echo "[gnss-field] dsp_fw=$DSP_FW log=$LOG" >&2
# shellcheck disable=SC2086
exec /bin/mtk-gnss --dev /dev/stpgps --dsp-fw "$DSP_FW" $EXTRA_ARGS \
	| /bin/mtk-gnss-screen --log "$LOG"

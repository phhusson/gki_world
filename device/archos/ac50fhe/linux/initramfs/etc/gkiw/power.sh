#!/bin/sh
# Battery protection for the AC50FHE harness.
#
# On a weak (500 mA) USB supply the phone can drain faster than it charges
# with the display at full brightness.  When the pack falls below
# GKIW_POWER_LOW (default 30%) turn the backlight off and pin the CPU to its
# lowest OPP; keep both until it recovers to GKIW_POWER_HIGH (default 60%).
# Transitions are logged to /dev/kmsg so they show up in dmesg and in the
# ramoops log.

BAT=${GKIW_POWER_BAT:-/sys/class/power_supply/pm8916-bms-vm}
CPUFREQ=${GKIW_POWER_CPUFREQ:-/sys/devices/system/cpu/cpufreq/policy0}
LOW=${GKIW_POWER_LOW:-30}
HIGH=${GKIW_POWER_HIGH:-60}
# The VM-BMS capacity estimate can be wrong (e.g. a stale OCV read at boot
# keeps it at 100% while charging).  Cross-check the pack voltage against the
# board's OCV table: 30% = 3.767 V and 60% = 3.856 V.
LOW_MV=${GKIW_POWER_LOW_MV:-3767000}
HIGH_MV=${GKIW_POWER_HIGH_MV:-3856000}
POLL=${GKIW_POWER_POLL:-10}
# Let the modem/WCNSS and the GCC sync_state settle before blanking the fb;
# an early blank races the boot and can wedge the display/AXI path.
STARTUP=${GKIW_POWER_STARTUP:-30}

BL=$(ls -d /sys/class/backlight/*/brightness 2>/dev/null | head -1)
FB=${GKIW_POWER_FB:-/sys/class/graphics/fb0/blank}
protected=0
saved_bl=
saved_max=

log() {
	echo "gkiw-power: $*" > /dev/kmsg 2>/dev/null || echo "gkiw-power: $*"
}

protect_on() {
	if [ -n "$BL" ]; then
		saved_bl=$(cat "$BL" 2>/dev/null)
		echo 0 > "$BL" 2>/dev/null
	fi
	# Blank the fb as well so the DRM driver stops the display video/DMA;
	# the backlight alone leaves the display pipeline running.
	[ -w "$FB" ] && echo 4 > "$FB" 2>/dev/null
	if [ -e "$CPUFREQ/scaling_max_freq" ]; then
		saved_max=$(cat "$CPUFREQ/scaling_max_freq" 2>/dev/null)
		min=$(cat "$CPUFREQ/scaling_min_freq" 2>/dev/null)
		[ -n "$min" ] && echo "$min" > "$CPUFREQ/scaling_max_freq" 2>/dev/null
	fi
	protected=1
	log "battery low (${cap:-?}%, ${mv:-?}uV), backlight off (was ${saved_bl:-?}), fb blanked, cpu max ${saved_max:-?} -> ${min:-?}"
}

protect_off() {
	# Unblank first so the backlight does not flash on a dark panel.
	[ -w "$FB" ] && echo 0 > "$FB" 2>/dev/null
	if [ -n "$BL" ] && [ -n "$saved_bl" ]; then
		echo "$saved_bl" > "$BL" 2>/dev/null
	fi
	if [ -n "$saved_max" ]; then
		echo "$saved_max" > "$CPUFREQ/scaling_max_freq" 2>/dev/null
	fi
	protected=0
	log "battery recovered (${cap:-?}%, ${mv:-?}uV), fb unblanked, backlight ${saved_bl:-?}, cpu max ${saved_max:-?}"
}

sleep "$STARTUP"

while :; do
	cap=$(cat "$BAT/capacity" 2>/dev/null)
	mv=$(cat "$BAT/voltage_now" 2>/dev/null)
	cap_ok=0
	mv_ok=0
	case "$cap" in ''|*[!0-9]*) ;; *) cap_ok=1 ;; esac
	case "$mv" in ''|*[!0-9]*) ;; *) mv_ok=1 ;; esac

	if [ "$cap_ok" -eq 0 ] && [ "$mv_ok" -eq 0 ]; then
		sleep "$POLL"
		continue
	fi

	if [ "$protected" -eq 0 ]; then
		low=0
		[ "$cap_ok" -eq 1 ] && [ "$cap" -le "$LOW" ] && low=1
		[ "$mv_ok" -eq 1 ] && [ "$mv" -le "$LOW_MV" ] && low=1
		[ "$low" -eq 1 ] && protect_on
	else
		recovered=1
		[ "$cap_ok" -eq 1 ] && [ "$cap" -lt "$HIGH" ] && recovered=0
		[ "$mv_ok" -eq 1 ] && [ "$mv" -lt "$HIGH_MV" ] && recovered=0
		[ "$recovered" -eq 1 ] && protect_off
	fi

	sleep "$POLL"
done

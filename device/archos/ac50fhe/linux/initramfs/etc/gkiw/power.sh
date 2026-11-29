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
POLL=${GKIW_POWER_POLL:-10}

BL=$(ls -d /sys/class/backlight/*/brightness 2>/dev/null | head -1)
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
	if [ -e "$CPUFREQ/scaling_max_freq" ]; then
		saved_max=$(cat "$CPUFREQ/scaling_max_freq" 2>/dev/null)
		min=$(cat "$CPUFREQ/scaling_min_freq" 2>/dev/null)
		[ -n "$min" ] && echo "$min" > "$CPUFREQ/scaling_max_freq" 2>/dev/null
	fi
	protected=1
	log "battery low, backlight off (was ${saved_bl:-?}), cpu max ${saved_max:-?} -> ${min:-?}"
}

protect_off() {
	if [ -n "$BL" ] && [ -n "$saved_bl" ]; then
		echo "$saved_bl" > "$BL" 2>/dev/null
	fi
	if [ -n "$saved_max" ]; then
		echo "$saved_max" > "$CPUFREQ/scaling_max_freq" 2>/dev/null
	fi
	protected=0
	log "battery recovered, backlight ${saved_bl:-?}, cpu max ${saved_max:-?}"
}

while :; do
	cap=$(cat "$BAT/capacity" 2>/dev/null)
	case "$cap" in
	''|*[!0-9]*)
		sleep "$POLL"
		continue
		;;
	esac

	if [ "$protected" -eq 0 ] && [ "$cap" -le "$LOW" ]; then
		protect_on
	elif [ "$protected" -eq 1 ] && [ "$cap" -ge "$HIGH" ]; then
		protect_off
	fi

	sleep "$POLL"
done

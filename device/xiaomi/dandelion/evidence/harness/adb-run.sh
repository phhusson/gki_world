#!/bin/bash
# Drive the mainline kernel over adb (FunctionFS gkiw-adbd in the
# initramfs): trigger the modem boot in the background (its sysfs
# write blocks for the whole HS1/HS2+FS sequence), then poll dmesg
# until HS2 resolves.
#
# Never use `adb shell` here: the pty shell service hangs on exit
# with busybox sh in this initramfs and wedges adbd.  exec-out only.
# Concurrent exec sessions wedge adbd during the FS flood, so:
# pet-wdt loop only before the trigger (kernel CCCI loops pet the
# TOPRGU themselves during HS2), trigger once the kernel has
# settled (~40 s uptime), then dmesg polls (each poll also stamps
# /gkiw-heartbeat via adbd receipt).
set -u
cd /home/phh/Git/gki_world
H=/home/phh/Git/gki_world/device/xiaomi/dandelion/evidence/harness

find_serial() {
	adb devices -l 2>/dev/null | awk '$3=="usb:1-2" {print $1; exit}'
}

S=""
for i in $(seq 1 90); do
	S=$(find_serial)
	[ -n "$S" ] && break
	sleep 0.5
done
if [ -z "$S" ]; then
	echo "no adb device on usb:1-2 (ACM fallback?)"
	exit 1
fi
echo "adb serial: $S"

# Watchdog heartbeat loop until the trigger (see header note).
( while true; do timeout 8 adb -s "$S" exec-out pet-wdt >/dev/null 2>&1; sleep 3; done ) &
PETPID=$!
trap 'kill $PETPID 2>/dev/null' EXIT

# exec-out can hang on close even when the command ran; judge by output.
OUT_OK=$(timeout 15 adb -s "$S" exec-out "ls /bin/mdk >/dev/null && echo adb-ok" 2>/dev/null)
case "$OUT_OK" in
*adb-ok*) echo "adb-ok" ;;
*) echo "adb exec-out not responding"; exit 1 ;;
esac

echo "waiting for kernel to settle before trigger..."
sleep 30
echo "triggering modem boot (background sysfs write)"
timeout 15 adb -s "$S" exec-out "mdk >/dev/null 2>&1 &" >/dev/null 2>&1
kill $PETPID 2>/dev/null
trap - EXIT
echo "mdk trigger sent (rc ignored), polling dmesg..."
OUT=$H/console.txt
: > "$OUT"
# Stay silent through the early FS flood (concurrent exec sessions
# wedge adbd then), then poll: each poll also stamps the heartbeat.
sleep 20
DEADLINE=$(( $(date +%s) + 300 ))
while [ "$(date +%s)" -lt "$DEADLINE" ]; do
	timeout 30 adb -s "$S" exec-out dmesg > "$OUT.tmp" 2>/dev/null
	if [ -s "$OUT.tmp" ]; then
		mv "$OUT.tmp" "$OUT"
		if grep -aqE "HS2 (seen|TIMEOUT)" "$OUT"; then
			break
		fi
	fi
	sleep 5
done

echo "=== console key ==="
grep -aE "gkiw>|mainline USB|mtk-ccci|HS1|HS2|hs2 rch|D2H_EXCEPTION|runtime sent|rt_data filled|MD feat|md_rt|ring0|reset|panic|Oops|Unable|Call trace" "$OUT" 2>/dev/null | sed 's/\r//' | tail -80
echo "=== raw tail ==="
tail -c 3000 "$OUT" 2>/dev/null | cat -v

timeout 10 adb -s "$S" exec-out "/init reset" >/dev/null 2>&1
sleep 2
echo "=== state ==="
timeout 5 fastboot devices 2>/dev/null
adb devices 2>/dev/null
# Nonzero when HS2 never resolved over adb (full.sh may still
# have it in the passive ACM capture).
grep -aqE "HS2 (seen|TIMEOUT)" "$OUT" 2>/dev/null

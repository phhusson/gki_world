#!/bin/bash
# Drive the mainline kernel over adb (FunctionFS gkiw-adbd in the
# initramfs): trigger the modem boot in the background (its sysfs
# write blocks for the whole HS1/HS2+FS sequence), wait out the HS2
# window, then capture dmesg.
#
# Never use `adb shell` here: the pty shell service hangs on exit
# with busybox sh in this initramfs and wedges adbd.  exec-out only.
# No pet-wdt loop during the modem boot either: concurrent exec
# sessions wedge adbd then; the 60 s attach grace plus the kernel
# CCCI driver's own TOPRGU petting cover the HS2 window.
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

# exec-out can hang on close even when the command ran; judge by output.
OUT_OK=$(timeout 15 adb -s "$S" exec-out "ls /bin/mdk >/dev/null && echo adb-ok" 2>/dev/null)
case "$OUT_OK" in
*adb-ok*) echo "adb-ok" ;;
*) echo "adb exec-out not responding"; exit 1 ;;
esac

echo "triggering modem boot (background sysfs write)"
timeout 15 adb -s "$S" exec-out "mdk >/dev/null 2>&1 &" >/dev/null 2>&1
echo "mdk trigger sent (rc ignored), waiting out HS2 window..."
sleep 45

OUT=$H/console.txt
: > "$OUT"
for try in 1 2 3 4 5 6; do
	timeout 30 adb -s "$S" exec-out dmesg > "$OUT.tmp" 2>/dev/null
	if [ -s "$OUT.tmp" ]; then
		mv "$OUT.tmp" "$OUT"
		if grep -aqE "HS2 (seen|TIMEOUT)" "$OUT"; then
			break
		fi
	fi
	echo "dmesg poll $try empty/unresolved, retrying..."
	sleep 10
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

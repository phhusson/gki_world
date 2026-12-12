#!/bin/bash
set -u
cd /home/phh/Git/gki_world
LK=HQ7D8HDMT4RKW8R8
UB=e3b098cfa8e9bc7d10b62e0988a08a89
IMG=.bootloader/build-dandelion-linux/boot-linux.img
H=/home/phh/Git/gki_world/device/xiaomi/dandelion/evidence/harness
UBOOT=.bootloader/build-dandelion-uboot/gkiw-2ndstage-flash.img
devs() { timeout 5 fastboot devices 2>/dev/null; }
waitfor() { local s=$1 n=${2:-60}; for _ in $(seq 1 "$n"); do devs | grep -q "$s" && return 0; sleep 0.3; done; return 1; }

if ! devs | grep -q "$LK"; then echo "need LK fastboot (HQ7D8HDMT4RKW8R8)"; devs; exit 1; fi

echo "restoring U-Boot to boot"
timeout 30 fastboot -s "$LK" flash boot $UBOOT 2>&1 | tail -2
timeout 10 fastboot -s "$LK" reboot >/dev/null 2>&1
waitfor "$UB" || { echo "no U-Boot"; exit 1; }
echo "ub up"

# Watchdog stays armed and is petted on USB activity / explicit pet; a
# stalled transfer resets to LK fastboot instead of wedging.
timeout 6 fastboot -s "$UB" getvar gkiw-pet >/dev/null 2>&1
timeout 6 fastboot -s "$UB" oem uboot-cmd:setenv fastboot_bootcmd >/dev/null 2>&1

rm -f "$H/console.txt" "$H/console-tty.txt"
# Passive ACM black-box capture (init kmsg logger): sends no
# commands; adb below stays the command path.  It survives adbd
# wedging during the modem FS flood, when adb polling cannot.
( timeout 420 python3 "$H/tty-run.py" --passive 400 > "$H/console-tty.txt" 2>&1 ) &
READER=$!
sleep 0.3
echo "booting $(basename "$IMG")"
timeout 60 fastboot -s "$UB" boot "$IMG" 2>&1 | tail -3

# Primary command transport: adb (FunctionFS gkiw-adbd).
ADBRC=0
timeout 320 "$H/adb-run.sh" || ADBRC=$?
kill $READER 2>/dev/null
wait $READER 2>/dev/null
RESOLVED=0
grep -aqE "HS2 (seen|TIMEOUT)" "$H/console.txt" 2>/dev/null && RESOLVED=1
grep -aqE "HS2 (seen|TIMEOUT)" "$H/console-tty.txt" 2>/dev/null && RESOLVED=1
if [ "$RESOLVED" != 1 ] && [ "$ADBRC" != 0 ]; then
	# adb never came up: interactive ACM fallback (sends mdk,
	# then dmesg).  Only reached when adb failed outright.
	echo "adb failed outright, ACM fallback..."
	timeout 200 python3 "$H/tty-run.py" > "$H/console-tty2.txt" 2>&1
	echo "=== console key (ACM fallback) ==="
	grep -aE "gkiw>|mainline USB|mtk-ccci|HS1|HS2|hs2 rch|D2H_EXCEPTION|runtime sent|rt_data filled|MD feat|md_rt|ring0|reset|panic|Oops|Unable|Call trace" "$H/console-tty2.txt" 2>/dev/null | sed 's/\r//' | tail -80
	echo "=== raw tail (ACM fallback) ==="
	tail -c 3000 "$H/console-tty2.txt" 2>/dev/null | cat -v
fi
echo "=== passive ACM key ==="
grep -aE "mtk-ccci|HS1|HS2|D2H_EXCEPTION|FS summary|FS op counts" "$H/console-tty.txt" 2>/dev/null | sed 's/\r//' | tail -40
echo "=== state ==="
devs
lsusb 2>/dev/null | grep -iE "18d1|2717|0e8d|0525" | head

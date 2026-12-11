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

rm -f "$H/console.txt"
( python3 "$H/tty-run.py" > "$H/console-tty.txt" 2>&1 ) &
READER=$!
sleep 0.3
echo "booting $(basename "$IMG")"
timeout 60 fastboot -s "$UB" boot "$IMG" 2>&1 | tail -3

# Primary host transport is now adb (FunctionFS gkiw-adbd); the ttyACM
# reader above is the fallback for ACM-only boots (adbd failed).
if timeout 300 "$H/adb-run.sh"; then
	kill $READER 2>/dev/null
else
	wait $READER 2>/dev/null
	echo "=== console key ==="
	grep -aE "gkiw>|mainline USB|mtk-ccci|HS1|HS2|hs2 rch|D2H_EXCEPTION|runtime sent|rt_data filled|MD feat|md_rt|ring0|reset|panic|Oops|Unable|Call trace" "$H/console-tty.txt" 2>/dev/null | sed 's/\r//' | tail -80
	echo "=== raw tail ==="
	tail -c 3000 "$H/console-tty.txt" 2>/dev/null | cat -v
fi
echo "=== state ==="
devs
lsusb 2>/dev/null | grep -iE "18d1|2717|0e8d|0525" | head

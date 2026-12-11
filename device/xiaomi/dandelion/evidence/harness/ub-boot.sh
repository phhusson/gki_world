#!/bin/bash
set -u
cd /home/phh/Git/gki_world
UB=e3b098cfa8e9bc7d10b62e0988a08a89
IMG=.bootloader/build-dandelion-linux/boot-linux.img
H=/home/phh/Git/gki_world/device/xiaomi/dandelion/evidence/harness
devs() { timeout 5 fastboot devices 2>/dev/null; }

if ! devs | grep -q "$UB"; then echo "need U-Boot fastboot (e3b098...)"; devs; exit 1; fi

# The watchdog stays armed: the fastboot poll pets it on new USB activity
# (and on this explicit pet), so long transfers are safe but a wedged gadget
# resets to LK fastboot instead of hanging.  Do not turn it off here.
timeout 6 fastboot -s "$UB" getvar gkiw-pet >/dev/null 2>&1
timeout 6 fastboot -s "$UB" oem uboot-cmd:setenv fastboot_bootcmd >/dev/null 2>&1

rm -f "$H/console.txt"
( python3 "$H/tty-run.py" > "$H/console-tty.txt" 2>&1 ) &
READER=$!
sleep 0.3
echo "booting via U-Boot: $(basename "$IMG")"
timeout 60 fastboot -s "$UB" boot "$IMG" 2>&1 | tail -3

# Primary host transport is adb; ttyACM reader above is the fallback.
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

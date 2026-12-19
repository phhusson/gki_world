#!/bin/sh
# Host heartbeat for the fbx7hd Linux image: stamp /gkiw-heartbeat over adb
# every second.  Without it the device reboots back into the 2ndstage ~10 s
# after it loses the host.
SERIAL=${SERIAL:-2369662923}
while :; do
	adb -s "$SERIAL" exec-out /bin/pet-wdt >/dev/null 2>&1
	sleep 1
done

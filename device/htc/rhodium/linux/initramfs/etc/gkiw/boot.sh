#!/bin/sh
# HTC Touch Pro2 (Rhodium) boot hook:
#   - Wireless ADB listener (`gkiw-adbd --tcp`, active when /etc/gkiw/adb-tcp
#     or /run/adbd-tcp.port is present; stays alive when USB is unplugged).
#   - NTP + Qualcomm gpsOneXTRA AGPS injection (`gkiw-rhodium-agps`).
#   - Optional standalone GNSS field-mode screen (`gkiw-rhodium-gnss-screen`
#     when /etc/gkiw/gnss-auto is present).

PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

mkdir -p /run /tmp

# Seed kernel CRNG immediately so wpa_supplicant/OpenSSL getrandom() does not block.
if [ -x /bin/gkiw-rhodium-seed-rng ]; then
	/bin/gkiw-rhodium-seed-rng
fi

# Wireless ADB over TCP (separate from USB FunctionFS adbd).
if [ -x /bin/gkiw-adbd ]; then
	(
		while true; do
			/bin/gkiw-adbd --tcp >> /tmp/adbd-tcp.log 2>&1
			sleep 1
		done
	) &
fi

# NTP time sync + PDAPI UTC time injection + XTRA predicted orbits injection.
if [ -x /bin/gkiw-rhodium-agps ]; then
	/bin/gkiw-rhodium-agps > /tmp/agps.log 2>&1 &
fi

# Optional standalone GNSS screen for unplugged clear-sky outdoor testing.
if [ -e /etc/gkiw/gnss-auto ] && [ -x /bin/gkiw-rhodium-gnss-screen ]; then
	(
		# Wait briefly for Wi-Fi + AGPS (up to 20s) before starting GPS fix.
		i=0
		while [ ! -e /run/gkiw-agps-ready ] && [ "$i" -lt 100 ]; do
			sleep 0.2
			i=$((i + 1))
		done
		/bin/gkiw-rhodium-gnss-screen > /tmp/gnss.log 2>&1
	) &
fi

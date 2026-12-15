#!/bin/busybox sh
# Fetch NTP time and inject GNSS assistance data into the QMI LOC service.
#
# The device has no battery-backed wall clock, so the GNSS engine starts
# with a 1970/1980 time base and an expired factory XTRA database.  This
# hook:
#   1. steps CLOCK_REALTIME from SNTP (gkiw-ntp),
#   2. injects UTC time into LOC (qmicli --loc-inject-time),
#   3. downloads a fresh XTRA3 prediction file (trying the modem's servers
#      in turn; some endpoints serve an incompatible legacy file),
#   4. injects its parts via QMI LOC (gkiw-gnss-xtra, waiting for each
#      per-part indication),
#   5. marks /run/gkiw-agps-ready so the GNSS screen can start, then
#      refreshes every 6 hours.

PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

NTP=/bin/gkiw-ntp
XTRA=/bin/gkiw-gnss-xtra
QMICLI=/usr/bin/qmicli
READY=/run/gkiw-agps-ready
TMP=/tmp/xtra3grc.bin

mkdir -p /run /tmp

log() {
	echo "gkiw-agps: $*"
}

inject_time() {
	[ -x "$QMICLI" ] || return 0
	if "$QMICLI" -d qrtr://0 --loc-inject-time >/dev/null 2>&1; then
		log "injected UTC time into GNSS"
		return 0
	fi
	log "LOC UTC time injection failed"
	return 1
}

download_xtra() {
	url=$1
	rm -f "$TMP"
	/bin/busybox wget -q -T 20 -O "$TMP" "$url" 2>/dev/null || return 1
	[ -s "$TMP" ] || return 1
	size=$(wc -c < "$TMP" 2>/dev/null)
	[ "${size:-0}" -ge 1024 ] || return 1
	[ "${size:-0}" -le 65535 ] || return 1
	return 0
}

try_servers() {
	for url in \
		http://xtrapath1.izatcloud.net/xtra3grc.bin \
		http://xtrapath2.izatcloud.net/xtra3grc.bin \
		http://xtrapath3.izatcloud.net/xtra3grc.bin
	do
		if ! download_xtra "$url"; then
			log "download failed: $url"
			continue
		fi
		size=$(wc -c < "$TMP")
		log "downloaded $url ($size bytes)"
		if "$XTRA" -m predicted "$TMP"; then
			log "injected XTRA from $url"
			return 0
		fi
		log "XTRA rejected: $url"
	done
	return 1
}

report_validity() {
	[ -x "$QMICLI" ] || return 0
	"$QMICLI" -d qrtr://0 --loc-get-predicted-orbits-data-validity 2>&1 |
	while IFS= read -r line; do
		log "$line"
	done
}

while true; do
	if [ ! -x "$NTP" ] || ! "$NTP" -t 2; then
		log "NTP sync not ready, retrying"
		sleep 4
		continue
	fi

	inject_time
	if [ -x "$XTRA" ] && try_servers; then
		report_validity
		: > "$READY"
		sleep 21600
		continue
	fi

	# A stale/dirty LOC state can make injection reject parameters.
	# Clear it only when no GNSS session is active (so we do not disrupt
	# a running screen session), then retry once before backing off.
	if ! pidof gkiw-gnss-screen >/dev/null 2>&1; then
		if [ -x "$QMICLI" ]; then
			"$QMICLI" -d qrtr://0 --loc-delete-assistance-data >/dev/null 2>&1
			inject_time
		fi
		if [ -x "$XTRA" ] && try_servers; then
			report_validity
			: > "$READY"
			sleep 21600
			continue
		fi
	fi

	log "AGPS setup not complete, retrying"
	sleep 30
done

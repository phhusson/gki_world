#!/bin/busybox sh
# Fetch NTP time and inject UTC + XTRA3 (xtra3grcej.bin) into QMI_LOC on olson.
#
# Writes:
#   /run/gkiw-agps-status  (human-readable one-line status for gkiw-gnss-field)
#   /run/gkiw-agps-ready   (marker once UTC + XTRA3 succeeded)

PATH=/bin:/sbin:/usr/bin:/usr/sbin
export PATH

NTP=/bin/gkiw-ntp
XTRA=/bin/gkiw-gnss-xtra-raw
READY=/run/gkiw-agps-ready
STATUS=/run/gkiw-agps-status
TMP=/tmp/xtra3grcej.bin

mkdir -p /run /tmp

log() {
	echo "gkiw-agps: $*"
}

set_status() {
	echo "$*" > "$STATUS"
}

download_xtra() {
	url=$1
	rm -f "$TMP"
	/bin/busybox wget -q -T 20 -O "$TMP" "$url" 2>/dev/null || return 1
	[ -s "$TMP" ] || return 1
	size=$(wc -c < "$TMP" 2>/dev/null)
	[ "${size:-0}" -ge 1024 ] || return 1
	[ "${size:-0}" -le 131072 ] || return 1
	return 0
}

try_servers() {
	for url in \
		http://path1.xtracloud.net/xtra3grcej.bin \
		http://path2.xtracloud.net/xtra3grcej.bin \
		http://path3.xtracloud.net/xtra3grcej.bin
	do
		if ! download_xtra "$url"; then
			log "download failed: $url"
			continue
		fi
		size=$(wc -c < "$TMP")
		log "downloaded $url ($size bytes)"
		if "$XTRA" inject "$TMP"; then
			val=$("$XTRA" validity 2>&1 | head -n1)
			log "injected XTRA from $url ($val)"
			set_status "NTP_OK XTRA_OK(${size}B)"
			return 0
		fi
		log "XTRA rejected: $url"
	done
	return 1
}

set_status "WAIT_NET"
while true; do
	if [ ! -x "$NTP" ] || ! "$NTP" -t 2 >/dev/null 2>&1; then
		set_status "WAIT_NTP"
		sleep 4
		continue
	fi

	if [ -x "$XTRA" ] && "$XTRA" time >/dev/null 2>&1; then
		log "injected UTC time into QMI_LOC"
	else
		log "UTC time injection failed"
		set_status "NTP_OK TIME_ERR"
		sleep 10
		continue
	fi

	if try_servers; then
		: > "$READY"
		sleep 21600
		continue
	fi

	set_status "NTP_OK XTRA_ERR"
	sleep 30
done

#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
#
# Bring the modem Q6 online and scan for networks (MCC/MNC).
#
# Run after gkiw-modem-up (the board boot hook starts the modem
# automatically).  The QMI control service is on QRTR node 0.  Without a SIM
# the modem still performs a full PLMN scan; it can take up to a minute, so
# keep the gkiw host heartbeat running.

set -u

QMI=${QMI:-/usr/bin/qmicli}
DEV=${QMI_DEV:-qrtr://0}

# Wait for the modem's DMS service (the QMI services appear a few seconds
# after the remoteproc is up).
i=0
while [ "$i" -lt 30 ]; do
	"$QMI" -d "$DEV" --dms-get-operating-mode >/dev/null 2>&1 && break
	i=$((i + 1))
	sleep 1
done

# A freshly booted Q6 reports "shutting-down"; make it online before scanning.
"$QMI" -d "$DEV" --dms-set-operating-mode=online || true
sleep 3

exec "$QMI" -d "$DEV" --nas-network-scan

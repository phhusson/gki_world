#!/bin/sh
# Stamp the watchdog heartbeat file read by watchdog_daemon() in init.c.
# The host holder runs this every 1-2s via `adb exec-out /bin/pet-wdt`;
# the phone pets its watchdog only while stamps keep arriving.
date +%s > /gkiw-heartbeat 2>/dev/null || touch /gkiw-heartbeat

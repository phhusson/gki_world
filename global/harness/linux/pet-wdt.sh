#!/bin/sh
# Stamp the watchdog heartbeat file read by watchdog_daemon() in init.c.
# The host holder runs this every 10s via `adb exec-out pet-wdt`; the
# phone pets its PMIC watchdog only while stamps keep arriving.
date +%s > /gkiw-heartbeat 2>/dev/null || touch /gkiw-heartbeat

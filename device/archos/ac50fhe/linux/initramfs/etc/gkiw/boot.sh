#!/bin/sh
# Archos 50f Helium boot hook: route the loudspeaker at -20 dB.
#
# The digital gain control has 1 dB steps with 0 dB at value 84, so 64 is
# -20 dB.  RX3 MIX1 INP1 = 3 selects I2S RX1 as the source.

# EM3071x light/proximity sensor is an out-of-tree module.
[ -e /lib/modules/em3071x.ko ] && insmod /lib/modules/em3071x.ko

# Bring up the WCNSS (WiFi + Bluetooth).  It is marked qcom,no-auto-boot in
# the DT: auto-booting it during the deferred-probe storm hangs the boot in
# wait_for_device_probe, while starting it here completes in ~1.5 s.
(
	i=0
	while [ "$i" -lt 300 ]; do
		for r in /sys/class/remoteproc/remoteproc*; do
			[ -e "$r/name" ] || continue
			if [ "$(cat "$r/name")" = "a204000.remoteproc" ]; then
				echo start > "$r/state"
				exit 0
			fi
		done
		sleep 0.1
		i=$((i + 1))
	done
) &

# Bring up the modem Q6 (rmtfs serves its EFS).  The QMI services appear a
# few seconds later; gkiw-modem-scan brings the modem online and scans.
[ -x /bin/gkiw-modem-up ] && /bin/gkiw-modem-up

# Battery protection daemon (backlight off below 30%, restore at 60%).
[ -x /etc/gkiw/power.sh ] && /etc/gkiw/power.sh >/dev/null 2>&1 &

i=0
while [ ! -e /dev/snd/pcmC0D0p ] && [ "$i" -lt 50 ]; do
	sleep 0.2
	i=$((i + 1))
done
[ -e /dev/snd/pcmC0D0p ] || exit 0

/bin/gkiw-amixer set "RX3 Digital Volume" 64
/bin/gkiw-amixer set "SPK DAC Switch" 1
/bin/gkiw-amixer set "RX3 MIX1 INP1" 3

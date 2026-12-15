#!/bin/sh
# Archos 50f Helium boot hook: audio routing and board setup.

# EM3071x light/proximity sensor is an out-of-tree module.
[ -e /lib/modules/em3071x.ko ] && insmod /lib/modules/em3071x.ko

# Wireless adb: separate listener process (idle unless /etc/gkiw/adb-tcp or
# `adb tcpip PORT` enables a port), independent from the USB FunctionFS adbd.
if [ -x /bin/gkiw-adbd ]; then
	(
		while true; do
			/bin/gkiw-adbd --tcp >> /tmp/adbd-tcp.log 2>&1
			sleep 1
		done
	) &
fi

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
# Q6's audio service clears the LPASS PCNOC mport clock gate and resets the
# LPASS digital codec registers while booting: lpass-cpu re-asserts the
# clock on stream start, and we wait for Q6 to finish before applying the
# mixer settings below (otherwise they are wiped while Q6 boots).
[ -x /bin/gkiw-modem-up ] && /bin/gkiw-modem-up

i=0
while [ "$i" -lt 100 ]; do
	[ "$(cat /sys/class/remoteproc/remoteproc0/state 2>/dev/null)" = "running" ] && break
	sleep 0.1
	i=$((i + 1))
done
# Let the Q6 audio firmware finish its codec reset after remoteproc start.
sleep 2

# Battery protection daemon (backlight off below 30%, restore at 60%).
[ -x /etc/gkiw/power.sh ] && /etc/gkiw/power.sh >/dev/null 2>&1 &

i=0
while [ ! -e /dev/snd/pcmC0D0p ] && [ "$i" -lt 50 ]; do
	sleep 0.2
	i=$((i + 1))
done
[ -e /dev/snd/pcmC0D0p ] || exit 0

AMIXER=/bin/gkiw-amixer

# Digital gain has 1 dB steps with 0 dB at 84, so 64 is -20 dB.
$AMIXER set "RX1 Digital Volume" 64
$AMIXER set "RX2 Digital Volume" 64
$AMIXER set "RX3 Digital Volume" 64

# Speaker: PMIC class-D amp on the RX3 chain, fed from I2S RX1.
# Capture uses the handset mic: AMIC1 -> ADC1 -> DEC1.
route_speaker() {
	$AMIXER set "SPK DAC Switch" 0
	$AMIXER set "RX3 MIX1 INP1" 0
	$AMIXER set "HPHL" 0
	$AMIXER set "HPHR" 0
	$AMIXER set "RX1 MIX1 INP1" 0
	$AMIXER set "RX2 MIX1 INP1" 0
	$AMIXER set "RDAC2 MUX" 0
	$AMIXER set "SPK DAC Switch" 1
	$AMIXER set "RX3 MIX1 INP1" 3
	$AMIXER set "ADC1 Volume" 1
	$AMIXER set "DEC1 MUX" 1
}

# Headphones: stereo HPHL/HPHR PA via RX1 (left) and RX2 (right) chains.
# HPHL/HPHR enum: 0 = ZERO, 1 = Switch; RDAC2 MUX enum: 0 = RX1, 1 = RX2.
# Headset mic: AMIC2 -> ADC2 (INP2) -> DEC1 (MIC BIAS Internal2 is routed
# to AMIC2 in the board DTS).
route_headphones() {
	$AMIXER set "SPK DAC Switch" 0
	$AMIXER set "RX3 MIX1 INP1" 0
	$AMIXER set "RX1 MIX1 INP1" 3
	$AMIXER set "RX2 MIX1 INP1" 4
	$AMIXER set "RDAC2 MUX" 1
	$AMIXER set "HPHL" 1
	$AMIXER set "HPHR" 1
	$AMIXER set "ADC2 Volume" 1
	$AMIXER set "ADC2 MUX" 1
	$AMIXER set "DEC1 MUX" 2
}

(
	last=
	while true; do
		if /bin/gkiw-jack -q "Headset Jack"; then
			cur=headphones
		else
			cur=speaker
		fi
		if [ "$cur" != "$last" ]; then
			route_$cur >/dev/null 2>&1
			last=$cur
		fi
		sleep 1
	done
) &

# Bring up cellular data once the modem is registered and audio is configured.
[ -x /bin/gkiw-modem-data-up ] &&
	/bin/gkiw-modem-data-up > /tmp/modem-data.log 2>&1 &

# GNSS time/XTRA assistance for the QMI LOC engine (NTP + AGPS injection).
if [ -x /bin/gkiw-gnss-agps ]; then
	/bin/gkiw-gnss-agps > /tmp/agps.log 2>&1 &
fi

# Optional standalone GNSS monitor for untethered field tests.  Wait briefly
# for the AGPS hook so the first LOC_START already has time and predicted
# orbits; fall back to starting anyway if the network is unavailable.
if [ -e /etc/gkiw/gnss-auto ] && [ -x /bin/gkiw-gnss-screen ]; then
	(
		if [ -x /bin/gkiw-gnss-agps ]; then
			i=0
			while [ ! -e /run/gkiw-agps-ready ] && [ "$i" -lt 150 ]; do
				sleep 0.2
				i=$((i + 1))
			done
		fi
		/bin/gkiw-gnss-screen > /tmp/gnss.log 2>&1
	) &
fi

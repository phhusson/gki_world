#!/bin/sh
# Archos 50f Helium boot hook: audio routing and board setup.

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

# Do NOT auto-start the modem Q6: its apr_audio_svc firmware takes over the
# LPASS audio block at boot, after which direct mainline LPASS playback
# stalls with an ALSA DMA/IRQ timeout until the next reboot.  This unit has
# no SIM.  /bin/gkiw-modem-up is still available manually for experiments
# (starting it breaks audio until reboot).
# [ -x /bin/gkiw-modem-up ] && /bin/gkiw-modem-up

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
}

# Headphones: stereo HPHL/HPHR PA via RX1 (left) and RX2 (right) chains.
# HPHL/HPHR enum: 0 = ZERO, 1 = Switch; RDAC2 MUX enum: 0 = RX1, 1 = RX2.
route_headphones() {
	$AMIXER set "SPK DAC Switch" 0
	$AMIXER set "RX3 MIX1 INP1" 0
	$AMIXER set "RX1 MIX1 INP1" 3
	$AMIXER set "RX2 MIX1 INP1" 4
	$AMIXER set "RDAC2 MUX" 1
	$AMIXER set "HPHL" 1
	$AMIXER set "HPHR" 1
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

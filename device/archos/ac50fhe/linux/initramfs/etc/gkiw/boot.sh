#!/bin/sh
# Archos 50f Helium boot hook: route the loudspeaker at -20 dB.
#
# The digital gain control has 1 dB steps with 0 dB at value 84, so 64 is
# -20 dB.  RX3 MIX1 INP1 = 3 selects I2S RX1 as the source.

# EM3071x light/proximity sensor is an out-of-tree module.
[ -e /lib/modules/em3071x.ko ] && insmod /lib/modules/em3071x.ko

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

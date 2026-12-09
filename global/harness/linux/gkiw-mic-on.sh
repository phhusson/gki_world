#!/bin/sh
# Route the S10e internal digital microphones to the AIF1 capture slots.
#
# The capture path is policy, so the codec leaves the AIF1TX mixers on None
# until userspace selects a source.  The two internal DMICs sit on IN3 and
# IN4; a plugged headset would use IN1 instead.  Run this before gkiw-arec.
set -e

gkiw-amixer set "AIF1TX1 Input 1" IN3L
gkiw-amixer set "AIF1TX2 Input 1" IN4L

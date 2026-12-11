#!/bin/sh
# Device-side logcat: stream the kernel log (or dump it with -d).
# adbd also serves this natively when the host advertises logcat.
case " $* " in
*" -d "*) exec dmesg ;;
*) exec cat /dev/kmsg ;;
esac

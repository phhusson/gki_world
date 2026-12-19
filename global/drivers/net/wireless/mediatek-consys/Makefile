# SPDX-License-Identifier: GPL-2.0-only
# Out-of-tree build:
#   make -C <kernel> ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- M=$(PWD) modules
# Select a single SoC module with WIFI_MOD=mt6739-wifi or WIFI_MOD=mt6765-wifi.

ifneq ($(WIFI_MOD),)
obj-m += $(WIFI_MOD).o
else
obj-m += mt6739-wifi.o mt6765-wifi.o
endif

mt6739-wifi-y := mt6739-wifi-main.o mt6739-wifi-hif.o mt6739-wifi-cfg80211.o
mt6765-wifi-y := mt6765-wifi-main.o

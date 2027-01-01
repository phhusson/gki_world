# SPDX-License-Identifier: GPL-2.0-only
# In-tree build via CONFIG_BATTERY_MT6323, or out-of-tree build:
#   make -C <kernel> ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- M=$(PWD) modules

ifdef CONFIG_BATTERY_MT6323
obj-$(CONFIG_BATTERY_MT6323) += mt6323-battery.o
else
obj-m += mt6323-battery.o
endif

# SPDX-License-Identifier: GPL-2.0-only
# In-tree build via CONFIG_SND_MT8163_AUDIO, or out-of-tree build:
#   make -C <kernel> ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- M=$(PWD) modules

ifdef CONFIG_SND_MT8163_AUDIO
obj-$(CONFIG_SND_MT8163_AUDIO) += mt8163-audio.o
else
obj-m += mt8163-audio.o
endif

# SPDX-License-Identifier: GPL-2.0-only
# In-tree build via CONFIG_VIDEO_MT8163_CAM, or out-of-tree build:
#   make -C <kernel> ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- M=$(PWD) modules

ifdef CONFIG_VIDEO_MT8163_CAM
obj-$(CONFIG_VIDEO_MT8163_CAM) += mt8163-cam.o
else
obj-m += mt8163-cam.o
endif

# SPDX-License-Identifier: GPL-2.0-only
# In-tree build via CONFIG_VIDEO_MEDIATEK_VDEC, or out-of-tree build:
#   make -C <kernel> ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- M=$(PWD) modules

mtk-vdec-y := mtk-vdec-core.o mtk-vdec-h264.o mtk-vdec-hevc.o

ifdef CONFIG_VIDEO_MEDIATEK_VDEC
obj-$(CONFIG_VIDEO_MEDIATEK_VDEC) += mtk-vdec.o
else
obj-m += mtk-vdec.o
endif

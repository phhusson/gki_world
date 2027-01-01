# SPDX-License-Identifier: GPL-2.0-only
# In-tree build via CONFIG_MTK_MT8163_CONSYS, or out-of-tree build:
#   make -C <kernel> ARCH=arm64 CROSS_COMPILE=aarch64-linux-gnu- M=$(PWD) modules

ifdef CONFIG_MTK_MT8163_CONSYS
obj-$(CONFIG_MTK_MT8163_CONSYS) += mt8163-consys.o
else
obj-m += mt8163-consys.o
endif

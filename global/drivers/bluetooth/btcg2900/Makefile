# SPDX-License-Identifier: GPL-2.0-only
ccflags-y += -I$(srctree)/drivers/bluetooth
obj-m += btcg2900.o
btcg2900-y := btcg2900_core.o
btcg2900-$(CONFIG_VIDEO_DEV) += btcg2900_radio.o

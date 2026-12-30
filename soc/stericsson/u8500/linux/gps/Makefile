# SPDX-License-Identifier: GPL-2.0-only
CROSS_COMPILE ?= arm-linux-gnueabihf-
CC := $(CROSS_COMPILE)gcc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
LDFLAGS ?= -static
LDLIBS := -lm

PVT_DIR   := ../../../../global/tools/gnss
UGNSS_DIR := ../../../../global/drivers/gnss/ugnss

all: cg2900-gnss cg2900-gnss-ctl

cg2900-gnss: cg2900-gnss.c $(PVT_DIR)/gkiw_gnss_pvt.c $(PVT_DIR)/gkiw_gnss_pvt.h $(UGNSS_DIR)/ugnss.h
	$(CC) $(CFLAGS) -I$(PVT_DIR) -I$(UGNSS_DIR) $(LDFLAGS) -o $@ $< $(PVT_DIR)/gkiw_gnss_pvt.c $(LDLIBS)

cg2900-gnss-ctl: cg2900-gnss-ctl.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

clean:
	rm -f cg2900-gnss cg2900-gnss-ctl

.PHONY: all clean

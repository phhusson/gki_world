CROSS_COMPILE ?= aarch64-linux-gnu-
CC := $(CROSS_COMPILE)gcc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
LDFLAGS ?= -static
LDLIBS := -lm
PVT_DIR := ../../../../global/tools/gnss

all: mtk-gnss mtk-gnss-screen extract-dsp-fw

mtk-gnss: mtk-gnss.c $(PVT_DIR)/gkiw_gnss_pvt.c $(PVT_DIR)/gkiw_gnss_pvt.h
	$(CC) $(CFLAGS) -I$(PVT_DIR) $(LDFLAGS) -o $@ $< $(PVT_DIR)/gkiw_gnss_pvt.c $(LDLIBS)

mtk-gnss-screen: mtk-gnss-screen.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

extract-dsp-fw: extract-dsp-fw.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $<

clean:
	rm -f mtk-gnss mtk-gnss-screen extract-dsp-fw

.PHONY: all clean

CROSS_COMPILE ?= arm-linux-gnueabihf-
CC := $(CROSS_COMPILE)gcc
HOSTCC ?= gcc
CFLAGS := -O3 -Wall -Wextra

all: modem_sdr modem_sdr_ui

font_atlas.h: gen_font_atlas.py
	python3 gen_font_atlas.py $@

modem_sdr: modem_sdr.c
	$(CC) $(CFLAGS) -static -o $@ $< -lm

modem_sdr_ui: modem_sdr_ui.c font_atlas.h
	$(CC) $(CFLAGS) -static -o $@ $< -lm -lpthread

modem_sdr_host: modem_sdr.c
	$(HOSTCC) $(CFLAGS) -DMODEM_SDR_HOST_ONLY -o $@ $< -lm

clean:
	rm -f modem_sdr modem_sdr_ui modem_sdr_host

.PHONY: all clean

CROSS_COMPILE ?= aarch64-linux-gnu-
CC = $(CROSS_COMPILE)gcc
CFLAGS ?= -O2 -Wall -Wextra -static

all: modem_ctl

modem_ctl: modem_ctl.c
	$(CC) $(CFLAGS) -o $@ $<

clean:
	rm -f modem_ctl

.PHONY: all clean

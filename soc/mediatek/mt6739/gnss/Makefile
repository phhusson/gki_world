CROSS_COMPILE ?= aarch64-linux-gnu-
CC := $(CROSS_COMPILE)gcc
CFLAGS ?= -O2 -Wall -Wextra -std=gnu11
LDFLAGS ?= -static
LDLIBS := -lm

all: mtk-gnss mtk-gnss-screen

mtk-gnss: mtk-gnss.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

mtk-gnss-screen: mtk-gnss-screen.c
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $< $(LDLIBS)

clean:
	rm -f mtk-gnss mtk-gnss-screen

.PHONY: all clean

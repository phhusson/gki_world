CROSS_COMPILE ?= aarch64-linux-gnu-
CC := $(CROSS_COMPILE)gcc
CFLAGS := -O2 -Wall -Wextra -static

all: qi_tx

qi_tx: qi_tx.c
	$(CC) $(CFLAGS) $< -o $@

clean:
	rm -f qi_tx

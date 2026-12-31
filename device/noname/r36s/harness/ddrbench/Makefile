# SPDX-License-Identifier: GPL-2.0-only
CROSS_COMPILE ?= aarch64-linux-gnu-
CC := $(CROSS_COMPILE)gcc
OBJCOPY := $(CROSS_COMPILE)objcopy

CFLAGS := -ffreestanding -fno-pic -fno-pie -nostdlib -O2 -mgeneral-regs-only -Wall -Wextra

all: ddrbench.bin

ddrbench.elf: ddrbench.ld start.S ddrbench.c
	$(CC) $(CFLAGS) -T ddrbench.ld start.S ddrbench.c -o $@

ddrbench.bin: ddrbench.elf
	$(OBJCOPY) -O binary $< $@

clean:
	rm -f ddrbench.elf ddrbench.bin

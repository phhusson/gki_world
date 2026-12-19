CROSS_COMPILE ?= aarch64-linux-gnu-
CC = $(CROSS_COMPILE)gcc
KDIR ?= $(CURDIR)/../../../../../.bootloader/linux-exynos9820
CFLAGS = -O2 -Wall -Wextra -static -idirafter $(KDIR)/include/uapi

all: npu_bench

npu_bench: exynos_npu_lib.c npu_bench.c exynos_npu_lib.h
	$(CC) $(CFLAGS) exynos_npu_lib.c npu_bench.c -o $@

clean:
	rm -f npu_bench

.PHONY: all clean

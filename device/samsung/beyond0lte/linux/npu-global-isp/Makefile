CC := aarch64-linux-gnu-gcc
CFLAGS = -O2 -Wall -Wextra -static -idirafter ../../../../../.bootloader/linux-exynos9820/include/uapi

all: npu_global_isp

npu_global_isp: npu_global_isp.c
	$(CC) $(CFLAGS) $< -o $@ -lm

clean:
	rm -f npu_global_isp

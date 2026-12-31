CROSS_COMPILE ?= arm-linux-gnueabihf-
CC := $(CROSS_COMPILE)gcc
OBJCOPY := $(CROSS_COMPILE)objcopy

CFLAGS := -mcpu=arm926ej-s -marm -mthumb-interwork -Os -Wall -Wextra \
          -ffreestanding -nostdlib -fno-tree-loop-distribute-patterns
LDFLAGS := -T sweep_fw.ld -Wl,--build-id=none

.PHONY: all ste0 clean

all: sweep_fw.bin

sweep_fw.elf: sweep_fw.c sweep_fw.ld
	$(CC) $(CFLAGS) $(LDFLAGS) sweep_fw.c -o $@

sweep_fw.bin: sweep_fw.elf
	$(OBJCOPY) -O binary $< $@

# Example: make ste0 WSM=/path/to/wsm_22.bin SDD=/path/to/sdd_22.bin
ste0: sweep_fw.bin
	@test -n "$(WSM)" -a -n "$(SDD)" || { echo "Usage: make ste0 WSM=/path/to/wsm_22.bin SDD=/path/to/sdd_22.bin"; exit 1; }
	python3 mk_ste0.py --wsm "$(WSM)" --sdd "$(SDD)" --code sweep_fw.bin -o cw1200_sweep.ste0

clean:
	rm -f sweep_fw.elf sweep_fw.bin cw1200_sweep.ste0

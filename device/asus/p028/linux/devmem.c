// SPDX-License-Identifier: GPL-2.0-only
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	uint64_t addr;
	int width = 32, fd, do_write = 0;
	uint32_t val = 0;
	void *p;
	char *base;

	if (argc < 2) {
		fprintf(stderr, "usage: %s <addr> [8|16|32] [val]\n", argv[0]);
		return 1;
	}
	addr = strtoull(argv[1], NULL, 0);
	if (argc >= 3)
		width = atoi(argv[2]);
	if (argc >= 4) {
		val = (uint32_t)strtoul(argv[3], NULL, 0);
		do_write = 1;
	}

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		perror("open /dev/mem");
		return 1;
	}
	p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
		 fd, addr & ~4095ULL);
	if (p == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	base = (char *)p + (addr & 4095ULL);

	switch (width) {
	case 8:
		if (do_write)
			*(volatile uint8_t *)base = (uint8_t)val;
		printf("0x%02x\n", *(volatile uint8_t *)base);
		break;
	case 16:
		if (do_write)
			*(volatile uint16_t *)base = (uint16_t)val;
		printf("0x%04x\n", *(volatile uint16_t *)base);
		break;
	case 32:
	default:
		if (do_write)
			*(volatile uint32_t *)base = val;
		printf("0x%08x\n", *(volatile uint32_t *)base);
		break;
	}
	return 0;
}

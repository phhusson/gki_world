// SPDX-License-Identifier: GPL-2.0-only
/*
 * Dump a physical MMIO window to stdout, four 32-bit registers per line.
 *
 *   gkiw-memdump <base> <size>
 *
 * Values may be decimal or 0x-prefixed.  Used by the bring-up initramfs to
 * snapshot hardware state left running by the bootloader (display pipeline,
 * audio blocks) before any gkiw driver reprograms it.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>

int main(int argc, char **argv)
{
	unsigned long base, size, page, off;
	long page_size = sysconf(_SC_PAGESIZE);
	volatile uint32_t *p;
	int fd, i;

	if (argc != 3) {
		fprintf(stderr, "usage: %s <base> <size>\n", argv[0]);
		return 2;
	}

	base = strtoul(argv[1], NULL, 0);
	size = strtoul(argv[2], NULL, 0);
	if (!size)
		return 2;

	page = base & ~((unsigned long)page_size - 1);
	off = base - page;

	fd = open("/dev/mem", O_RDONLY | O_SYNC);
	if (fd < 0) {
		fprintf(stderr, "open /dev/mem: %s\n", strerror(errno));
		return 1;
	}

	p = mmap(NULL, size + off, PROT_READ, MAP_SHARED, fd, page);
	if (p == MAP_FAILED) {
		fprintf(stderr, "mmap: %s\n", strerror(errno));
		return 1;
	}
	p = (volatile uint32_t *)((char *)p + off);

	for (i = 0; i < (int)(size / 4); i += 4)
		printf("%08lx: %08x %08x %08x %08x\n",
		       base + (unsigned long)i * 4,
		       p[i], p[i + 1], p[i + 2], p[i + 3]);

	munmap((void *)p - off, size + off);
	close(fd);
	return 0;
}

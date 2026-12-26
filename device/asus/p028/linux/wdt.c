// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal MT8163 TOPRGU helper for host-petted watchdog over adb.
 *   pet          kick TOPRGU (0x10007008 <- 0x1971)
 *   wdt-reboot   immediate SWRST (0x10007014 <- 0x1209)
 */

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MTK_WDT_BASE	0x10007000UL
#define MTK_WDT_RESTART	0x08
#define MTK_WDT_SWRST	0x14

int main(int argc, char **argv)
{
	int reboot = (argc > 0 && strstr(argv[0], "reboot")) ||
		     (argc > 1 && !strcmp(argv[1], "reboot"));
	int fd = open("/dev/mem", O_RDWR | O_SYNC);
	volatile uint32_t *wdt;

	if (fd < 0) {
		perror("/dev/mem");
		return 1;
	}
	wdt = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
		   fd, MTK_WDT_BASE);
	if (wdt == MAP_FAILED) {
		perror("mmap");
		close(fd);
		return 1;
	}
	if (reboot)
		wdt[MTK_WDT_SWRST / 4] = 0x1209U;
	else
		wdt[MTK_WDT_RESTART / 4] = 0x1971U;
	munmap((void *)wdt, 4096);
	close(fd);
	return 0;
}

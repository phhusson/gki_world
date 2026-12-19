// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal mainline bringup init.
 *
 * Proves userspace was reached, reports the USB UDC state, and runs a tiny
 * command console on the gadget serial port (/dev/ttyGS0).
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <stdlib.h>


/* Minimal i2c-dev ABI (avoids pulling non-uapi headers). */
#define I2C_RDWR	0x0707
#define I2C_M_RD	0x0001
struct i2c_msg {
	unsigned short addr;
	unsigned short flags;
	unsigned short len;
	unsigned char *buf;
};
struct i2c_rdwr_ioctl_data {
	struct i2c_msg *msgs;
	unsigned int nmsgs;
};

static int kmsg = -1;
static int tty = -1;

static void klog(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0 && kmsg >= 0)
		write(kmsg, buf, n);
}

static void tty_write_all(const char *s, size_t len)
{
	while (len && tty >= 0) {
		ssize_t n = write(tty, s, len);

		if (n > 0) {
			s += n;
			len -= n;
		} else if (errno == EAGAIN || errno == EINTR) {
			usleep(1000);
		} else {
			break;
		}
	}
}

static void tty_puts(const char *s)
{
	if (tty >= 0)
		tty_write_all(s, strlen(s));
}

static void tty_printf(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n > 0 && tty >= 0)
		write(tty, buf, n);
}

static void cat_to_tty(const char *path)
{
	char buf[768];
	int fd, n;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0) {
		tty_printf("%s: empty\r\n", path);
		return;
	}
	buf[n] = '\0';
	tty_printf("%s: %s\r\n", path, buf);
}

static void list_to_tty(const char *path)
{
	DIR *d = opendir(path);
	struct dirent *de;

	if (!d) {
		tty_printf("opendir %s: %d\r\n", path, errno);
		return;
	}
	tty_printf("%s:\r\n", path);
	while ((de = readdir(d))) {
		if (de->d_name[0] == '.')
			continue;
		tty_printf("  %s\r\n", de->d_name);
	}
	closedir(d);
}

extern int sndtest_run(const char *mode);

static void run_sndtest(const char *mode)
{
	/* Keep the initramfs small: the ALSA test is linked into init rather
	 * than shipped as a second static (and therefore large) executable. */
	dup2(tty, STDOUT_FILENO);
	dup2(tty, STDERR_FILENO);
	sndtest_run(mode);
}

static void stream_to_tty(const char *path)
{
	char buf[4096];
	ssize_t n;
	int fd = open(path, O_RDONLY);

	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		tty_write_all(buf, n);
	close(fd);
}

static void pstore_to_tty(void)
{
	static const char *const path = "/sys/fs/pstore/console-ramoops-0";
	char buf[4096];

	list_to_tty("/sys/fs/pstore");
	ssize_t n;
	off_t size, off;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	size = lseek(fd, 0, SEEK_END);
	off = size > 32768 ? size - 32768 : 0;
	lseek(fd, off, SEEK_SET);
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		tty_write_all(buf, n);
	close(fd);
}

static void dmesg_to_tty(void)
{
	static char buf[1 << 20];
	int n, off;

	klog("gkiw: dmesg marker\n");
	n = klogctl(3 /* SYSLOG_ACTION_READ_ALL */, buf, sizeof(buf));
	if (n <= 0) {
		tty_printf("klogctl: %d\r\n", n);
		return;
	}
	tty_printf("dmesg bytes: %d\r\n", n);
	/* The interesting ASoC errors are at the tail. */
	off = n > 65536 ? n - 65536 : 0;
	tty_write_all(buf + off, n - off);
}


static void i2c_scan(void)
{
	char path[32];
	int bus, addr, fd;

	for (bus = 0; bus < 16; bus++) {
		snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		tty_printf("i2c-%d:", bus);
		for (addr = 0x03; addr <= 0x77; addr++) {
			struct i2c_msg msg = {
				.addr = addr, .flags = 0, .len = 0,
			};
			struct i2c_rdwr_ioctl_data args = {
				.msgs = &msg, .nmsgs = 1,
			};

			if (ioctl(fd, I2C_RDWR, &args) == 0)
				tty_printf(" %02x", addr);
		}
		tty_puts("\r\n");
		close(fd);
	}
}


static void i2c_read_probe(void)
{
	static const int addrs[] = { 0x6b };
	char path[32];
	int bus, i, fd;

	for (bus = 0; bus < 16; bus++) {
		snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
		fd = open(path, O_RDWR);
		if (fd < 0)
			continue;
		tty_printf("i2c-%d:", bus);
		for (i = 0; i < (int)(sizeof(addrs) / sizeof(addrs[0])); i++) {
			unsigned char reg = 0x00, val = 0;
			struct i2c_msg msgs[2] = {
				{ .addr = addrs[i], .flags = 0, .len = 1,
				  .buf = &reg },
				{ .addr = addrs[i], .flags = I2C_M_RD, .len = 1,
				  .buf = &val },
			};
			struct i2c_rdwr_ioctl_data args = {
				.msgs = msgs, .nmsgs = 2,
			};

			errno = 0;
			if (ioctl(fd, I2C_RDWR, &args) == 2)
				tty_printf(" %02x=%02x", addrs[i], val);
			else
				tty_printf(" %02x=err%d", addrs[i], errno);
		}
		tty_puts("\r\n");
		close(fd);
	}
}


static void pinmux_to_tty(void)
{
	static const int want[] = { 48, 49, 50, 51, 153, 161, 162 };
	char line[256];
	FILE *f;
	int i, pin, n;

	static const char *const paths[] = {
		"/sys/kernel/debug/pinctrl/10005000.pinctrl-pinctrl_paris/pinmux-pins",
		"/sys/kernel/debug/pinctrl/1000b000.pinctrl/pinmux-pins",
		"/sys/kernel/debug/pinctrl/pinctrl-mt6765/pinmux-pins",
	};
	int pi;

	f = NULL;
	for (pi = 0; pi < (int)(sizeof(paths) / sizeof(paths[0])); pi++) {
		f = fopen(paths[pi], "r");
		if (f)
			break;
	}
	if (!f) {
		tty_printf("pinmux: %d\r\n", errno);
		list_to_tty("/sys/kernel/debug/pinctrl");
		return;
	}
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "pin %d", &pin) != 1)
			continue;
		for (i = 0; i < (int)(sizeof(want) / sizeof(want[0])); i++) {
			if (pin == want[i]) {
				n = strlen(line);
				tty_write_all(line, n);
				break;
			}
		}
	}
	fclose(f);
}


static unsigned int le32(const unsigned char *p)
{
	return p[0] | (p[1] << 8) | (p[2] << 16) | ((unsigned int)p[3] << 24);
}

static volatile unsigned char *phys_map(unsigned long long phys, size_t size)
{
	void *p;
	int fd = open("/dev/mem", O_RDWR);

	if (fd < 0)
		return NULL;
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)phys);
	close(fd);
	return p == MAP_FAILED ? NULL : (volatile unsigned char *)p;
}

#define MR(p, off) (*(volatile unsigned int *)((volatile unsigned char *)(p) + (off)))

static int md_poll_bit(volatile unsigned char *p, unsigned int off,
		       unsigned int mask, unsigned int want, int ms)
{
	int i;

	for (i = 0; i < ms; i++) {
		if ((MR(p, off) & mask) == want)
			return 0;
		usleep(1000);
	}
	return -1;
}

/*
 * Stage-1 modem bring-up: power on the MD1 MTCMOS domain, release the
 * AP<->MD bus protection and initialise the MD PLL.  This mirrors
 * vendor clk-mt6765-pg.c / md_sys1_platform.c.  Everything is timeout
 * guarded so a failure leaves the AP alive for the watchdog.
 */
static void md_gates_on(void)
{
	volatile unsigned char *infra = phys_map(0x10001000, 0x1000);

	if (!infra)
		return;
	/* Only the CLDMA/MCU bus clocks; leave the CCIF AP gate alone so
	 * the AP's direct SRAM window keeps working.
	 */
	/* setclr semantics: CLR registers enable (SET disables);
	 * 0xa8=IFR4_CLR bit3 CLDMA bclk, 0xc4=IFR5_CLR bit17 MCU PM. */
	MR(infra, 0xa8) = (1u << 3);
	MR(infra, 0xc4) = (1u << 17);
}

static int md_power_on(void)
{
	volatile unsigned char *spm = phys_map(0x10006000, 0x1000);
	volatile unsigned char *infra = phys_map(0x10001000, 0x1000);
	volatile unsigned char *top = phys_map(0x10000000, 0x100);
	volatile unsigned char *apmix = phys_map(0x1000c000, 0x100);
	volatile unsigned char *pll = phys_map(0x20140000, 0x1000);
	volatile unsigned char *clksw = phys_map(0x20150000, 0x1000);
	volatile unsigned char *stats = phys_map(0x1020e000, 0x1000);
	volatile unsigned char *mdreg = phys_map(0x20000000, 0x1000);
	volatile unsigned char *rgu = phys_map(0x200f0000, 0x1000);
	unsigned int v;
	int i;

	if (!spm || !infra || !top || !apmix || !pll || !clksw || !mdreg || !rgu) {
		tty_puts("mdpower: mmap failed\r\n");
		return -1;
	}

	/* Vendor enables the CCIF/CLDMA gates before MTCMOS power-on. */
	md_gates_on();

	tty_printf("mdpower: before status=%#x/%#x pwrcon=%#x\r\n",
		   MR(spm, 0x180), MR(spm, 0x184), MR(spm, 0x320));

	/* Release the AP->MD AXI bus protection (MD1_sys_prepare_op). */
	MR(infra, 0x2a4) = 0x18u;	/* clear PROTECTEN step2_0 */
	MR(infra, 0x2ac) = 0x40u;	/* clear PROTECTEN_1 step2_1 */
	MR(infra, 0x2a4) = 0x80u;	/* clear PROTECTEN step1_0 */
	tty_printf("mdpower: bus prot sta=%#x/%#x\r\n",
		   MR(infra, 0x228), MR(infra, 0x258));

	/* MD1 MTCMOS power-on sequence (clk-mt6765-pg.c). */
	v = MR(spm, 0x320);
	MR(spm, 0x320) = v & ~0x1u;		/* RST_B = 0 */
	MR(spm, 0x320) = MR(spm, 0x320) | 0x4u | 0x8u;	/* ON, ON_2ND */
	if (md_poll_bit(spm, 0x180, 0x1, 0x1, 1000) ||
	    md_poll_bit(spm, 0x184, 0x1, 0x1, 1000)) {
		tty_printf("mdpower: MTCMOS ack timeout status=%#x/%#x\r\n",
			   MR(spm, 0x180), MR(spm, 0x184));
		return -1;
	}
	MR(spm, 0x320) = MR(spm, 0x320) & ~(1u << 8);	/* SRAM_PDN = 0 */
	MR(spm, 0x394) = MR(spm, 0x394) | 0x1u;		/* MD_SRAM_ISO_CON */
	MR(spm, 0x320) = MR(spm, 0x320) & ~0x2u;	/* ISO = 0 */
	MR(spm, 0x320) = MR(spm, 0x320) & ~0x10u;	/* CLK_DIS = 0 */
	MR(spm, 0x320) = MR(spm, 0x320) | 0x1u;	/* RST_B = 1 */
	MR(spm, 0x398) = MR(spm, 0x398) & ~0x1u;	/* MD_EXTRA_PWR_CON */
	tty_printf("mdpower: MTCMOS on status=%#x/%#x pwrcon=%#x\r\n",
		   MR(spm, 0x180), MR(spm, 0x184), MR(spm, 0x320));

	/* topclkgen: clear md1 clock mux bits 8/9. */
	v = MR(top, 0) & ~((1u << 8) | (1u << 9));
	MR(top, 0) = v;
	tty_printf("mdpower: topclkgen0=%#x\r\n", MR(top, 0));

	/* AP<->MD bus protection. */
	MR(infra, 0x370) = MR(infra, 0x370) & ~0x1u;
	MR(infra, 0x2a8) = 1u << 6;
	if (md_poll_bit(infra, 0x258, 1u << 6, 1u << 6, 1000))
		tty_printf("mdpower: md2peri prot ack timeout en=%#x rdy=%#x\r\n",
			   MR(infra, 0x250), MR(infra, 0x258));
	MR(infra, 0xf0c) = (MR(infra, 0xf0c) & ~0xffu) | 0x21u;
	tty_printf("mdpower: infra prot en=%#x rdy=%#x srcclkena=%#x dummy=%#x\r\n",
		   MR(infra, 0x250), MR(infra, 0x258), MR(infra, 0xf0c),
		   MR(infra, 0x370));
	tty_printf("mdpower: mdreg boot=%#x gcon0=%#x rgu=%#x pll0=%#x\r\n",
		   MR(mdreg, 0x24), MR(mdreg, 0x450), MR(rgu, 0x100), MR(pll, 0));

	/* MD PLL init (md_sys1_platform.c md1_pll_init). */
	for (i = 0; i < 200; i++) {
		v = MR(pll, 0);
		if (v)
			break;
		usleep(20000);
	}
	tty_printf("mdpower: pll ver=%#x (waited %d)\r\n", MR(pll, 0), i);
	if (!MR(pll, 0)) {
		tty_printf("mdpower: PLL did not come out of reset; abort\r\n");
		return -1;
	}

	MR(apmix, 0) = MR(apmix, 0) | 0x2u;
	usleep(100);
	MR(pll, 0x4) = 0x02020E88;
	MR(pll, 0x60) = 0x801713B1;
	MR(pll, 0x58) = 0x80171400;
	MR(pll, 0x50) = 0x80229E00;
	MR(pll, 0x48) = 0x80204E00;
	MR(pll, 0x40) = 0x80213C00;
	for (i = 0; i < 2000 && ((MR(pll, 0xC00) >> 14) & 1); i++)
		usleep(10);
	MR(pll, 0x64) = MR(pll, 0x64) & ~0x80u;
	MR(pll, 0x104) = 0x04C43100;
	MR(pll, 0x10) = 0x00100010;
	for (i = 0; i < 500; i++) {
		if (MR(pll, 0x10) == 0x00100010)
			break;
		usleep(20000);
	}
	tty_printf("mdpower: pll ctrl=%#x (i=%d)\r\n", MR(pll, 0x10), i);
	for (i = 0; i < 500; i++) {
		if ((MR(clksw, 0x84) & 0x8000u) == 0x8000u)
			break;
		usleep(20000);
	}
	tty_printf("mdpower: clksw84=%#x (i=%d)\r\n", MR(clksw, 0x84), i);

	MR(clksw, 0x24) = MR(clksw, 0x24) | 0x3u;
	MR(clksw, 0x24) = MR(clksw, 0x24) | 0x58103FCu;
	MR(clksw, 0x28) = MR(clksw, 0x28) | 0x10u;
	MR(clksw, 0x20) = 0x1u;
	MR(pll, 0x314) = 0xFFFFu;
	MR(pll, 0x318) = 0xFFFFu;
	MR(pll, 0xF00) = 0x62930000u;

	if (stats)
		tty_printf("mdpower: boot stats %#x %#x\r\n",
			   MR(stats, 0x300), MR(stats, 0x304));
	tty_printf("mdpower: done status=%#x/%#x pll=%#x\r\n",
		   MR(spm, 0x180), MR(spm, 0x184), MR(pll, 0xF00));
	return 0;
}

static void mdpower_to_tty(void)
{
	md_power_on();
}

static int md_load_region(int fd, unsigned long long phys,
			  unsigned long long src, unsigned long long len)
{
	static unsigned char buf[1 << 20];
	unsigned long long base = phys & ~0xfffull;
	unsigned long long delta = phys - base;
	volatile unsigned char *p = phys_map(base, delta + len);
	unsigned long long off;

	if (!p) {
		tty_printf("mdboot: map %#llx (%#llx) failed\r\n", phys, len);
		return -1;
	}
	for (off = 0; off < len; off += sizeof(buf)) {
		size_t want = sizeof(buf);
		ssize_t n;

		if (want > len - off)
			want = len - off;
		n = pread(fd, buf, want, src + off);
		if (n <= 0) {
			tty_printf("mdboot: pread %#llx failed %d\r\n",
				   src + off, (int)n);
			return -1;
		}
		memcpy((void *)((volatile unsigned char *)p + delta + off),
		       buf, n);
	}
	munmap((void *)p, delta + len);
	return 0;
}

static int md_boot_layout;

static void mdboot_to_tty(void)
{
	static unsigned char hdr[0x200];
	volatile unsigned char *mdreg, *stats, *ccif;
	volatile unsigned char *smem, *infra;
	unsigned int dsize, hsz, mdsize, dsp_off, dsp_size;
	unsigned long long rom_src, rom_len, md_src, md_off = 0x1700000ull;
	int fd, i;

	mdreg = phys_map(0x20000000, 0x1000);
	stats = phys_map(0x1020e000, 0x1000);
	ccif = phys_map(0x10209000, 0x1000);
	infra = phys_map(0x10001000, 0x1000);
	smem = phys_map(0x78000000, 0x170000);
	fd = open("/dev/mmcblk0p22", O_RDONLY);
	if (!mdreg || !stats || !ccif || !infra || fd < 0) {
		tty_puts("mdboot: map/open failed\r\n");
		return;
	}

	/* Clear the CCIF SRAM and publish the smem handshake.
	 * Do NOT reset the CLDMA/CCIF here: on this unit the reset bit leaves
	 * the SRAM window dead, so the magic would never land.
	 */
	for (i = 0; i < 128; i++)
		MR(ccif, 0x100 + i * 4) = 0;
	/* magic "nbt r" / md-view smem addr / size at the SRAM tail */
	MR(ccif, 0x100) = 0xdeadbeefu;	/* SRAM access test */
	MR(ccif, 0x2f4) = 0x7274626eu;
	MR(ccif, 0x2f8) = 0x40000800u;
	MR(ccif, 0x2fc) = 0x00002800u;
	tty_printf("mdboot: ccif test=%#x tail=%#x/%#x/%#x con=%#x\r\n",
		   MR(ccif, 0x100), MR(ccif, 0x2f4), MR(ccif, 0x2f8),
		   MR(ccif, 0x2fc), MR(ccif, 0x0));

	/* Power MD1 only after the CCIF handshake is published: the MD1
	 * power-on resets/locks the CCIF SRAM on this unit.
	 */
	if (md_power_on()) {
		tty_puts("mdboot: power-on failed\r\n");
		return;
	}
	/* Vendor post-access: enable MD->AP and AP->MD again.  Leaving
	 * MD2PERI_PROT set (as the pre-access does) blocks the MD's HS1
	 * packet/IRQ from reaching the AP.
	 */
	MR(infra, 0x2ac) = 1u << 6;	/* clear MD2PERI_PROT */
	MR(infra, 0x2a4) = 1u << 7;	/* clear PERI2MD_PROT */
	tty_printf("mdboot: post-access md2peri en=%#x rdy=%#x\r\n",
		   MR(infra, 0x250), MR(infra, 0x258));

	/* CCIF AP gate left alone -> the SRAM survives the MTCMOS power-on.
	 * Do not touch the downlink header (0x100..): the MD writes HS1 there.
	 */
	tty_printf("mdboot: post-power tail=%#x/%#x/%#x\r\n",
		   MR(ccif, 0x2f4), MR(ccif, 0x2f8), MR(ccif, 0x2fc));

	if (pread(fd, hdr, sizeof(hdr), 4) != (ssize_t)sizeof(hdr)) {
		tty_puts("mdboot: no section header\r\n");
		return;
	}
	dsize = le32(hdr + 0);
	hsz = le32(hdr + 48);
	rom_src = 4 + hsz;
	rom_len = dsize - rom_src;
	tty_printf("mdboot: rom src=%#llx len=%#llx dsize=%#x hdr=%u\r\n",
		   rom_src, rom_len, dsize, hsz);
	if (rom_len > 0x2000000ull) {
		tty_puts("mdboot: rom size looks wrong\r\n");
		return;
	}

	/* Disable the MD watchdog before releasing it. */
	MR((phys_map(0x200f0000, 0x1000)), 0x100) = 0x55000030u;

	/* CHECK_HEADER image starts at the end of the md1rom section. */
	if (pread(fd, hdr, sizeof(hdr), dsize) != (ssize_t)sizeof(hdr)) {
		tty_puts("mdboot: no check header\r\n");
		return;
	}
	mdsize = le32(hdr + 176);
	dsp_off = le32(hdr + 184);
	dsp_size = le32(hdr + 188);
	md_src = (unsigned long long)dsize + 0x200;
	tty_printf("mdboot: layout=%d md src=%#llx len=%u dsp=%#x/%#x\r\n",
		   md_boot_layout, md_src, mdsize, dsp_off, dsp_size);
	if (mdsize == 0 || mdsize > 0x4000000) {
		tty_puts("mdboot: md size looks wrong\r\n");
		return;
	}

	switch (md_boot_layout) {
	case 1:
		if (md_load_region(fd, 0x8e000000ull, md_src, mdsize))
			return;
		if (md_load_region(fd, 0x8e000000ull + 0x10000000ull - rom_len,
				   rom_src, rom_len))
			return;
		break;
	case 2:
		if (md_load_region(fd, 0x8e000000ull, md_src, mdsize))
			return;
		break;
	case 3:
		if (md_load_region(fd, 0x8e000000ull, rom_src, rom_len))
			return;
		break;
	default:
		if (md_load_region(fd, 0x8e000000ull, rom_src, rom_len))
			return;
		if (md_load_region(fd, 0x8e000000ull + md_off, md_src, mdsize))
			return;
		break;
	}
	close(fd);

	tty_printf("mdboot: releasing boot vector (before %#x)\r\n",
		   MR(mdreg, 0x24));
	MR(mdreg, 0x24) = 1u;

	/* Tight poll for the MD's HS1 packet / channel. */
	{
		unsigned int rch = 0, c0 = 0, c1 = 0;
		int hit = 0;

		for (i = 0; i < 1000; i++) {
			rch = MR(ccif, 0x10);
			c0 = MR(ccif, 0x10c);
			c1 = MR(ccif, 0x104);
			if (rch || c0 == 0x5555ffffu) {
				hit = 1;
				break;
			}
			usleep(1000);
		}
		tty_printf("mdboot: fast %d ms hit=%d rch=%#x reserved=%#x data1=%#x\r\n",
			   i, hit, rch, c0, c1);
		MR(ccif, 0x14) = rch & 0xffffu;	/* ack any channel */
	}

	{
		unsigned int lp0 = 0xffffffff, lp1 = 0xffffffff;

		for (i = 0; i < 5; i++) {
			unsigned int s0 = MR(stats, 0x300), s1 = MR(stats, 0x304);
			unsigned int con = MR(ccif, 0x0), busy = MR(ccif, 0x4);
			unsigned int rch = MR(ccif, 0x10);
			unsigned int c0 = MR(ccif, 0x10c), c1 = MR(ccif, 0x110);
			unsigned int m0 = smem ? MR(smem, 0x0) : 0;
			unsigned int m1 = smem ? MR(smem, 0x4) : 0;

			if (s0 != lp0 || s1 != lp1) {
				tty_printf("mdboot: stat=%#x/%#x ccif=%#x/%#x rch=%#x dl=%#x/%#x smem=%#x/%#x\r\n",
					   s0, s1, con, busy, rch, c0, c1, m0, m1);
				lp0 = s0;
				lp1 = s1;
			}
			usleep(200000);
		}
	}
	tty_printf("mdboot: final stat=%#x/%#x ccif=%#x/%#x rch=%#x sram=%#x/%#x\r\n",
		   MR(stats, 0x300), MR(stats, 0x304), MR(ccif, 0x0),
		   MR(ccif, 0x4), MR(ccif, 0x10), MR(ccif, 0x100),
		   MR(ccif, 0x104));
}

static void mdcert_to_tty(void)
{
	static unsigned char hdr[0x200], b[4];
	const char *path = "/dev/mmcblk0p22";
	unsigned long long off = 0x159ed64ull;
	int fd, n = 0;
	unsigned long long p;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	for (p = off; p < off + 0x2000; p++) {
		if (pread(fd, b, 4, p) != 4)
			break;
		if (le32(b) == 0x58881688u)
			break;
	}
	tty_printf("mdcert: first magic @%#llx\r\n", p);
	while (n < 20) {
		unsigned int dsize, maddr, mode, ext, hsz, ver, itype, lend, align;
		char name[33];

		if (pread(fd, b, 4, p) != 4 ||
		    le32(b) != 0x58881688u) {
			tty_printf("mdcert: no magic @%#llx\r\n", p);
			break;
		}
		if (pread(fd, hdr, sizeof(hdr), p + 4) != (ssize_t)sizeof(hdr))
			break;
		dsize = le32(hdr + 0);
		memcpy(name, hdr + 4, 32);
		name[32] = '\0';
		maddr = le32(hdr + 36);
		mode = le32(hdr + 40);
		ext = le32(hdr + 44);
		hsz = le32(hdr + 48);
		ver = le32(hdr + 52);
		itype = le32(hdr + 56);
		lend = le32(hdr + 60);
		align = le32(hdr + 64);
		tty_printf("mdcert[%d] @%#llx %-12s dsize=%#x maddr=%#x mode=%#x hdr=%u v=%u type=%#x align=%#x end=%u ext=%#x\r\n",
			   n, p, name, dsize, maddr, mode, hsz, ver, itype,
			   align, lend, ext);
		if (hsz < 0x50 || hsz > 0x1000 || dsize > 0x4000000)
			break;
		p += 4 + hsz + dsize;
		if (align)
			p += (align - (dsize % align)) % align;
		if (lend)
			break;
		n++;
	}
	close(fd);
}

static void mdbin_to_tty(void)
{
	static const unsigned long long offs[] = { 0x204, 0x159ed64, 0x1fee590 };
	static unsigned char b[32];
	const char *path = "/dev/mmcblk0p22";
	int fd, i, k;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	for (i = 0; i < (int)(sizeof(offs) / sizeof(offs[0])); i++) {
		if (pread(fd, b, sizeof(b), offs[i]) != (ssize_t)sizeof(b)) {
			tty_printf("off %#llx: read fail\r\n", offs[i]);
			continue;
		}
		tty_printf("bin @%#llx:", offs[i]);
		for (k = 0; k < (int)sizeof(b); k++)
			tty_printf(" %02x", b[k]);
		tty_printf(" | ");
		for (k = 0; k < (int)sizeof(b); k++)
			tty_printf("%c", b[k] >= 32 && b[k] < 127 ? b[k] : '.');
		tty_puts("\r\n");
	}
	close(fd);
}

static void mdscan_to_tty(void)
{
	static unsigned char buf[256 * 1024];
	static const char *const marks[] = {
		"CHECK_HEADER", "MT6765_S00", "MT6293_S00", "MOLY.LR12A",
		"cert1", "cert2",
	};
	const char *path = "/dev/mmcblk0p22";
	int fd, found[6] = { 0 };
	unsigned long long off = 0;
	ssize_t n;
	size_t i, m;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	while ((n = pread(fd, buf, sizeof(buf), off)) > 0) {
		for (i = 0; i + 12 <= (size_t)n; i++) {
			for (m = 0; m < sizeof(marks) / sizeof(marks[0]); m++) {
				size_t len = strlen(marks[m]);

				if (found[m] < 3 &&
				    !memcmp(buf + i, marks[m], len)) {
					tty_printf("mark %s @%#llx\r\n",
						   marks[m], off + i);
					found[m]++;
				}
			}
		}
		off += n;
	}
	tty_printf("scan done\r\n");
	close(fd);
}

static void mdconst_to_tty(void)
{
	static const unsigned int consts[] = {
		0x10209000,	/* CCIF AP */
		0x1020a000,	/* CCIF MD */
		0x200f0000,	/* CLDMA AP */
		0x200e0000,	/* CLDMA MD */
		0x1020e300,	/* MD boot stats */
		0x7274626e,	/* md-smem magic */
		0x43434349,	/* AP feature pattern */
		0x5555ffff,	/* MD_INIT_CHK_ID */
		0x54430007,	/* HS1 stage */
		0x53320000,	/* boot trace */
		0x8e000000,	/* md-ram AP view */
		0x40000000,	/* md-ram MD view */
		0x00d35e98,	/* &ICCC in ccci_hs.c rodata */
		0x00d35e70,	/* &"ccci_hs.c" rodata */
		0x00d35ea0,	/* &default feature table */
		0x00135e98,	/* base 0 */
		0x40135e98,	/* base 0x40000000 */
		0x8f35e98,	/* base 0x8e000000 */
		0x0135ea0,	/* base 0, table */
	};
	static unsigned char buf[256 * 1024];
	const char *path = "/dev/mmcblk0p22";
	unsigned long long off = 0, limit = 0x6400000ull;
	int fd, cnt[sizeof(consts) / sizeof(consts[0])] = { 0 };
	ssize_t n;
	size_t i, j;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	while (off < limit && (n = pread(fd, buf, sizeof(buf), off)) > 0) {
		for (i = 0; i + 4 <= (size_t)n; i += 4) {
			unsigned int w;

			memcpy(&w, buf + i, 4);
			for (j = 0; j < sizeof(consts) / sizeof(consts[0]); j++) {
				if (w == consts[j] && cnt[j] < 6) {
					tty_printf("const %#x @%#llx\r\n",
						   consts[j], off + i);
					cnt[j]++;
				}
			}
		}
		off += n;
	}
	tty_puts("mdconst done\r\n");
	close(fd);
}

static void mdstrings_to_tty(void)
{
	static unsigned char buf[65536];
	const char *path = "/dev/mmcblk0p22";
	char str[160];
	unsigned long long off = 0;
	ssize_t n;
	size_t i;
	int slen = 0, fd, printed = 0;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	while ((n = pread(fd, buf, sizeof(buf), off)) > 0) {
		for (i = 0; i < (size_t)n; i++) {
			unsigned char c = buf[i];

			if (c >= 0x20 && c < 0x7f) {
				if (slen < (int)sizeof(str) - 1)
					str[slen++] = c;
			} else {
				if (slen >= 6) {
					str[slen] = '\0';
					tty_printf("%#llx: %s\r\n",
						   off + i - slen, str);
					if (++printed >= 6000)
						break;
				}
				slen = 0;
			}
		}
		if (printed >= 6000)
			break;
		off += n;
	}
	tty_printf("mdstrings done: %d\r\n", printed);
	close(fd);
}

static const char b64tab[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static void mddump_to_tty(const char *args)
{
	const char *path = "/dev/mmcblk0p22";
	static unsigned char buf[4095];	/* multiple of 3 */
	char line[88];
	unsigned long long off, len;
	char *end;
	int fd, n, li = 0, i;

	off = strtoull(args, &end, 16);
	if (end == args) {
		tty_puts("usage: mddump <hex_off> <hex_len>\r\n");
		return;
	}
	while (*end == ' ')
		end++;
	len = strtoull(end, NULL, 16);
	if (!len) {
		tty_puts("mddump: zero length\r\n");
		return;
	}
	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	while (len) {
		size_t want = len < sizeof(buf) ? (size_t)len : sizeof(buf);

		n = pread(fd, buf, want, off);
		if (n <= 0)
			break;
		for (i = 0; i + 2 < n; i += 3) {
			unsigned int v = ((unsigned int)buf[i] << 16) |
					 ((unsigned int)buf[i + 1] << 8) |
					 buf[i + 2];

			line[li++] = b64tab[(v >> 18) & 63];
			line[li++] = b64tab[(v >> 12) & 63];
			line[li++] = b64tab[(v >> 6) & 63];
			line[li++] = b64tab[v & 63];
			if (li >= 76) {
				line[li++] = '\n';
				line[li] = '\0';
				tty_puts(line);
				li = 0;
			}
		}
		if (i < n) {
			unsigned int v = (unsigned int)buf[i] << 16;

			if (i + 1 < n)
				v |= (unsigned int)buf[i + 1] << 8;
			line[li++] = b64tab[(v >> 18) & 63];
			line[li++] = b64tab[(v >> 12) & 63];
			line[li++] = (i + 1 < n) ? b64tab[(v >> 6) & 63] : '=';
			line[li++] = '=';
		}
		off += n;
		len -= n;
	}
	if (li) {
		line[li++] = '\n';
		line[li] = '\0';
		tty_puts(line);
	}
	tty_puts("MDDUMP-END\r\n");
	close(fd);
}

static void write_file(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);

	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}
	tty_printf("%s: write %s -> %zd\r\n", path, val,
		   write(fd, val, strlen(val)));
	close(fd);
}

static void mdalive_to_tty(void)
{
	volatile unsigned char *spm = phys_map(0x10006000, 0x1000);
	volatile unsigned char *pll = phys_map(0x20140000, 0x1000);
	volatile unsigned char *mdreg = phys_map(0x20000000, 0x1000);
	volatile unsigned char *stats = phys_map(0x1020e000, 0x1000);
	unsigned int pwr0, pwr1, pv, mk, st0, st1, n0, n1;
	int i, moved = 0;

	if (!spm || !pll || !mdreg || !stats) {
		tty_puts("mdalive: map failed\r\n");
		return;
	}
	pwr0 = MR(spm, 0x180);
	if (md_power_on()) {
		tty_puts("mdalive: power-on failed\r\n");
		return;
	}
	pwr1 = MR(spm, 0x180);
	pv = MR(pll, 0);
	mk = MR(pll, 0xF00);
	st0 = MR(stats, 0x300);
	st1 = MR(stats, 0x304);

	MR(mdreg, 0x24) = 1u;	/* MD_BOOT_VECTOR_EN */
	for (i = 0; i < 300; i++) {
		n0 = MR(stats, 0x300);
		n1 = MR(stats, 0x304);
		if (n0 != st0 || n1 != st1) {
			moved = 1;
			break;
		}
		usleep(10000);
	}
	n0 = MR(stats, 0x300);
	n1 = MR(stats, 0x304);
	tty_printf("mdalive: pwr %#x->%#x md1=%d pll=%#x marker=%#x stats %#x/%#x -> %#x/%#x (%d ms)\r\n",
		   pwr0, pwr1, !!(pwr1 & 1), pv, mk, st0, st1, n0, n1, i * 10);
	if ((pwr1 & 1) && pv != 0 && mk == 0x62930000u && moved)
		tty_puts("mdalive: MODEM ALIVE\r\n");
	else
		tty_puts("mdalive: NOT ALIVE\r\n");
}

static void md_dump(const char *name, unsigned long long phys, size_t size,
		    const unsigned int *offs, int n)
{
	volatile unsigned char *p;
	int fd, i;

	fd = open("/dev/mem", O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: open /dev/mem: %d\r\n", name, errno);
		return;
	}
	p = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, (off_t)phys);
	if (p == MAP_FAILED) {
		tty_printf("%s: mmap %#llx: %d\r\n", name, phys, errno);
		close(fd);
		return;
	}
	tty_printf("%s@%#llx:", name, phys);
	for (i = 0; i < n; i++)
		tty_printf(" %03x=%08x", offs[i],
			   *(volatile unsigned int *)(p + offs[i]));
	tty_printf("\r\n");
	munmap((void *)p, size);
	close(fd);
}

static void md_words(const char *name, unsigned long long phys, size_t size,
		     unsigned int start, int words)
{
	volatile unsigned char *p;
	int fd, i;

	fd = open("/dev/mem", O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: open /dev/mem: %d\r\n", name, errno);
		return;
	}
	p = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, (off_t)phys);
	if (p == MAP_FAILED) {
		tty_printf("%s: mmap %#llx: %d\r\n", name, phys, errno);
		close(fd);
		return;
	}
	tty_printf("%s@%#llx+%#x:", name, phys, start);
	for (i = 0; i < words; i++)
		tty_printf(" %08x",
			   *(volatile unsigned int *)(p + start + i * 4));
	tty_printf("\r\n");
	munmap((void *)p, size);
	close(fd);
}

static void mdsram_to_tty(void)
{
	volatile unsigned char *ccif = phys_map(0x10209000, 0x1000);

	if (!ccif) {
		tty_puts("mdsram: map failed\r\n");
		return;
	}
	tty_printf("mdsram: con=%#x sram=%#x %#x\r\n", MR(ccif, 0x0),
		   MR(ccif, 0x100), MR(ccif, 0x104));
	MR(ccif, 0x100) = 0xdeadbeefu;
	MR(ccif, 0x104) = 0x12345678u;
	tty_printf("mdsram: written %#x %#x\r\n", MR(ccif, 0x100),
		   MR(ccif, 0x104));
	MR(ccif, 0x0) = 0x5a5a5a5au;
	tty_printf("mdsram: con write %#x\r\n", MR(ccif, 0x0));
	MR(ccif, 0x0) = 0;
}

static void mdstate_to_tty(void)
{
	static const unsigned int spm_offs[] = {
		0x180, 0x184, 0x30c, 0x320, 0x394, 0x398,
	};
	static const unsigned int ccif_offs[] = {
		0x000, 0x004, 0x008, 0x00c, 0x010, 0x014,
	};
	static const unsigned int cldma_offs[] = {
		0x000, 0x014, 0x028, 0x030, 0x040, 0x400, 0x414, 0x418,
	};

	md_dump("spm", 0x10006000, 0x1000, spm_offs,
		sizeof(spm_offs) / sizeof(spm_offs[0]));
	md_dump("ccif_ap", 0x10209000, 0x1000, ccif_offs,
		sizeof(ccif_offs) / sizeof(ccif_offs[0]));
	md_dump("ccif_md", 0x1020a000, 0x1000, ccif_offs,
		sizeof(ccif_offs) / sizeof(ccif_offs[0]));
	md_words("ccif_ap.sram", 0x10209000, 0x1000, 0x100, 16);
	md_words("ccif_md.sram", 0x1020a000, 0x1000, 0x100, 16);
	md_dump("cldma_ao", 0x10014000, 0x1000, cldma_offs,
		sizeof(cldma_offs) / sizeof(cldma_offs[0]));
	md_dump("cldma_pdn", 0x1021b000, 0x1000, cldma_offs,
		sizeof(cldma_offs) / sizeof(cldma_offs[0]));
	md_words("mdram", 0x8e000000, 0x1000, 0x000, 16);
	md_words("md_smem", 0x78000000, 0x1000, 0x000, 24);
	md_words("ccci", 0x7c000000, 0x1000, 0x000, 16);
}

/*
 * Decode the CHECK_HEADER records in the modem image partition
 * (/dev/mmcblk0p22, "md1img").  The vendor ccci_util loader walks the same
 * records; dumping them here avoids needing the vendor driver just to inspect
 * the firmware.
 */
static void mdimg_to_tty(void)
{
	static const char magic[] = "CHECK_HEADER";
	static unsigned char buf[1 << 20];
	const char *path = "/dev/mmcblk0p22";
	off_t pos = 0;
	int fd, i, found = 0;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		tty_printf("%s: %d\r\n", path, errno);
		return;
	}

	/* MediaTek md1img container: [magic 0x58881688][header][data][pad]... */
	{
		unsigned char hb[0x200];
		unsigned long long off = 0;
		int n;

		for (n = 0; n < 32; n++) {
			unsigned int m, dsize, maddr, mode, hsz, ver, itype, lend, align;
			char name[33];

			if (pread(fd, hb, 4, off) != 4 || le32(hb) != 0x58881688)
				break;
			if (pread(fd, hb, sizeof(hb), off + 4) != (ssize_t)sizeof(hb))
				break;
			dsize = le32(hb + 0);
			memcpy(name, hb + 4, 32);
			name[32] = '\0';
			maddr = le32(hb + 36);
			mode = le32(hb + 40);
			hsz = le32(hb + 48);
			ver = le32(hb + 52);
			itype = le32(hb + 56);
			lend = le32(hb + 60);
			align = le32(hb + 64);
			m = le32(hb + 44);
			tty_printf("sec @%#llx %-16s dsize=%#x maddr=%#x mode=%#x hdr=%u v=%u type=%u align=%#x end=%u ext=%#x\r\n",
				   off, name, dsize, maddr, mode, hsz, ver, itype,
				   align, lend, m);
			if (hsz < 0x50 || hsz > 0x1000)
				break;
			off += 4 + hsz + dsize;
			if (align) {
				unsigned int pad = (align - (dsize % align)) % align;

				off += pad;
			}
			if (lend)
				break;
		}
	}

	for (;;) {
		ssize_t n = pread(fd, buf, sizeof(buf), pos);

		if (n <= 0)
			break;
		for (i = 0; i + 12 <= n; i++) {
			const unsigned char *h = buf + i;
			char plat[17], ver[33];

			if (memcmp(h, magic, 12))
				continue;
			memcpy(plat, h + 24, 16);
			plat[16] = '\0';
			memcpy(ver, h + 104, 32);
			ver[32] = '\0';
			tty_printf("chk @0x%llx: verno=%u type=%u plat=%s mem=%u img=%u ver=%s\r\n",
				   (unsigned long long)(pos + i), le32(h + 12),
				   le32(h + 20), plat, le32(h + 172),
				   le32(h + 176), ver);
			found++;
		}
		if (n < (ssize_t)sizeof(buf))
			break;
		pos += n - 11;
	}
	close(fd);
	tty_printf("mdimg check headers: %d\r\n", found);
}

static void regs_to_tty(void)
{
	static const char *const base = "/sys/class/regulator";
	DIR *d = opendir(base);
	struct dirent *de;

	if (!d) {
		tty_printf("%s: %d\r\n", base, errno);
		return;
	}
	while ((de = readdir(d))) {
		char path[160], name[64] = "?", mv[32] = "?", st[16] = "?";
		int fd, n;

		if (de->d_name[0] == '.')
			continue;
		snprintf(path, sizeof(path), "%s/%s/name", base, de->d_name);
		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			n = read(fd, name, sizeof(name) - 1);
			if (n > 0) {
				name[n] = '\0';
				if (name[n - 1] == '\n')
					name[n - 1] = '\0';
			}
			close(fd);
		}
		snprintf(path, sizeof(path), "%s/%s/microvolts", base, de->d_name);
		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			n = read(fd, mv, sizeof(mv) - 1);
			if (n > 0) {
				mv[n] = '\0';
				if (mv[n - 1] == '\n')
					mv[n - 1] = '\0';
			}
			close(fd);
		}
		snprintf(path, sizeof(path), "%s/%s/state", base, de->d_name);
		fd = open(path, O_RDONLY);
		if (fd >= 0) {
			n = read(fd, st, sizeof(st) - 1);
			if (n > 0) {
				st[n] = '\0';
				if (st[n - 1] == '\n')
					st[n - 1] = '\0';
			}
			close(fd);
		}
		tty_printf("  %-20s %-10s %s\r\n", name, mv, st);
	}
	closedir(d);
}

static void drm_to_tty(void)
{
	list_to_tty("/dev/dri");
	list_to_tty("/sys/class/drm");
	cat_to_tty("/sys/class/drm/card0-DSI-1/status");
	cat_to_tty("/sys/class/drm/card0-DSI-1/enabled");
	cat_to_tty("/sys/kernel/debug/dri/0/summary");
	cat_to_tty("/sys/kernel/debug/dri/0/state");
}

static void report(void)
{
	DIR *d;
	struct dirent *de;

	klog("gkiw: mainline initramfs alive\n");
	tty_puts("\r\ngkiw: mainline USB console\r\n");

	d = opendir("/sys/class/udc");
	if (d) {
		tty_puts("UDC:");
		while ((de = readdir(d))) {
			if (de->d_name[0] == '.')
				continue;
			klog("gkiw: UDC %s\n", de->d_name);
			tty_printf(" %s", de->d_name);
		}
		closedir(d);
		tty_puts("\r\n");
	} else {
		tty_puts("UDC: none\r\n");
	}

	cat_to_tty("/sys/kernel/debug/devices_deferred");
}

static void handle(const char *line)
{
	if (!strcmp(line, "help")) {
		tty_puts("commands: help uname ls udc deferred i2c i2cscan power reg batt sound irq clk pstore dmesg sndlist rec probe regs mdpower mdboot mdk mdalive mdsram mdstate mdimg reset\r\n");
	} else if (!strcmp(line, "uname")) {
		cat_to_tty("/proc/version");
	} else if (!strcmp(line, "adbdlog")) {
		cat_to_tty("/adbd.log");
	} else if (!strcmp(line, "ls")) {
		list_to_tty("/");
	} else if (!strcmp(line, "udc")) {
		list_to_tty("/sys/class/udc");
	} else if (!strcmp(line, "deferred")) {
		cat_to_tty("/sys/kernel/debug/devices_deferred");
	} else if (!strcmp(line, "drm")) {
		drm_to_tty();
	} else if (!strcmp(line, "i2c")) {
		list_to_tty("/sys/bus/i2c/devices");
	} else if (!strcmp(line, "i2cscan")) {
		i2c_scan();
	} else if (!strcmp(line, "i2cread")) {
		i2c_read_probe();
	} else if (!strncmp(line, "i2cwr ", 6)) {
		/* i2cwr <bus> <addr> <reg> <val>: write one byte */
		unsigned int bus, addr, reg, val;
		char path[32];
		unsigned char buf[2];
		struct i2c_msg msg;
		struct i2c_rdwr_ioctl_data args = {
			.msgs = &msg, .nmsgs = 1,
		};
		int fd;

		if (sscanf(line + 6, "%u %u %u %u", &bus, &addr, &reg,
			   &val) != 4 || bus > 15 || addr > 0x7f ||
		    reg > 0xff || val > 0xff) {
			tty_puts("usage: i2cwr <bus> <addr> <reg> <val>\r\n");
		} else {
			snprintf(path, sizeof(path), "/dev/i2c-%u", bus);
			fd = open(path, O_RDWR);
			if (fd < 0) {
				tty_printf("i2cwr: open %s: %d\r\n",
					   path, errno);
			} else {
				buf[0] = (unsigned char)reg;
				buf[1] = (unsigned char)val;
				msg.addr = (unsigned short)addr;
				msg.flags = 0;
				msg.len = 2;
				msg.buf = buf;
				errno = 0;
				if (ioctl(fd, I2C_RDWR, &args) == 1)
					tty_printf(
						"i2cwr: %s[%02x]+%02x=%02x ok\r\n",
						path, addr, reg, val);
				else
					tty_printf(
						"i2cwr: %s[%02x]+%02x=%02x err %d\r\n",
						path, addr, reg, val, errno);
				close(fd);
			}
		}
	} else if (!strncmp(line, "i2crd ", 6)) {
		/* i2crd <bus> <addr> <reg>: read one byte */
		unsigned int bus, addr, reg;
		char path[32];
		unsigned char regbuf, val = 0;
		struct i2c_msg msgs[2];
		struct i2c_rdwr_ioctl_data args = {
			.msgs = msgs, .nmsgs = 2,
		};
		int fd;

		if (sscanf(line + 6, "%u %u %u", &bus, &addr, &reg) != 3 ||
		    bus > 15 || addr > 0x7f || reg > 0xff) {
			tty_puts("usage: i2crd <bus> <addr> <reg>\r\n");
		} else {
			snprintf(path, sizeof(path), "/dev/i2c-%u", bus);
			fd = open(path, O_RDWR);
			if (fd < 0) {
				tty_printf("i2crd: open %s: %d\r\n",
					   path, errno);
			} else {
				regbuf = (unsigned char)reg;
				msgs[0].addr = (unsigned short)addr;
				msgs[0].flags = 0;
				msgs[0].len = 1;
				msgs[0].buf = &regbuf;
				msgs[1].addr = (unsigned short)addr;
				msgs[1].flags = I2C_M_RD;
				msgs[1].len = 1;
				msgs[1].buf = &val;
				errno = 0;
				if (ioctl(fd, I2C_RDWR, &args) == 2)
					tty_printf(
						"i2crd: %s[%02x]+%02x=%02x\r\n",
						path, addr, reg, val);
				else
					tty_printf(
						"i2crd: %s[%02x]+%02x err %d\r\n",
						path, addr, reg, errno);
				close(fd);
			}
		}
	} else if (!strcmp(line, "pinmux")) {
		pinmux_to_tty();
	} else if (!strcmp(line, "power")) {
		list_to_tty("/sys/class/power_supply");
	} else if (!strncmp(line, "peek ", 5)) {
		/* peek <phys-hex> [nwords]: dump MMIO words via /dev/mem */
		unsigned long long phys = strtoull(line + 5, NULL, 0);
		unsigned int n = 16;
		const char *sp = strchr(line + 5, ' ');

		if (sp)
			n = (unsigned int)strtoul(sp + 1, NULL, 0);
		if (n > 256)
			n = 256;
		{
			volatile unsigned char *p = phys_map(phys & ~0xfffull,
								 0x1000);
			unsigned int base = (unsigned int)(phys & 0xfff);
			unsigned int k;

			if (!p) {
				tty_printf("peek: mmap %#llx failed\n", phys);
			} else {
				for (k = 0; k < n; k++)
					tty_printf("%#llx: %#010x\n",
						   phys + k * 4,
						   MR(p, base + k * 4));
				munmap((void *)p, 0x1000);
			}
		}
	} else if (!strncmp(line, "poke ", 5)) {
		/* poke <phys-hex> <val-hex>: write u32 via /dev/mem */
		unsigned long long phys = strtoull(line + 5, NULL, 0);
		const char *sp = strchr(line + 5, ' ');

		if (sp) {
			unsigned int val = (unsigned int)strtoul(sp + 1, NULL, 0);
			volatile unsigned char *p =
				phys_map(phys & ~0xfffull, 0x1000);

			if (!p) {
				tty_printf("poke: mmap %#llx failed\n", phys);
			} else {
				MR(p, (unsigned int)(phys & 0xfff)) = val;
				tty_printf("poke %#llx = %#x (now %#x)\n", phys,
					   val, MR(p, (unsigned int)(phys & 0xfff)));
				munmap((void *)p, 0x1000);
			}
		}
	} else if (!strncmp(line, "dumpmem ", 8)) {
		/* dumpmem <phys-hex> <len-hex>: raw dump to /tmp/dumpmem.bin */
		unsigned long long phys = strtoull(line + 8, NULL, 0);
		const char *sp = strchr(line + 8, ' ');
		size_t len = 0x1000;

		if (sp)
			len = (size_t)strtoul(sp + 1, NULL, 0);
		if (len > 0x400000)
			len = 0x400000;
		{
			volatile unsigned char *p = phys_map(phys, len);
			int fd = open("/tmp/dumpmem.bin",
				      O_WRONLY | O_CREAT | O_TRUNC, 0644);

			if (!p || fd < 0) {
				tty_printf("dumpmem: map=%p fd=%d errno=%d\n",
					   (void *)p, fd, errno);
			} else {
				size_t off = 0;

				while (off < len) {
					ssize_t w = write(fd,
							  (const void *)(p + off),
							  len - off);
					if (w <= 0)
						break;
					off += (size_t)w;
				}
				fsync(fd);
				tty_printf("dumpmem: wrote %zu/%zu errno=%d\n",
					   off, len, errno);
				munmap((void *)p, len);
			}
			if (fd >= 0)
				close(fd);
		}
	} else if (!strcmp(line, "reg")) {
		list_to_tty("/sys/class/regulator");
	} else if (!strcmp(line, "sound")) {
		cat_to_tty("/proc/asound/cards");
		cat_to_tty("/proc/asound/pcm");
		list_to_tty("/dev/snd");
	} else if (!strcmp(line, "clk")) {
		stream_to_tty("/sys/kernel/debug/clk/clk_summary");
	} else if (!strcmp(line, "irq")) {
		stream_to_tty("/proc/interrupts");
	} else if (!strcmp(line, "pstore")) {
		pstore_to_tty();
	} else if (!strcmp(line, "dmesg")) {
		dmesg_to_tty();
	} else if (!strcmp(line, "sndlist")) {
		run_sndtest("list");
	} else if (!strcmp(line, "rec")) {
		run_sndtest("rec");
	} else if (!strcmp(line, "sine")) {
		run_sndtest("sine");
	} else if (!strcmp(line, "loopback")) {
		run_sndtest("loopback");
	} else if (!strcmp(line, "play")) {
		run_sndtest("play");
	} else if (!strcmp(line, "hp")) {
		run_sndtest("hp");
	} else if (!strcmp(line, "earpiece")) {
		run_sndtest("earpiece");
	} else if (!strcmp(line, "probe")) {
		run_sndtest("probe");
	} else if (!strcmp(line, "batt")) {
		static const char *const props[] = {
			"status", "online", "health", "charge_type",
			"usb_type", "input_current_limit",
			"input_voltage_limit", "constant_charge_current",
			"constant_charge_voltage",
		};
		char path[128];
		int i;

		for (i = 0; i < (int)(sizeof(props) / sizeof(props[0])); i++) {
			snprintf(path, sizeof(path),
				 "/sys/class/power_supply/bq256xx-charger/%s",
				 props[i]);
			cat_to_tty(path);
		}
	} else if (!strcmp(line, "regs")) {
		regs_to_tty();
	} else if (!strcmp(line, "mdcert")) {
		mdcert_to_tty();
	} else if (!strcmp(line, "mdscan")) {
		mdscan_to_tty();
	} else if (!strcmp(line, "mdstrings")) {
		mdstrings_to_tty();
	} else if (!strcmp(line, "mdconst")) {
		mdconst_to_tty();
	} else if (!strncmp(line, "mddump ", 7)) {
		mddump_to_tty(line + 7);
	} else if (!strcmp(line, "mdbin")) {
		mdbin_to_tty();
	} else if (!strcmp(line, "mdk")) {
		write_file("/sys/bus/platform/devices/md-ccci/boot", "1");
	} else if (!strcmp(line, "cops")) {
		write_file("/sys/bus/platform/devices/md-ccci/at",
			   "AT+COPS=?\r");
	} else if (!strcmp(line, "mdalive")) {
		mdalive_to_tty();
	} else if (!strcmp(line, "scpstart")) {
		/* Start SCP (vendor scp_sys_full_reset + reset_scp):
		 * read region info at SRAM+0x400 (staged by LK),
		 * copy loader DRAM->SRAM, restore region info,
		 * release reset via cfg+0.
		 */
		volatile unsigned char *sram = phys_map(0x10500000, 0x40000);
		volatile unsigned char *cfg = phys_map(0x105c0000, 0x1000);
		unsigned char saved[64];
		unsigned int i;

		if (!sram || !cfg) {
			tty_printf("scpstart: map failed sram=%p cfg=%p\n",
				   (void *)sram, (void *)cfg);
		} else {
			unsigned int loader_start = MR(sram, 0x400);
			unsigned int loader_size = MR(sram, 0x404);
			unsigned int dram_start = MR(sram, 0x410);
			unsigned int dram_size = MR(sram, 0x414);
			volatile unsigned char *dram;

			tty_printf("scpstart: loader %#x+%#x dram %#x+%#x cfg0=%#x sleep=%#x\n",
				   loader_start, loader_size,
				   dram_start, dram_size,
				   MR(cfg, 0), MR(cfg, 0x114));
			if (loader_start < 0x40000000 || loader_size > 0x3f000 ||
			    !loader_size) {
				tty_puts("scpstart: insane loader info, abort\n");
			} else {
				unsigned int base = loader_start & ~0xfffu;
				unsigned int delta = loader_start - base;
				size_t maplen = ((size_t)loader_size + delta +
						 0xfff) & ~0xfffull;

				memcpy(saved, (const void *)(sram + 0x400), 64);
				dram = phys_map(base, maplen);
				if (!dram) {
					tty_printf("scpstart: dram map failed errno=%d\n",
						   errno);
				} else {
					volatile unsigned int *t =
						(volatile unsigned int *)sram;
					const volatile unsigned int *s =
						(const volatile unsigned int *)(dram +
									 delta);

					for (i = 0; i < (loader_size + 3) / 4; i++)
						t[i] = s[i];
					memcpy((void *)(sram + 0x400), saved, 64);
					MR(cfg, 0) = 1;
					tty_printf("scpstart: released, cfg0=%#x sleep=%#x\n",
						   MR(cfg, 0), MR(cfg, 0x114));
					munmap((void *)dram, maplen);
				}
			}
			munmap((void *)sram, 0x40000);
			munmap((void *)cfg, 0x1000);
		}
	} else if (!strcmp(line, "mdsram")) {
		mdsram_to_tty();
	} else if (!strcmp(line, "mdramdump")) {
		/* Dump MD RAM (0x8e000000, decompressed image)
		 * to /tmp/mdram.bin for host-side RE.
		 */
		static const unsigned long long base = 0x8e000000ull;
		static const size_t len = 0x7e00000;
		volatile unsigned char *p = phys_map(base, len);
		int fd = open("/tmp/mdram.bin", O_WRONLY | O_CREAT | O_TRUNC,
			      0644);

		if (!p || fd < 0) {
			tty_printf("mdramdump: map=%p fd=%d errno=%d\n",
				   (void *)p, fd, errno);
		} else {
			size_t off = 0;

			while (off < len) {
				size_t chunk = len - off;
				ssize_t w;

				if (chunk > 0x100000)
					chunk = 0x100000;
				w = write(fd, (const void *)(p + off), chunk);
				if (w <= 0)
					break;
				off += (size_t)w;
			}
			fsync(fd);
			tty_printf("mdramdump: wrote %zu/%zu bytes errno=%d\n",
				   off, len, errno);
			munmap((void *)p, len);
		}
		if (fd >= 0)
			close(fd);
	} else if (!strcmp(line, "mdboot")) {
		md_boot_layout = 0;
		mdboot_to_tty();
	} else if (!strcmp(line, "mdbootmd")) {
		md_boot_layout = 1;
		mdboot_to_tty();
	} else if (!strcmp(line, "mdbootmdonly")) {
		md_boot_layout = 2;
		mdboot_to_tty();
	} else if (!strcmp(line, "mdbootromonly")) {
		md_boot_layout = 3;
		mdboot_to_tty();
	} else if (!strcmp(line, "mdpower")) {
		mdpower_to_tty();
	} else if (!strcmp(line, "mdstate")) {
		mdstate_to_tty();
	} else if (!strcmp(line, "mdimg")) {
		mdimg_to_tty();
	} else if (!strcmp(line, "reset")) {
		tty_puts("resetting...\r\n");
		sync();
		reboot(RB_AUTOBOOT);
	} else if (*line) {
		tty_printf("unknown: %s\r\n", line);
	}
}

/*
 * The 2ndstage arms the TOPRGU watchdog (16 s max) before jumping to Linux
 * and nothing in the kernel pets it (CONFIG_MEDIATEK_WATCHDOG is unset), so
 * without this the board resets to LK fastboot ~16 s after preboot, in the
 * middle of a long mdk/dmesg capture.  Pet it from the console loop: while
 * init is alive and dispatching commands the watchdog is fed, and a hung
 * kernel/init still resets as intended.
 */
static volatile unsigned int *ap_wdt_restart;

static void ap_wdt_init(void)
{
	int fd = open("/dev/mem", O_RDWR);
	void *p;

	if (fd < 0)
		return;
	p = mmap(NULL, 0x1000, PROT_WRITE, MAP_SHARED, fd, 0x10007000);
	close(fd);
	if (p != MAP_FAILED)
		ap_wdt_restart = (volatile unsigned int *)((char *)p + 0x08);
}

static void ap_wdt_pet(void)
{
	if (ap_wdt_restart)
		*ap_wdt_restart = 0x1971;	/* WDT_RESTART key */
}

/* Defined below (gadget setup); declared here for the console. */
static int adbd_started;

static void console_loop(void)
{
	char line[128];
	int len = 0;
	char c;

	for (;;) {
		ssize_t n = read(tty, &c, 1);

		if (n < 0) {
			/* Idle petting only in ACM-only mode (no
			 * watchdog daemon then); with adbd up, the
			 * daemon owns the TOPRGU so a wedged adbd
			 * still resets the board.
			 */
			if (!adbd_started)
				ap_wdt_pet();
			usleep(100000);
			continue;
		}
		if (n == 0) {
			usleep(100000);
			continue;
		}
		if (c == '\r')
			continue;
		if (c == '\n') {
			line[len] = '\0';
			ap_wdt_pet();
			handle(line);
			ap_wdt_pet();
			len = 0;
			tty_puts("gkiw> ");
			continue;
		}
		write(tty, &c, 1);
		if (len < (int)sizeof(line) - 1)
			line[len++] = c;
	}
}

/*
 * USB gadget via configfs (port of the global harness pattern in
 * global/harness/linux/init.c): FunctionFS "ffs.adb" served by the
 * unauthenticated gkiw-adbd daemon is the primary host transport
 * (adb shell / exec-out / push / pull); the ACM console below remains
 * the fallback when adbd does not come up.  The UDC is only bound
 * once adbd has reported its descriptors ready.
 */
#define GADGET "/sys/kernel/config/usb_gadget/g1"

static int gadget_write(const char *path, const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int fd, len;

	va_start(ap, fmt);
	len = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (len < 0 || len >= (int)sizeof(buf))
		return -1;
	fd = open(path, O_WRONLY);
	if (fd < 0)
		return -1;
	if (write(fd, buf, len) != len) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static void gadget_make_dir(const char *path)
{
	if (mkdir(path, 0755) && errno != EEXIST)
		klog("gkiw: mkdir %s: %s\n", path, strerror(errno));
}

static int first_udc(char *name, size_t size)
{
	struct dirent *de;
	DIR *dir;

	dir = opendir("/sys/class/udc");
	if (!dir)
		return -1;
	while ((de = readdir(dir))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, ".."))
			continue;
		snprintf(name, size, "%s", de->d_name);
		closedir(dir);
		return 0;
	}
	closedir(dir);
	return -1;
}

/* Read a small text file, sanitize to [A-Za-z0-9._-].  -1 on failure. */
static int read_sanitized(const char *path, char *buf, size_t size)
{
	char raw[1024];
	int fd, n, i, out = 0;

	if (size < 2)
		return -1;
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, raw, sizeof(raw) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	raw[n] = '\0';
	for (i = 0; i < n && raw[i] && out < (int)size - 1; i++) {
		unsigned char c = raw[i];

		if (isspace(c))
			break;
		if (!isalnum(c) && c != '.' && c != '_' && c != '-')
			c = '-';
		buf[out++] = c;
	}
	while (out > 0 && buf[out - 1] == '-')
		out--;
	buf[out] = '\0';
	if (!out)
		return -1;
	if (buf[0] == '-') {
		int skip = 0;

		while (buf[skip] == '-')
			skip++;
		memmove(buf, buf + skip, out - skip + 1);
		out -= skip;
	}
	return out > 0 ? out : -1;
}

/*
 * Derive a unique USB serial: bootloader cmdline, DT, SoC serial,
 * /proc/cpuinfo, eMMC serial (unique per device).
 */
static void gkiw_serial(char *out, size_t size)
{
	static const char *dt_paths[] = {
		"/sys/firmware/devicetree/base/chosen/serial-number",
		"/sys/firmware/devicetree/base/serial-number",
		"/proc/device-tree/chosen/serial-number",
		"/proc/device-tree/serial-number",
		NULL,
	};
	char buf[1024];
	int fd, n, i;

	fd = open("/proc/cmdline", O_RDONLY);
	if (fd >= 0) {
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0) {
			static const char *keys[] = {
				"androidboot.serialno=",
				"gkiw.serialno=",
				NULL,
			};
			int k;

			buf[n] = '\0';
			for (k = 0; keys[k]; k++) {
				char *p = strstr(buf, keys[k]);
				size_t j = 0;

				if (!p)
					continue;
				p += strlen(keys[k]);
				while (p[j] && !isspace((unsigned char)p[j]) &&
				       j < size - 1) {
					unsigned char c = p[j];

					if (!isalnum(c) && c != '.' &&
					    c != '_' && c != '-')
						c = '-';
					out[j++] = c;
				}
				out[j] = '\0';
				if (j)
					return;
			}
		}
	}
	for (i = 0; dt_paths[i]; i++)
		if (read_sanitized(dt_paths[i], out, size) > 0)
			return;
	if (read_sanitized("/sys/block/mmcblk0/device/serial", out,
			   size) > 0)
		return;
	snprintf(out, size, "gkiw-dandelion");
}

static volatile sig_atomic_t gkiw_adbd_stop;

static void gkiw_adbd_sigterm(int sig)
{
	(void)sig;
	gkiw_adbd_stop = 1;
}

/* Supervisor: respawn gkiw-adbd until told to stop with SIGTERM. */
static void adbd_supervisor(const char *serial, int pipefds[2])
{
	signal(SIGTERM, gkiw_adbd_sigterm);
	signal(SIGPIPE, SIG_DFL);
	setenv("GKIW_ADBD_SERIAL", serial, 1);
	close(pipefds[0]);

	while (!gkiw_adbd_stop) {
		char fdstr[16];
		pid_t pid;
		int status;
		pid_t w;

		snprintf(fdstr, sizeof(fdstr), "%d", pipefds[1]);
		pid = fork();
		if (pid == 0) {
			execl("/bin/gkiw-adbd", "gkiw-adbd", fdstr,
			      (char *)NULL);
			_exit(127);
		}
		if (pid < 0) {
			sleep(1);
			continue;
		}
		do {
			w = waitpid(pid, &status, 0);
		} while (w < 0 && errno == EINTR && !gkiw_adbd_stop);
		if (gkiw_adbd_stop) {
			kill(pid, SIGTERM);
			waitpid(pid, &status, 0);
			break;
		}
		klog("gkiw: gkiw-adbd exited (status %#x), restarting\n",
		     status);
		sleep(1);
	}
	_exit(0);
}

/* Start the adbd supervisor; wait (bounded) for descriptor-ready. */
static int start_adbd(const char *serial, pid_t *sup_out)
{
	int pfd[2], r;
	struct pollfd p;
	char byte;
	ssize_t n;
	pid_t sup;

	*sup_out = -1;
	if (pipe(pfd))
		return -1;
	sup = fork();
	if (sup == 0) {
		adbd_supervisor(serial, pfd);
		_exit(127);
	}
	close(pfd[1]);
	if (sup < 0) {
		close(pfd[0]);
		return -1;
	}
	*sup_out = sup;

	p.fd = pfd[0];
	p.events = POLLIN;
	r = poll(&p, 1, 3000);
	n = r > 0 ? read(pfd[0], &byte, 1) : 0;
	close(pfd[0]);
	return n == 1 ? 0 : -1;
}

static void setup_gadget(void)
{
	char udc[64];
	char serial[64];
	int i;
	int ffs_ok = 0;
	pid_t adbd_sup = -1;

	gkiw_serial(serial, sizeof(serial));

	gadget_make_dir("/sys/kernel/config");
	mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);

	gadget_make_dir(GADGET);
	gadget_make_dir(GADGET "/functions");
	gadget_make_dir(GADGET "/configs");
	gadget_make_dir(GADGET "/strings");
	/* Google VID/PID for adb (18d1:4ee7): stock udev perms. */
	gadget_write(GADGET "/idVendor", "0x18d1");
	gadget_write(GADGET "/idProduct", "0x4ee7");
	gadget_write(GADGET "/bcdUSB", "0x0200");
	gadget_write(GADGET "/bcdDevice", "0x0100");

	gadget_make_dir(GADGET "/strings/0x409");
	gadget_write(GADGET "/strings/0x409/manufacturer", "gki_world");
	gadget_write(GADGET "/strings/0x409/product", "gkiw dandelion");
	gadget_write(GADGET "/strings/0x409/serialnumber", "%s", serial);

	gadget_make_dir(GADGET "/configs/c.1");
	gadget_make_dir(GADGET "/configs/c.1/strings/0x409");
	gadget_write(GADGET "/configs/c.1/strings/0x409/configuration",
		     "ACM+ADB");
	gadget_write(GADGET "/configs/c.1/MaxPower", "250");

	gadget_make_dir(GADGET "/functions/acm.gs0");

	gadget_make_dir("/dev/usb-ffs");
	gadget_make_dir("/dev/usb-ffs/adb");
	/* 6.x kernels look the ffs dev up by name at mount time:
	 * the configfs instance must exist first.
	 */
	gadget_make_dir(GADGET "/functions/ffs.adb");
	if (mount("adb", "/dev/usb-ffs/adb", "functionfs", 0, NULL) == 0) {
		ffs_ok = 1;
	} else {
		klog("gkiw: mount functionfs: %s (no adb gadget)\n",
		     strerror(errno));
	}

	if (chdir(GADGET)) {
		klog("gkiw: chdir %s: %s\n", GADGET, strerror(errno));
	} else if (ffs_ok &&
		   symlink("functions/ffs.adb", "configs/c.1/ffs.adb") &&
		   errno != EEXIST) {
		klog("gkiw: symlink ffs.adb: %s\n", strerror(errno));
	}

	if (ffs_ok) {
		if (!start_adbd(serial, &adbd_sup)) {
			adbd_started = 1;
			klog("gkiw: adbd ready (serial %s)\n", serial);
		} else {
			klog("gkiw: adbd not ready, continuing ACM-only\n");
			unlink(GADGET "/configs/c.1/ffs.adb");
			if (adbd_sup > 0) {
				kill(adbd_sup, SIGTERM);
				waitpid(adbd_sup, NULL, 0);
			}
			ffs_ok = 0;
		}
	}
	/* Always link ACM alongside FunctionFS: adbd stays the
	 * command path, but the ACM console + kmsg logger (forked
	 * in main) remain an independent capture path if adbd
	 * wedges under host load during modem boot.
	 */
	if (chdir(GADGET) == 0) {
		if (symlink("functions/acm.gs0", "configs/c.1/acm.gs0") &&
		    errno != EEXIST)
			klog("gkiw: symlink acm.gs0: %s\n",
			     strerror(errno));
	}

	for (i = 0; i < 200; i++) {
		if (!first_udc(udc, sizeof(udc)))
			break;
		usleep(50000);
	}
	if (i == 200) {
		klog("gkiw: no UDC found\n");
		return;
	}
	if (gadget_write(GADGET "/UDC", "%s", udc)) {
		klog("gkiw: cannot bind %s (%s)\n", udc, strerror(errno));
		if (adbd_started && chdir(GADGET) == 0) {
			/* Endpoint budget fallback: ACM-only. */
			unlink(GADGET "/configs/c.1/ffs.adb");
			if (adbd_sup > 0) {
				kill(adbd_sup, SIGTERM);
				waitpid(adbd_sup, NULL, 0);
			}
			adbd_started = 0;
			if (symlink("functions/acm.gs0",
				    "configs/c.1/acm.gs0") &&
			    errno != EEXIST)
				klog("gkiw: symlink acm.gs0: %s\n",
				     strerror(errno));
			if (!gadget_write(GADGET "/UDC", "%s", udc))
				klog("gkiw: ACM gadget bound to %s\n", udc);
		}
	} else {
		klog("gkiw: gadget bound to %s (adbd %s)\n", udc,
		     adbd_started ? "up" : "down");
	}
}

static void install_applets(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		execl("/bin/busybox", "busybox", "--install", "-s", "/bin",
		      (char *)NULL);
		_exit(127);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

/*
 * TOPRGU watchdog owner for the adb transport: pet the 16 s timer
 * while the host keeps stamping /gkiw-heartbeat (adbd stamps on any
 * incoming packet; the host also runs pet-wdt periodically), with a
 * 60 s attach grace.  After that a vanished host lets the timer
 * expire and the board resets into LK fastboot.
 */
static void watchdog_daemon(void)
{
	time_t boot, last;

	signal(SIGHUP, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);

	boot = time(NULL);
	last = boot;
	for (;;) {
		struct stat st;
		time_t now;

		if (stat("/gkiw-heartbeat", &st) == 0 &&
		    st.st_mtime > last)
			last = st.st_mtime;
		/* CCCI service loop stamps this while it runs
		 * (post-HS2), keeping the board up through long
		 * modem-idle periods even if adbd wedges.
		 */
		if (stat("/gkiw-ccci-heartbeat", &st) == 0 &&
		    st.st_mtime > last)
			last = st.st_mtime;
		now = time(NULL);
		if (now - last <= 5 || now - boot < 60)
			ap_wdt_pet();
		sleep(1);
	}
}

/*
 * Passive kernel-log stream to the ACM gadget.  adbd remains
 * the command path; this is only an independent black-box
 * capture for boots where adbd wedges under host load (its
 * output is also what the tty fallback harness reads).
 *
 * Polls klogctl(READ_ALL) and forwards the new suffix.  A
 * /proc/kmsg stream reader proved unreliable here (it went
 * silent at modem trigger time); the ring only wraps after
 * ~1 MB, and a wrap between polls just re-sends the buffer.
 * Nonblocking writes retry briefly, then drop, when no host
 * reader is attached instead of stalling the logger.
 */
static void kmsg_logger(void)
{
	static char buf[1 << 20];
	int out;
	size_t sent = 0;

	signal(SIGHUP, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);

	out = open("/dev/ttyGS0", O_WRONLY | O_NONBLOCK);
	if (out < 0)
		_exit(1);
	for (;;) {
		int n = klogctl(3 /* SYSLOG_ACTION_READ_ALL */, buf,
				sizeof(buf));
		size_t have;

		if (n < 0) {
			usleep(200000);
			continue;
		}
		/* n < sent means the ring wrapped: resend all. */
		have = (size_t)n >= sent ? sent : 0;
		{
			/* Dedicated logger process: block-retry on
			 * EAGAIN instead of dropping (the initial
			 * backlog dump is ~200 KB and the host reader
			 * drains slower than we produce it).
			 */
			while ((size_t)n > have) {
				ssize_t w = write(out, buf + have,
						  (size_t)n - have);

				if (w > 0) {
					have += (size_t)w;
					continue;
				}
				if (errno != EAGAIN && errno != EINTR) {
					close(out);
					out = open("/dev/ttyGS0",
						   O_WRONLY | O_NONBLOCK);
					if (out < 0) {
						usleep(100000);
						out = open("/dev/ttyGS0",
							   O_WRONLY | O_NONBLOCK);
						if (out < 0)
							break;
					}
					continue;
				}
				usleep(10000);
			}
		}
		sent = (size_t)n;
		usleep(200000);
	}
}

/* ---- one-shot command dispatch (adb shell / exec-out) ---- */

static const char *const gkiw_commands[] = {
	"batt", "clk", "deferred", "dmesg", "drm", "earpiece", "help",
	"hp", "i2c", "i2cread", "i2crd", "i2cscan", "i2cwr", "irq",
	"loopback", "ls",
	"mdalive", "mdbin", "mdboot", "mdbootmd", "mdbootmdonly",
	"cops", "mdbootromonly", "mdcert", "mdconst", "mddump", "mdimg", "mdk",
	"mdpower", "mdramdump", "mdscan", "mdsram", "mdstate", "mdstrings", "pinmux",
	"peek", "play", "poke", "power", "probe", "pstore", "rec", "reg", "regs", "reset", "scpstart", "dumpmem",
	"sine", "sndlist", "sound", "udc", "uname",
	NULL,
};

static int is_gkiw_command(const char *s)
{
	int i;

	for (i = 0; gkiw_commands[i]; i++)
		if (!strcmp(s, gkiw_commands[i]))
			return 1;
	return 0;
}

/*
 * If invoked as a command (/bin/mdk symlink, or /init <cmd> ...),
 * run it once with stdout as the console and exit.  Returns 1 when
 * the command was dispatched.
 */
static int dispatch_command(int argc, char **argv)
{
	const char *base = argv[0] ? strrchr(argv[0], '/') : NULL;
	char linebuf[256];
	int i, start;

	base = base ? base + 1 : (argv[0] ? argv[0] : "");
	if (is_gkiw_command(base)) {
		snprintf(linebuf, sizeof(linebuf), "%s", base);
		start = 1;
	} else if (argc > 1 && is_gkiw_command(argv[1])) {
		snprintf(linebuf, sizeof(linebuf), "%s", argv[1]);
		start = 2;
	} else {
		return 0;
	}
	for (i = start; i < argc; i++) {
		strlcat(linebuf, " ", sizeof(linebuf));
		strlcat(linebuf, argv[i], sizeof(linebuf));
	}
	tty = STDOUT_FILENO;
	ap_wdt_pet();
	handle(linebuf);
	ap_wdt_pet();
	return 1;
}

/*
 * Android BCB lives in the "para" partition (command field at
 * offset 0: "bootonce-bootloader" etc. set by `reboot bootloader`).
 * LK honors it on every reset and our kernel never clears it, so
 * the board would land in LK fastboot forever.  Clear the command
 * field once at boot (LK already acted on it for this boot).
 */
static void clear_bcb(void)
{
	int i;

	for (i = 1; i < 64; i++) {
		char path[128], devpath[64];
		char buf[256];
		int fd, n;

		snprintf(path, sizeof(path),
			 "/sys/class/block/mmcblk0p%d/uevent", i);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n <= 0)
			continue;
		buf[n] = '\0';
		if (!strstr(buf, "PARTNAME=para"))
			continue;
		snprintf(devpath, sizeof(devpath), "/dev/mmcblk0p%d", i);
		fd = open(devpath, O_RDWR);
		if (fd < 0)
			return;
		n = read(fd, buf, 32);
		if (n == 32 && !memcmp(buf, "boot", 4)) {
			memset(buf, 0, 32);
			lseek(fd, 0, SEEK_SET);
			if (write(fd, buf, 32) == 32)
				klog("gkiw: cleared BCB boot command\n");
			fsync(fd);
		}
		close(fd);
		return;
	}
}

int main(int argc, char **argv)
{
	int i;

	mkdir("/sys", 0755);
	mkdir("/sys/kernel", 0755);
	mkdir("/sys/kernel/debug", 0755);

	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	/* adbd needs devpts for forkpty shells. */
	mkdir("/dev/pts", 0755);
	mount("devpts", "/dev/pts", "devpts", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mkdir("/sys/fs/pstore", 0755);
	mount("pstore", "/sys/fs/pstore", "pstore", 0, NULL);
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
	clear_bcb();

	/*
	 * Stock NVRAM partitions for the CCCI FS proxy in the kernel
	 * driver (MD boot reads IMEI/NVRAM files from here).  Mounted
	 * read-only; modem writes go to the /tmp ramfs mirror, which
	 * the driver populates by copying on open.
	 */
	mkdir("/nvdata", 0755);
	mkdir("/protect_f", 0755);
	mkdir("/protect_s", 0755);
	mount("/dev/mmcblk0p12", "/nvdata", "ext4", MS_RDONLY, NULL);
	mount("/dev/mmcblk0p15", "/protect_f", "ext4", MS_RDONLY, NULL);
	mount("/dev/mmcblk0p16", "/protect_s", "ext4", MS_RDONLY, NULL);
	mkdir("/tmp", 0755);
	/* CCCI FS mirror roots (per MD drive letter). */
	mkdir("/tmp/Z", 0755);
	mkdir("/tmp/X", 0755);
	mkdir("/tmp/Y", 0755);
	mkdir("/tmp/W", 0755);
	mkdir("/tmp/V", 0755);
	mkdir("/tmp/NVRAM", 0755);
	mkdir("/tmp/NVRAM/NVD_DATA", 0755);
	mkdir("/tmp/NVRAM/NVD_IMEI", 0755);
	mkdir("/tmp/NVRAM/BACKUP", 0755);
	mkdir("/tmp/NVRAM/CALIBRAT", 0755);
	mkdir("/tmp/NVRAM/NVD_CORE", 0755);

	kmsg = open("/dev/kmsg", O_WRONLY);
	ap_wdt_init();
	ap_wdt_pet();

	/* adb shell / exec-out command invocation (/bin/mdk etc.) */
	if (dispatch_command(argc, argv))
		return 0;

	/* Load out-of-tree touchscreen module once /vendor firmware is mounted. */
	if (!access("/lib/modules/novatek-nt36xxx-spi.ko", R_OK)) {
		pid_t p = fork();

		if (p == 0) {
			execl("/bin/busybox", "busybox", "insmod",
			      "/lib/modules/novatek-nt36xxx-spi.ko",
			      (char *)NULL);
			_exit(127);
		}
		if (p > 0)
			waitpid(p, NULL, 0);
	}

	setup_gadget();
	install_applets();

	/* Bring up WiFi + ADB-over-TCP when config is bundled in initramfs. */
	if (!access("/etc/wpa_supplicant/wpa_supplicant.conf", R_OK) &&
	    !access("/bin/gkiw-wifi-up", X_OK)) {
		if (fork() == 0) {
			sleep(2);
			execl("/bin/busybox", "busybox", "sh",
			      "/bin/gkiw-wifi-up", (char *)NULL);
			_exit(0);
		}
	}

	/* ACM console tty (linked alongside adbd; see setup_gadget):
	 * wait briefly for it to appear.  Absence is not fatal when
	 * adbd is up (adb-only mode), only without any transport.
	 */
	for (i = 0; i < 50; i++) {
		tty = open("/dev/ttyGS0", O_RDWR | O_NONBLOCK);
		if (tty >= 0)
			break;
		usleep(100000);
	}
	if (tty < 0 && !adbd_started) {
		klog("gkiw: no /dev/ttyGS0 (%d)\n", errno);
		for (;;)
			sleep(3600);
	}
	if (tty >= 0) {
		struct termios tio;

		if (!tcgetattr(tty, &tio)) {
			cfmakeraw(&tio);
			tcsetattr(tty, TCSANOW, &tio);
		}
		report();
		tty_puts("gkiw> ");
	}

	if (adbd_started) {
		if (fork() == 0) {
			watchdog_daemon();
			_exit(0);
		}
		if (tty >= 0 && fork() == 0) {
			console_loop();
			_exit(0);
		}
		if (tty >= 0 && fork() == 0) {
			kmsg_logger();
			_exit(0);
		}
		/* adbd is the command console; PID 1 supervises the
		 * watchdog, ACM console and kmsg logger children.
		 */
		for (;;)
			sleep(3600);
	}

	/* ACM-only fallback: PID 1 runs the console (and the
	 * passive kmsg logger alongside it).
	 */
	if (tty >= 0 && fork() == 0) {
		kmsg_logger();
		_exit(0);
	}
	console_loop();
	return 0;
}

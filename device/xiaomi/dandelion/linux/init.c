// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal mainline bringup init.
 *
 * Proves userspace was reached, reports the USB UDC state, and runs a tiny
 * command console on the gadget serial port (/dev/ttyGS0).
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/klog.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <termios.h>
#include <unistd.h>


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
			tty_printf("mdimg @0x%llx: verno=%u type=%u plat=%s mem=%u img=%u ver=%s\r\n",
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
	tty_printf("mdimg headers: %d\r\n", found);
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
		tty_puts("commands: help uname ls udc deferred i2c i2cscan power reg batt sound irq clk pstore dmesg sndlist rec probe mdimg reset\r\n");
	} else if (!strcmp(line, "uname")) {
		cat_to_tty("/proc/version");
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
	} else if (!strcmp(line, "pinmux")) {
		pinmux_to_tty();
	} else if (!strcmp(line, "power")) {
		list_to_tty("/sys/class/power_supply");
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

static void console_loop(void)
{
	char line[128];
	int len = 0;
	char c;

	for (;;) {
		ssize_t n = read(tty, &c, 1);

		if (n < 0) {
			usleep(100000);
			continue;
		}
		if (n == 0)
			continue;
		if (c == '\r')
			continue;
		if (c == '\n') {
			line[len] = '\0';
			handle(line);
			len = 0;
			tty_puts("gkiw> ");
			continue;
		}
		write(tty, &c, 1);
		if (len < (int)sizeof(line) - 1)
			line[len++] = c;
	}
}

int main(void)
{
	int i;

	mkdir("/sys", 0755);
	mkdir("/sys/kernel", 0755);
	mkdir("/sys/kernel/debug", 0755);

	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mkdir("/sys/fs/pstore", 0755);
	mount("pstore", "/sys/fs/pstore", "pstore", 0, NULL);
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);

	kmsg = open("/dev/kmsg", O_WRONLY);

	/* The gadget binds during device init; wait for its tty to appear. */
	for (i = 0; i < 50; i++) {
		tty = open("/dev/ttyGS0", O_RDWR | O_NONBLOCK);
		if (tty >= 0)
			break;
		usleep(100000);
	}
	if (tty < 0) {
		klog("gkiw: no /dev/ttyGS0 (%d)\n", errno);
		for (;;)
			sleep(3600);
	}

	{
		struct termios tio;

		if (!tcgetattr(tty, &tio)) {
			cfmakeraw(&tio);
			tcsetattr(tty, TCSANOW, &tio);
		}
	}

	report();
	tty_puts("gkiw> ");
	console_loop();
	return 0;
}

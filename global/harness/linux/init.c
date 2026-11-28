// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal gki_world Linux init: expose a USB ACM serial gadget and hand the
 * console to a shell. No network, no sshd, no auth. Development images only.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/watchdog.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define GADGET "/sys/kernel/config/usb_gadget/g1"
#define TTY "/dev/ttyGS0"
#define HBTTY "/dev/ttyGS1"

/*
 * Userspace owns the PMIC watchdog.  It is only petted while the host keeps
 * sending heartbeats on the second ACM port, so losing the USB link (or the
 * host test harness) resets the phone back into the second stage.
 */
#define GKIW_WDT_TIMEOUT 30
#define GKIW_WDT_HEARTBEAT 5

/*
 * Boot-progress marker for the 2ndstage.  The page is reserved (but mapped)
 * in the Linux DT; /dev/mem writes it uncached so it survives a watchdog
 * reset and can be read with `fastboot oem pstore:...` from U-Boot.
 */
#define GKIW_MARKER_ADDR 0x9c000000
static volatile unsigned int *gkiw_marker;

static void gkiw_mark(unsigned int value)
{
	if (!gkiw_marker) {
		void *p;
		int fd = open("/dev/mem", O_RDWR | O_SYNC);

		if (fd < 0)
			return;
		p = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED,
			 fd, GKIW_MARKER_ADDR);
		close(fd);
		if (p == MAP_FAILED)
			return;
		gkiw_marker = p;
	}
	*gkiw_marker = value;
}

static void logmsg(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
}

/* Log from the detached watchdog daemon; stderr may be the console tty. */
static void klog(const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int fd;
	int len;

	va_start(ap, fmt);
	len = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (len < 0 || len >= (int)sizeof(buf))
		return;

	fd = open("/dev/kmsg", O_WRONLY);
	if (fd < 0)
		return;
	write(fd, buf, len);
	close(fd);
}

static int write_file(const char *path, const char *fmt, ...)
{
	char buf[256];
	va_list ap;
	int fd;
	int len;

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

static void make_dir(const char *path)
{
	if (mkdir(path, 0755) && errno != EEXIST)
		logmsg("gkiw: mkdir %s: %s\n", path, strerror(errno));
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

static void setup_gadget(void)
{
	char udc[64];

	make_dir("/sys/kernel/config");
	mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);

	make_dir(GADGET);
	make_dir(GADGET "/functions");
	make_dir(GADGET "/configs");
	make_dir(GADGET "/strings");
	write_file(GADGET "/idVendor", "0x1b8e");
	write_file(GADGET "/idProduct", "0xfada");
	write_file(GADGET "/bcdUSB", "0x0200");
	write_file(GADGET "/bcdDevice", "0x0100");

	make_dir(GADGET "/strings/0x409");
	write_file(GADGET "/strings/0x409/manufacturer", "gki_world");
	write_file(GADGET "/strings/0x409/product", "gkiw ACM");
	write_file(GADGET "/strings/0x409/serialnumber", "gkiw");

	make_dir(GADGET "/configs/c.1");
	make_dir(GADGET "/configs/c.1/strings/0x409");
	write_file(GADGET "/configs/c.1/strings/0x409/configuration", "ACM");
	write_file(GADGET "/configs/c.1/MaxPower", "250");

	make_dir(GADGET "/functions/acm.gs0");
	make_dir(GADGET "/functions/acm.gs1");

	/*
	 * configfs resolves the symlink target relative to the caller's cwd.
	 * Stand in the gadget root, as the usual shell setup does.
	 */
	if (chdir(GADGET)) {
		logmsg("gkiw: chdir %s: %s\n", GADGET, strerror(errno));
	} else {
		if (symlink("functions/acm.gs0", "configs/c.1/acm.gs0") &&
		    errno != EEXIST)
			logmsg("gkiw: symlink acm.gs0: %s\n", strerror(errno));
		if (symlink("functions/acm.gs1", "configs/c.1/acm.gs1") &&
		    errno != EEXIST)
			logmsg("gkiw: symlink acm.gs1: %s\n", strerror(errno));
	}

	if (first_udc(udc, sizeof(udc))) {
		logmsg("gkiw: no UDC found\n");
		return;
	}
	if (write_file(GADGET "/UDC", "%s", udc))
		logmsg("gkiw: cannot bind %s\n", udc);
	else
		logmsg("gkiw: ACM gadget bound to %s\n", udc);
}

static void install_applets(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		execl("/bin/busybox", "busybox", "--install", "-s", "/bin", NULL);
		_exit(127);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

/*
 * Paint vertical colour bars on /dev/fb0.  The second stage leaves the panel
 * and MDP3 scanout running, so this is a visible proof that Linux owns the
 * framebuffer even without a DRM/KMS driver for the display controller.
 */
static void fb_test_pattern(void)
{
	struct fb_fix_screeninfo fix;
	struct fb_var_screeninfo var;
	static const unsigned int colors[] = {
		0xffffff, 0xffff00, 0x00ffff, 0x00ff00,
		0xff00ff, 0xff0000, 0x0000ff, 0x000000,
	};
	unsigned char *fb;
	int fd, x, y, bytes;

	fd = open("/dev/fb0", O_RDWR);
	if (fd < 0)
		return;
	if (ioctl(fd, FBIOGET_FSCREENINFO, &fix) ||
	    ioctl(fd, FBIOGET_VSCREENINFO, &var)) {
		close(fd);
		return;
	}
	fb = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (fb == MAP_FAILED) {
		close(fd);
		return;
	}

	bytes = var.bits_per_pixel / 8;
	for (y = 0; y < var.yres; y++) {
		unsigned char *line = fb + y * fix.line_length;

		for (x = 0; x < var.xres; x++) {
			unsigned int c =
				colors[x * (sizeof(colors) / sizeof(colors[0])) /
				       var.xres];

			if (bytes == 2) {
				unsigned short p = ((c >> 19) & 0x1f) << 11 |
						   ((c >> 10) & 0x3f) << 5 |
						   ((c >> 3) & 0x1f);
				((unsigned short *)line)[x] = p;
			} else if (bytes == 3) {
				line[x * 3 + 0] = c >> 16;
				line[x * 3 + 1] = c >> 8;
				line[x * 3 + 2] = c;
			} else if (bytes == 4) {
				((unsigned int *)line)[x] = 0xff000000 | c;
			}
		}
	}

	munmap(fb, fix.smem_len);
	close(fd);
	klog("gkiw: framebuffer test pattern drawn\n");
}

/*
 * Own /dev/watchdog and only ping it while heartbeats are arriving on the
 * second ACM port.  The kernel stops its own keepalive as soon as the device
 * is opened, so a host that stops pinging (harness crash, USB unplug, host
 * reboot) gets a reset after GKIW_WDT_TIMEOUT seconds.
 */
static void watchdog_daemon(void)
{
	unsigned int timeout = GKIW_WDT_TIMEOUT;
	struct termios tio;
	int beating = -1;
	unsigned int heartbeats = 0;
	time_t last, last_report;
	int wdt, hb;
	int i;

	/* The console may go away while we are still supposed to reset. */
	signal(SIGHUP, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);

	wdt = open("/dev/watchdog", O_WRONLY);
	if (wdt < 0) {
		klog("gkiw-wdt: no /dev/watchdog: %s\n", strerror(errno));
		return;
	}
	if (ioctl(wdt, WDIOC_SETTIMEOUT, &timeout))
		klog("gkiw-wdt: set timeout failed: %s\n", strerror(errno));
	ioctl(wdt, WDIOC_GETTIMEOUT, &timeout);

	for (i = 0; i < 200; i++) {
		hb = open(HBTTY, O_RDONLY | O_NOCTTY | O_NONBLOCK);
		if (hb >= 0)
			break;
		usleep(50000);
	}
	if (hb < 0) {
		klog("gkiw-wdt: %s missing: %s (watchdog left to the kernel)\n",
		     HBTTY, strerror(errno));
		return;
	}

	if (!tcgetattr(hb, &tio)) {
		cfmakeraw(&tio);
		tcsetattr(hb, TCSANOW, &tio);
	}

	last = time(NULL);
	last_report = last;

	/* Reload the hardware timer with our timeout before waiting. */
	if (ioctl(wdt, WDIOC_KEEPALIVE, 0))
		klog("gkiw-wdt: initial keepalive failed: %s\n", strerror(errno));
	klog("gkiw-wdt: %us timeout, heartbeat on %s\n", timeout, HBTTY);

	for (;;) {
		struct pollfd pfd = {
			.fd = hb,
			.events = POLLIN,
		};
		int now_beating;
		int ret;

		ret = poll(&pfd, 1, 1000);
		if (ret > 0) {
			if (pfd.revents & POLLIN) {
				char buf[64];

				if (read(hb, buf, sizeof(buf)) > 0)
					last = time(NULL);
			}
			if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL))
				usleep(200000);
		}

		now_beating = time(NULL) - last <= GKIW_WDT_HEARTBEAT;
		if (now_beating != beating) {
			klog("gkiw-wdt: host heartbeat %s\n",
			     now_beating ? "started" : "lost");
			beating = now_beating;
		}
		if (now_beating) {
			if (ioctl(wdt, WDIOC_KEEPALIVE, 0))
				klog("gkiw-wdt: keepalive failed: %s\n",
				     strerror(errno));
			heartbeats++;
		}
		if (time(NULL) - last_report >= 10) {
			klog("gkiw-wdt: %d heartbeats, %s\n", heartbeats,
			     now_beating ? "beating" : "waiting");
			last_report = time(NULL);
		}
	}
}

int main(void)
{
	int fd = -1;
	int i;

	make_dir("/dev");
	make_dir("/proc");
	make_dir("/sys");
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	gkiw_mark(0x474b0002);

	setup_gadget();
	gkiw_mark(0x474b0003);

	for (i = 0; i < 200; i++) {
		fd = open(TTY, O_RDWR);
		if (fd >= 0)
			break;
		usleep(50000);
	}
	if (fd < 0) {
		logmsg("gkiw: %s did not appear: %s\n", TTY, strerror(errno));
		for (;;)
			sleep(3600);
	}

	setsid();
	ioctl(fd, TIOCSCTTY, 1);
	dup2(fd, 0);
	dup2(fd, 1);
	dup2(fd, 2);

	install_applets();
	gkiw_mark(0x474b0004);

	/* Start the watchdog owner before the shell takes over the console. */
	if (fork() == 0) {
		watchdog_daemon();
		_exit(0);
	}

	/* Route the loudspeaker once the sound card has appeared. */
	if (fork() == 0) {
		sleep(3);
		execl("/bin/busybox", "busybox", "sh", "-c",
		      "/bin/gkiw-amixer set 'RX3 Digital Volume' 64; "
		      "/bin/gkiw-amixer set 'SPK DAC Switch' 1; "
		      "/bin/gkiw-amixer set 'RX3 MIX1 INP1' 3",
		      NULL);
		_exit(0);
	}

	/* Draw the bars once the VT/fbcon has settled. */
	if (fork() == 0) {
		sleep(3);
		fb_test_pattern();
		_exit(0);
	}

	setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1);
	setenv("HOME", "/", 1);
	setenv("TERM", "linux", 1);

	{
		struct termios tio;

		if (!tcgetattr(fd, &tio)) {
			cfmakeraw(&tio);
			tio.c_oflag |= OPOST | ONLCR;
			tcsetattr(fd, TCSANOW, &tio);
		}
	}

	chdir("/");

	logmsg("\n\ngkiw: USB ACM shell ready on /dev/ttyGS0\n");
	logmsg("gkiw: host: socat - /dev/ttyACM0,raw,echo=0\n");
	logmsg("gkiw: heartbeat: write to /dev/ttyACM1 or the phone resets in %ds\n\n",
	       GKIW_WDT_TIMEOUT);

	execl("/bin/busybox", "busybox", "sh", "-i", NULL);
	logmsg("gkiw: exec busybox failed: %s\n", strerror(errno));
	for (;;)
		sleep(3600);
}

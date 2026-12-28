// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal gki_world Linux init: expose a USB ACM serial gadget and hand the
 * console to a shell. No network, no sshd, no auth. Development images only.
 *
 * The gadget also carries a FunctionFS "ffs.adb" function served by the
 * unauthenticated gkiw-adbd daemon (adbd.c): adb shell / exec-out / push /
 * pull.  If that fails to come up the gadget binds ACM-only and the shell
 * plus host heartbeat below remain the recovery path.
 */

#define _GNU_SOURCE

#include <ctype.h>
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
#include <sys/reboot.h>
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
#ifndef GKIW_WDT_TIMEOUT
#define GKIW_WDT_TIMEOUT 120
#endif
#ifndef GKIW_WDT_HEARTBEAT
#define GKIW_WDT_HEARTBEAT 5
#endif
#ifndef GKIW_WDT_REBOOT
#define GKIW_WDT_REBOOT 10
#endif
/* Give the host time to notice and attach before requiring heartbeats. */
#ifndef GKIW_WDT_ATTACH_GRACE
#define GKIW_WDT_ATTACH_GRACE 60
#endif

/*
 * Some boards hand a running watchdog over from the second stage but have no
 * Linux driver for it (the Exynos9820 is one).  A build can define
 * GKIW_WDT_MMIO_BASE to let the daemon reload the counter through /dev/mem
 * instead; the second stage has already unmasked the PMU reset gate.
 *
 * Only the watchdog page is touched.  Its MMIO page has no kernel mapping on
 * these boards, while the PMU page does: mapping the PMU through /dev/mem
 * creates a Normal-NC alias of an existing Device mapping and the first access
 * faults with SIGBUS.
 */
#ifdef GKIW_WDT_MMIO_BASE
#ifndef GKIW_WDT_MMIO_COUNT
#define GKIW_WDT_MMIO_COUNT 47607	/* 26 MHz * 60 s / (256 * 128) */
#endif
#ifndef GKIW_WDT_MMIO_TIMEOUT
#define GKIW_WDT_MMIO_TIMEOUT 60
#endif

#define GKIW_WTCON	0x00
#define GKIW_WTDAT	0x04
#define GKIW_WTCNT	0x08
#define GKIW_WTCLRINT	0x0c
#define GKIW_WTCON_RSTEN	(1u << 0)
#define GKIW_WTCON_ENABLE	(1u << 5)
#define GKIW_WTCON_DIV128	(3u << 3)
#define GKIW_WTCON_PRESCALE(x)	((x) << 8)

static void klog(const char *fmt, ...);

static volatile unsigned char *wdt_mmio;
static unsigned int wdt_mmio_count;

static void mmio_wdt_ping(void)
{
	*(volatile unsigned int *)(wdt_mmio + GKIW_WTCNT) = wdt_mmio_count;
	*(volatile unsigned int *)(wdt_mmio + GKIW_WTCLRINT) = 1;
}

static int mmio_wdt_init(void)
{
	unsigned int wtcon;
	void *p;
	int fd;

	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0)
		return -1;
	p = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		 GKIW_WDT_MMIO_BASE);
	close(fd);
	if (p == MAP_FAILED)
		return -1;

	wdt_mmio = p;
	wdt_mmio_count = *(volatile unsigned int *)(wdt_mmio + GKIW_WTDAT);
	if (!wdt_mmio_count)
		wdt_mmio_count = GKIW_WDT_MMIO_COUNT;

	*(volatile unsigned int *)(wdt_mmio + GKIW_WTDAT) = wdt_mmio_count;
	wtcon = *(volatile unsigned int *)(wdt_mmio + GKIW_WTCON);
	wtcon |= GKIW_WTCON_ENABLE | GKIW_WTCON_RSTEN | GKIW_WTCON_DIV128 |
		 GKIW_WTCON_PRESCALE(0xff);
	*(volatile unsigned int *)(wdt_mmio + GKIW_WTCON) = wtcon;
	mmio_wdt_ping();
	klog("gkiw-wdt: mmio watchdog at %#lx, count %u\n",
	     (unsigned long)GKIW_WDT_MMIO_BASE, wdt_mmio_count);
	return 0;
}
#endif /* GKIW_WDT_MMIO_BASE */

/*
 * Boot-progress marker for the 2ndstage.  The page is reserved (but mapped)
 * in the Linux DT; /dev/mem writes it uncached so it survives a watchdog
 * reset and can be read with `fastboot oem pstore:...` from U-Boot.
 */
#ifndef GKIW_MARKER_ADDR
#define GKIW_MARKER_ADDR 0x9c000000
#endif
static volatile unsigned int *gkiw_marker;

static void gkiw_mark(unsigned int value)
{
	if (!GKIW_MARKER_ADDR)
		return;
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

/*
 * Log to both the current console and /dev/kmsg.  The console may be the
 * gadget TTY that never appeared, while /dev/kmsg always ends up in the
 * pstore console buffer for the next U-Boot boot.
 */
static void logmsg(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int fd, len;

	va_start(ap, fmt);
	len = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (len <= 0)
		return;
	if (len >= (int)sizeof(buf))
		len = sizeof(buf) - 1;

	fwrite(buf, 1, len, stderr);
	fflush(stderr);

	fd = open("/dev/kmsg", O_WRONLY);
	if (fd >= 0) {
		write(fd, buf, len);
		close(fd);
	}

	/* Mirror to pstore pmsg: survives reset and is readable from the
	 * second stage even when the ramoops console stream is broken. */
	fd = open("/dev/pmsg0", O_WRONLY);
	if (fd >= 0) {
		write(fd, buf, len);
		close(fd);
	}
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
	if (fd >= 0) {
		write(fd, buf, len);
		close(fd);
	}

	/* Mirror to pstore pmsg so daemon/susp-test logs survive a
	 * watchdog reset (see logmsg). */
	fd = open("/dev/pmsg0", O_WRONLY);
	if (fd >= 0) {
		write(fd, buf, len);
		close(fd);
	}
}

/*
 * A failed bring-up must not sit in an infinite sleep until the PMIC
 * watchdog bites: that reset lands in the crash-dump loader.  Log what we
 * know and ask the SoC for a normal reboot, which returns to the second
 * stage with the boot-progress page and the pstore console intact.
 */
static void diag_reboot(const char *why)
{
	klog("gkiw: %s; rebooting for diagnostics\n", why);
	reboot(RB_AUTOBOOT);
	sleep(5);
	reboot(RB_AUTOBOOT);
	for (;;)
		sleep(3600);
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

static int adbd_started;

/*
 * Read a small text file, cut at the first NUL (DT strings), strip
 * trailing whitespace, and sanitize in place to [A-Za-z0-9._-].
 * Returns the length, or -1 when there is no usable content.
 */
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
	/* skip leading dashes from sanitization */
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
 * Derive a unique USB serial: bootloader cmdline first
 * (androidboot.serialno, the standard Android location), then the
 * device tree, then the SoC serial, then /proc/cpuinfo.  A constant
 * fallback keeps old boards working (single device per port).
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

					if (!isalnum(c) && c != '.' && c != '_' &&
					    c != '-')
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

	{
		struct dirent *de;
		DIR *dir = opendir("/sys/devices");

		if (dir) {
			while ((de = readdir(dir)) != NULL) {
				char path[256];

				if (strncmp(de->d_name, "soc", 3))
					continue;
				snprintf(path, sizeof(path),
					 "/sys/devices/%s/serial_number", de->d_name);
				if (read_sanitized(path, out, size) > 0) {
					closedir(dir);
					return;
				}
			}
			closedir(dir);
		}
	}

	fd = open("/proc/cpuinfo", O_RDONLY);
	if (fd >= 0) {
		n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0) {
			char *p;

			buf[n] = '\0';
			p = strstr(buf, "\nSerial");
			if (p && (p = strchr(p, ':')) != NULL) {
				char cand[128];
				size_t j = 0;

				p++;
				while (*p && isspace((unsigned char)*p))
					p++;
				while (p[j] && !isspace((unsigned char)p[j]) &&
				       j < sizeof(cand) - 1) {
					cand[j] = p[j];
					j++;
				}
				cand[j] = '\0';
				for (i = 0; cand[i] && (size_t)i < size - 1; i++)
					out[i] = cand[i];
				out[i] = '\0';
				if (i)
					return;
			}
		}
	}

	snprintf(out, size, "gkiw");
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
		logmsg("gkiw: gkiw-adbd exited (status %#x), restarting\n",
		       status);
		sleep(1);
	}
	_exit(0);
}

/*
 * Start the adbd supervisor and wait (bounded) for the daemon to
 * report that its FunctionFS descriptors are in.  Returns 0 when
 * the daemon is ready to have the UDC bound.
 */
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

#ifndef GKIW_USB_VID
#define GKIW_USB_VID "0x18d1"
#endif
#ifndef GKIW_USB_PID
#define GKIW_USB_PID "0x4ee7"
#endif

static void gkiw_cmdline_param(const char *key, char *out, size_t size,
			       const char *def)
{
	char buf[1024];
	int fd, n;

	snprintf(out, size, "%s", def);
	fd = open("/proc/cmdline", O_RDONLY);
	if (fd < 0)
		return;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return;
	buf[n] = '\0';

	char *p = strstr(buf, key);
	if (!p)
		return;
	p += strlen(key);
	size_t j = 0;
	while (p[j] && !isspace((unsigned char)p[j]) && j < size - 1) {
		out[j] = p[j];
		j++;
	}
	if (j)
		out[j] = '\0';
}

static void setup_gadget(void)
{
	char udc[64];
	char serial[64];
	char usb_vid[16];
	char usb_pid[16];
	int i;
	int ffs_ok = 0;
	pid_t adbd_sup = -1;

	gkiw_serial(serial, sizeof(serial));
	gkiw_cmdline_param("gkiw.usb_vid=", usb_vid, sizeof(usb_vid),
			   GKIW_USB_VID);
	gkiw_cmdline_param("gkiw.usb_pid=", usb_pid, sizeof(usb_pid),
			   GKIW_USB_PID);

	make_dir("/sys/kernel/config");
	mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);

	make_dir(GADGET);
	make_dir(GADGET "/functions");
	make_dir(GADGET "/configs");
	make_dir(GADGET "/strings");
	/*
	 * Default to Google VID/PID for adb (18d1:4ee7), overridable via
	 * GKIW_USB_VID/PID or gkiw.usb_vid=/gkiw.usb_pid= (e.g. to reuse an
	 * existing Windows WinUSB binding like 18d1:d00d).
	 */
	write_file(GADGET "/idVendor", "%s", usb_vid);
	write_file(GADGET "/idProduct", "%s", usb_pid);
	write_file(GADGET "/bcdUSB", "0x0200");
	write_file(GADGET "/bcdDevice", "0x0100");

	make_dir(GADGET "/strings/0x409");
	write_file(GADGET "/strings/0x409/manufacturer", "gki_world");
	write_file(GADGET "/strings/0x409/product", "gkiw ACM");
	write_file(GADGET "/strings/0x409/serialnumber", "%s", serial);

	make_dir(GADGET "/configs/c.1");
	make_dir(GADGET "/configs/c.1/strings/0x409");
	write_file(GADGET "/configs/c.1/strings/0x409/configuration", "ACM");
	write_file(GADGET "/configs/c.1/MaxPower", "250");

	make_dir(GADGET "/functions/acm.gs0");
	make_dir(GADGET "/functions/acm.gs1");

	/*
	 * FunctionFS for adbd.  The mountpoint name ("adb") must match
	 * the function instance ("ffs.adb").  Failure here (e.g. a
	 * kernel without CONFIG_USB_F_FS) only loses adb; the ACM
	 * gadget below still binds.
	 */
	make_dir("/dev/usb-ffs");
	make_dir("/dev/usb-ffs/adb");
	/*
	 * 6.x kernels look the ffs dev up by name at mount time
	 * (ffs_acquire_dev): the configfs instance must exist first.
	 */
	make_dir(GADGET "/functions/ffs.adb");
	if (mount("adb", "/dev/usb-ffs/adb", "functionfs", 0, NULL) == 0) {
		ffs_ok = 1;
	} else {
		logmsg("gkiw: mount functionfs: %s (no adb gadget)\n",
		       strerror(errno));
	}

	/*
	 * configfs resolves the symlink target relative to the caller's cwd.
	 * Stand in the gadget root, as the usual shell setup does.
	 */
	if (chdir(GADGET)) {
		logmsg("gkiw: chdir %s: %s\n", GADGET, strerror(errno));
	} else {
		/*
		 * acm.gs0 (the shell) links only as the no-adb fallback
		 * below: 2xACM+FFS needs 5 IN endpoints, more than this
		 * UDC has.  gs1 (heartbeat) always links.
		 */
		/* acm.gs0/gs1 link only in the no-adb fallback below. */
		if (ffs_ok &&
		    symlink("functions/ffs.adb", "configs/c.1/ffs.adb") &&
		    errno != EEXIST)
			logmsg("gkiw: symlink ffs.adb: %s\n", strerror(errno));
	}

	/*
	 * Start adbd and wait for its FunctionFS descriptors before
	 * binding the UDC: enumeration must not happen against a
	 * function whose endpoints are not ready.  On failure drop
	 * the function and bind ACM-only (the recovery path).
	 */
	if (ffs_ok) {
		if (!start_adbd(serial, &adbd_sup)) {
			adbd_started = 1;
			logmsg("gkiw: adbd ready (serial %s)\n", serial);
		} else {
			logmsg("gkiw: adbd not ready, continuing ACM-only\n");
			unlink(GADGET "/configs/c.1/ffs.adb");
			if (adbd_sup > 0) {
				kill(adbd_sup, SIGTERM);
				waitpid(adbd_sup, NULL, 0);
			}
			ffs_ok = 0;
		}
	}
	if (!ffs_ok && chdir(GADGET) == 0) {
		if (symlink("functions/acm.gs0", "configs/c.1/acm.gs0") &&
		    errno != EEXIST)
			logmsg("gkiw: symlink acm.gs0: %s\n", strerror(errno));
		if (symlink("functions/acm.gs1", "configs/c.1/acm.gs1") &&
		    errno != EEXIST)
			logmsg("gkiw: symlink acm.gs1: %s\n", strerror(errno));
	}

	for (i = 0; i < 200; i++) {
		if (!first_udc(udc, sizeof(udc)))
			break;
		usleep(50000);
	}
	if (i == 200) {
		logmsg("gkiw: no UDC found\n");
		return;
	}
	if (write_file(GADGET "/UDC", "%s", udc))
		logmsg("gkiw: cannot bind %s\n", udc);
	else
		logmsg("gkiw: ACM gadget bound to %s\n", udc);
}

/*
 * The stock firmware partition is a vfat image on the UFS.  Mount it and
 * expose the modem/ADSP/SLPI/WCN blobs through /lib/firmware, so the
 * remoteproc drivers can boot from the stock firmware without copying tens
 * of megabytes into the initramfs.  Then start the coprocessors whose first
 * probe ran before the firmware was available.
 */
/* The WCN3990 firmware crashes without the DIAG router on QRTR. */
static void start_diag_router(void)
{
	pid_t pid = fork();

	if (pid == 0) {
		execl("/usr/bin/diag-router", "diag-router", NULL);
		_exit(127);
	}
}

/* The modem reads its EFS partitions through rmtfs over QRTR. */
static void start_rmtfs(void)
{
	make_dir("/mnt/efs");
	system("ln -sf /dev/sdf1 /mnt/efs/modem_fs1; "
	       "ln -sf /dev/sdf2 /mnt/efs/modem_fs2; "
	       "ln -sf /dev/sdf3 /mnt/efs/modem_fsc; "
	       "ln -sf /dev/sdf4 /mnt/efs/modem_fsg");
	if (fork() == 0) {
		execl("/usr/bin/rmtfs", "rmtfs", "-o", "/mnt/efs", NULL);
		_exit(127);
	}
}

static void start_adsprpcd(void)
{
	if (fork() == 0) {
		/* rfsa resolves qcom/msm8998/fxtec/... relative to this. */
		chdir("/lib/firmware");
		execl("/usr/sbin/adsprpcd", "adsprpcd", NULL);
		_exit(127);
	}
}

static void stock_firmware(void)
{
	int ret;

	make_dir("/mnt/sde18");
	if (mount("/dev/sde18", "/mnt/sde18", "ext4", MS_RDONLY, NULL)) {
		logmsg("gkiw: mount /dev/sde18: %s\n", strerror(errno));
	} else {
		system("mkdir -p /usr/lib/rfsa /vendor/lib/rfsa; "
		       "ln -sf /mnt/sde18/lib/rfsa/adsp /usr/lib/rfsa/adsp; "
		       "ln -sf /mnt/sde18/lib/rfsa/adsp /vendor/lib/rfsa/adsp");
	}

	make_dir("/mnt/sde5");
	ret = mount("/dev/sde5", "/mnt/sde5", "vfat", MS_RDONLY, NULL);
	if (ret) {
		logmsg("gkiw: mount /dev/sde5: %s\n", strerror(errno));
		return;
	}
	system("mkdir -p /firmware /vendor/firmware_mnt; "
	       "ln -sf /mnt/sde5/image /firmware/image; "
	       "ln -sf /mnt/sde5/image /vendor/firmware_mnt/image");
	make_dir("/lib/firmware");

	ret = system(
		"for f in /mnt/sde5/image/*; do "
		"b=${f##*/}; "
		"case \"$b\" in "
		"modem.*|mba.*|adsp.*|slpi.*|wlanmdsp.*|bdwlan.*|adspr.*|adspua.*) "
		"ln -sf \"$f\" \"/lib/firmware/$b\";; "
		"esac; "
		"done; "
		"for f in /mnt/sde5/image/slpi_v2.*; do "
		"b=${f##*/}; "
		"ln -sf \"$f\" \"/lib/firmware/slpi.${b#slpi_v2.}\"; "
		"done; "
		"for r in /sys/class/remoteproc/remoteproc*; do "
		"[ -e \"$r/state\" ] && echo start > \"$r/state\"; "
		"done");
	if (ret)
		logmsg("gkiw: stock firmware setup returned %d\n", ret);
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
 * Own the watchdog and only ping it while heartbeats are arriving on the
 * second ACM port.  With a /dev/watchdog driver, opening the device stops the
 * kernel's own keepalive; with the MMIO fallback, the second stage's timer is
 * simply reloaded here.  Either way a host that stops pinging (harness crash,
 * USB unplug, host reboot) gets a reset.
 */
static void apcs_wdt_disarm(void);

/*
 * Heartbeat staleness is measured in monotonic time: CLOCK_MONOTONIC
 * stops across s2idle, so suspend duration does not count as host
 * silence (the host physically cannot pet while USB is suspended).
 */
static time_t mono_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec;
}

static void watchdog_daemon(void)
{
	unsigned int timeout = GKIW_WDT_TIMEOUT;
	struct termios tio;
	int beating = -1;
	int ever_beating = 0;
	unsigned int heartbeats = 0;
	time_t attached, last, last_report, last_arm, last_stamp = 0;
	time_t last_field_stamp = 0;
	int field_enabled;
	int wdt = -1, hb, wdt2 = -1;
	const char *wdt2_path = "/dev/watchdog";
	int mmio = 0;
	int i;

	/* The console may go away while we are still supposed to reset. */
	signal(SIGHUP, SIG_IGN);
	signal(SIGPIPE, SIG_IGN);

	/*
	 * Explicit field opt-in: only images with this marker honour the
	 * stamp written by an on-device field app (e.g. gkiw-gnss-screen).
	 * The app still has to actively stamp /gkiw-field-heartbeat; if it
	 * exits or hangs the normal host-loss reset still fires.
	 */
	field_enabled = !access("/etc/gkiw/field-heartbeat", R_OK);
	if (field_enabled)
		klog("gkiw-wdt: field heartbeat stamp enabled\n");

	/*
	 * Prefer the PM8998 PON watchdog (watchdog1): the AP/KPSS block is
	 * the one that does not bite reliably on this board.  The PMIC
	 * hard reset lands in EDL/ABL, which the host loop can recover.
	 */
	/*
	 * The watchdog driver may still be probing when init starts
	 * (deferred probe); retry briefly instead of giving up and
	 * leaving the kernel watchdog core pinging the hardware timer
	 * forever with no userspace owner.
	 */
	for (i = 0; i < 300 && wdt < 0; i++) {
		const char *path = "/dev/watchdog1";

		wdt = open(path, O_WRONLY);
		if (wdt < 0) {
			wdt2_path = "/dev/watchdog1";
			path = "/dev/watchdog";
			wdt = open(path, O_WRONLY);
		}
		if (wdt < 0) {
			path = "/dev/watchdog0";
			wdt = open(path, O_WRONLY);
		}
		if (wdt >= 0)
			klog("gkiw-wdt: opened %s\n", path);
		if (wdt < 0)
			usleep(100000);
	}
	if (wdt < 0) {
#ifdef GKIW_WDT_MMIO_BASE
		if (!mmio_wdt_init()) {
			mmio = 1;
			timeout = GKIW_WDT_MMIO_TIMEOUT;
		} else
#endif
		{
			klog("gkiw-wdt: no /dev/watchdog1/0: %s\n", strerror(errno));
			return;
		}
	}
	if (!mmio) {
		if (ioctl(wdt, WDIOC_SETTIMEOUT, &timeout))
			klog("gkiw-wdt: set timeout failed: %s\n", strerror(errno));
		ioctl(wdt, WDIOC_GETTIMEOUT, &timeout);
	}

	/* Feed the APCS watchdog from the start: the kernel driver arms
	 * it at probe (~30s) and it bites while we wait for the tty. */
	wdt2 = open(wdt2_path, O_WRONLY);
	if (wdt2 >= 0)
		ioctl(wdt2, WDIOC_KEEPALIVE, 0);

	if (adbd_started) {
		/* Heartbeat via /gkiw-heartbeat stamps (host: adb exec-out pet-wdt). */
		hb = -1;
	} else {
		/* Explicit petting only: never feed the watchdog while
		 * waiting for the heartbeat tty to appear. */
		for (i = 0; i < 600; i++) {
			hb = open(HBTTY, O_RDONLY | O_NOCTTY | O_NONBLOCK);
			if (hb >= 0)
				break;
			usleep(50000);
		}
	}
	if (!adbd_started && hb < 0) {
		/*
		 * No heartbeat tty: never feed the watchdog autonomously.
		 * Sleeping with the fd open lets the hardware timer bite
		 * (the kernel watchdog is nowayout, so even exit/close
		 * would keep it armed).
		 */
		klog("gkiw-wdt: %s missing: %s (not feeding watchdog)\n",
		     HBTTY, strerror(errno));
		for (;;)
			sleep(3600);
	}

	if (!tcgetattr(hb, &tio)) {
		cfmakeraw(&tio);
		tcsetattr(hb, TCSANOW, &tio);
	}

	attached = mono_now();
	last = attached;
	last_report = last;
	last_arm = last;

	/* Reload the hardware timer with our timeout before waiting. */
#ifdef GKIW_WDT_MMIO_BASE
	if (mmio)
		mmio_wdt_ping();
	else
#endif
	if (ioctl(wdt, WDIOC_KEEPALIVE, 0))
		klog("gkiw-wdt: initial keepalive failed: %s\n", strerror(errno));
	/* Also feed the APCS watchdog if the kernel claimed it: it re-arms
	 * across s2idle power collapse and bites ~20s after resume. */
	if (wdt2 >= 0)
		ioctl(wdt2, WDIOC_KEEPALIVE, 0);
	klog("gkiw-wdt: %us timeout, heartbeat on %s\n", timeout,
	     adbd_started ? "/gkiw-heartbeat" : HBTTY);

	for (;;) {
		struct pollfd pfd;
		int now_beating;
		int ret;

		/*
		 * The USB gadget tty is re-created across suspend/resume; the
		 * old fd gets POLLHUP.  Reopen it so the host heartbeat can
		 * resume instead of letting the PMIC watchdog expire.
		 */
		if (!adbd_started && hb < 0) {
			for (i = 0; i < 200; i++) {
				hb = open(HBTTY, O_RDONLY | O_NOCTTY | O_NONBLOCK);
				if (hb >= 0)
					break;
				usleep(50000);
			}
			if (hb >= 0) {
				if (!tcgetattr(hb, &tio)) {
					cfmakeraw(&tio);
					tcsetattr(hb, TCSANOW, &tio);
				}
				klog("gkiw-wdt: reconnected heartbeat on %s\n",
				     HBTTY);
			}
		}

		pfd.fd = hb;
		pfd.events = POLLIN;
		ret = poll(&pfd, 1, 1000);
		if (ret > 0) {
			if (pfd.revents & POLLIN) {
				char buf[64];

				if (read(hb, buf, sizeof(buf)) > 0)
					last = mono_now();
			}
			if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
				close(hb);
				hb = -1;
			}
		}

		if (adbd_started) {
			struct stat st;

			/*
			 * The stamp mtime is realtime; convert its last
			 * change to monotonic time (see mono_now).
			 */
			if (stat("/gkiw-heartbeat", &st) == 0 &&
			    st.st_mtime != last_stamp) {
				last_stamp = st.st_mtime;
				last = mono_now();
			}
			if (field_enabled &&
			    stat("/gkiw-field-heartbeat", &st) == 0 &&
			    st.st_mtime != last_field_stamp) {
				last_field_stamp = st.st_mtime;
				last = mono_now();
			}
		}
		/*
		 * The APCS wdt enable resets with its power domain across
		 * s2idle and bites ~20s after resume; disarm it every loop
		 * (incl. the first post-thaw iteration, before beating).
		 */
		apcs_wdt_disarm();
		now_beating = mono_now() - last <= GKIW_WDT_HEARTBEAT;
		if (now_beating)
			ever_beating = 1;
		if (now_beating != beating) {
			klog("gkiw-wdt: host heartbeat %s\n",
			     now_beating ? "started" : "lost");
			beating = now_beating;
		}
		/*
		 * Explicit petting only: the host holder stamps
		 * /gkiw-heartbeat (adbd) or writes the ACM heartbeat tty
		 * every second.  No autonomous feeding anywhere: if the
		 * host goes away, the hardware timer bites within its
		 * timeout and unwedges the device.
		 */
		if (now_beating) {
#ifdef GKIW_WDT_MMIO_BASE
			if (mmio)
				mmio_wdt_ping();
			else
#endif
			if (ioctl(wdt, WDIOC_KEEPALIVE, 0))
				klog("gkiw-wdt: keepalive failed: %s\n",
				     strerror(errno));
			if (wdt2 >= 0)
				ioctl(wdt2, WDIOC_KEEPALIVE, 0);
			heartbeats++;
		} else if (mono_now() - last > GKIW_WDT_REBOOT) {
			/*
			 * Do not wait for the hardware watchdog: its reset
			 * path can land in ABL's fastboot.  A normal reboot
			 * goes through PSCI and ABL boots the second stage.
			 */
			klog("gkiw-wdt: host lost for %ds, rebooting\n",
			     GKIW_WDT_REBOOT);
					reboot(RB_AUTOBOOT);
			sleep(5);
			reboot(RB_AUTOBOOT);
			/* Stop feeding but keep the fd open so the
			 * hardware watchdog stays armed and bites. */
			for (;;)
				sleep(3600);
		}
		if (mono_now() - last_report >= 10) {
			klog("gkiw-wdt: %d heartbeats, %s\n", heartbeats,
			     now_beating ? "beating" : "waiting");
			last_report = mono_now();
		}
	}
}

/*
 * U-Boot arms the APCS watchdog (0xb017000) before booting Linux and expects
 * the OS to take it over.  There is no driver for it in this build, and its
 * clock keeps running across s2idle, so it bites the SoC about 20 s after a
 * resume.  Linux uses the PMIC PON watchdog as its safety net, so disarm the
 * APCS one for good.
 */
#define APCS_WDT_BASE	0xb017000
#define APCS_WDT_EN	0x08

static int apcs_wdt_is_qcom(void)
{
	char buf[256];
	int fd, n, i;

	fd = open("/proc/device-tree/compatible", O_RDONLY);
	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf));
	close(fd);
	if (n < 4)
		return 0;
	/*
	 * MSM8998/APQ8098 (0x17817000) and SDM670/SDM710 (0x17980000) have
	 * their APSS watchdog elsewhere (owned by the qcom-wdt driver);
	 * 0xb017000 is not a watchdog there, and accessing it stalls the bus.
	 */
	for (i = 0; i + 11 <= n; i++)
		if (!memcmp(buf + i, "qcom,sdm670", 11) ||
		    !memcmp(buf + i, "qcom,sdm710", 11))
			return 0;
	for (i = 0; i + 12 <= n; i++)
		if (!memcmp(buf + i, "qcom,msm8998", 12) ||
		    !memcmp(buf + i, "qcom,apq8098", 12))
			return 0;
	for (i = 0; i + 4 <= n; i++)
		if (!memcmp(buf + i, "qcom", 4))
			return 1;
	return 0;
}

static void apcs_wdt_disarm(void)
{
	static int disarm_logged;
	volatile unsigned int *en;
	void *base;
	int fd;

	/* If Linux bound a watchdog driver to 0xb017000, leave it alone so
	 * we don't disarm the very /dev/watchdog we are feeding. */
	if (!access("/sys/bus/platform/devices/b017000.watchdog/driver", F_OK))
		return;

	/* The APCS block only exists on QCOM; poking 0xb017000 via
	 * /dev/mem on other SoCs (e.g. exynos9820) raises an SError
	 * and panics PID 1 during early init. */
	if (!apcs_wdt_is_qcom())
		return;

	fd = open("/dev/mem", O_RDWR | O_SYNC);

	if (fd < 0) {
		klog("gkiw: no /dev/mem to disarm APCS wdt: %s\n",
		     strerror(errno));
		return;
	}
	base = mmap(NULL, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		    APCS_WDT_BASE);
	if (base == MAP_FAILED) {
		klog("gkiw: cannot map APCS wdt: %s\n", strerror(errno));
	} else {
		en = (volatile unsigned int *)((char *)base + APCS_WDT_EN);
		*en = 0;
		if (!disarm_logged) {
			disarm_logged = 1;
			klog("gkiw: APCS watchdog disarmed\n");
		}
		munmap(base, 0x1000);
	}
	close(fd);
}

int main(void)
{
	int fd = -1;
	int i;

	make_dir("/dev");
	make_dir("/proc");
	make_dir("/sys");
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	/* adbd needs devpts for forkpty shells. */
	make_dir("/dev/pts");
	mount("devpts", "/dev/pts", "devpts", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	make_dir("/sys/fs/pstore");
	mount("pstore", "/sys/fs/pstore", "pstore", 0, NULL);
	gkiw_mark(0x474b0002);

	apcs_wdt_disarm();

	/* TEMP s2idle test: if /gkiw-susp-test exists, suspend at +45s. */
	if (!access("/gkiw-susp-test", F_OK) && fork() == 0) {
		char buf[64];
		long long now = 0;
		int fd;
		ssize_t n;

		klog("gkiw: susp-test armed\n");
		sleep(45);
		fd = open("/sys/power/mem_sleep", O_WRONLY);
		if (fd >= 0) {
			if (write(fd, "s2idle", 6) < 0)
				klog("gkiw: susp-test mem_sleep write failed: %s\n", strerror(errno));
			close(fd);
		}
		fd = open("/sys/class/rtc/rtc0/since_epoch", O_RDONLY);
		if (fd >= 0) {
			n = read(fd, buf, sizeof(buf) - 1);
			if (n > 0) {
				buf[n] = 0;
				now = strtoll(buf, NULL, 10);
			}
			close(fd);
		}
		klog("gkiw: susp-test going down now=%lld\n", now);
		snprintf(buf, sizeof(buf), "%lld", now + 12);
		fd = open("/sys/class/rtc/rtc0/wakealarm", O_WRONLY);
		if (fd >= 0) {
			if (write(fd, buf, strlen(buf)) < 0)
				klog("gkiw: susp-test wakealarm failed: %s\n", strerror(errno));
			close(fd);
		}
		fd = open("/sys/power/state", O_WRONLY);
		if (fd >= 0) {
			if (write(fd, "mem", 3) < 0)
				klog("gkiw: susp-test state write failed: %s\n", strerror(errno));
			close(fd);
		}
		klog("gkiw: susp-test resumed\n");
		_exit(0);
	}

	/*
	 * Run optional early hook before USB gadget setup so out-of-tree
	 * modules (e.g. charger/VBUS regulators) can probe before UDC binds.
	 */
	if (!access("/etc/gkiw/early.sh", R_OK)) {
		pid_t ep = fork();

		if (ep == 0) {
			execl("/bin/busybox", "sh", "/etc/gkiw/early.sh", NULL);
			_exit(127);
		}
		if (ep > 0)
			waitpid(ep, NULL, 0);
	}

	setup_gadget();
	gkiw_mark(0x474b0003);

	if (!adbd_started) {
		for (i = 0; i < 600; i++) {
			fd = open(TTY, O_RDWR);
			if (fd >= 0)
				break;
			usleep(50000);
		}
		if (fd < 0) {
			logmsg("gkiw: %s did not appear: %s\n", TTY, strerror(errno));
#ifndef GKIW_SUSP_TEST
			diag_reboot("USB ACM tty did not appear");
#endif
		}

		setsid();
		ioctl(fd, TIOCSCTTY, 1);
		dup2(fd, 0);
		dup2(fd, 1);
		dup2(fd, 2);
	}

	install_applets();
#if 0
	start_diag_router(); /* AC50FHE: suspected modem SSR trigger, keep off */
#endif
	/*
	 * Modem ownership stays with the device boot hook
	 * (/etc/gkiw/boot.sh -> gkiw-modem-up): a second rmtfs here, or
	 * stock-firmware symlinks over /lib/firmware, races the hook and
	 * puts the modem into an SSR loop.  (AC50FHE, verified)
	 */
#if 0
	start_rmtfs();
	stock_firmware();
	start_adsprpcd();
#endif
	gkiw_mark(0x474b0004);

	/* Start the watchdog owner before the shell takes over the console. */
	if (fork() == 0) {
		watchdog_daemon();
		_exit(0);
	}

	/* Device-specific boot hook (e.g. audio routing) from the overlay. */
	if (fork() == 0) {
		sleep(2);
		if (!access("/etc/gkiw/boot.sh", R_OK))
			execl("/bin/busybox", "busybox", "sh",
			      "/etc/gkiw/boot.sh", NULL);
		_exit(0);
	}

	/* Bring up WiFi if the initramfs carries a generated config. */
	if (!access("/etc/wpa_supplicant/wpa_supplicant.conf", R_OK) &&
	    !access("/bin/gkiw-wifi-up", X_OK)) {
		if (fork() == 0) {
			sleep(2);
			execl("/bin/busybox", "busybox", "sh",
			      "/bin/gkiw-wifi-up", NULL);
			_exit(0);
		}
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

	if (!adbd_started) {
		logmsg("\n\ngkiw: USB ACM shell ready on /dev/ttyGS0\n");
		logmsg("gkiw: host: socat - /dev/ttyACM0,raw,echo=0\n");
	}
	logmsg("gkiw: heartbeat: write to /dev/ttyACM1 or the phone resets in %ds\n\n",
	       GKIW_WDT_TIMEOUT);
	if (adbd_started)
		logmsg("gkiw: adb available (unauthenticated, dev only): "
		       "adb shell / exec-out / push / pull\n\n");

	if (adbd_started) {
		/* No ACM shell in this composite: adbd is the console. */
		for (;;)
			sleep(3600);
	}

	/*
	 * Keep the init as PID 1 and run the console shell as a child.  The
	 * USB console hangs up across suspend/resume; if the shell were PID 1
	 * its exit would panic the kernel.  Restart it instead, so the device
	 * stays alive and the watchdog can do its job.
	 */
	for (;;) {
		pid_t p;
		int cfd = -1;
		int j;

		/*
		 * The gadget console is re-created across suspend/resume, so
		 * the fd opened at boot goes stale.  Reopen the current
		 * /dev/ttyGS0 before each shell so the console comes back
		 * after a resume.
		 */
		for (j = 0; j < 200; j++) {
			cfd = open(TTY, O_RDWR | O_NOCTTY);
			if (cfd >= 0)
				break;
			usleep(50000);
		}
		if (cfd >= 0) {
			ioctl(cfd, TIOCSCTTY, 1);
			dup2(cfd, 0);
			dup2(cfd, 1);
			dup2(cfd, 2);
			if (cfd > 2)
				close(cfd);
		}

		p = fork();
		if (p == 0) {
			signal(SIGHUP, SIG_IGN);
			signal(SIGPIPE, SIG_IGN);
			execl("/bin/busybox", "busybox", "sh", "-i", NULL);
			_exit(1);
		}
		if (p > 0)
			waitpid(p, NULL, 0);
		else
			sleep(1);
	}
}

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal static PID 1 for Asus P028 (MT8163) mainline Linux bringup.
 *
 * Mounts /proc, /sys, /dev, /sys/kernel/config, binds a USB configfs ACM
 * gadget (18d1:d001 -> /dev/ttyGS0), and serves a lightweight command loop
 * with a strictly host-petted TOPRGU watchdog via /dev/mem.
 *
 * Supported commands on /dev/ttyGS0 (newline-terminated):
 *   pet                  kick TOPRGU (0x10007008 <- 0x1971)
 *   reboot               immediate TOPRGU SWRST (0x10007014 <- 0x1209)
 *   uname                print kernel release/machine
 *   dmesg                dump kernel ring buffer (klogctl)
 *   cat <path>           print file contents
 *   ls <path>            list directory entries
 *   peek <addr> [count]  read 32-bit physical words via /dev/mem
 *   write <path> <val>   write string to a file (sysfs/proc)
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define MTK_WDT_BASE		0x10007000UL
#define MTK_WDT_RESTART		0x08
#define MTK_WDT_SWRST		0x14
#define WDT_RESTART_KEY		0x1971U
#define WDT_SWRST_KEY		0x1209U

static volatile uint32_t *g_wdt;
static int g_mem_fd = -1;

static void log_msg(const char *msg)
{
	int fd;
	ssize_t ignored;

	fd = open("/dev/kmsg", O_WRONLY);
	if (fd >= 0) {
		ignored = write(fd, msg, strlen(msg));
		close(fd);
	}
	fd = open("/dev/pmsg0", O_WRONLY);
	if (fd >= 0) {
		ignored = write(fd, msg, strlen(msg));
		close(fd);
	}
	(void)ignored;
}

static int write_file(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY | O_TRUNC);
	ssize_t rc;

	if (fd < 0)
		return -errno;
	rc = write(fd, val, strlen(val));
	close(fd);
	return rc < 0 ? -errno : 0;
}

static void find_udc(char *buf, size_t len)
{
	DIR *d = opendir("/sys/class/udc");
	struct dirent *de;

	buf[0] = '\0';
	if (!d)
		return;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.')
			continue;
		snprintf(buf, len, "%.127s", de->d_name);
		break;
	}
	closedir(d);
}

static volatile sig_atomic_t g_adbd_stop;

static void on_sigterm(int sig)
{
	(void)sig;
	g_adbd_stop = 1;
}

static void adbd_supervisor(const char *serial, int pfd[2])
{
	signal(SIGTERM, on_sigterm);
	signal(SIGPIPE, SIG_DFL);
	setenv("GKIW_ADBD_SERIAL", serial, 1);
	setenv("GKIW_ADBD_SHELL", "/bin/sh", 1);
	setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1);
	close(pfd[0]);

	while (!g_adbd_stop) {
		char fdstr[16];
		pid_t pid;
		int status = 0;

		snprintf(fdstr, sizeof(fdstr), "%d", pfd[1]);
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
		while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
			if (g_adbd_stop) {
				kill(pid, SIGTERM);
				waitpid(pid, &status, 0);
				break;
			}
		}
		if (g_adbd_stop)
			break;
		log_msg("gkiw-p028: gkiw-adbd exited, restarting\n");
		sleep(1);
	}
	_exit(0);
}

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

static int setup_usb_gadget(const char *udc)
{
	const char *g = "/sys/kernel/config/usb_gadget/g1";
	const char *serial = "p028-linux";
	int ffs_ok = 0;
	pid_t sup = -1;
	char path[256];
	int rc;

	mkdir(g, 0755);
	write_file("/sys/kernel/config/usb_gadget/g1/idVendor", "0x18d1\n");
	write_file("/sys/kernel/config/usb_gadget/g1/idProduct", "0x4ee7\n");
	write_file("/sys/kernel/config/usb_gadget/g1/bcdDevice", "0x0100\n");
	write_file("/sys/kernel/config/usb_gadget/g1/bcdUSB", "0x0200\n");

	mkdir("/sys/kernel/config/usb_gadget/g1/strings/0x409", 0755);
	write_file("/sys/kernel/config/usb_gadget/g1/strings/0x409/serialnumber",
		   "p028-linux\n");
	write_file("/sys/kernel/config/usb_gadget/g1/strings/0x409/manufacturer",
		   "gki_world\n");
	write_file("/sys/kernel/config/usb_gadget/g1/strings/0x409/product",
		   "Asus P028 Linux\n");

	mkdir("/sys/kernel/config/usb_gadget/g1/configs/c.1", 0755);
	mkdir("/sys/kernel/config/usb_gadget/g1/configs/c.1/strings/0x409", 0755);
	write_file("/sys/kernel/config/usb_gadget/g1/configs/c.1/strings/0x409/configuration",
		   "adb\n");
	write_file("/sys/kernel/config/usb_gadget/g1/configs/c.1/MaxPower", "500\n");

	mkdir("/dev/usb-ffs", 0755);
	mkdir("/dev/usb-ffs/adb", 0755);
	mkdir("/sys/kernel/config/usb_gadget/g1/functions/ffs.adb", 0755);
	if (mount("adb", "/dev/usb-ffs/adb", "functionfs", 0, NULL) == 0 &&
	    access("/bin/gkiw-adbd", X_OK) == 0) {
		rc = symlink("/sys/kernel/config/usb_gadget/g1/functions/ffs.adb",
			     "/sys/kernel/config/usb_gadget/g1/configs/c.1/ffs.adb");
		(void)rc;
		if (start_adbd(serial, &sup) == 0) {
			ffs_ok = 1;
			log_msg("gkiw-p028: adbd ready (18d1:4ee7)\n");
		} else {
			unlink("/sys/kernel/config/usb_gadget/g1/configs/c.1/ffs.adb");
			if (sup > 0) {
				kill(sup, SIGTERM);
				waitpid(sup, NULL, 0);
			}
			log_msg("gkiw-p028: adbd failed, falling back to ACM\n");
		}
	}

	if (!ffs_ok) {
		write_file("/sys/kernel/config/usb_gadget/g1/idProduct", "0xd001\n");
		write_file("/sys/kernel/config/usb_gadget/g1/configs/c.1/strings/0x409/configuration",
			   "acm\n");
		mkdir("/sys/kernel/config/usb_gadget/g1/functions/acm.usb0", 0755);
		rc = symlink("/sys/kernel/config/usb_gadget/g1/functions/acm.usb0",
			     "/sys/kernel/config/usb_gadget/g1/configs/c.1/acm.usb0");
		(void)rc;
	}

	snprintf(path, sizeof(path), "%s/UDC", g);
	write_file(path, udc);
	return ffs_ok;
}

static void wdt_init(void)
{
	void *p;

	g_mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (g_mem_fd < 0)
		return;
	p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
		 g_mem_fd, MTK_WDT_BASE);
	if (p != MAP_FAILED)
		g_wdt = (volatile uint32_t *)p;
}

static void wdt_pet(void)
{
	if (g_wdt)
		g_wdt[MTK_WDT_RESTART / 4] = WDT_RESTART_KEY;
}

static void write_all(int fd, const char *buf, size_t len)
{
	size_t off = 0;

	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);

		if (n <= 0) {
			if (n < 0 && (errno == EAGAIN || errno == EINTR)) {
				usleep(1000);
				continue;
			}
			break;
		}
		off += (size_t)n;
	}
}

static void reply(int fd, const char *s)
{
	write_all(fd, s, strlen(s));
}

static void cmd_cat(int out, const char *path)
{
	int fd = open(path, O_RDONLY);
	char buf[1024];
	ssize_t n;

	if (fd < 0) {
		snprintf(buf, sizeof(buf), "ERR open %s: %d\n", path, errno);
		reply(out, buf);
		return;
	}
	while ((n = read(fd, buf, sizeof(buf))) > 0)
		write_all(out, buf, (size_t)n);
	close(fd);
	reply(out, "\n");
}

static void cmd_ls(int out, const char *path)
{
	DIR *d = opendir(path);
	struct dirent *de;
	char line[300];

	if (!d) {
		snprintf(line, sizeof(line), "ERR opendir %s: %d\n", path, errno);
		reply(out, line);
		return;
	}
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.' &&
		    (de->d_name[1] == '\0' ||
		     (de->d_name[1] == '.' && de->d_name[2] == '\0')))
			continue;
		snprintf(line, sizeof(line), "%s\n", de->d_name);
		reply(out, line);
	}
	closedir(d);
}

static void cmd_dmesg(int out)
{
	int sz = klogctl(10, NULL, 0); /* SYSLOG_ACTION_SIZE_BUFFER */
	char *buf;
	int n;

	if (sz <= 0)
		sz = 65536;
	buf = malloc((size_t)sz + 1);
	if (!buf) {
		reply(out, "ERR oom\n");
		return;
	}
	n = klogctl(3, buf, sz); /* SYSLOG_ACTION_READ_ALL */
	if (n > 0)
		write_all(out, buf, (size_t)n);
	free(buf);
	reply(out, "\n");
}

static void cmd_peek(int out, const char *args)
{
	unsigned long addr = 0;
	unsigned int count = 1, i;
	unsigned long page, off;
	void *map;
	char line[128];

	if (g_mem_fd < 0) {
		reply(out, "ERR no /dev/mem\n");
		return;
	}
	if (sscanf(args, "%lx %u", &addr, &count) < 1) {
		reply(out, "ERR usage: peek <addr> [count]\n");
		return;
	}
	if (count == 0 || count > 64)
		count = 1;
	page = addr & ~0xfffUL;
	off = addr & 0xfffUL;
	map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, g_mem_fd, (off_t)page);
	if (map == MAP_FAILED) {
		snprintf(line, sizeof(line), "ERR mmap %lx: %d\n", page, errno);
		reply(out, line);
		return;
	}
	for (i = 0; i < count && (off + i * 4) < 4096; i++) {
		uint32_t v = *(volatile uint32_t *)((char *)map + off + i * 4);

		snprintf(line, sizeof(line), "%08lx: %08x\n", addr + i * 4, v);
		reply(out, line);
	}
	munmap(map, 4096);
}

static void handle_cmd(int out, char *cmd)
{
	char line[512];

	while (*cmd == ' ' || *cmd == '\t')
		cmd++;
	if (!*cmd)
		return;

	if (!strcmp(cmd, "pet")) {
		if (g_wdt) {
			g_wdt[MTK_WDT_RESTART / 4] = WDT_RESTART_KEY;
			reply(out, "OK pet\n");
		} else {
			reply(out, "ERR no wdt\n");
		}
	} else if (!strncmp(cmd, "bl ", 3)) {
		unsigned int lvl = (unsigned int)strtoul(cmd + 3, NULL, 0);
		void *map = g_mem_fd >= 0 ?
			mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED,
			     g_mem_fd, 0x14014000UL) : MAP_FAILED;

		if (map != MAP_FAILED) {
			volatile uint32_t *pwm = (volatile uint32_t *)map;

			if (lvl == 0) {
				pwm[0x00 / 4] = 0;
				pwm[0x1c / 4] = 0;
			} else {
				if (lvl > 1023)
					lvl = 1023;
				pwm[0x1c / 4] = (lvl << 16) | 0x3ffU;
				pwm[0x0c / 4] = 1;
				pwm[0x0c / 4] = 0;
				pwm[0x00 / 4] = 1;
			}
			munmap(map, 4096);
			snprintf(line, sizeof(line), "OK bl %u\n", lvl);
			reply(out, line);
		} else {
			reply(out, "ERR bl mmap\n");
		}
	} else if (!strcmp(cmd, "reboot")) {
		reply(out, "OK reboot\n");
		if (g_wdt)
			g_wdt[MTK_WDT_SWRST / 4] = WDT_SWRST_KEY;
	} else if (!strcmp(cmd, "uname")) {
		struct utsname u;

		if (uname(&u) == 0) {
			snprintf(line, sizeof(line), "%s %s %s %s %s\n",
				 u.sysname, u.nodename, u.release, u.version,
				 u.machine);
			reply(out, line);
		}
	} else if (!strcmp(cmd, "dmesg")) {
		cmd_dmesg(out);
	} else if (!strncmp(cmd, "cat ", 4)) {
		cmd_cat(out, cmd + 4);
	} else if (!strncmp(cmd, "ls ", 3)) {
		cmd_ls(out, cmd + 3);
	} else if (!strncmp(cmd, "peek ", 5)) {
		cmd_peek(out, cmd + 5);
	} else if (!strncmp(cmd, "write ", 6)) {
		char *sp = strchr(cmd + 6, ' ');

		if (!sp) {
			reply(out, "ERR usage: write <path> <val>\n");
		} else {
			int rc;

			*sp++ = '\0';
			rc = write_file(cmd + 6, sp);
			snprintf(line, sizeof(line), "%s %d\n",
				 rc ? "ERR" : "OK", rc);
			reply(out, line);
		}
	} else {
		snprintf(line, sizeof(line), "ERR unknown: %.400s\n", cmd);
		reply(out, line);
	}
	reply(out, "__END__\n");
}

static void serve_acm(void)
{
	struct termios tio;
	char buf[512];
	size_t pos = 0;
	int fd = -1, i;

	for (i = 0; i < 20; i++) {
		fd = open("/dev/ttyGS0", O_RDWR | O_NOCTTY);
		if (fd >= 0)
			break;
		usleep(200000);
	}
	if (fd < 0) {
		log_msg("gkiw-p028: cannot open /dev/ttyGS0\n");
		for (;;)
			sleep(1);
	}

	if (tcgetattr(fd, &tio) == 0) {
		cfmakeraw(&tio);
		tcsetattr(fd, TCSANOW, &tio);
	}

	log_msg("gkiw-p028: ACM shell ready\n");

	for (;;) {
		char ch;
		ssize_t n = read(fd, &ch, 1);

		if (n <= 0) {
			usleep(5000);
			continue;
		}
		if (ch == '\r' || ch == '\n') {
			buf[pos] = '\0';
			if (pos > 0)
				handle_cmd(fd, buf);
			pos = 0;
		} else if (pos + 1 < sizeof(buf)) {
			buf[pos++] = ch;
		}
	}
}

int main(void)
{
	char udc[128];
	char line[256];
	int i;

	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	mkdir("/dev", 0755);
	mkdir("/tmp", 1777);
	mkdir("/run", 0755);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);
	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mkdir("/dev/pts", 0755);
	mount("devpts", "/dev/pts", "devpts", 0, NULL);
	mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
	mount("tmpfs", "/run", "tmpfs", 0, NULL);
	mount("configfs", "/sys/kernel/config", "configfs", 0, NULL);
	mount("pstore", "/sys/fs/pstore", "pstore", 0, NULL);
	mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);

	if (access("/bin/busybox", X_OK) == 0) {
		pid_t p = fork();

		if (p == 0) {
			execl("/bin/busybox", "busybox", "--install", "-s",
			      "/bin", (char *)NULL);
			_exit(127);
		}
		if (p > 0)
			waitpid(p, NULL, 0);
	}

	wdt_init();
	log_msg("gkiw-p028: PID 1 started!\n");

	if (access("/etc/wpa_supplicant/wpa_supplicant.conf", R_OK) == 0 &&
	    access("/bin/gkiw-adbd", X_OK) == 0) {
		pid_t wp = fork();

		if (wp == 0) {
			/* Pet briefly while Wi-Fi associates and DHCP runs. */
			pid_t petter = fork();

			if (petter == 0) {
				int k;

				for (k = 0; k < 8; k++) {
					wdt_pet();
					sleep(5);
				}
				_exit(0);
			}
			mkdir("/mnt", 0755);
			mkdir("/mnt/system", 0755);
			mount("/dev/mmcblk0p26", "/mnt/system", "ext4",
			      MS_RDONLY, NULL);
			write_file("/sys/module/firmware_class/parameters/path",
				   "/mnt/system/vendor/firmware");
			write_file("/sys/devices/platform/soc/180f0000.wifi/boot",
				   "1\n");
			wdt_pet();
			{
				pid_t sh = fork();

				if (sh == 0) {
					execl("/bin/sh", "sh", "/bin/gkiw-wifi-up",
					      (char *)NULL);
					_exit(127);
				}
				if (sh > 0)
					waitpid(sh, NULL, 0);
			}
			wdt_pet();
			if (petter > 0) {
				kill(petter, SIGTERM);
				waitpid(petter, NULL, 0);
			}
			setenv("GKIW_ADBD_SERIAL", "p028-wifi", 1);
			setenv("GKIW_ADBD_SHELL", "/bin/sh", 1);
			setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1);
			for (;;) {
				pid_t ap = fork();

				if (ap == 0) {
					execl("/bin/gkiw-adbd", "gkiw-adbd",
					      "--tcp", "5555", (char *)NULL);
					_exit(127);
				}
				if (ap > 0)
					waitpid(ap, NULL, 0);
				sleep(1);
			}
		}
	}

	for (i = 0; i < 10; i++) {
		find_udc(udc, sizeof(udc));
		if (udc[0])
			break;
		sleep(1);
	}

	snprintf(line, sizeof(line), "gkiw-p028: UDC='%s' wdt=%d\n",
		 udc, g_wdt ? 1 : 0);
	log_msg(line);

	if (udc[0]) {
		if (setup_usb_gadget(udc)) {
			log_msg("gkiw-p028: USB gadget bound (adb)\n");
			/* Fall back to device role for USB-A-to-C cables without CC Rp */
			write_file("/sys/class/usb_role/11200000.usb-role-switch/role",
				   "device\n");
			for (;;) {
				if (waitpid(-1, NULL, 0) < 0 && errno == ECHILD)
					sleep(60);
			}
		}
		log_msg("gkiw-p028: USB gadget bound (acm fallback)\n");
	}

	serve_acm();
	return 0;
}

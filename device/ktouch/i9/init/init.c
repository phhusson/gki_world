// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal gki_world userspace for the first MT6739 boot.  It mounts the
 * pseudo filesystems and writes markers to /dev/kmsg, which the pstore
 * console captures for the next 2ndstage boot.
 */

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void kmsg(const char *s)
{
	int fd = open("/dev/kmsg", O_WRONLY);

	if (fd >= 0) {
		write(fd, s, strlen(s));
		close(fd);
	}
}

static void run(const char *path, char *const argv[])
{
	pid_t pid = fork();

	if (pid == 0) {
		int fd = open("/dev/kmsg", O_WRONLY);

		if (fd >= 0) {
			dup2(fd, STDOUT_FILENO);
			dup2(fd, STDERR_FILENO);
			close(fd);
		}
		execv(path, argv);
		_exit(127);
	}
	if (pid > 0)
		waitpid(pid, NULL, 0);
}

int main(void)
{
	mkdir("/dev", 0755);
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);

	mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
	mount("proc", "/proc", "proc", 0, NULL);
	mount("sysfs", "/sys", "sysfs", 0, NULL);

	kmsg("gkiw: userspace init reached on MT6739\n");

	/*
	 * Bring-up diagnostic: leave a warm reboot after the drivers have
	 * probed so the in-kernel early console buffer survives in DRAM.
	 */
	{
		int fd = open("/proc/sys/kernel/printk_ratelimit", O_WRONLY);

		if (fd >= 0) {
			write(fd, "0", 1);
			close(fd);
		}
	}
	{
		char *v4l2[] = { "/gkiw-v4l2h264", NULL };

		kmsg("gkiw: vdec test start\n");
		run("/gkiw-v4l2h264", v4l2);
		kmsg("gkiw: vdec test done\n");
	}

	sleep(6);
	kmsg("gkiw: warm reboot to keep the early log\n");
	reboot(RB_AUTOBOOT);
	for (;;)
		sleep(3600);



	{
		char *list_all[] = { "/gkiw-amixer", "list", NULL };
		char *list_ul1[] = { "/gkiw-amixer", "list", "UL1", NULL };
		char *list_mic[] = { "/gkiw-amixer", "list", "Mic", NULL };
		char *list_pga[] = { "/gkiw-amixer", "list", "PGA", NULL };
		char *list_vol[] = { "/gkiw-amixer", "list", "Volume", NULL };
		char *set_ul1[] = { "/gkiw-amixer", "set",
				    "UL1_CH1 ADDA_UL_CH1", "1", NULL };
		char *set_ul2[] = { "/gkiw-amixer", "set",
				    "UL1_CH2 ADDA_UL_CH2", "1", NULL };
		char *set_mic[] = { "/gkiw-amixer", "set",
				    "Mic Type Mux", "1", NULL };
		char *set_pgal[] = { "/gkiw-amixer", "set",
				     "PGA L Mux", "1", NULL };
		char *set_pgar[] = { "/gkiw-amixer", "set",
				     "PGA R Mux", "1", NULL };
		char *set_micvol[] = { "/gkiw-amixer", "set",
				      "Mic Volume", "4", NULL };
		char *arec[] = { "/gkiw-arec", "2", NULL };

		/* The ASoC card probe is deferred until the codec is ready. */
		sleep(3);
		{
			char b[160];
			int dev = access("/sys/bus/platform/devices/mt6357-sound",
					 F_OK) == 0;
			int bound = access("/sys/bus/platform/devices/mt6357-sound/driver",
					   F_OK) == 0;

			snprintf(b, sizeof(b),
				 "gkiw: codec_dev=%d codec_bound=%d card=%d\n",
				 dev, bound,
				 access("/dev/snd/controlC0", F_OK) == 0);
			kmsg(b);
		}
		run("/gkiw-amixer", list_all);
		run("/gkiw-amixer", list_ul1);
		run("/gkiw-amixer", list_mic);
		run("/gkiw-amixer", list_pga);
		run("/gkiw-amixer", list_vol);
		run("/gkiw-amixer", set_ul1);
		run("/gkiw-amixer", set_ul2);
		run("/gkiw-amixer", set_mic);
		run("/gkiw-amixer", set_pgal);
		run("/gkiw-amixer", set_pgar);
		run("/gkiw-amixer", set_micvol);
		run("/gkiw-arec", arec);
	}

	kmsg("gkiw: waiting for the 2ndstage watchdog\n");
	for (;;)
		sleep(3600);
}

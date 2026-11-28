// SPDX-License-Identifier: GPL-2.0-only
/*
 * Validate speaker playback with the accelerometer.
 *
 * Sets the accelerometer bandwidth to 1 kHz, samples it while idle and while
 * gkiw-aplay plays a 440 Hz tone, and prints the AC RMS for both phases.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/wait.h>

struct stats {
	int n;
	double mean[3], m2[3];
};

static int read_axis(const char *dir, const char *axis, long *out)
{
	char path[256], buf[32];
	int fd, n;

	snprintf(path, sizeof(path), "%s/in_accel_%s_raw", dir, axis);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	*out = strtol(buf, NULL, 10);
	return 0;
}

static int find_accel(char *dir, size_t dirlen)
{
	DIR *d = opendir("/sys/bus/iio/devices");
	struct dirent *de;

	if (!d)
		return -1;

	while ((de = readdir(d))) {
		char path[256];

		if (strncmp(de->d_name, "iio:device", 10))
			continue;
		snprintf(dir, dirlen, "/sys/bus/iio/devices/%s", de->d_name);
		snprintf(path, sizeof(path), "%s/in_accel_x_raw", dir);
		if (!access(path, R_OK)) {
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

static void set_max_bandwidth(const char *dir)
{
	char path[256], buf[128];
	int fd, n, best = 0, val;

	snprintf(path, sizeof(path),
		 "%s/in_accel_filter_low_pass_3db_frequency_available", dir);
	fd = open(path, O_RDONLY);
	if (fd < 0)
		return;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return;
	buf[n] = '\0';

	for (char *p = buf; *p; ) {
		char *end;

		val = strtol(p, &end, 10);
		if (end == p)
			break;
		if (val > best)
			best = val;
		p = end;
	}
	if (!best)
		return;

	snprintf(buf, sizeof(buf), "%d", best);
	snprintf(path, sizeof(path),
		 "%s/in_accel_filter_low_pass_3db_frequency", dir);
	fd = open(path, O_WRONLY);
	if (fd >= 0) {
		if (write(fd, buf, strlen(buf)) > 0)
			printf("accelerometer bandwidth: %d Hz\n", best);
		close(fd);
	}
}

static void sample(const char *dir, int duration_ms, struct stats *s)
{
	struct timespec start, now;

	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		long v[3];
		int i;

		if (read_axis(dir, "x", &v[0]) || read_axis(dir, "y", &v[1]) ||
		    read_axis(dir, "z", &v[2]))
			break;
		if (!s->n) {
			for (i = 0; i < 3; i++)
				s->mean[i] = v[i];
			s->n = 1;
		} else {
			s->n++;
			for (i = 0; i < 3; i++) {
				double delta = v[i] - s->mean[i];

				s->mean[i] += delta / s->n;
				s->m2[i] += delta * (v[i] - s->mean[i]);
			}
		}
		usleep(2000);
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while ((now.tv_sec - start.tv_sec) * 1000 +
		 (now.tv_nsec - start.tv_nsec) / 1000000 < duration_ms);
}

static double total_rms(const struct stats *s)
{
	double total = 0;
	int i;

	if (s->n < 2)
		return 0;
	for (i = 0; i < 3; i++)
		total += s->m2[i] / s->n;
	return sqrt(total);
}

int main(int argc, char **argv)
{
	struct stats idle = { 0 }, play = { 0 };
	char dir[256];
	pid_t pid;
	double a, b;
	int seconds = 4;
	double freq = 440.0;

	if (argc > 1)
		seconds = atoi(argv[1]);
	if (argc > 2)
		freq = atof(argv[2]);

	if (find_accel(dir, sizeof(dir))) {
		fprintf(stderr, "no accelerometer found\n");
		return 1;
	}
	printf("accelerometer: %s\n", dir);
	set_max_bandwidth(dir);

	printf("sampling idle...\n");
	sample(dir, 500, &idle);

	pid = fork();
	if (pid == 0) {
		char arg[8], farg[16];

		snprintf(arg, sizeof(arg), "%d", seconds);
		snprintf(farg, sizeof(farg), "%g", freq);
		execl("/bin/gkiw-aplay", "gkiw-aplay", arg, farg, NULL);
		_exit(127);
	}

	printf("sampling while playing...\n");
	sample(dir, seconds * 1000, &play);
	if (pid > 0)
		waitpid(pid, NULL, 0);

	a = total_rms(&idle);
	b = total_rms(&play);
	printf("total rms idle %.2f, playing %.2f, ratio %.1fx\n", a, b,
	       b / (a > 0.05 ? a : 0.05));

	return b > a * 2 ? 0 : 2;
}

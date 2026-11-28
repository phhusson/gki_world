// SPDX-License-Identifier: GPL-2.0-only
/*
 * Validate the vibrator with the accelerometer.
 *
 * Samples the raw accelerometer while the vibrator is idle and while
 * gkiw-vib plays a rumble, then prints the per-axis standard deviation and
 * peak-to-peak excursion for both phases.  A working vibrator shows a large
 * increase in the vibration phase.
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

#include <signal.h>
#include <sys/wait.h>

struct stats {
	int n;
	double mean[4], m2[4];
	long min[4], max[4];
};

static const char *axis_name[4] = { "x", "y", "z", "|v|" };

static int write_file(const char *path, const char *value)
{
	int fd = open(path, O_WRONLY);
	int ret;

	if (fd < 0)
		return -1;
	ret = write(fd, value, strlen(value));
	close(fd);
	return ret < 0 ? -1 : 0;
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

	snprintf(path, sizeof(path),
		 "%s/in_accel_filter_low_pass_3db_frequency", dir);
	snprintf(buf, sizeof(buf), "%d", best);
	if (!write_file(path, buf))
		printf("accelerometer bandwidth: %d Hz\n", best);
}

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
		snprintf(path, sizeof(path), "/sys/bus/iio/devices/%s",
			 de->d_name);
		snprintf(dir, dirlen, "%s", path);
		snprintf(path, sizeof(path), "%s/in_accel_x_raw", dir);
		if (!access(path, R_OK)) {
			closedir(d);
			return 0;
		}
	}
	closedir(d);
	return -1;
}

static void stats_add(struct stats *s, const long v[4])
{
	int i;

	if (!s->n) {
		for (i = 0; i < 4; i++) {
			s->min[i] = s->max[i] = v[i];
			s->mean[i] = v[i];
			s->m2[i] = 0;
		}
		s->n = 1;
		return;
	}

	s->n++;
	for (i = 0; i < 4; i++) {
		double delta = v[i] - s->mean[i];

		s->mean[i] += delta / s->n;
		s->m2[i] += delta * (v[i] - s->mean[i]);
		if (v[i] < s->min[i])
			s->min[i] = v[i];
		if (v[i] > s->max[i])
			s->max[i] = v[i];
	}
}

static void sample(const char *dir, int duration_ms, struct stats *s)
{
	struct timespec start, now;

	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		long x, y, z, v[4];

		if (read_axis(dir, "x", &x) || read_axis(dir, "y", &y) ||
		    read_axis(dir, "z", &z))
			break;
		v[0] = x;
		v[1] = y;
		v[2] = z;
		v[3] = (long)sqrt((double)x * x + (double)y * y + (double)z * z);
		stats_add(s, v);
		usleep(2000);
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while ((now.tv_sec - start.tv_sec) * 1000 +
		 (now.tv_nsec - start.tv_nsec) / 1000000 < duration_ms);
}

static double ac_rms(const struct stats *s, int axis)
{
	if (s->n < 2)
		return 0;
	/* m2 is the sum of squared deviations from the mean. */
	return sqrt(s->m2[axis] / s->n);
}

static void print_stats(const char *label, const struct stats *s)
{
	double total = 0;
	int i;

	printf("%s (%d samples)\n", label, s->n);
	for (i = 0; i < 3; i++) {
		double rms = ac_rms(s, i);

		total += rms * rms;
		printf("  %-3s mean %8.1f  rms %6.2f  pp %ld\n",
		       axis_name[i], s->mean[i], rms,
		       s->max[i] - s->min[i]);
	}
	printf("  total rms %.2f\n", sqrt(total));
}

int main(int argc, char **argv)
{
	struct stats idle = { 0 }, vib = { 0 };
	char dir[256];
	double total_idle, total_vib;
	pid_t pid;
	int i;

	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);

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
		execl("/bin/gkiw-vib", "gkiw-vib", "3", NULL);
		_exit(127);
	}

	printf("sampling while vibrating...\n");
	sample(dir, 3000, &vib);
	if (pid > 0) {
		int status, i;

		for (i = 0; i < 50; i++) {
			if (waitpid(pid, &status, WNOHANG) == pid)
				break;
			usleep(100000);
		}
		if (i == 50) {
			printf("vibrator process did not exit, killing\n");
			kill(pid, SIGKILL);
			waitpid(pid, &status, 0);
		}
	}

	print_stats("idle", &idle);
	print_stats("vibrating", &vib);

	total_idle = 0;
	total_vib = 0;
	for (i = 0; i < 3; i++) {
		total_idle += ac_rms(&idle, i) * ac_rms(&idle, i);
		total_vib += ac_rms(&vib, i) * ac_rms(&vib, i);
	}
	total_idle = sqrt(total_idle);
	total_vib = sqrt(total_vib);
	printf("total rms idle %.2f, vibrating %.2f, ratio %.1fx\n",
	       total_idle, total_vib,
	       total_vib / (total_idle > 0.05 ? total_idle : 0.05));

	return total_vib > total_idle * 2 ? 0 : 2;
}

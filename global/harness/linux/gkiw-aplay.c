// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny ALSA PCM player for the gki_world initramfs.
 *
 * Plays a 440 Hz sine on the first playback PCM (usually /dev/snd/pcmC0D0p)
 * for N seconds.  It talks to the kernel UAPI directly, so it needs no
 * alsa-lib.
 *
 *   gkiw-aplay [seconds] [freq] [segment]
 *
 * With "segment", the tone plays left-only for the first second,
 * right-only for the second, then both, so channel wiring can be
 * told apart by ear.  GKIW_APLAY_PCM overrides the PCM path (boards
 * whose headphone output is not the first playback PCM).
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/ioctl.h>

#include <sound/asound.h>

#define RATE	48000
#define CHANNELS 2
#define DEFAULT_FREQ	440.0

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int ret = ioctl(fd, req, arg);

	if (ret < 0)
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return ret;
}

static void mask_clear_all(struct snd_mask *m)
{
	memset(m, 0, sizeof(*m));
}

static void mask_set_bit(struct snd_mask *m, unsigned int bit)
{
	m->bits[bit / 32] |= 1U << (bit % 32);
}

static void mask_set_all(struct snd_mask *m)
{
	memset(m, 0xff, sizeof(*m));
}

static struct snd_mask *param_mask(struct snd_pcm_hw_params *p, int param)
{
	return &p->masks[param - SNDRV_PCM_HW_PARAM_FIRST_MASK];
}

static struct snd_interval *param_interval(struct snd_pcm_hw_params *p,
					   int param)
{
	return &p->intervals[param - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
}

static void set_any(struct snd_pcm_hw_params *p)
{
	int i;

	memset(p, 0, sizeof(*p));
	p->flags = SNDRV_PCM_HW_PARAMS_NORESAMPLE;

	for (i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK -
			SNDRV_PCM_HW_PARAM_FIRST_MASK; i++)
		mask_set_all(&p->masks[i]);

	for (i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL -
			SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++) {
		p->intervals[i].min = 0;
		p->intervals[i].max = ~0U;
	}
}

static int find_pcm(char *path, size_t len)
{
	static const char *const names[] = {
		"/dev/snd/pcmC0D0p", "/dev/snd/pcmC0D1p", "/dev/snd/pcmC1D0p",
	};
	const char *env = getenv("GKIW_APLAY_PCM");
	size_t i;

	if (env && env[0]) {
		snprintf(path, len, "%s", env);
		return 0;
	}

	for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		if (!access(names[i], R_OK | W_OK)) {
			snprintf(path, len, "%s", names[i]);
			return 0;
		}
	}
	return -1;
}

int main(int argc, char **argv)
{
	struct snd_pcm_hw_params params;
	struct snd_xferi xfer;
	unsigned int period_size = 1024, channels = CHANNELS;
	int fd, seconds = 3, ret, segment = 0;
	double freq = DEFAULT_FREQ, phase = 0, step;
	int16_t *buf;
	unsigned long long frames = 0, total;
	unsigned int underruns = 0;
	char path[64];

	if (argc > 1)
		seconds = atoi(argv[1]);
	if (seconds <= 0)
		seconds = 1;
	if (argc > 2)
		freq = atof(argv[2]);
	if (freq <= 0)
		freq = DEFAULT_FREQ;
	if (argc > 3 && !strcmp(argv[3], "segment"))
		segment = 1;

	if (find_pcm(path, sizeof(path))) {
		fprintf(stderr, "no playback PCM found\n");
		return 1;
	}
	printf("using %s\n", path);

	fd = open(path, O_RDWR);
	if (fd < 0) {
		perror(path);
		return 1;
	}

	set_any(&params);
	mask_clear_all(param_mask(&params, SNDRV_PCM_HW_PARAM_ACCESS));
	mask_set_bit(param_mask(&params, SNDRV_PCM_HW_PARAM_ACCESS),
		     SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	mask_clear_all(param_mask(&params, SNDRV_PCM_HW_PARAM_FORMAT));
	mask_set_bit(param_mask(&params, SNDRV_PCM_HW_PARAM_FORMAT),
		     SNDRV_PCM_FORMAT_S16_LE);
	mask_clear_all(param_mask(&params, SNDRV_PCM_HW_PARAM_SUBFORMAT));
	mask_set_bit(param_mask(&params, SNDRV_PCM_HW_PARAM_SUBFORMAT),
		     SNDRV_PCM_SUBFORMAT_STD);
	param_interval(&params, SNDRV_PCM_HW_PARAM_RATE)->min = RATE;
	param_interval(&params, SNDRV_PCM_HW_PARAM_RATE)->max = RATE;
	param_interval(&params, SNDRV_PCM_HW_PARAM_CHANNELS)->min = CHANNELS;
	param_interval(&params, SNDRV_PCM_HW_PARAM_CHANNELS)->max = CHANNELS;

	if (xioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &params, "hw_refine"))
		return 1;
	period_size = param_interval(&params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min;
	if (!period_size)
		period_size = 1024;
	channels = param_interval(&params, SNDRV_PCM_HW_PARAM_CHANNELS)->min;
	printf("hw_params: %u Hz, %u ch, period %u frames\n", RATE, channels,
	       period_size);

	if (xioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &params, "hw_params"))
		return 1;
	if (xioctl(fd, SNDRV_PCM_IOCTL_PREPARE, NULL, "prepare"))
		return 1;

	buf = malloc(period_size * channels * sizeof(*buf));
	if (!buf)
		return 1;

	step = 2.0 * M_PI * freq / RATE;
	total = (unsigned long long)seconds * RATE;

	while (frames < total) {
		unsigned int n = period_size, i;

		if (total - frames < n)
			n = total - frames;

		for (i = 0; i < n; i++) {
			int16_t sample = (int16_t)(sin(phase) * 28000);
			unsigned int seg = (frames + i) / RATE;

			phase += step;
			if (phase >= 2.0 * M_PI)
				phase -= 2.0 * M_PI;
			if (segment) {
				buf[2 * i] = (seg == 0 || seg >= 2) ? sample : 0;
				buf[2 * i + 1] = (seg == 1 || seg >= 2) ? sample : 0;
			} else {
				buf[2 * i] = sample;
				buf[2 * i + 1] = sample;
			}
		}

		memset(&xfer, 0, sizeof(xfer));
		xfer.buf = buf;
		xfer.frames = n;
		ret = ioctl(fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xfer);
		if (ret < 0) {
			if (errno == EPIPE) {
				underruns++;
				xioctl(fd, SNDRV_PCM_IOCTL_PREPARE, NULL,
				       "prepare");
				continue;
			}
			fprintf(stderr, "write: %s\n", strerror(errno));
			break;
		}
		if (xfer.result < 0) {
			if (xfer.result == -EPIPE) {
				underruns++;
				xioctl(fd, SNDRV_PCM_IOCTL_PREPARE, NULL,
				       "prepare");
				continue;
			}
			fprintf(stderr, "write: %s\n", strerror(-xfer.result));
			break;
		}
		frames += xfer.result;
	}

	xioctl(fd, SNDRV_PCM_IOCTL_DRAIN, NULL, "drain");
	free(buf);
	close(fd);
	printf("played %llu frames (%u underruns)\n", frames, underruns);
	return 0;
}

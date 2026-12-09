// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny ALSA PCM recorder for the gki_world initramfs.
 *
 * Records a capture PCM (usually /dev/snd/pcmC0D0c, or the codec link when
 * the card names it) for N seconds, then reports per-channel RMS and the level
 * of a couple of test tones (100 Hz / 1 kHz) so a headless setup can still
 * tell "silence" from "a live microphone".  GKIW_AREC_PCM overrides the path.
 *
 *   gkiw-arec [seconds]
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/ioctl.h>

#include <sound/asound.h>

#define RATE		48000
#define MAX_CHANNELS	8
#define MAX_SECONDS	60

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
	p->flags = 0;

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
	FILE *f;
	char line[256];
	const char *env = getenv("GKIW_AREC_PCM");

	/*
	 * An explicit path wins, for boards whose capture PCMs are ambiguous.
	 * Otherwise use Capture_1 (the FE link wired to the ADDA capture path),
	 * then the codec link by name.  The /dev/snd scan order is not stable
	 * and the last links are hostless.
	 */
	if (env && env[0]) {
		snprintf(path, len, "%s", env);
		return 0;
	}

	f = fopen("/proc/asound/pcm", "r");
	if (!f) {
		fprintf(stderr, "cannot open /proc/asound/pcm: %s\n",
			strerror(errno));
		return -1;
	}

	while (fgets(line, sizeof(line), f)) {
		int card, dev;
		char candidate[64];

		if (!strstr(line, "capture"))
			continue;
		if (sscanf(line, "%d-%d:", &card, &dev) != 2)
			continue;
		snprintf(candidate, sizeof(candidate),
			 "/dev/snd/pcmC%dD%dc", card, dev);
		if (strstr(line, "Capture_1") || strstr(line, "Codec")) {
			snprintf(path, len, "%s", candidate);
			fclose(f);
			return 0;
		}
		/* Remember the first capture PCM as a fallback. */
		if (path[0] == '\0')
			snprintf(path, len, "%s", candidate);
	}

	fclose(f);
	return path[0] ? 0 : -1;
}

/* Streaming single-bin Goertzel detector. */
struct goertzel {
	double coeff;
	double s1, s2;
	unsigned long long n;
};

static void goertzel_init(struct goertzel *g, double freq, unsigned int rate)
{
	g->coeff = 2.0 * cos(2.0 * M_PI * freq / rate);
	g->s1 = 0;
	g->s2 = 0;
	g->n = 0;
}

static void goertzel_feed(struct goertzel *g, double x)
{
	double s0 = x + g->coeff * g->s1 - g->s2;

	g->s2 = g->s1;
	g->s1 = s0;
	g->n++;
}

static double goertzel_rms(const struct goertzel *g)
{
	if (!g->n)
		return 0;
	return sqrt(g->s1 * g->s1 + g->s2 * g->s2 -
		    g->coeff * g->s1 * g->s2) / g->n;
}

int main(int argc, char **argv)
{
	struct snd_pcm_hw_params params;
	struct snd_xferi xfer;
	unsigned int period_size = 1024, channels = 2;
	int fd, seconds = 3, ret, fix_channels = 0;
	int16_t *buf;
	unsigned long long frames = 0, total;
	double *sumsq;
	unsigned long long *peak;
	unsigned long long zeros = 0, clipped = 0;
	double mean = 0;
	int vmin = 0, vmax = 0;
	unsigned long long idx_base = 0;
	int nzfound = 0, periods = 0;
	struct goertzel tone100, tone1k;
	char path[64];
	time_t deadline;

	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);

	if (argc > 1)
		seconds = atoi(argv[1]);
	if (seconds <= 0)
		seconds = 1;
	if (seconds > MAX_SECONDS)
		seconds = MAX_SECONDS;
	if (argc > 2)
		fix_channels = atoi(argv[2]);
	if (fix_channels > MAX_CHANNELS)
		fix_channels = MAX_CHANNELS;

	if (find_pcm(path, sizeof(path))) {
		fprintf(stderr, "no capture PCM found\n");
		return 1;
	}
	printf("using %s\n", path);

	fd = open(path, O_RDWR | O_NONBLOCK);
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
	param_interval(&params, SNDRV_PCM_HW_PARAM_CHANNELS)->min =
		fix_channels ? (unsigned int)fix_channels : 1;
	param_interval(&params, SNDRV_PCM_HW_PARAM_CHANNELS)->max =
		fix_channels ? (unsigned int)fix_channels : 2;

	if (xioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &params, "hw_refine"))
		return 1;
	period_size = param_interval(&params, SNDRV_PCM_HW_PARAM_PERIOD_SIZE)->min;
	if (!period_size)
		period_size = 1024;
	channels = param_interval(&params, SNDRV_PCM_HW_PARAM_CHANNELS)->min;
	if (!channels)
		channels = 1;
	if (channels > MAX_CHANNELS)
		channels = MAX_CHANNELS;
	printf("hw_params: %u Hz, %u ch, period %u frames\n", RATE, channels,
	       period_size);

	if (xioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &params, "hw_params"))
		return 1;
	if (xioctl(fd, SNDRV_PCM_IOCTL_PREPARE, NULL, "prepare"))
		return 1;

	buf = malloc((size_t)period_size * channels * sizeof(*buf));
	sumsq = calloc(channels, sizeof(*sumsq));
	peak = calloc(channels, sizeof(*peak));
	if (!buf || !sumsq || !peak)
		return 1;

	total = (unsigned long long)seconds * RATE;
	deadline = time(NULL) + seconds + 1;

	goertzel_init(&tone100, 100.0, RATE);
	goertzel_init(&tone1k, 1000.0, RATE);

	while (frames < total) {
		unsigned int n = period_size, c;
		size_t i;

		if (time(NULL) > deadline) {
			printf("timeout after %llu frames\n", frames);
			break;
		}

		if (total - frames < n)
			n = total - frames;

		memset(&xfer, 0, sizeof(xfer));
		xfer.buf = buf;
		xfer.frames = n;
		ret = ioctl(fd, SNDRV_PCM_IOCTL_READI_FRAMES, &xfer);
		if (ret < 0) {
			if (errno == EAGAIN) {
				usleep(10000);
				continue;
			}
			if (errno == EPIPE) {
				xioctl(fd, SNDRV_PCM_IOCTL_PREPARE, NULL,
				       "prepare");
				continue;
			}
			fprintf(stderr, "read: %s\n", strerror(errno));
			break;
		}
		if (xfer.result < 0) {
			if (xfer.result == -EPIPE) {
				xioctl(fd, SNDRV_PCM_IOCTL_PREPARE, NULL,
				       "prepare");
				continue;
			}
			fprintf(stderr, "read: %s\n", strerror(-xfer.result));
			break;
		}

		for (i = 0; i < (size_t)xfer.result; i++) {
			int32_t v0 = buf[i * channels];


			goertzel_feed(&tone100, v0);
			goertzel_feed(&tone1k, v0);

			for (c = 0; c < channels; c++) {
				int32_t v = buf[i * channels + c];
				unsigned long long a = v < 0 ? -v : v;

				sumsq[c] += (double)v * v;
				if (a > peak[c])
					peak[c] = a;
				if (c == 0) {
					mean += v;
					if (!v)
						zeros++;
					if (a >= 32000)
						clipped++;
					if (v < vmin)
						vmin = v;
					if (v > vmax)
						vmax = v;
				}
			}
		}

		frames += xfer.result;
		idx_base += xfer.result;
	}

	for (unsigned int c = 0; c < channels; c++)
		printf("ch%u: rms %.1f peak %llu\n", c,
		       frames ? sqrt(sumsq[c] / frames) : 0.0, peak[c]);

	/* DC, spread and how much of the stream is exactly silent. */
	printf("ch0: mean %.1f  min %d max %d  zeros %.2f%%  clipped %.2f%%\n",
	       frames ? mean / frames : 0.0, vmin, vmax,
	       frames ? 100.0 * zeros / frames : 0.0,
	       frames ? 100.0 * clipped / frames : 0.0);

	printf("\n");
	printf("tone 100Hz: %.1f  tone 1kHz: %.1f\n",
	       goertzel_rms(&tone100), goertzel_rms(&tone1k));

	free(buf);
	free(sumsq);
	free(peak);
	xioctl(fd, SNDRV_PCM_IOCTL_DROP, NULL, "drop");
	close(fd);
	printf("recorded %llu frames\n", frames);
	return 0;
}

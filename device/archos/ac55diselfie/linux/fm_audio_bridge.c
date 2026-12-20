#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sound/asound.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static void fm_cmd(int fd, uint16_t op, const uint8_t *p, uint8_t plen)
{
	uint8_t pkt[260], rx[512];
	pkt[0] = op & 0xff;
	pkt[1] = (op >> 8) & 0xff;
	pkt[2] = plen;
	if (plen && p) memcpy(pkt + 3, p, plen);
	write(fd, pkt, 3 + plen);
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	while (poll(&pfd, 1, 600) > 0) {
		ssize_t r = read(fd, rx, sizeof(rx));
		if (r <= 0) break;
		if ((rx[0] == 0x0f || rx[0] == 0x10) && r >= 6) {
			uint16_t rop = (uint16_t)rx[3] | ((uint16_t)rx[4] << 8);
			if (rop == op) break;
		}
	}
}

static int pcm_setup(const char *path, unsigned int rate, unsigned int ch,
		     unsigned int period_frames, unsigned int periods,
		     unsigned int start_thresh)
{
	int fd = open(path, O_RDWR);
	if (fd < 0) { perror(path); return -1; }

	struct snd_pcm_hw_params p;
	memset(&p, 0, sizeof(p));
	for (int i = 0; i < (int)(sizeof(p.masks)/sizeof(p.masks[0])); i++)
		memset(&p.masks[i], 0xff, sizeof(p.masks[i]));
	for (int i = 0; i < (int)(sizeof(p.intervals)/sizeof(p.intervals[0])); i++) {
		p.intervals[i].min = 0;
		p.intervals[i].max = ~0u;
	}
	p.rmask = ~0u;
	p.info = ~0u;
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_REFINE, &p) < 0) {
		perror("HW_REFINE");
		close(fd);
		return -1;
	}
	memset(&p.masks[SNDRV_PCM_HW_PARAM_ACCESS - SNDRV_PCM_HW_PARAM_FIRST_MASK], 0, sizeof(p.masks[0]));
	p.masks[SNDRV_PCM_HW_PARAM_ACCESS - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits[0] =
		1u << SNDRV_PCM_ACCESS_RW_INTERLEAVED;
	memset(&p.masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK], 0, sizeof(p.masks[0]));
	p.masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits[0] =
		1u << SNDRV_PCM_FORMAT_S16_LE;
	memset(&p.masks[SNDRV_PCM_HW_PARAM_SUBFORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK], 0, sizeof(p.masks[0]));
	p.masks[SNDRV_PCM_HW_PARAM_SUBFORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits[0] =
		1u << SNDRV_PCM_SUBFORMAT_STD;
	p.intervals[SNDRV_PCM_HW_PARAM_CHANNELS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min = ch;
	p.intervals[SNDRV_PCM_HW_PARAM_CHANNELS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].max = ch;
	p.intervals[SNDRV_PCM_HW_PARAM_CHANNELS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].integer = 1;
	p.intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min = rate;
	p.intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].max = rate;
	p.intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].integer = 1;
	p.intervals[SNDRV_PCM_HW_PARAM_PERIOD_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min = period_frames;
	p.intervals[SNDRV_PCM_HW_PARAM_PERIOD_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].max = period_frames;
	p.intervals[SNDRV_PCM_HW_PARAM_PERIOD_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].integer = 1;
	p.intervals[SNDRV_PCM_HW_PARAM_PERIODS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min = periods;
	p.intervals[SNDRV_PCM_HW_PARAM_PERIODS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].max = periods;
	p.intervals[SNDRV_PCM_HW_PARAM_PERIODS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].integer = 1;
	if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &p) < 0) {
		perror("HW_PARAMS");
		close(fd);
		return -1;
	}
	unsigned long buf_size = (unsigned long)period_frames * periods;
	unsigned long boundary = buf_size;
	while (boundary * 2UL <= (1UL << 30)) boundary *= 2UL;

	struct snd_pcm_sw_params sw;
	memset(&sw, 0, sizeof(sw));
	sw.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
	sw.period_step = 1;
	sw.avail_min = period_frames;
	sw.start_threshold = start_thresh;
	sw.stop_threshold = buf_size * 4UL;
	sw.boundary = boundary;
	if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0) {
		perror("SW_PARAMS");
		close(fd);
		return -1;
	}
	if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
		perror("PREPARE");
		close(fd);
		return -1;
	}
	return fd;
}

int main(int argc, char **argv)
{
	uint32_t khz = (argc >= 2) ? (uint32_t)strtoul(argv[1], NULL, 0) : 105900;
	int secs = (argc >= 3) ? atoi(argv[2]) : 15;

	int fm = open("/dev/rpmsg0", O_RDWR);
	if (fm < 0) { perror("open rpmsg0"); return 1; }
	fm_cmd(fm, 0x4c01, NULL, 0);
	uint8_t mute = 0;
	fm_cmd(fm, 0x4c05, &mute, 1);
	uint8_t fp[4] = { khz & 0xff, (khz >> 8) & 0xff, (khz >> 16) & 0xff, (khz >> 24) & 0xff };
	fm_cmd(fm, 0x5401, fp, 4);
	printf("Streaming FM %.1f MHz for %d s...\n", khz / 1000.0, secs);
	fflush(stdout);

	const unsigned int rate = 48000, ch = 2, period = 960, periods = 8;
	int cap = pcm_setup("/dev/snd/pcmC0D1c", rate, ch, period, periods, period);
	int pb = pcm_setup("/dev/snd/pcmC0D0p", rate, ch, period, periods, period * 4);
	if (cap < 0 || pb < 0) return 1;

	/* Pre-fill silence? No, let capture fill 4 periods before playback auto-starts */
	if (ioctl(cap, SNDRV_PCM_IOCTL_START) < 0) {
		perror("START cap");
		return 1;
	}

	int16_t buf[960 * 2];
	int n_periods = (secs * rate) / period;
	int cap_xrun = 0, pb_xrun = 0;

	for (int i = 0; i < n_periods; i++) {
		struct snd_xferi x = { .buf = buf, .frames = period };
		if (ioctl(cap, SNDRV_PCM_IOCTL_READI_FRAMES, &x) < 0) {
			if (errno == EPIPE) {
				cap_xrun++;
				ioctl(cap, SNDRV_PCM_IOCTL_PREPARE);
				ioctl(cap, SNDRV_PCM_IOCTL_START);
				continue;
			}
			perror("READI");
			break;
		}
		struct snd_xferi w = { .buf = buf, .frames = period };
		if (ioctl(pb, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &w) < 0) {
			if (errno == EPIPE) {
				pb_xrun++;
				ioctl(pb, SNDRV_PCM_IOCTL_PREPARE);
				ioctl(pb, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &w);
			} else {
				perror("WRITEI");
				break;
			}
		}
	}

	printf("Done: %d periods (cap_xrun=%d pb_xrun=%d)\n", n_periods, cap_xrun, pb_xrun);
	close(cap);
	close(pb);
	fm_cmd(fm, 0x4c02, NULL, 0);
	close(fm);
	return 0;
}

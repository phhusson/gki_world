// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal ALSA control + capture test for the dandelion bringup initramfs.
 *
 * Uses only the raw ALSA UAPI (no alsa-lib): lists the card controls, sets
 * the MT6357 analog mic path (Mic Type = ACC, PGA L = AIN0) and captures a
 * short mono S16_LE stream from the VUL PCM, printing level statistics.
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* The UAPI headers use kernel/sparse annotations which userspace lacks. */
#undef __user
#undef __force
#undef __bitwise
#undef __packed
#undef __kernel
#define __user
#define __force
#define __bitwise
#define __kernel
#define __packed __attribute__((packed))

#include <sound/asound.h>

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

static void out_all(const char *s)
{
	while (*s) {
		ssize_t n = write(STDOUT_FILENO, s, strlen(s));

		if (n > 0)
			s += n;
		else if (errno == EAGAIN || errno == EINTR)
			usleep(1000);
		else
			break;
	}
}

static void klog_line(const char *line);
static void klog_afe_irq(void);

#define CTL_DEV "/dev/snd/controlC0"
#define PCM_DEV "/dev/snd/pcmC0D3c"
#define RATE 48000
#define CHANNELS 1
#define PERIOD_FRAMES 1024
#define PERIODS 4

static int ctl_fd = -1;

static void list_controls(void)
{
	struct snd_ctl_elem_list list;
	struct snd_ctl_elem_id *ids;
	unsigned int i;

	memset(&list, 0, sizeof(list));
	if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0) {
		perror("ELEM_LIST(count)");
		return;
	}
	printf("controls: %u\n", list.count);
	if (!list.count)
		return;

	ids = calloc(list.count, sizeof(*ids));
	if (!ids)
		return;

	list.space = list.count;
	list.pids = ids;
	if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0) {
		perror("ELEM_LIST(ids)");
		free(ids);
		return;
	}

	for (i = 0; i < list.used; i++) {
		struct snd_ctl_elem_info info;

		memset(&info, 0, sizeof(info));
		info.id = ids[i];
		if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0)
			continue;

		printf("  %u %-28s type=%u", ids[i].numid, ids[i].name,
		       info.type);
		if (info.type == SNDRV_CTL_ELEM_TYPE_INTEGER)
			printf(" min=%ld max=%ld", info.value.integer.min,
			       info.value.integer.max);
		if (info.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED) {
			unsigned int j;

			printf(" items=%u [", info.value.enumerated.items);
			for (j = 0; j < info.value.enumerated.items; j++) {
				info.value.enumerated.item = j;
				if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_INFO,
					  &info) < 0)
					break;
				printf("%s%s", j ? "," : "",
				       info.value.enumerated.name);
			}
			printf("]");
		}
		printf("\n");
	}
	free(ids);
}

static int set_enum(const char *name, const char *item)
{
	struct snd_ctl_elem_info info;
	struct snd_ctl_elem_value val;
	struct snd_ctl_elem_id id;
	unsigned int i;

	memset(&id, 0, sizeof(id));
	id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strncpy((char *)id.name, name, sizeof(id.name) - 1);

	memset(&info, 0, sizeof(info));
	info.id = id;
	if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0) {
		printf("  no control '%s'\n", name);
		return -1;
	}
	if (info.type != SNDRV_CTL_ELEM_TYPE_ENUMERATED) {
		printf("  '%s' is not an enum\n", name);
		return -1;
	}

	for (i = 0; i < info.value.enumerated.items; i++) {
		info.value.enumerated.item = i;
		if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0)
			return -1;
		if (!strcmp(info.value.enumerated.name, item))
			break;
	}
	if (i >= info.value.enumerated.items) {
		printf("  '%s' has no item '%s'\n", name, item);
		return -1;
	}

	memset(&val, 0, sizeof(val));
	val.id = id;
	val.value.enumerated.item[0] = i;
	if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val) < 0) {
		printf("  write '%s' = '%s' failed: %s\n", name, item,
		       strerror(errno));
		return -1;
	}
	printf("  set '%s' = '%s' (%u)\n", name, item, i);
	return 0;
}

static int set_int(const char *name, long value)
{
	struct snd_ctl_elem_value val;
	struct snd_ctl_elem_id id;

	memset(&id, 0, sizeof(id));
	id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strncpy((char *)id.name, name, sizeof(id.name) - 1);

	memset(&val, 0, sizeof(val));
	val.id = id;
	val.value.integer.value[0] = value;
	val.value.integer.value[1] = value;
	if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val) < 0) {
		printf("  write '%s' = %ld failed: %s\n", name, value,
		       strerror(errno));
		return -1;
	}
	printf("  set '%s' = %ld\n", name, value);
	return 0;
}

static int set_bool(const char *name, long value)
{
	struct snd_ctl_elem_value val;
	struct snd_ctl_elem_id id;

	memset(&id, 0, sizeof(id));
	id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strncpy((char *)id.name, name, sizeof(id.name) - 1);

	memset(&val, 0, sizeof(val));
	val.id = id;
	val.value.integer.value[0] = value;
	if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val) < 0) {
		printf("  write '%s' = %ld failed: %s\n", name, value,
		       strerror(errno));
		return -1;
	}
	printf("  set '%s' = %ld\n", name, value);
	return 0;
}

static void show_int_range(const char *name)
{
	struct snd_ctl_elem_info info;
	struct snd_ctl_elem_id id;

	memset(&id, 0, sizeof(id));
	id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
	strncpy((char *)id.name, name, sizeof(id.name) - 1);
	memset(&info, 0, sizeof(info));
	info.id = id;
	if (ioctl(ctl_fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0) {
		printf("  no control '%s'\n", name);
		return;
	}
	printf("  '%s' range %ld..%ld step %ld count %u\n", name,
	       info.value.integer.min, info.value.integer.max,
	       info.value.integer.step, info.count);
}

static void mask_set(struct snd_pcm_hw_params *p, int var, unsigned int bit)
{
	struct snd_mask *m = &p->masks[var - SNDRV_PCM_HW_PARAM_FIRST_MASK];

	memset(m, 0, sizeof(*m));
	m->bits[bit / 32] |= 1U << (bit % 32);
}

static void interval_set(struct snd_pcm_hw_params *p, int var,
			 unsigned int value)
{
	struct snd_interval *i =
		&p->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];

	memset(i, 0, sizeof(*i));
	i->min = value;
	i->max = value;
}

static void fill_hw(struct snd_pcm_hw_params *hw, unsigned int rate,
		    unsigned int ch, unsigned int period, unsigned int periods,
		    unsigned int fmt, unsigned int bits)
{
	unsigned int i;

	memset(hw, 0, sizeof(*hw));
	/* ALSA treats a zeroed interval as exactly {0}; start from "any". */
	for (i = 0; i < ARRAY_SIZE(hw->masks); i++)
		memset(&hw->masks[i], 0xff, sizeof(struct snd_mask));
	for (i = 0; i < ARRAY_SIZE(hw->intervals); i++) {
		hw->intervals[i].min = 0;
		hw->intervals[i].max = UINT_MAX;
	}
	mask_set(hw, SNDRV_PCM_HW_PARAM_ACCESS,
		 SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	mask_set(hw, SNDRV_PCM_HW_PARAM_FORMAT, fmt);
	mask_set(hw, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
	interval_set(hw, SNDRV_PCM_HW_PARAM_RATE, rate);
	interval_set(hw, SNDRV_PCM_HW_PARAM_CHANNELS, ch);
	interval_set(hw, SNDRV_PCM_HW_PARAM_SAMPLE_BITS, bits);
	interval_set(hw, SNDRV_PCM_HW_PARAM_FRAME_BITS, bits * ch);
	interval_set(hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, period);
	interval_set(hw, SNDRV_PCM_HW_PARAM_PERIODS, periods);
	interval_set(hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE, period * periods);
}

static int try_pcm(const char *dev, int capture, const char *label)
{
	struct snd_pcm_hw_params hw;
	int fd, ret;

	fd = open(dev, (capture ? O_RDONLY : O_WRONLY) | O_NONBLOCK);
	if (fd < 0) {
		printf("  %s open: %s\n", label, strerror(errno));
		return -1;
	}
	fill_hw(&hw, 48000, 2, 1024, 4, SNDRV_PCM_FORMAT_S16_LE, 16);
	ret = ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw);
	printf("  %s hw_params: %s\n", label, ret ? strerror(errno) : "ok");
	close(fd);
	return ret;
}

static void probe_pcms(void)
{
	printf("probe:\n");
	try_pcm("/dev/snd/pcmC0D0p", 0, "DL1 playback");
	try_pcm("/dev/snd/pcmC0D1p", 0, "DL2 playback");
	try_pcm("/dev/snd/pcmC0D2c", 1, "AWB capture");
	try_pcm("/dev/snd/pcmC0D3c", 1, "VUL capture");
}


static int capture(void)
{
	static const unsigned int rates[] = { 48000, 32000, 16000, 8000 };
	static const unsigned int chans[] = { 2, 1 };
	static const unsigned int periods_size[] = { 1024, 512, 2048, 256 };
	static const unsigned int periods_num[] = { 4, 2, 8 };
	struct snd_pcm_hw_params hw;
	unsigned int period_frames = PERIOD_FRAMES, ch = CHANNELS;
	unsigned int period_bytes;
	unsigned char *buf;
	long long sum = 0, sumv = 0;
	unsigned int count = 0, peak = 0, nonzero = 0;
	int fd, ret, i, blocks;
	unsigned int ri, ci, pi, ni;

	fd = open(PCM_DEV, O_RDONLY | O_NONBLOCK);
	if (fd < 0) {
		printf("open %s: %s\n", PCM_DEV, strerror(errno));
		return -1;
	}


	ret = -EINVAL;
	for (ri = 0; ri < ARRAY_SIZE(rates) && ret; ri++)
		for (ci = 0; ci < ARRAY_SIZE(chans) && ret; ci++)
			for (pi = 0; pi < ARRAY_SIZE(periods_size) && ret; pi++)
				for (ni = 0; ni < ARRAY_SIZE(periods_num) && ret; ni++) {
					fill_hw(&hw, rates[ri], chans[ci],
						periods_size[pi], periods_num[ni],
						SNDRV_PCM_FORMAT_S16_LE, 16);
					ret = ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS,
						    &hw);
					if (ret)
						continue;
					period_frames = periods_size[pi];
					ch = chans[ci];
				}
	if (ret) {
		printf("HW_PARAMS: no supported combination\n");
		close(fd);
		return -1;
	}
	printf("hw: rate=%u ch=%u period=%u periods=%u\n",
	       hw.intervals[SNDRV_PCM_HW_PARAM_RATE -
			    SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min,
	       hw.intervals[SNDRV_PCM_HW_PARAM_CHANNELS -
			    SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min,
	       hw.intervals[SNDRV_PCM_HW_PARAM_PERIOD_SIZE -
			    SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min,
	       hw.intervals[SNDRV_PCM_HW_PARAM_PERIODS -
			    SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min);

	period_bytes = period_frames * ch * 2;
	if (ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0)
		printf("PREPARE: %s\n", strerror(errno));
	if (ioctl(fd, SNDRV_PCM_IOCTL_START) < 0)
		printf("START: %s\n", strerror(errno));

	buf = malloc(period_bytes);
	if (!buf) {
		close(fd);
		return -1;
	}

	for (blocks = 0; blocks < 8; blocks++) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int16_t *s;
		int n, frames;

		ret = poll(&pfd, 1, 100);
		if (ret <= 0)
			continue;
		n = read(fd, buf, period_bytes);
		if (n < 0) {
			if (errno == EAGAIN)
				continue;
			printf("read: %s\n", strerror(errno));
			break;
		}
		frames = n / 2;
		s = (int16_t *)buf;
		for (i = 0; i < frames; i++) {
			int v = s[i];

			if (v < 0)
				v = -v;
			if ((unsigned int)v > peak)
				peak = v;
			sum += (long long)s[i] * s[i];
			sumv += s[i];
			count++;
			if (s[i])
				nonzero++;
		}
		if (blocks == 0) {
			printf("first: ");
			for (i = 0; i < frames && i < 12; i++)
				printf("%04x ", (unsigned short)s[i]);
			printf("\n");
		}
	}

	if (count) {
		long rms = 0, acrms = 0;
		long long mean = sumv / (long long)count;
		long long acpow = sum / count - mean * mean;
		long long acc = sum;
		char msg[200];
		int k;

		if (acpow < 0)
			acpow = 0;
		while (acc > 0) { /* integer sqrt of the mean */
			long long guess = rms + 1;

			if (guess * guess > acc / count)
				break;
			rms = guess;
		}
		while ((long long)(acrms + 1) * (acrms + 1) <= acpow)
			acrms++;
		snprintf(msg, sizeof(msg),
			 "captured %u samples peak=%u rms=%ld mean=%lld ac_rms=%ld nonzero=%u\n",
			 count, peak, rms, mean, acrms, nonzero);
		out_all(msg);
		snprintf(msg, sizeof(msg),
			 "gkiw: capture count=%u peak=%u rms=%ld mean=%lld ac_rms=%ld nonzero=%u\n",
			 count, peak, rms, mean, acrms, nonzero);
		k = open("/dev/kmsg", O_WRONLY);
		if (k >= 0) {
			write(k, msg, strlen(msg));
			close(k);
		}
	} else {
		out_all("captured no samples\n");
		klog_line("gkiw: capture no samples\n");
	}
	klog_afe_irq();

	free(buf);
	ioctl(fd, SNDRV_PCM_IOCTL_DROP);
	close(fd);
	return count ? 0 : -1;
}

static void klog_line(const char *line)
{
	char buf[600];
	int k, n;

	n = snprintf(buf, sizeof(buf), "<1>%s", line);
	k = open("/dev/kmsg", O_WRONLY);
	if (k >= 0) {
		write(k, buf, n);
		close(k);
	}
}

static void klog_afe_irq(void)
{
	char buf[512], *p;
	FILE *f = fopen("/proc/interrupts", "r");

	if (!f)
		return;
	while (fgets(buf, sizeof(buf), f)) {
		if (strstr(buf, "Afe_ISR")) {
			p = strchr(buf, '\n');
			if (p)
				*p = '\0';
			klog_line("gkiw: ");
			klog_line(buf);
			klog_line("\n");
			break;
		}
	}
	fclose(f);
}

static int loopback(void)
{
	struct snd_pcm_hw_params hw;
	unsigned char *pbbuf, *capbuf;
	long long sum = 0;
	unsigned int count = 0, peak = 0, nonzero = 0;
	const unsigned int period = 1024, periods = 4, ch = 2;
	const unsigned int bytes = period * ch * 2;
	int pb, cap, i, j, n, ret;

	printf("loopback path setup:\n");
	/* Capture side: VUL from the internal ADDA, codec loopback source. */
	set_enum("Mic Type Mux", "Loopback");
	set_enum("AIN Mux", "INT ADC");
	set_bool("O09 I03 Switch", 1);
	set_bool("O10 I04 Switch", 1);
	/* Playback side: DL1 -> O03/O04 -> INT ADDA playback -> codec AIF RX. */
	set_bool("INT ADDA O03_O04 Switch", 1);
	set_bool("O03 I05 Switch", 1);
	set_bool("O04 I06 Switch", 1);

	pb = open("/dev/snd/pcmC0D0p", O_WRONLY | O_NONBLOCK);
	if (pb < 0) {
		printf("loopback: open playback: %s\n", strerror(errno));
		return -1;
	}
	fill_hw(&hw, 48000, 2, period, periods,
		SNDRV_PCM_FORMAT_S16_LE, 16);
	if (ioctl(pb, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
		printf("loopback: playback hw_params: %s\n", strerror(errno));
		close(pb);
		return -1;
	}
	ioctl(pb, SNDRV_PCM_IOCTL_PREPARE);
	ioctl(pb, SNDRV_PCM_IOCTL_START);

	cap = open("/dev/snd/pcmC0D3c", O_RDONLY | O_NONBLOCK);
	if (cap < 0) {
		printf("loopback: open capture: %s\n", strerror(errno));
		close(pb);
		return -1;
	}
	fill_hw(&hw, 48000, 2, period, periods,
		SNDRV_PCM_FORMAT_S16_LE, 16);
	if (ioctl(cap, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
		printf("loopback: capture hw_params: %s\n", strerror(errno));
		close(pb);
		close(cap);
		return -1;
	}
	ioctl(cap, SNDRV_PCM_IOCTL_PREPARE);
	ioctl(cap, SNDRV_PCM_IOCTL_START);

	pbbuf = malloc(bytes);
	capbuf = malloc(bytes);
	if (!pbbuf || !capbuf) {
		free(pbbuf);
		free(capbuf);
		close(pb);
		close(cap);
		return -1;
	}

	/* 1 kHz square, 48 samples per cycle, stereo interleaved. */
	for (i = 0; i < (int)period; i++) {
		short v = ((i / 24) & 1) ? -12000 : 12000;

		((short *)pbbuf)[2 * i] = v;
		((short *)pbbuf)[2 * i + 1] = v;
	}

	for (j = 0; j < 100; j++) {
		struct pollfd po = { .fd = pb, .events = POLLOUT };
		struct pollfd pc = { .fd = cap, .events = POLLIN };

		if (poll(&po, 1, 0) > 0) {
			ret = write(pb, pbbuf, bytes);
			(void)ret;
		}
		if (poll(&pc, 1, 20) > 0) {
			n = read(cap, capbuf, bytes);
			if (n > 0) {
				short *s = (short *)capbuf;
				int frames = n / 2;

				for (i = 0; i < frames; i++) {
					int val = s[i];

					if (val < 0)
						val = -val;
					if ((unsigned int)val > peak)
						peak = val;
					sum += (long long)s[i] * s[i];
					count++;
					if (s[i])
						nonzero++;
				}
			}
		}
	}

	if (count) {
		long rms = 0;
		long long acc = sum;
		char msg[200];

		while (acc > 0) {
			long long guess = rms + 1;

			if (guess * guess > acc / count)
				break;
			rms = guess;
		}
		snprintf(msg, sizeof(msg),
			 "captured %u samples peak=%u rms=%ld nonzero=%u\n",
			 count, peak, rms, nonzero);
		out_all(msg);
		snprintf(msg, sizeof(msg),
			 "gkiw: loopback count=%u peak=%u rms=%ld nonzero=%u\n",
			 count, peak, rms, nonzero);
		klog_line(msg);
	} else {
		out_all("loopback captured no samples\n");
		klog_line("gkiw: loopback no samples\n");
	}

	free(pbbuf);
	free(capbuf);
	ioctl(pb, SNDRV_PCM_IOCTL_DROP);
	close(pb);
	ioctl(cap, SNDRV_PCM_IOCTL_DROP);
	close(cap);
	return count ? 0 : -1;
}

/* 1 kHz, -20 dBFS (amplitude 3162); lineout adds -10 dB for -30 dB. */
static const short play_sine[48] = {
	0, 413, 818, 1210, 1581, 1925, 2236, 2509, 2738, 2921, 3054, 3135, 3162, 3135, 3054, 2921, 2738, 2509, 2236, 1925, 1581, 1210, 818, 413, 0, -413, -818, -1210, -1581, -1925, -2236, -2509, -2738, -2921, -3054, -3135, -3162, -3135, -3054, -2921, -2738, -2509, -2236, -1925, -1581, -1210, -818, -413
};

enum play_output {
	PLAY_SPEAKER,
	PLAY_HEADPHONE,
	PLAY_EARPIECE,
};

static int play_tone(enum play_output out)
{
	struct snd_pcm_hw_params hw;
	unsigned char *buf;
	const unsigned int period = 1024, periods = 4, ch = 2;
	const unsigned int bytes = period * ch * 2;
	const char *name = out == PLAY_HEADPHONE ? "headphone" :
			   out == PLAY_EARPIECE ? "earpiece" : "speaker";
	const char *level = out == PLAY_HEADPHONE ? "-32 dB" :
			    out == PLAY_EARPIECE ? "0 dB" : "-30 dB";
	const int gain = out == PLAY_EARPIECE ? 10 : 1;
	unsigned int written = 0;
	int pb, i, j, n;

	printf("%s path setup (%s):\n", name, level);
	set_enum("DAC Mux", "Normal Path");
	set_bool("INT ADDA O03_O04 Switch", 1);
	set_bool("O03 I05 Switch", 1);
	set_bool("O04 I06 Switch", 1);
	switch (out) {
	case PLAY_HEADPHONE:
		set_enum("Headphone Left Source", "DAC");
		set_enum("Headphone Right Source", "DAC");
		/* -12 dB analog gain; the tone below is -20 dBFS. */
		set_int("Headphone Volume", 11);
		show_int_range("Headphone Volume");
		break;
	case PLAY_EARPIECE:
		set_enum("Handset Source", "Playback");
		/* Earpiece is a small driver: 0 dB analog, -20 dBFS tone. */
		set_int("Handset Volume", 11);
		show_int_range("Handset Volume");
		break;
	case PLAY_SPEAKER:
	default:
		set_enum("Line Out Source", "Playback");
		/* -10 dB analog gain; the tone below is -20 dBFS. */
		set_int("Lineout Volume", 1);
		show_int_range("Lineout Volume");
		break;
	}

	pb = open("/dev/snd/pcmC0D0p", O_WRONLY | O_NONBLOCK);
	if (pb < 0) {
		printf("play: open playback: %s\n", strerror(errno));
		return -1;
	}
	fill_hw(&hw, 48000, 2, period, periods,
		SNDRV_PCM_FORMAT_S16_LE, 16);
	if (ioctl(pb, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
		printf("play: hw_params: %s\n", strerror(errno));
		close(pb);
		return -1;
	}
	ioctl(pb, SNDRV_PCM_IOCTL_PREPARE);
	ioctl(pb, SNDRV_PCM_IOCTL_START);

	buf = malloc(bytes);
	if (!buf) {
		close(pb);
		return -1;
	}
	for (i = 0; i < (int)period; i++) {
		int s = (int)play_sine[i % 48] * gain;
		short v = s > 32767 ? 32767 : (s < -32767 ? -32767 : (short)s);

		((short *)buf)[2 * i] = v;
		((short *)buf)[2 * i + 1] = v;
	}
	for (j = 0; j < 450; j++) {
		struct pollfd po = { .fd = pb, .events = POLLOUT };

		if (poll(&po, 1, 100) <= 0)
			continue;
		n = write(pb, buf, bytes);
		if (n > 0)
			written += n;
	}
	printf("played %u bytes (~%u ms) at %s\n", written,
	       written / (2 * ch * 48), level);
	free(buf);
	ioctl(pb, SNDRV_PCM_IOCTL_DROP);
	close(pb);
	return written ? 0 : -1;
}

/* Called from init after stdout/stderr have been pointed at the USB tty. */
int sndtest_run(const char *mode)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	ctl_fd = open(CTL_DEV, O_RDWR);
	if (ctl_fd < 0) {
		printf("open %s: %s\n", CTL_DEV, strerror(errno));
		return 1;
	}

	if (mode && !strcmp(mode, "loopback"))
		return loopback();

	if (mode && !strcmp(mode, "play"))
		return play_tone(PLAY_SPEAKER);

	if (mode && !strcmp(mode, "hp"))
		return play_tone(PLAY_HEADPHONE);

	if (mode && !strcmp(mode, "earpiece"))
		return play_tone(PLAY_EARPIECE);

	if (mode && !strcmp(mode, "probe")) {
		probe_pcms();
		return 0;
	}

	if (mode && !strcmp(mode, "list")) {
		list_controls();
		return 0;
	}

	printf("mic path setup:\n");
	/* Codec ADC: analog main mic on AIN0 (MICBIAS0 follows the route). */
	if (mode && !strcmp(mode, "sine"))
		set_enum("Mic Type Mux", "Sine Generator");
	else
		set_enum("Mic Type Mux", "ACC");
	set_enum("PGA L Mux", "AIN0");
	set_enum("PGA R Mux", "AIN0");
	/* The vendor capture path uses 24 dB PGA gain (Mic Volume = 4). */
	set_int("Mic Volume", 4);
	/* AFE: feed the VUL memif from the internal ADDA capture, not I2S. */
	set_enum("AIN Mux", "INT ADC");
	set_bool("O09 I03 Switch", 1);
	set_bool("O10 I04 Switch", 1);
	show_int_range("Mic Volume");

	printf("capture:\n");
	return capture() ? 0 : 0;
}

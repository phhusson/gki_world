// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal stateful V4L2 M2M video encoder test (e.g. Qualcomm Venus).
 *
 * Usage: gkiw-v4l2m2m-enc <device> <h264|hevc> <width> <height> <frames> <out-file>
 *
 * Generates a moving NV12 test pattern on OUTPUT_MPLANE, encodes to raw
 * Annex-B H.264 or HEVC on CAPTURE_MPLANE, issues V4L2_ENC_CMD_STOP, writes
 * the stream to <out-file>, and reports frame/byte/FPS statistics.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define MAX_BUFS 16

struct mapped_buf {
	void *ptr;
	size_t len;
};

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR);
	return r;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t fnv1a_update(uint32_t h, const uint8_t *p, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		h ^= p[i];
		h *= 16777619u;
	}
	return h;
}

static int set_ctrl(int fd, uint32_t id, int32_t val, const char *name)
{
	struct v4l2_control c;

	memset(&c, 0, sizeof(c));
	c.id = id;
	c.value = val;
	if (xioctl(fd, VIDIOC_S_CTRL, &c) < 0) {
		fprintf(stderr, "warn: S_CTRL %s=%d failed: %s\n",
			name, val, strerror(errno));
		return -1;
	}
	return 0;
}

/* Fill an NV12 frame with moving color bars + sliding bright block. */
static void fill_nv12(uint8_t *dst, uint32_t w, uint32_t h,
		      uint32_t stride, uint32_t scanlines, uint32_t frame)
{
	static const uint8_t bar_y[8] = { 235, 210, 170, 145, 106, 81, 41, 16 };
	static const uint8_t bar_u[8] = { 128, 16, 166, 54, 202, 90, 240, 128 };
	static const uint8_t bar_v[8] = { 128, 146, 16, 34, 222, 240, 110, 128 };
	uint32_t x, y;
	uint32_t bx = (frame * 16) % (w > 64 ? w - 64 : 1);
	uint32_t by = (frame * 8) % (h > 64 ? h - 64 : 1);
	uint8_t *uv = dst + (size_t)stride * scanlines;

	for (y = 0; y < h; y++) {
		uint8_t *row = dst + (size_t)y * stride;

		for (x = 0; x < w; x++) {
			uint32_t idx = ((x + frame * 4) * 8 / w) & 7;
			uint8_t v = bar_y[idx];

			if (x >= bx && x < bx + 64 && y >= by && y < by + 64)
				v = 240;
			row[x] = v;
		}
	}
	for (y = 0; y < h / 2; y++) {
		uint8_t *row = uv + (size_t)y * stride;

		for (x = 0; x < w / 2; x++) {
			uint32_t idx = ((x * 2 + frame * 4) * 8 / w) & 7;

			row[x * 2] = bar_u[idx];
			row[x * 2 + 1] = bar_v[idx];
		}
	}
}

static int alloc_mmap_bufs(int fd, enum v4l2_buf_type type, int req_count,
			   struct mapped_buf *bufs, int *out_count,
			   uint32_t *out_num_planes)
{
	struct v4l2_requestbuffers rb;
	struct v4l2_plane planes[VIDEO_MAX_PLANES];
	struct v4l2_buffer buf;
	int i;

	memset(&rb, 0, sizeof(rb));
	rb.count = req_count;
	rb.type = type;
	rb.memory = V4L2_MEMORY_MMAP;
	if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0) {
		perror("REQBUFS");
		return -1;
	}
	if (rb.count > MAX_BUFS)
		rb.count = MAX_BUFS;
	*out_count = (int)rb.count;

	for (i = 0; i < *out_count; i++) {
		memset(&buf, 0, sizeof(buf));
		memset(planes, 0, sizeof(planes));
		buf.type = type;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		buf.length = VIDEO_MAX_PLANES;
		buf.m.planes = planes;
		if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
			perror("QUERYBUF");
			return -1;
		}
		if (i == 0)
			*out_num_planes = buf.length;
		bufs[i].len = planes[0].length;
		bufs[i].ptr = mmap(NULL, bufs[i].len, PROT_READ | PROT_WRITE,
				   MAP_SHARED, fd, planes[0].m.mem_offset);
		if (bufs[i].ptr == MAP_FAILED) {
			perror("mmap");
			return -1;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev, *codec, *out_path;
	uint32_t w, h, total_frames, fps = 30, bitrate = 2000000, gop = 30;
	uint32_t fourcc;
	int fd, out_fd = -1;
	struct v4l2_format fmt;
	struct v4l2_streamparm parm;
	struct mapped_buf out_bufs[MAX_BUFS], cap_bufs[MAX_BUFS];
	int out_count = 0, cap_count = 0;
	uint32_t out_nplanes = 1, cap_nplanes = 1;
	uint32_t stride, scanlines, out_size;
	enum v4l2_buf_type out_type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	enum v4l2_buf_type cap_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	uint32_t queued = 0, sent = 0, pkts = 0, keyframes = 0;
	uint64_t total_bytes = 0, t0, t1;
	uint32_t hash = 2166136261u;
	int use_eos_cmd = 0, done = 0, i;
	int idle_timeouts = 0;

	if (argc < 7) {
		fprintf(stderr,
			"Usage: %s <dev> <h264|hevc> <w> <h> <frames> <out-file> [bitrate] [fps]\n",
			argv[0]);
		return 1;
	}
	dev = argv[1];
	codec = argv[2];
	w = (uint32_t)strtoul(argv[3], NULL, 10);
	h = (uint32_t)strtoul(argv[4], NULL, 10);
	total_frames = (uint32_t)strtoul(argv[5], NULL, 10);
	out_path = argv[6];
	if (argc > 7)
		bitrate = (uint32_t)strtoul(argv[7], NULL, 10);
	if (argc > 8)
		fps = (uint32_t)strtoul(argv[8], NULL, 10);
	if (argc > 9 && !strcmp(argv[9], "--eos-cmd"))
		use_eos_cmd = 1;
	gop = fps;

	if (!strcmp(codec, "h264"))
		fourcc = V4L2_PIX_FMT_H264;
	else if (!strcmp(codec, "hevc") || !strcmp(codec, "h265"))
		fourcc = V4L2_PIX_FMT_HEVC;
	else {
		fprintf(stderr, "unsupported codec: %s\n", codec);
		return 1;
	}

	fd = open(dev, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		perror(dev);
		return 1;
	}
	out_fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out_fd < 0) {
		perror(out_path);
		close(fd);
		return 1;
	}

	/* Set CAPTURE (encoded bitstream) format first. */
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = cap_type;
	fmt.fmt.pix_mp.width = w;
	fmt.fmt.pix_mp.height = h;
	fmt.fmt.pix_mp.pixelformat = fourcc;
	fmt.fmt.pix_mp.num_planes = 1;
	fmt.fmt.pix_mp.plane_fmt[0].sizeimage = w * h;
	if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
		perror("S_FMT CAPTURE");
		return 1;
	}
	printf("CAPTURE: %.4s %ux%u sizeimage=%u\n",
	       (char *)&fmt.fmt.pix_mp.pixelformat,
	       fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height,
	       fmt.fmt.pix_mp.plane_fmt[0].sizeimage);

	/* Set OUTPUT (raw NV12) format. */
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = out_type;
	fmt.fmt.pix_mp.width = w;
	fmt.fmt.pix_mp.height = h;
	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	fmt.fmt.pix_mp.num_planes = 1;
	fmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
	if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
		perror("S_FMT OUTPUT");
		return 1;
	}
	stride = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
	out_size = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
	/* Derive Venus vertical stride (scanlines) from sizeimage = stride * scanlines * 3 / 2. */
	if (stride)
		scanlines = (out_size * 2) / (stride * 3);
	else
		scanlines = h;
	if (scanlines < h)
		scanlines = h;
	printf("OUTPUT:  %.4s %ux%u stride=%u scanlines=%u sizeimage=%u\n",
	       (char *)&fmt.fmt.pix_mp.pixelformat,
	       fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height,
	       stride, scanlines, out_size);

	/* Set frame rate. */
	memset(&parm, 0, sizeof(parm));
	parm.type = out_type;
	parm.parm.output.timeperframe.numerator = 1;
	parm.parm.output.timeperframe.denominator = fps;
	if (xioctl(fd, VIDIOC_S_PARM, &parm) < 0)
		fprintf(stderr, "warn: S_PARM failed: %s\n", strerror(errno));

	/* Configure rate control & header mode. */
	set_ctrl(fd, V4L2_CID_MPEG_VIDEO_BITRATE, (int32_t)bitrate, "BITRATE");
	set_ctrl(fd, V4L2_CID_MPEG_VIDEO_GOP_SIZE, (int32_t)gop, "GOP_SIZE");
	set_ctrl(fd, V4L2_CID_MPEG_VIDEO_HEADER_MODE,
		 V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME, "HEADER_MODE");
	if (fourcc == V4L2_PIX_FMT_H264) {
		set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_PROFILE,
			 V4L2_MPEG_VIDEO_H264_PROFILE_HIGH, "H264_PROFILE");
		set_ctrl(fd, V4L2_CID_MPEG_VIDEO_H264_LEVEL,
			 V4L2_MPEG_VIDEO_H264_LEVEL_4_0, "H264_LEVEL");
	}

	if (alloc_mmap_bufs(fd, out_type, 4, out_bufs, &out_count, &out_nplanes) < 0 ||
	    alloc_mmap_bufs(fd, cap_type, 4, cap_bufs, &cap_count, &cap_nplanes) < 0)
		return 1;

	/* Queue all CAPTURE buffers. */
	for (i = 0; i < cap_count; i++) {
		struct v4l2_plane planes[VIDEO_MAX_PLANES] = { 0 };
		struct v4l2_buffer buf = { 0 };

		buf.type = cap_type;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		buf.length = cap_nplanes;
		buf.m.planes = planes;
		if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) {
			perror("QBUF CAPTURE");
			return 1;
		}
	}

	/* Pre-fill and queue initial OUTPUT buffers. */
	t0 = now_ns();
	for (i = 0; i < out_count && sent < total_frames; i++) {
		struct v4l2_plane planes[VIDEO_MAX_PLANES] = { 0 };
		struct v4l2_buffer buf = { 0 };

		fill_nv12(out_bufs[i].ptr, w, h, stride, scanlines, sent);
		planes[0].bytesused = out_size;
		buf.type = out_type;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		buf.length = out_nplanes;
		buf.m.planes = planes;
		buf.timestamp.tv_sec = sent / fps;
		buf.timestamp.tv_usec = (sent % fps) * (1000000 / fps);
		if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) {
			perror("QBUF OUTPUT");
			return 1;
		}
		sent++;
		queued++;
	}

	if (xioctl(fd, VIDIOC_STREAMON, &cap_type) < 0) {
		perror("STREAMON CAPTURE");
		return 1;
	}
	if (xioctl(fd, VIDIOC_STREAMON, &out_type) < 0) {
		perror("STREAMON OUTPUT");
		return 1;
	}

	while (!done) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLOUT };
		int pr;

		if (sent == total_frames && pkts >= total_frames) {
			done = 1;
			break;
		}
		if (use_eos_cmd && sent == total_frames) {
			struct v4l2_encoder_cmd cmd = { .cmd = V4L2_ENC_CMD_STOP };

			if (xioctl(fd, VIDIOC_ENCODER_CMD, &cmd) < 0)
				perror("ENC_CMD_STOP");
			use_eos_cmd = 0;
		}

		pr = poll(&pfd, 1, sent == total_frames ? 500 : 5000);
		if (pr < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			break;
		}
		if (pr == 0) {
			if (sent == total_frames && pkts > 0 && ++idle_timeouts >= 1)
				break;
			fprintf(stderr, "timeout waiting for encoder (sent=%u pkts=%u)\n",
				sent, pkts);
			break;
		}

		/* Drain encoded CAPTURE buffers. */
		while (1) {
			struct v4l2_plane planes[VIDEO_MAX_PLANES] = { 0 };
			struct v4l2_buffer buf = { 0 };

			buf.type = cap_type;
			buf.memory = V4L2_MEMORY_MMAP;
			buf.length = cap_nplanes;
			buf.m.planes = planes;
			if (xioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
				if (errno == EAGAIN)
					break;
				perror("DQBUF CAPTURE");
				done = 1;
				break;
			}
			if (planes[0].bytesused > 0) {
				const uint8_t *p = (const uint8_t *)cap_bufs[buf.index].ptr +
						   planes[0].data_offset;
				size_t n = planes[0].bytesused;

				if (write(out_fd, p, n) != (ssize_t)n) {
					perror("write");
					done = 1;
					break;
				}
				hash = fnv1a_update(hash, p, n);
				total_bytes += n;
				pkts++;
				if (buf.flags & V4L2_BUF_FLAG_KEYFRAME)
					keyframes++;
			}
			if (buf.flags & V4L2_BUF_FLAG_LAST) {
				done = 1;
				break;
			}
			if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) {
				perror("re-QBUF CAPTURE");
				done = 1;
				break;
			}
		}

		/* Reclaim and refill OUTPUT buffers. */
		while (1) {
			struct v4l2_plane planes[VIDEO_MAX_PLANES] = { 0 };
			struct v4l2_buffer buf = { 0 };

			buf.type = out_type;
			buf.memory = V4L2_MEMORY_MMAP;
			buf.length = out_nplanes;
			buf.m.planes = planes;
			if (xioctl(fd, VIDIOC_DQBUF, &buf) < 0) {
				if (errno == EAGAIN)
					break;
				perror("DQBUF OUTPUT");
				done = 1;
				break;
			}
			queued--;
			if (sent < total_frames) {
				fill_nv12(out_bufs[buf.index].ptr, w, h,
					  stride, scanlines, sent);
				planes[0].bytesused = out_size;
				planes[0].data_offset = 0;
				buf.timestamp.tv_sec = sent / fps;
				buf.timestamp.tv_usec = (sent % fps) * (1000000 / fps);
				if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) {
					perror("re-QBUF OUTPUT");
					done = 1;
					break;
				}
				sent++;
				queued++;
			}
		}
	}

	t1 = now_ns();
	xioctl(fd, VIDIOC_STREAMOFF, &out_type);
	xioctl(fd, VIDIOC_STREAMOFF, &cap_type);
	close(out_fd);
	close(fd);

	double secs = (double)(t1 - t0) / 1e9;
	printf("DONE: codec=%s frames=%u pkts=%u keyframes=%u bytes=%llu time=%.3fs fps=%.1f fnv1a=0x%08x\n",
	       codec, sent, pkts, keyframes, (unsigned long long)total_bytes,
	       secs, secs > 0 ? (double)pkts / secs : 0.0, hash);
	return pkts > 0 ? 0 : 1;
}

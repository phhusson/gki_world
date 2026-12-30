// SPDX-License-Identifier: GPL-2.0-only
/*
 * OLSON SVP demo: OEMCrypto copy-to-secure (TA cmd 0x6102a CopyBuffer type 1)
 * copies a clear Annex-B H.264 stream into a CP-owned lowmem V4L2 secure
 * bitstream buffer, then Venus decodes it in a secure session.
 *
 * Usage: svp_copy_demo <video-dev> <clear.h264> [test-keybox]
 *
 * Requires /dev/tee0 (mainline TEE API) + the packed Widevine TA (loaded by libqcom_wv.so
 * from /tmp/olson-widevine.qsee).  A public staging test keybox is installed
 * into RAM-only GPFS (/tmp/wv_qcom_gpfs by default); no license/key is needed
 * for the copy itself and production keybox files are not touched.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "wv_driver.h"

#define MAX_CAP_BUFS 16
#define V4L2_CID_MPEG_VIDC_VIDEO_SECURE 0x00992001UL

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

static uint8_t *read_file(const char *path, size_t *out_len)
{
	int fd = open(path, O_RDONLY);
	struct stat st;
	uint8_t *buf;
	ssize_t n;

	if (fd < 0) {
		perror(path);
		return NULL;
	}
	if (fstat(fd, &st) < 0 || st.st_size <= 0) {
		perror("fstat");
		close(fd);
		return NULL;
	}
	buf = malloc((size_t)st.st_size);
	if (!buf) {
		close(fd);
		return NULL;
	}
	n = read(fd, buf, (size_t)st.st_size);
	close(fd);
	if (n != st.st_size) {
		free(buf);
		return NULL;
	}
	*out_len = (size_t)st.st_size;
	return buf;
}

static int start_capture(int fd, struct mapped_buf *cap, int *cap_count)
{
	struct v4l2_format fmt;
	struct v4l2_requestbuffers rb;
	struct v4l2_plane planes[VIDEO_MAX_PLANES];
	struct v4l2_buffer buf;
	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	int i;

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = type;
	if (xioctl(fd, VIDIOC_G_FMT, &fmt) < 0) {
		perror("G_FMT CAPTURE");
		return -1;
	}
	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	if (xioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
		perror("S_FMT CAPTURE");
		return -1;
	}
	fprintf(stderr, "CAPTURE fmt: %ux%u stride=%u sizeimage=%u\n",
		fmt.fmt.pix_mp.width, fmt.fmt.pix_mp.height,
		fmt.fmt.pix_mp.plane_fmt[0].bytesperline,
		fmt.fmt.pix_mp.plane_fmt[0].sizeimage);

	memset(&rb, 0, sizeof(rb));
	rb.count = 8;
	rb.type = type;
	rb.memory = V4L2_MEMORY_MMAP;
	if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0) {
		perror("REQBUFS CAPTURE");
		return -1;
	}
	if (rb.count > MAX_CAP_BUFS)
		rb.count = MAX_CAP_BUFS;
	*cap_count = (int)rb.count;

	for (i = 0; i < *cap_count; i++) {
		memset(&buf, 0, sizeof(buf));
		memset(planes, 0, sizeof(planes));
		buf.type = type;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = i;
		buf.length = 1;
		buf.m.planes = planes;
		if (xioctl(fd, VIDIOC_QUERYBUF, &buf) < 0) {
			perror("QUERYBUF CAPTURE");
			return -1;
		}
		cap[i].len = planes[0].length;
		cap[i].ptr = mmap(NULL, cap[i].len, PROT_READ | PROT_WRITE,
				  MAP_SHARED, fd, planes[0].m.mem_offset);
		if (cap[i].ptr == MAP_FAILED) {
			cap[i].ptr = NULL;
			perror("mmap CAPTURE");
			return -1;
		}
		if (xioctl(fd, VIDIOC_QBUF, &buf) < 0) {
			perror("QBUF CAPTURE");
			return -1;
		}
	}
	if (xioctl(fd, VIDIOC_STREAMON, &type) < 0) {
		perror("STREAMON CAPTURE");
		return -1;
	}
	return 0;
}

static int oemcrypto_copytosecure(const uint8_t *data, uint32_t len,
				  int32_t out_fd, uint32_t *rc_out)
{
	/* OEMCrypto_CopyBuffer secure-output path (TA 0x6102a, type 1 SG). */
	return wv_driver_copy_to_secure(data, len, out_fd, len, 0, rc_out);
}

int main(int argc, char **argv)
{
	const char *dev, *src_path, *keybox_path;
	uint8_t *bs;
	size_t bs_len;
	uint32_t rc_out = 0xdeadbeef;
	int vfd = -1, exp_fd = -1, cap_count = 0, cap_started = 0;
	int frames = 0, eos = 0, ret = 1, i, rc;
	struct v4l2_capability cap;
	struct v4l2_format fmt;
	struct v4l2_requestbuffers rb;
	struct v4l2_plane planes[VIDEO_MAX_PLANES];
	struct v4l2_buffer buf;
	struct v4l2_event_subscription sub;
	struct v4l2_decoder_cmd cmd;
	struct v4l2_exportbuffer exp;
	struct mapped_buf capb[MAX_CAP_BUFS];
	enum v4l2_buf_type otype = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	enum v4l2_buf_type ctype = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	bool inited = false;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 3) {
		fprintf(stderr, "usage: %s <video-dev> <clear.h264> [test-keybox]\n",
			argv[0]);
		return 1;
	}
	dev = argv[1];
	src_path = argv[2];
	keybox_path = argc > 3 ? argv[3] : "/tmp/WidevineTestOnlyKeybox000.bin";

	bs = read_file(src_path, &bs_len);
	if (!bs || bs_len == 0 || bs_len > 0x400000)
		return 1;

	if (!getenv("WV_QCOM_GPFS_DIR")) {
		mkdir("/tmp/wv_qcom_gpfs", 0755);
		setenv("WV_QCOM_GPFS_DIR", "/tmp/wv_qcom_gpfs", 1);
	}
	rc = wv_driver_init();
	printf("oemcrypto_init=%d\n", rc);
	if (rc)
		goto out;
	inited = true;
	if (wv_driver_is_keybox_valid() != 0) {
		size_t kb_len = 0;
		uint8_t *kb = read_file(keybox_path, &kb_len);
		uint8_t wrapped[0xa8];
		size_t wrapped_len = sizeof(wrapped);

		if (!kb) {
			free(kb);
			goto out;
		}
		rc = wv_driver_wrap_keybox(kb, kb_len, wrapped, &wrapped_len);
		printf("wrap_keybox=%d len=%zu\n", rc, wrapped_len);
		free(kb);
		if (rc)
			goto out;
		rc = wv_driver_install_keybox(wrapped, wrapped_len);
		printf("install_keybox=%d\n", rc);
		if (rc)
			goto out;
	}
	rc = wv_driver_is_keybox_valid();
	printf("is_keybox_valid=%d\n", rc);
	if (rc)
		goto out;

	vfd = open(dev, O_RDWR | O_NONBLOCK);
	if (vfd < 0) {
		perror(dev);
		goto out;
	}
	memset(&cap, 0, sizeof(cap));
	if (xioctl(vfd, VIDIOC_QUERYCAP, &cap) < 0) {
		perror("QUERYCAP");
		goto out;
	}
	printf("%s: %s (%s) bytes=%zu\n", dev, cap.driver, cap.card, bs_len);

	{
		struct v4l2_control c = {
			.id = V4L2_CID_MPEG_VIDC_VIDEO_SECURE,
			.value = 1,
		};
		if (xioctl(vfd, VIDIOC_S_CTRL, &c) < 0) {
			perror("S_CTRL secure=1");
			goto out;
		}
	}
	memset(&sub, 0, sizeof(sub));
	sub.type = V4L2_EVENT_SOURCE_CHANGE;
	xioctl(vfd, VIDIOC_SUBSCRIBE_EVENT, &sub);
	memset(&sub, 0, sizeof(sub));
	sub.type = V4L2_EVENT_EOS;
	xioctl(vfd, VIDIOC_SUBSCRIBE_EVENT, &sub);

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = otype;
	fmt.fmt.pix_mp.width = 128;
	fmt.fmt.pix_mp.height = 128;
	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
	fmt.fmt.pix_mp.num_planes = 1;
	fmt.fmt.pix_mp.plane_fmt[0].sizeimage = 1 << 20;
	if (xioctl(vfd, VIDIOC_S_FMT, &fmt) < 0) {
		perror("S_FMT OUTPUT");
		goto out;
	}

	memset(&rb, 0, sizeof(rb));
	rb.count = 1;
	rb.type = otype;
	rb.memory = V4L2_MEMORY_MMAP;
	if (xioctl(vfd, VIDIOC_REQBUFS, &rb) < 0) {
		perror("REQBUFS OUTPUT");
		goto out;
	}

	memset(&buf, 0, sizeof(buf));
	memset(planes, 0, sizeof(planes));
	buf.type = otype;
	buf.memory = V4L2_MEMORY_MMAP;
	buf.index = 0;
	buf.length = 1;
	buf.m.planes = planes;
	if (xioctl(vfd, VIDIOC_QUERYBUF, &buf) < 0) {
		perror("QUERYBUF OUTPUT");
		goto out;
	}
	if (bs_len > planes[0].length) {
		fprintf(stderr, "bitstream %zu > OUTPUT buf %u\n",
			bs_len, planes[0].length);
		goto out;
	}
	memset(&exp, 0, sizeof(exp));
	exp.type = otype;
	exp.index = 0;
	exp.plane = 0;
	exp.flags = O_CLOEXEC;
	if (xioctl(vfd, VIDIOC_EXPBUF, &exp) < 0) {
		perror("VIDIOC_EXPBUF OUTPUT");
		goto out;
	}
	exp_fd = exp.fd;
	rc = oemcrypto_copytosecure(bs, (uint32_t)bs_len, exp_fd, &rc_out);
	printf("oemcrypto_copytosecure=%d rc_out=0x%x\n", rc, rc_out);
	if (rc || rc_out)
		goto out;

	memset(&buf, 0, sizeof(buf));
	memset(planes, 0, sizeof(planes));
	buf.type = otype;
	buf.memory = V4L2_MEMORY_MMAP;
	buf.index = 0;
	buf.length = 1;
	buf.m.planes = planes;
	planes[0].bytesused = (uint32_t)bs_len;
	if (xioctl(vfd, VIDIOC_QBUF, &buf) < 0) {
		perror("QBUF OUTPUT");
		goto out;
	}
	if (xioctl(vfd, VIDIOC_STREAMON, &otype) < 0) {
		perror("STREAMON OUTPUT");
		goto out;
	}
	memset(&cmd, 0, sizeof(cmd));
	cmd.cmd = V4L2_DEC_CMD_STOP;
	if (xioctl(vfd, VIDIOC_DECODER_CMD, &cmd) < 0)
		perror("DECODER_CMD STOP");

	memset(capb, 0, sizeof(capb));
	while (!eos) {
		struct pollfd pfd = { .fd = vfd, .events = POLLIN | POLLPRI };
		int pr = poll(&pfd, 1, 3000);

		if (pr < 0) {
			if (errno == EINTR)
				continue;
			perror("poll");
			break;
		}
		if (pr == 0) {
			fprintf(stderr, "poll timeout (cap_started=%d frames=%d)\n",
				cap_started, frames);
			break;
		}
		if (pfd.revents & POLLPRI) {
			struct v4l2_event ev;

			memset(&ev, 0, sizeof(ev));
			while (xioctl(vfd, VIDIOC_DQEVENT, &ev) == 0) {
				if (ev.type == V4L2_EVENT_SOURCE_CHANGE &&
				    !cap_started) {
					if (start_capture(vfd, capb,
							  &cap_count) < 0)
						goto out;
					cap_started = 1;
				} else if (ev.type == V4L2_EVENT_EOS) {
					eos = 1;
				}
			}
		}
		if (pfd.revents & POLLERR) {
			fprintf(stderr, "poll error event\n");
			break;
		}
		if (cap_started && (pfd.revents & POLLIN)) {
			while (1) {
				memset(&buf, 0, sizeof(buf));
				memset(planes, 0, sizeof(planes));
				buf.type = ctype;
				buf.memory = V4L2_MEMORY_MMAP;
				buf.length = 1;
				buf.m.planes = planes;
				if (xioctl(vfd, VIDIOC_DQBUF, &buf) < 0) {
					if (errno == EAGAIN)
						break;
					perror("DQBUF CAPTURE");
					eos = 1;
					break;
				}
				if (planes[0].bytesused > 0) {
					frames++;
					printf("frame %d: bytes=%u flags=0x%x (secure)\n",
					       frames, planes[0].bytesused,
					       buf.flags);
				}
				if (buf.flags & V4L2_BUF_FLAG_LAST)
					eos = 1;
				if (!eos && xioctl(vfd, VIDIOC_QBUF, &buf) < 0)
					perror("QBUF CAPTURE requeue");
			}
		}
	}
	printf("decoded %d frame(s)\n", frames);
	ret = frames > 0 ? 0 : 1;

out:
	if (vfd >= 0) {
		xioctl(vfd, VIDIOC_STREAMOFF, &ctype);
		xioctl(vfd, VIDIOC_STREAMOFF, &otype);
	}
	for (i = 0; i < cap_count; i++)
		if (capb[i].ptr)
			munmap(capb[i].ptr, capb[i].len);
	if (exp_fd >= 0)
		close(exp_fd);
	if (vfd >= 0)
		close(vfd);
	if (inited)
		printf("oemcrypto_terminate=%d\n", wv_driver_terminate());
	free(bs);
	return ret;
}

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
#include <sys/stat.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#include "wv_driver.h"

#ifndef DRM_MODE_FB_SECURE
#define DRM_MODE_FB_SECURE (1 << 2)
#endif

#define MAX_CAP_BUFS 16
#define V4L2_CID_MPEG_VIDC_VIDEO_SECURE 0x00992001UL

struct capture_buf {
	int exp_fd;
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

static int start_capture(int fd, struct capture_buf *cap, int *cap_count,
			 int *cap_width, int *cap_height, int *cap_pitch,
			 int *cap_luma_size)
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
	*cap_width = fmt.fmt.pix_mp.width;
	*cap_height = fmt.fmt.pix_mp.height;
	*cap_pitch = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
	*cap_luma_size = *cap_pitch * *cap_height;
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
		struct v4l2_exportbuffer exp;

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
		memset(&exp, 0, sizeof(exp));
		exp.type = type;
		exp.index = i;
		exp.plane = 0;
		exp.flags = O_CLOEXEC;
		if (xioctl(fd, VIDIOC_EXPBUF, &exp) < 0) {
			perror("EXPBUF CAPTURE");
			return -1;
		}
		cap[i].exp_fd = exp.fd;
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

static int open_drm(void)
{
	int i;

	for (i = 0; i < 8; i++) {
		char path[64];
		struct drm_mode_card_res res = { 0 };
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 &&
		    res.count_crtcs > 0)
			return fd;
		close(fd);
	}
	return -1;
}

static int secure_scanout_fb(int card, int dmabuf_fd, int width, int height,
			     int pitch, int luma_size, uint32_t *fb_id)
{
	struct drm_prime_handle prime = { .fd = dmabuf_fd };
	struct drm_mode_fb_cmd2 fb = { 0 };

	if (ioctl(card, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime) < 0) {
		perror("PRIME_FD_TO_HANDLE");
		return -1;
	}

	fb.width = width;
	fb.height = height;
	fb.pixel_format = DRM_FORMAT_NV12;
	fb.flags = DRM_MODE_FB_MODIFIERS | DRM_MODE_FB_SECURE;
	fb.handles[0] = fb.handles[1] = prime.handle;
	fb.pitches[0] = fb.pitches[1] = pitch;
	fb.offsets[0] = 0;
	fb.offsets[1] = luma_size;
	fb.modifier[0] = fb.modifier[1] = DRM_FORMAT_MOD_LINEAR;
	if (ioctl(card, DRM_IOCTL_MODE_ADDFB2, &fb) < 0) {
		perror("MODE_ADDFB2");
		return -1;
	}
	*fb_id = fb.fb_id;
	printf("secure NV12 scanout fb=%u handle=%u dmabuf=%d\n",
	       fb.fb_id, prime.handle, dmabuf_fd);
	return 0;
}

static int set_drm_plane(int card, uint32_t fb_id, int src_w, int src_h)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_get_encoder enc = { 0 };
	struct drm_mode_get_plane_res pres = { 0 };
	struct drm_mode_modeinfo modes[16] = { 0 };
	struct drm_mode_set_plane sp = { 0 };
	uint32_t crtcs[8] = { 0 }, conns[8] = { 0 }, encoders[8] = { 0 }, planes[16] = { 0 };
	uint32_t crtc_id = 0;
	unsigned int i;

	res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs; res.count_crtcs = 8;
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns; res.count_connectors = 8;
	res.encoder_id_ptr = (uint64_t)(uintptr_t)encoders; res.count_encoders = 8;
	if (ioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) return -1;
	for (i = 0; i < res.count_connectors && i < 8; i++) {
		memset(&conn, 0, sizeof(conn));
		conn.connector_id = conns[i];
		conn.modes_ptr = (uint64_t)(uintptr_t)modes;
		conn.count_modes = 16;
		if (ioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) continue;
		if (conn.connection == 1 && conn.count_modes > 0) break;
	}
	if (!conn.count_modes) { fprintf(stderr, "no connected HDMI mode\n"); return -1; }
	{ struct drm_mode_crtc cur = { .crtc_id = 0 };
	  struct drm_mode_get_encoder e2 = { .encoder_id = conn.encoder_id };
	  if (ioctl(card, DRM_IOCTL_MODE_GETENCODER, &e2) == 0 && e2.crtc_id) {
	    cur.crtc_id = e2.crtc_id;
	    if (ioctl(card, DRM_IOCTL_MODE_GETCRTC, &cur) == 0 && cur.mode_valid)
	      modes[0] = cur.mode;
	  }
	  if (!modes[0].hdisplay) { modes[0].hdisplay = 1920; modes[0].vdisplay = 1080; }
	}
	enc.encoder_id = conn.encoder_id;
	if (ioctl(card, DRM_IOCTL_MODE_GETENCODER, &enc) < 0) return -1;
	crtc_id = enc.crtc_id ? enc.crtc_id : crtcs[0];
	/* Enable universal planes to find a primary/overlay plane */
	{ struct drm_set_client_cap cc = { .capability = 2, .value = 1 }; ioctl(card, DRM_IOCTL_SET_CLIENT_CAP, &cc); }
	pres.plane_id_ptr = (uint64_t)(uintptr_t)planes; pres.count_planes = 16;
	if (ioctl(card, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres) < 0) { perror("GETPLANERESOURCES"); return -1; }
	/* Use first plane supporting crtc_id that accepts our secure NV12 fb */
	for (i = 0; i < pres.count_planes && i < 16; i++) {
		uint32_t max_w = (uint32_t)src_w * 8;
		uint32_t max_h = (uint32_t)src_h * 8;
		struct drm_mode_get_plane gp = { .plane_id = planes[i] };
		if (ioctl(card, DRM_IOCTL_MODE_GETPLANE, &gp) < 0) continue;
		memset(&sp, 0, sizeof(sp));
		sp.plane_id = planes[i];
		sp.crtc_id = crtc_id;
		sp.fb_id = fb_id;
		sp.crtc_w = modes[0].hdisplay < max_w ? modes[0].hdisplay : max_w;
		sp.crtc_h = modes[0].vdisplay < max_h ? modes[0].vdisplay : max_h;
		sp.crtc_x = (int32_t)(modes[0].hdisplay - sp.crtc_w) / 2;
		sp.crtc_y = (int32_t)(modes[0].vdisplay - sp.crtc_h) / 2;
		sp.src_x = 0; sp.src_y = 0;
		sp.src_w = (uint32_t)src_w << 16;
		sp.src_h = (uint32_t)src_h << 16;
		if (ioctl(card, DRM_IOCTL_MODE_SETPLANE, &sp) == 0) {
			printf("LIVE SECURE SCANOUT OK: plane=%u crtc=%u fb=%u %dx%d -> %ux%u\n",
			       planes[i], crtc_id, fb_id, src_w, src_h, sp.crtc_w, sp.crtc_h);
			sleep(5);
			return 0;
		}
	}
	perror("MODE_SETPLANE");
	return -1;
}

static int set_drm_crtc(int card, uint32_t fb_id)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_get_encoder enc = { 0 };
	struct drm_mode_modeinfo modes[8] = { 0 };
	struct drm_mode_crtc crtc = { 0 };
	uint32_t crtcs[8] = { 0 }, conns[8] = { 0 }, encoders[8] = { 0 };
	uint32_t connector_id = 0, crtc_id = 0;
	unsigned int i;

	res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
	res.count_crtcs = 8;
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.count_connectors = 8;
	res.encoder_id_ptr = (uint64_t)(uintptr_t)encoders;
	res.count_encoders = 8;
	if (ioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0)
		return -1;

	for (i = 0; i < res.count_connectors && i < 8; i++) {
		memset(&conn, 0, sizeof(conn));
		memset(modes, 0, sizeof(modes));
		conn.connector_id = conns[i];
		conn.count_modes = 8;
		conn.modes_ptr = (uint64_t)(uintptr_t)modes;
		if (ioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0)
			return -1;
		if (conn.connection == 1 && conn.count_modes > 0) {
			connector_id = conn.connector_id;
			break;
		}
	}
	if (!connector_id)
		return -1;

	enc.encoder_id = conn.encoder_id;
	if (ioctl(card, DRM_IOCTL_MODE_GETENCODER, &enc) < 0)
		return -1;
	crtc_id = enc.crtc_id;
	if (!crtc_id && res.count_crtcs)
		crtc_id = crtcs[0];
	if (!crtc_id)
		return -1;

	crtc.crtc_id = crtc_id;
	crtc.fb_id = fb_id;
	crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&connector_id;
	crtc.count_connectors = 1;
	memcpy(&crtc.mode, &modes[0], sizeof(crtc.mode));
	crtc.mode_valid = 1;
	if (ioctl(card, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) {
		perror("MODE_SETCRTC");
		return -1;
	}
	printf("secure scanout crtc=%u connector=%u fb=%u\n",
	       crtc_id, connector_id, fb_id);
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev, *src_path, *keybox_path;
	uint8_t *bs;
	size_t bs_len;
	uint32_t rc_out = 0xdeadbeef;
	int vfd = -1, exp_fd = -1, cap_count = 0, cap_started = 0;
	int drm_fd = -1, cap_width = 0, cap_height = 0;
	int cap_pitch = 0, cap_luma_size = 0;
	int frames = 0, eos = 0, ret = 1, i, rc;
	uint32_t fb_id = 0;
	bool scanout_done = false;
	struct v4l2_capability cap;
	struct v4l2_format fmt;
	struct v4l2_requestbuffers rb;
	struct v4l2_plane planes[VIDEO_MAX_PLANES];
	struct v4l2_buffer buf;
	struct v4l2_event_subscription sub;
	struct v4l2_decoder_cmd cmd;
	struct v4l2_exportbuffer exp;
	struct capture_buf capb[MAX_CAP_BUFS];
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
	printf("is_keybox_valid=%d (skipping install)\n", wv_driver_is_keybox_valid());

	vfd = open(dev, O_RDWR | O_NONBLOCK);
	if (vfd < 0) {
		perror(dev);
		goto out;
	}
	drm_fd = open_drm();
	if (drm_fd < 0) {
		fprintf(stderr, "no DRM card with CRTCs\n");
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
	for (i = 0; i < MAX_CAP_BUFS; i++)
		capb[i].exp_fd = -1;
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
					if (start_capture(vfd, capb, &cap_count,
							  &cap_width, &cap_height,
							  &cap_pitch, &cap_luma_size) < 0)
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
					if (!scanout_done) {
						if (secure_scanout_fb(drm_fd,
						    capb[buf.index].exp_fd, cap_width,
						    cap_height, cap_pitch,
						    cap_luma_size, &fb_id) < 0)
							goto out;
						if (set_drm_plane(drm_fd, fb_id, cap_width, cap_height) < 0)
							goto out;
						scanout_done = true;
					}
				}
				if (buf.flags & V4L2_BUF_FLAG_LAST)
					eos = 1;
				if (!eos && xioctl(vfd, VIDIOC_QBUF, &buf) < 0)
					perror("QBUF CAPTURE requeue");
			}
		}
	}
	printf("decoded %d frame(s), secure scanout=%d\n", frames,
	       scanout_done);
	ret = frames > 0 && scanout_done ? 0 : 1;

out:
	if (vfd >= 0) {
		xioctl(vfd, VIDIOC_STREAMOFF, &ctype);
		xioctl(vfd, VIDIOC_STREAMOFF, &otype);
	}
	for (i = 0; i < cap_count; i++)
		if (capb[i].exp_fd >= 0)
			close(capb[i].exp_fd);
	if (exp_fd >= 0)
		close(exp_fd);
	if (drm_fd >= 0)
		close(drm_fd);
	if (vfd >= 0)
		close(vfd);
	if (inited)
		printf("oemcrypto_terminate=%d\n", wv_driver_terminate());
	free(bs);
	return ret;
}

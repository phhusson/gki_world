/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Pure standard Linux V4L2 stateful M2M H.264 test & zero-copy DMABUF demo
 * for ST-Ericsson DB8500 u8500-vdec -> u8500-b2r2 -> MCDE KMS.
 *
 * Zero cmioctl.h, zero /dev/mem, zero vendor userspace libraries.
 *
 * Usage:
 *   v4l2-h264-test <file.h264> [--dump <out.yuv>] [--b2r2] [--kms] [--loops N]
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/videodev2.h>

#ifndef V4L2_PIX_FMT_YUV420MB
#define V4L2_PIX_FMT_YUV420MB v4l2_fourcc('S', 'T', '1', '2')
#endif

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void *load_file(const char *path, size_t *out_sz)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) return NULL;
	off_t sz = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	void *buf = malloc((size_t)sz + 16);
	if (!buf) { close(fd); return NULL; }
	ssize_t n = read(fd, buf, (size_t)sz);
	close(fd);
	if (n < 0) { free(buf); return NULL; }
	*out_sz = (size_t)n;
	return buf;
}

static int find_v4l2_dev(const char *driver_name, char *path_out, size_t sz)
{
	for (int i = 0; i < 16; i++) {
		snprintf(path_out, sz, "/dev/video%d", i);
		int fd = open(path_out, O_RDWR | O_NONBLOCK);
		if (fd < 0) continue;
		struct v4l2_capability cap = {0};
		if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0 &&
		    strcmp((const char *)cap.driver, driver_name) == 0) {
			return fd;
		}
		close(fd);
	}
	return -1;
}

/* Minimal Annex-B Access Unit splitter (groups SPS/PPS/SEI/AUD + all slices of 1 picture) */
struct au_span {
	size_t off;
	size_t len;
};

static uint32_t read_ue_quick(const uint8_t *nal, size_t len)
{
	size_t p = 8; /* skip NAL header byte */
	int z = 0;
	while ((p >> 3) < len) {
		int bit = (nal[p >> 3] >> (7 - (p & 7))) & 1;
		p++;
		if (bit) break;
		z++;
		if (z > 24) return 1;
	}
	if (z == 0) return 0;
	uint32_t v = 0;
	for (int i = 0; i < z && (p >> 3) < len; i++, p++)
		v = (v << 1) | ((nal[p >> 3] >> (7 - (p & 7))) & 1);
	return ((1u << z) - 1u) + v;
}

static size_t split_aus(const uint8_t *bs, size_t sz, struct au_span **out_aus)
{
	size_t cap = 256, n = 0;
	struct au_span *aus = malloc(cap * sizeof(*aus));
	int cur_has_vcl = 0;
	size_t cur_start = 0;

	for (size_t i = 0; i + 4 < sz; i++) {
		if (bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 1) {
			size_t sc_start = (i > 0 && bs[i - 1] == 0) ? (i - 1) : i;
			int ntype = bs[i + 3] & 0x1f;
			int is_vcl = (ntype == 1 || ntype == 5);
			int is_delim = (ntype == 6 || ntype == 7 || ntype == 8 || ntype == 9);
			int starts_new = 0;

			if (cur_has_vcl) {
				if (is_delim) {
					starts_new = 1;
				} else if (is_vcl) {
					uint32_t first_mb = read_ue_quick(bs + i + 3, sz - (i + 3));
					if (first_mb == 0)
						starts_new = 1;
				}
			}
			if (starts_new) {
				if (n == cap) {
					cap *= 2;
					aus = realloc(aus, cap * sizeof(*aus));
				}
				aus[n].off = cur_start;
				aus[n].len = sc_start - cur_start;
				n++;
				cur_start = sc_start;
				cur_has_vcl = 0;
			}
			if (is_vcl)
				cur_has_vcl = 1;
			i += 2;
		}
	}
	if (cur_has_vcl && cur_start < sz) {
		if (n == cap) {
			cap *= 2;
			aus = realloc(aus, cap * sizeof(*aus));
		}
		aus[n].off = cur_start;
		aus[n].len = sz - cur_start;
		n++;
	}
	*out_aus = aus;
	return n;
}

/* Untile ST12 (YUV420MB) -> cropped YUV420P for bit-exact reference comparison */
static void dump_st12_cropped(int fd, const uint8_t *src, int vid_w, int vid_h,
			      int cl, int ct, int cw, int ch)
{
	static uint8_t *y_lin, *u_lin, *v_lin;
	static int bw, bh;
	if (vid_w != bw || vid_h != bh) {
		free(y_lin); free(u_lin); free(v_lin);
		y_lin = malloc((size_t)vid_w * vid_h);
		u_lin = malloc((size_t)(vid_w / 2) * (vid_h / 2));
		v_lin = malloc((size_t)(vid_w / 2) * (vid_h / 2));
		bw = vid_w; bh = vid_h;
	}
	int mb_w = vid_w / 16, mb_h = vid_h / 16;
	for (int my = 0; my < mb_h; my++) {
		for (int mx = 0; mx < mb_w; mx++) {
			int mb = my * mb_w + mx;
			const uint8_t *yb = src + mb * 256;
			for (int ry = 0; ry < 8; ry++) {
				int r0 = (my * 16 + ry * 2) * vid_w + mx * 16;
				int r1 = (my * 16 + ry * 2 + 1) * vid_w + mx * 16;
				for (int rx = 0; rx < 8; rx++) {
					y_lin[r0 + rx] = yb[ry * 16 + rx];
					y_lin[r1 + rx] = yb[ry * 16 + 8 + rx];
					y_lin[r0 + 8 + rx] = yb[(ry + 8) * 16 + rx];
					y_lin[r1 + 8 + rx] = yb[(ry + 8) * 16 + 8 + rx];
				}
			}
			const uint8_t *cb = src + vid_w * vid_h + mb * 128;
			for (int ry = 0; ry < 4; ry++) {
				int r0 = (my * 8 + ry * 2) * (vid_w / 2) + mx * 8;
				int r1 = (my * 8 + ry * 2 + 1) * (vid_w / 2) + mx * 8;
				for (int rx = 0; rx < 4; rx++) {
					u_lin[r0 + rx] = cb[ry * 16 + rx * 2];
					v_lin[r0 + rx] = cb[ry * 16 + rx * 2 + 1];
					u_lin[r1 + rx] = cb[ry * 16 + 8 + rx * 2];
					v_lin[r1 + rx] = cb[ry * 16 + 8 + rx * 2 + 1];
					u_lin[r0 + 4 + rx] = cb[(ry + 4) * 16 + rx * 2];
					v_lin[r0 + 4 + rx] = cb[(ry + 4) * 16 + rx * 2 + 1];
					u_lin[r1 + 4 + rx] = cb[(ry + 4) * 16 + 8 + rx * 2];
					v_lin[r1 + 4 + rx] = cb[(ry + 4) * 16 + 8 + rx * 2 + 1];
				}
			}
		}
	}
	for (int y = 0; y < ch; y++)
		if (write(fd, y_lin + (ct + y) * vid_w + cl, (size_t)cw) < 0) break;
	for (int y = 0; y < ch / 2; y++)
		if (write(fd, u_lin + (ct / 2 + y) * (vid_w / 2) + cl / 2, (size_t)(cw / 2)) < 0) break;
	for (int y = 0; y < ch / 2; y++)
		if (write(fd, v_lin + (ct / 2 + y) * (vid_w / 2) + cl / 2, (size_t)(cw / 2)) < 0) break;
}

/* Zero-copy DMABUF B2R2 -> optional KMS pipeline */
struct b2r2_zc {
	int fd;
	int drm_fd;
	uint32_t conn_id, crtc_id;
	uint32_t fb_id[2], handle[2], pitch, w, h;
	uint64_t drm_sz;
	int drm_dmabuf[2];
	int front, back;
	struct drm_mode_modeinfo mode;
	uint32_t in_sz, out_sz;
	int cap_dmabuf;
	int flip_pending;
	int flips;
	uint8_t *cap_map;
	int blits;
};

static int open_kms_prime(struct b2r2_zc *z)
{
	z->drm_fd = -1;
	z->drm_dmabuf[0] = z->drm_dmabuf[1] = -1;
	for (int idx = 0; idx < 4; idx++) {
		char p[32];
		snprintf(p, sizeof(p), "/dev/dri/card%d", idx);
		int fd = open(p, O_RDWR);
		if (fd < 0) continue;
		struct drm_mode_card_res res = {0};
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0 ||
		    !res.count_connectors || !res.count_crtcs) { close(fd); continue; }
		uint32_t conns[8] = {0}, crtcs[8] = {0}, encs[8] = {0};
		res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
		res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
		res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
		res.count_fbs = 0;
		if (res.count_connectors > 8) res.count_connectors = 8;
		if (res.count_crtcs > 8) res.count_crtcs = 8;
		if (res.count_encoders > 8) res.count_encoders = 8;
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) { close(fd); continue; }
		for (uint32_t i = 0; i < res.count_connectors; i++) {
			struct drm_mode_get_connector gc = { .connector_id = conns[i] };
			struct drm_mode_modeinfo modes[8];
			uint32_t cencs[4];
			if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) < 0) continue;
			if (gc.connection != 1 || !gc.count_modes) continue;
			if (gc.count_modes > 8) gc.count_modes = 8;
			if (gc.count_encoders > 4) gc.count_encoders = 4;
			gc.count_props = 0;
			gc.modes_ptr = (uint64_t)(uintptr_t)modes;
			gc.encoders_ptr = (uint64_t)(uintptr_t)cencs;
			if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) < 0) continue;
			z->drm_fd = fd;
			z->conn_id = conns[i];
			z->crtc_id = crtcs[0];
			z->mode = modes[0];
			z->w = modes[0].hdisplay;
			z->h = modes[0].vdisplay;
			break;
		}
		if (z->drm_fd >= 0) break;
		close(fd);
	}
	if (z->drm_fd < 0) return -1;
	for (int b = 0; b < 2; b++) {
		struct drm_mode_create_dumb cd = { .width = z->w, .height = z->h, .bpp = 32 };
		if (ioctl(z->drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) < 0) return -1;
		z->handle[b] = cd.handle;
		z->pitch = cd.pitch;
		z->drm_sz = cd.size;
		struct drm_mode_fb_cmd fb = {
			.width = z->w, .height = z->h, .pitch = z->pitch,
			.bpp = 32, .depth = 24, .handle = cd.handle
		};
		if (ioctl(z->drm_fd, DRM_IOCTL_MODE_ADDFB, &fb) < 0) return -1;
		z->fb_id[b] = fb.fb_id;
		struct drm_prime_handle ph = { .handle = cd.handle, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1 };
		if (ioctl(z->drm_fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph) < 0) return -1;
		z->drm_dmabuf[b] = ph.fd;
	}
	struct drm_mode_crtc crtc = {
		.crtc_id = z->crtc_id, .fb_id = z->fb_id[0],
		.set_connectors_ptr = (uint64_t)(uintptr_t)&z->conn_id,
		.count_connectors = 1, .mode = z->mode, .mode_valid = 1
	};
	ioctl(z->drm_fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
	z->front = 0; z->back = 1;
	return 0;
}

static int b2r2_zc_init(struct b2r2_zc *z, int in_w, int in_h, int crop_w, int crop_h,
			int n_in_bufs, int use_kms)
{
	char path[32];
	memset(z, 0, sizeof(*z));
	z->fd = -1;
	z->drm_fd = -1;
	z->fd = find_v4l2_dev("u8500-b2r2", path, sizeof(path));
	if (z->fd < 0) {
		fprintf(stderr, "u8500-b2r2 device not found\n");
		return -1;
	}
	int flags = fcntl(z->fd, F_GETFL);
	fcntl(z->fd, F_SETFL, flags & ~O_NONBLOCK);

	int out_w = 480, out_h = 270;
	if (use_kms && open_kms_prime(z) == 0) {
		out_w = (int)(z->w & ~15u);
		out_h = ((out_w * crop_h) / crop_w + 1) & ~1;
		if (out_h > (int)z->h) out_h = (int)(z->h & ~1u);
	}

	struct v4l2_format fmt = {0};
	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	fmt.fmt.pix.width = (uint32_t)in_w;
	fmt.fmt.pix.height = (uint32_t)in_h;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420MB;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	if (ioctl(z->fd, VIDIOC_S_FMT, &fmt) < 0) { perror("b2r2 S_FMT OUT"); return -1; }
	z->in_sz = fmt.fmt.pix.sizeimage;

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	fmt.fmt.pix.width = (uint32_t)out_w;
	fmt.fmt.pix.height = (uint32_t)out_h;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_XRGB32;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	if (ioctl(z->fd, VIDIOC_S_FMT, &fmt) < 0) { perror("b2r2 S_FMT CAP"); return -1; }
	z->out_sz = fmt.fmt.pix.sizeimage;

	struct v4l2_requestbuffers req = {
		.count = (uint32_t)n_in_bufs,
		.type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
		.memory = V4L2_MEMORY_DMABUF,
	};
	if (ioctl(z->fd, VIDIOC_REQBUFS, &req) < 0) { perror("b2r2 REQBUFS OUT DMABUF"); return -1; }

	if (z->drm_fd >= 0 && fmt.fmt.pix.bytesperline == z->pitch) {
		struct v4l2_requestbuffers creq = {
			.count = 2,
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.memory = V4L2_MEMORY_DMABUF,
		};
		if (ioctl(z->fd, VIDIOC_REQBUFS, &creq) == 0 && creq.count >= 2)
			z->cap_dmabuf = 1;
	}
	if (!z->cap_dmabuf) {
		struct v4l2_requestbuffers creq = {
			.count = 1,
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
			.memory = V4L2_MEMORY_MMAP,
		};
		if (ioctl(z->fd, VIDIOC_REQBUFS, &creq) < 0) { perror("b2r2 REQBUFS CAP"); return -1; }
		struct v4l2_buffer qb = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = 0 };
		if (ioctl(z->fd, VIDIOC_QUERYBUF, &qb) < 0) return -1;
		z->cap_map = mmap(NULL, qb.length, PROT_READ | PROT_WRITE, MAP_SHARED, z->fd, qb.m.offset);
	}

	enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	if (ioctl(z->fd, VIDIOC_STREAMON, &t) < 0) { perror("b2r2 STREAMON OUT"); return -1; }
	t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (ioctl(z->fd, VIDIOC_STREAMON, &t) < 0) { perror("b2r2 STREAMON CAP"); return -1; }
	printf("B2R2 zero-copy: %s %dx%d ST12(DMABUF) -> %dx%d XRGB32(%s)\n",
	       path, in_w, in_h, out_w, out_h, z->cap_dmabuf ? "MCDE PRIME DMABUF" : "MMAP");
	return 0;
}

static int b2r2_zc_blit(struct b2r2_zc *z, int vdec_idx, int dmabuf_fd, uint32_t bytesused)
{
	struct v4l2_buffer qin = {
		.type = V4L2_BUF_TYPE_VIDEO_OUTPUT,
		.memory = V4L2_MEMORY_DMABUF,
		.index = (uint32_t)vdec_idx,
		.bytesused = bytesused,
		.length = z->in_sz,
	};
	qin.m.fd = dmabuf_fd;

	struct v4l2_buffer qout = {
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
		.memory = z->cap_dmabuf ? V4L2_MEMORY_DMABUF : V4L2_MEMORY_MMAP,
		.index = z->cap_dmabuf ? (uint32_t)z->back : 0,
	};
	if (z->cap_dmabuf) {
		qout.m.fd = z->drm_dmabuf[z->back];
		qout.length = (uint32_t)z->drm_sz;
	}
	if (ioctl(z->fd, VIDIOC_QBUF, &qout) < 0) { perror("b2r2 QBUF CAP"); return -1; }
	if (ioctl(z->fd, VIDIOC_QBUF, &qin) < 0) { perror("b2r2 QBUF OUT"); return -1; }
	if (ioctl(z->fd, VIDIOC_DQBUF, &qin) < 0) { perror("b2r2 DQBUF OUT"); return -1; }
	if (ioctl(z->fd, VIDIOC_DQBUF, &qout) < 0) { perror("b2r2 DQBUF CAP"); return -1; }
	if (z->cap_dmabuf && z->drm_fd >= 0) {
		if (z->flip_pending) {
			struct pollfd pfd = { .fd = z->drm_fd, .events = POLLIN };
			if (poll(&pfd, 1, 100) > 0) {
				char evbuf[256];
				if (read(z->drm_fd, evbuf, sizeof(evbuf)) > 0)
					z->flip_pending = 0;
			}
		}
		struct drm_mode_crtc_page_flip pf = {
			.crtc_id = z->crtc_id,
			.fb_id = z->fb_id[z->back],
			.flags = DRM_MODE_PAGE_FLIP_EVENT,
		};
		if (ioctl(z->drm_fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0) {
			int t = z->front; z->front = z->back; z->back = t;
			z->flip_pending = 1;
			z->flips++;
		}
	}
	z->blits++;
	return 0;
}

int main(int argc, char **argv)
{
	const char *in_path = NULL;
	const char *dump_path = NULL;
	int use_b2r2 = 0, use_kms = 0, loops = 1;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--dump") == 0 && i + 1 < argc) dump_path = argv[++i];
		else if (strcmp(argv[i], "--b2r2") == 0) use_b2r2 = 1;
		else if (strcmp(argv[i], "--kms") == 0) { use_b2r2 = 1; use_kms = 1; }
		else if (strcmp(argv[i], "--loops") == 0 && i + 1 < argc) loops = atoi(argv[++i]);
		else if (!in_path) in_path = argv[i];
	}
	if (!in_path) {
		fprintf(stderr, "Usage: %s <file.h264> [--dump <out.yuv>] [--b2r2] [--kms] [--loops N]\n", argv[0]);
		return 1;
	}

	size_t bs_sz = 0;
	uint8_t *bs = load_file(in_path, &bs_sz);
	if (!bs) { perror(in_path); return 1; }
	struct au_span *aus = NULL;
	size_t naus = split_aus(bs, bs_sz, &aus);
	printf("Input: %s (%zu bytes, %zu AUs, loops=%d)\n", in_path, bs_sz, naus, loops);
	if (naus == 0) return 1;

	char vpath[32];
	int vfd = find_v4l2_dev("u8500-vdec", vpath, sizeof(vpath));
	if (vfd < 0) { fprintf(stderr, "u8500-vdec device not found\n"); return 1; }
	printf("VDEC: opened %s\n", vpath);

	struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE };
	if (ioctl(vfd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0) perror("SUBSCRIBE SOURCE_CHANGE");
	sub.type = V4L2_EVENT_EOS;
	if (ioctl(vfd, VIDIOC_SUBSCRIBE_EVENT, &sub) < 0) perror("SUBSCRIBE EOS");

	/* Set OUTPUT format (H.264 Annex-B) */
	struct v4l2_format ofmt = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT };
	ofmt.fmt.pix.width = 1920;
	ofmt.fmt.pix.height = 1088;
	ofmt.fmt.pix.pixelformat = V4L2_PIX_FMT_H264;
	ofmt.fmt.pix.sizeimage = 0x80000;
	if (ioctl(vfd, VIDIOC_S_FMT, &ofmt) < 0) { perror("S_FMT OUTPUT"); return 1; }

	/* Allocate OUTPUT buffers */
	struct v4l2_requestbuffers oreq = {
		.count = 4, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP
	};
	if (ioctl(vfd, VIDIOC_REQBUFS, &oreq) < 0) { perror("REQBUFS OUTPUT"); return 1; }
	uint8_t *omaps[8] = {0};
	uint32_t olens[8] = {0};
	int out_free[8] = {0};
	for (uint32_t i = 0; i < oreq.count; i++) {
		struct v4l2_buffer qb = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP, .index = i };
		if (ioctl(vfd, VIDIOC_QUERYBUF, &qb) < 0) { perror("QUERYBUF OUT"); return 1; }
		olens[i] = qb.length;
		omaps[i] = mmap(NULL, qb.length, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, qb.m.offset);
		if (omaps[i] == MAP_FAILED) { perror("mmap OUT"); return 1; }
		out_free[i] = 1;
	}

	enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	if (ioctl(vfd, VIDIOC_STREAMON, &bt) < 0) { perror("STREAMON OUTPUT"); return 1; }

	/* Queue AU #0 (SPS + PPS + IDR) to trigger V4L2_EVENT_SOURCE_CHANGE */
	memcpy(omaps[0], bs + aus[0].off, aus[0].len);
	struct v4l2_buffer q0 = {
		.type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP,
		.index = 0, .bytesused = (uint32_t)aus[0].len,
		.timestamp = { .tv_sec = 0, .tv_usec = 0 },
	};
	if (ioctl(vfd, VIDIOC_QBUF, &q0) < 0) { perror("QBUF OUT 0"); return 1; }
	out_free[0] = 0;

	/* Wait for V4L2_EVENT_SOURCE_CHANGE */
	struct pollfd pfd = { .fd = vfd, .events = POLLPRI };
	if (poll(&pfd, 1, 2000) <= 0 || !(pfd.revents & POLLPRI)) {
		fprintf(stderr, "Timeout waiting for V4L2_EVENT_SOURCE_CHANGE\n");
		return 1;
	}
	struct v4l2_event ev = {0};
	if (ioctl(vfd, VIDIOC_DQEVENT, &ev) < 0 || ev.type != V4L2_EVENT_SOURCE_CHANGE) {
		fprintf(stderr, "Unexpected event type %u\n", ev.type);
		return 1;
	}

	struct v4l2_format cfmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE };
	if (ioctl(vfd, VIDIOC_G_FMT, &cfmt) < 0) { perror("G_FMT CAP"); return 1; }
	struct v4l2_selection sel = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .target = V4L2_SEL_TGT_COMPOSE };
	if (ioctl(vfd, VIDIOC_G_SELECTION, &sel) < 0) {
		sel.r.left = 0; sel.r.top = 0;
		sel.r.width = cfmt.fmt.pix.width; sel.r.height = cfmt.fmt.pix.height;
	}
	struct v4l2_control ctrl = { .id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE };
	int min_cap = 6;
	if (ioctl(vfd, VIDIOC_G_CTRL, &ctrl) == 0 && ctrl.value >= 2)
		min_cap = ctrl.value;

	printf("SOURCE_CHANGE: coded=%ux%u fourcc=%.4s size=%u crop=%dx%d+%d+%d min_cap=%d\n",
	       cfmt.fmt.pix.width, cfmt.fmt.pix.height,
	       (const char *)&cfmt.fmt.pix.pixelformat, cfmt.fmt.pix.sizeimage,
	       sel.r.width, sel.r.height, sel.r.left, sel.r.top, min_cap);

	struct v4l2_requestbuffers creq = {
		.count = (uint32_t)min_cap, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP
	};
	if (ioctl(vfd, VIDIOC_REQBUFS, &creq) < 0) { perror("REQBUFS CAP"); return 1; }
	uint8_t *cmaps[18] = {0};
	uint32_t clens[18] = {0};
	int cexp[18];
	for (uint32_t i = 0; i < creq.count; i++) {
		cexp[i] = -1;
		struct v4l2_buffer qb = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i };
		if (ioctl(vfd, VIDIOC_QUERYBUF, &qb) < 0) { perror("QUERYBUF CAP"); return 1; }
		clens[i] = qb.length;
		cmaps[i] = mmap(NULL, qb.length, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, qb.m.offset);
		if (cmaps[i] == MAP_FAILED) { perror("mmap CAP"); return 1; }
		struct v4l2_exportbuffer eb = {
			.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .index = i, .flags = O_RDWR | O_CLOEXEC
		};
		if (ioctl(vfd, VIDIOC_EXPBUF, &eb) == 0)
			cexp[i] = eb.fd;
	}
	printf("CAPTURE: allocated %u buffers (DMABUF EXPBUF=%s)\n",
	       creq.count, cexp[0] >= 0 ? "yes" : "no");

	struct b2r2_zc b2r2;
	int b2r2_ok = 0;
	if (use_b2r2) {
		if (cexp[0] < 0) { fprintf(stderr, "EXPBUF failed\n"); return 1; }
		if (b2r2_zc_init(&b2r2, (int)cfmt.fmt.pix.width, (int)cfmt.fmt.pix.height,
				 (int)sel.r.width, (int)sel.r.height,
				 (int)creq.count, use_kms) == 0)
			b2r2_ok = 1;
	}

	int dump_fd = -1;
	if (dump_path) {
		dump_fd = open(dump_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (dump_fd < 0) { perror(dump_path); return 1; }
	}

	/* Queue all CAPTURE buffers and start CAPTURE streaming */
	for (uint32_t i = 0; i < creq.count; i++) {
		struct v4l2_buffer qb = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i };
		if (ioctl(vfd, VIDIOC_QBUF, &qb) < 0) { perror("QBUF CAP"); return 1; }
	}
	bt = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (ioctl(vfd, VIDIOC_STREAMON, &bt) < 0) { perror("STREAMON CAP"); return 1; }

	uint64_t t0 = now_ms();
	size_t total_aus = naus * (size_t)loops;
	size_t next_au = 1;
	int stop_sent = 0, got_eos = 0, decoded = 0;

	while (!got_eos) {
		/* Reclaim any finished OUTPUT buffers */
		for (;;) {
			struct v4l2_buffer dq = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP };
			if (ioctl(vfd, VIDIOC_DQBUF, &dq) < 0) break;
			out_free[dq.index] = 1;
		}

		/* Queue next AUs into free OUTPUT buffers */
		for (uint32_t i = 0; i < oreq.count && next_au < total_aus; i++) {
			if (!out_free[i]) continue;
			size_t idx = next_au % naus;
			memcpy(omaps[i], bs + aus[idx].off, aus[idx].len);
			struct v4l2_buffer q = {
				.type = V4L2_BUF_TYPE_VIDEO_OUTPUT, .memory = V4L2_MEMORY_MMAP,
				.index = i, .bytesused = (uint32_t)aus[idx].len,
				.timestamp = { .tv_sec = (long)(next_au / 30), .tv_usec = (long)((next_au % 30) * 33333) },
			};
			if (ioctl(vfd, VIDIOC_QBUF, &q) < 0) { perror("QBUF OUT"); return 1; }
			out_free[i] = 0;
			next_au++;
		}

		if (next_au >= total_aus && !stop_sent) {
			struct v4l2_decoder_cmd cmd = { .cmd = V4L2_DEC_CMD_STOP };
			if (ioctl(vfd, VIDIOC_DECODER_CMD, &cmd) < 0) perror("DEC_CMD_STOP");
			stop_sent = 1;
		}

		/* Poll for decoded CAPTURE frames, free OUTPUT buffers, or EOS */
		struct pollfd pf = { .fd = vfd, .events = POLLIN | POLLOUT | POLLPRI };
		int pr = poll(&pf, 1, 2000);
		if (pr <= 0) {
			fprintf(stderr, "Poll timeout (next_au=%zu/%zu decoded=%d stop=%d)\n",
				next_au, total_aus, decoded, stop_sent);
			break;
		}

		if (pf.revents & POLLPRI) {
			struct v4l2_event e = {0};
			while (ioctl(vfd, VIDIOC_DQEVENT, &e) == 0) {
				if (e.type == V4L2_EVENT_EOS)
					got_eos = 1;
			}
		}

		/* Dequeue all ready CAPTURE buffers */
		for (;;) {
			struct v4l2_buffer dq = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP };
			if (ioctl(vfd, VIDIOC_DQBUF, &dq) < 0) break;

			if (dq.bytesused > 0) {
				decoded++;
				if (dump_fd >= 0) {
					dump_st12_cropped(dump_fd, cmaps[dq.index],
							  (int)cfmt.fmt.pix.width, (int)cfmt.fmt.pix.height,
							  sel.r.left, sel.r.top,
							  (int)sel.r.width, (int)sel.r.height);
				}
				if (b2r2_ok)
					b2r2_zc_blit(&b2r2, (int)dq.index, cexp[dq.index], dq.bytesused);
			}
			if (dq.flags & V4L2_BUF_FLAG_LAST) {
				got_eos = 1;
				break;
			}
			/* Re-queue CAPTURE buffer */
			struct v4l2_buffer rq = {
				.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP,
				.index = dq.index
			};
			if (ioctl(vfd, VIDIOC_QBUF, &rq) < 0) { perror("QBUF CAP requeue"); return 1; }
		}
	}

	uint64_t dt = now_ms() - t0;
	if (b2r2_ok && b2r2.cap_dmabuf)
		printf("V4L2 Done: decoded=%d/%zu frames in %llu ms (%.1f fps) [3-hop zero-copy DMABUF -> B2R2 -> MCDE PRIME, blits=%d flips=%d]\n",
		       decoded, total_aus, (unsigned long long)dt,
		       dt ? (decoded * 1000.0 / (double)dt) : 0.0,
		       b2r2.blits, b2r2.flips);
	else
		printf("V4L2 Done: decoded=%d/%zu frames in %llu ms (%.1f fps)%s\n",
		       decoded, total_aus, (unsigned long long)dt,
		       dt ? (decoded * 1000.0 / (double)dt) : 0.0,
		       b2r2_ok ? " [B2R2 DMABUF zero-copy]" : "");

	if (dump_fd >= 0) close(dump_fd);
	bt = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ioctl(vfd, VIDIOC_STREAMOFF, &bt);
	bt = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	ioctl(vfd, VIDIOC_STREAMOFF, &bt);
	for (uint32_t i = 0; i < creq.count; i++) {
		if (cmaps[i] && cmaps[i] != MAP_FAILED) munmap(cmaps[i], clens[i]);
		if (cexp[i] >= 0) close(cexp[i]);
	}
	for (uint32_t i = 0; i < oreq.count; i++)
		if (omaps[i] && omaps[i] != MAP_FAILED) munmap(omaps[i], olens[i]);
	close(vfd);
	if (b2r2_ok) {
		close(b2r2.fd);
		if (b2r2.drm_fd >= 0) close(b2r2.drm_fd);
	}
	free(aus);
	free(bs);
	return (decoded == (int)total_aus) ? 0 : 1;
}

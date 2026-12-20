#define _GNU_SOURCE
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* ---- DMA-Heap & Exynos SVP ---- */
struct dma_heap_allocation_data {
	uint64_t len;
	uint32_t fd;
	uint32_t fd_flags;
	uint64_t heap_flags;
};
#define DMA_HEAP_IOC_MAGIC 'H'
#define DMA_HEAP_IOCTL_ALLOC _IOWR(DMA_HEAP_IOC_MAGIC, 0x0, struct dma_heap_allocation_data)

struct exynos_svp_buf_info {
	int32_t fd;
	uint32_t prot_id;
	uint32_t iova;
	uint32_t size;
	uint64_t phys;
};
struct exynos_svp_staging_info {
	uint64_t phys;
	uint32_t size;
	uint32_t pad;
};
#define EXYNOS_SVP_IOC_MAGIC 'S'
#define EXYNOS_SVP_IOC_GET_INFO      _IOWR(EXYNOS_SVP_IOC_MAGIC, 1, struct exynos_svp_buf_info)
#define EXYNOS_SVP_IOC_ALLOC_STAGING _IOWR(EXYNOS_SVP_IOC_MAGIC, 2, struct exynos_svp_staging_info)
#define EXYNOS_SVP_IOC_FLUSH_STAGING _IOW(EXYNOS_SVP_IOC_MAGIC, 3, struct exynos_svp_staging_info)

/* ---- Linux TEE subsystem (/dev/tee0) ---- */
#include <linux/tee.h>

#define TCI_SIZE 0xa10

static int g_teefd = -1, g_shm_fd = -1, g_shm_id = -1;
static uint32_t g_session;
static uint8_t *g_tci;

static int xioctl(int fd, unsigned long req, void *arg) {
	int r;
	do { r = ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
	return r;
}

static int wvdrm_invoke(uint32_t cmd_id) {
	uint8_t inv_buf[sizeof(struct tee_ioctl_invoke_arg) + sizeof(struct tee_ioctl_param)];
	struct tee_ioctl_invoke_arg *inv = (void *)inv_buf;
	struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)inv, .buf_len = sizeof(inv_buf) };

	memset(inv_buf, 0, sizeof(inv_buf));
	inv->func = cmd_id;
	inv->session = g_session;
	inv->num_params = 1;
	inv->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
	inv->params[0].a = 0;
	inv->params[0].b = TCI_SIZE;
	inv->params[0].c = g_shm_id;

	if (xioctl(g_teefd, TEE_IOC_INVOKE, &bd) < 0) {
		perror("TEE_IOC_INVOKE");
		return -1;
	}
	if (inv->ret || *(uint32_t *)g_tci != (cmd_id | 0x80000000U) || *(uint32_t *)(g_tci + 4)) {
		fprintf(stderr, "wvdrm(0x%x) failed: ret=0x%x origin=0x%x resp=0x%x rc=0x%x\n",
			cmd_id, inv->ret, inv->ret_origin, *(uint32_t *)g_tci, *(uint32_t *)(g_tci + 4));
		return -1;
	}
	return 0;
}

static int wvdrm_init(void) {
	struct tee_ioctl_version_data vers = {0};
	struct tee_ioctl_shm_alloc_data shm = { .size = TCI_SIZE };
	struct tee_ioctl_open_session_arg open_arg = {0};
	struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)&open_arg, .buf_len = sizeof(open_arg) };

	g_teefd = open("/dev/tee0", O_RDWR);
	if (g_teefd < 0) { perror("/dev/tee0"); return -1; }
	if (xioctl(g_teefd, TEE_IOC_VERSION, &vers) < 0) { perror("TEE_IOC_VERSION"); return -1; }
	printf("TEE /dev/tee0: impl_id=%u gen_caps=0x%x\n", vers.impl_id, vers.gen_caps);

	g_shm_fd = xioctl(g_teefd, TEE_IOC_SHM_ALLOC, &shm);
	if (g_shm_fd < 0) { perror("TEE_IOC_SHM_ALLOC"); return -1; }
	g_shm_id = shm.id;
	g_tci = mmap(NULL, shm.size, PROT_READ | PROT_WRITE, MAP_SHARED, g_shm_fd, 0);
	if (g_tci == MAP_FAILED) { perror("mmap tee shm"); return -1; }

	open_arg.uuid[11] = 'W';
	open_arg.uuid[12] = 'V';
	open_arg.uuid[13] = 'D';
	open_arg.uuid[14] = 'R';
	open_arg.uuid[15] = 'M';
	open_arg.clnt_login = TEE_IOCTL_LOGIN_PUBLIC;
	if (xioctl(g_teefd, TEE_IOC_OPEN_SESSION, &bd) < 0 || open_arg.ret) {
		fprintf(stderr, "TEE_IOC_OPEN_SESSION failed: errno=%d ret=0x%x origin=0x%x\n",
			errno, open_arg.ret, open_arg.ret_origin);
		return -1;
	}
	g_session = open_arg.session;

	memset(g_tci, 0, TCI_SIZE);
	*(uint32_t *)g_tci = 0x1000;
	if (wvdrm_invoke(0x1000)) return -1;
	printf("WVDRM TA initialized via /dev/tee0!\n");
	return 0;
}

static int wvdrm_copy(int svp_fd, void *stage_va, uint64_t stage_pa,
		      const void *src, uint32_t len, uint64_t dst_phys) {
	memcpy(stage_va, src, len);
	struct exynos_svp_staging_info fl = { .size = len };
	if (xioctl(svp_fd, EXYNOS_SVP_IOC_FLUSH_STAGING, &fl) < 0) { perror("FLUSH_STAGING"); return -1; }
	memset(g_tci, 0, TCI_SIZE);
	*(uint32_t *)(g_tci + 0x00) = 0x1103;
	*(uint32_t *)(g_tci + 0x0c) = len;
	*(uint64_t *)(g_tci + 0x10) = stage_pa;
	*(uint32_t *)(g_tci + 0x18) = len;
	*(uint64_t *)(g_tci + 0x20) = dst_phys;
	return wvdrm_invoke(0x1103);
}

static int heap_alloc(const char *path, size_t len) {
	int hfd = open(path, O_RDWR);
	if (hfd < 0) { perror(path); return -1; }
	struct dma_heap_allocation_data d = { .len = len, .fd_flags = O_RDWR | O_CLOEXEC };
	if (xioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &d) < 0) { perror("HEAP_ALLOC"); close(hfd); return -1; }
	close(hfd);
	return (int)d.fd;
}

static int get_svp_info(int svp_fd, int dmabuf_fd, struct exynos_svp_buf_info *info) {
	memset(info, 0, sizeof(*info));
	info->fd = dmabuf_fd;
	if (xioctl(svp_fd, EXYNOS_SVP_IOC_GET_INFO, info) < 0) { perror("SVP_GET_INFO"); return -1; }
	return 0;
}

/* ---- Annex-B H.264 AU splitter ---- */
static size_t find_sc(const uint8_t *buf, size_t len, size_t pos) {
	for (size_t i = pos; i + 3 < len; i++) {
		if (buf[i] == 0 && buf[i+1] == 0) {
			if (buf[i+2] == 1) return i;
			if (i + 4 < len && buf[i+2] == 0 && buf[i+3] == 1) return i;
		}
	}
	return len;
}
static size_t next_au(const uint8_t *buf, size_t len, size_t pos) {
	int seen_vcl = 0;
	size_t cur = find_sc(buf, len, pos);
	while (cur < len) {
		size_t hdr = cur + (buf[cur+2] == 1 ? 3 : 4);
		if (hdr < len) {
			int nt = buf[hdr] & 0x1f;
			int vcl = (nt >= 1 && nt <= 5);
			if (seen_vcl && (vcl || nt == 7 || nt == 8 || nt == 9)) return cur;
			if (vcl) seen_vcl = 1;
		}
		cur = find_sc(buf, len, cur + 3);
	}
	return len;
}

static int open_exynos_drm(uint32_t *crtc_id, uint32_t *conn_id,
			   uint32_t *nv12_plane_id, uint32_t *disp_w, uint32_t *disp_h) {
	for (int i = 0; i < 8; i++) {
		char path[32];
		snprintf(path, sizeof(path), "/dev/dri/card%d", i);
		int fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0) continue;
		struct drm_version ver = {0};
		char name[32] = {0};
		ver.name = name;
		ver.name_len = sizeof(name) - 1;
		if (xioctl(fd, DRM_IOCTL_VERSION, &ver) < 0) { close(fd); continue; }
		printf("DRM %s: driver=%s\n", path, name);
		if (strcmp(name, "exynos") != 0) {
			close(fd);
			continue;
		}
		struct drm_set_client_cap cap = { .capability = DRM_CLIENT_CAP_UNIVERSAL_PLANES, .value = 1 };
		xioctl(fd, DRM_IOCTL_SET_CLIENT_CAP, &cap);
		struct drm_mode_card_res res = {0};
		xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res);
		uint32_t crtcs[8] = {0}, conns[8] = {0};
		res.crtc_id_ptr = (uintptr_t)crtcs;
		res.connector_id_ptr = (uintptr_t)conns;
		res.count_fbs = 0; res.count_encoders = 0;
		xioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res);
		*crtc_id = crtcs[0]; *conn_id = conns[0];
		struct drm_mode_get_connector conn = { .connector_id = *conn_id };
		xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn);
		struct drm_mode_modeinfo modes[8] = {0};
		conn.modes_ptr = (uintptr_t)modes; conn.count_props = 0; conn.count_encoders = 0;
		xioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn);
		*disp_w = modes[0].hdisplay; *disp_h = modes[0].vdisplay;

		struct drm_mode_get_plane_res pres = {0};
		xioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres);
		uint32_t planes[16] = {0};
		pres.plane_id_ptr = (uintptr_t)planes;
		xioctl(fd, DRM_IOCTL_MODE_GETPLANERESOURCES, &pres);
		for (uint32_t p = 0; p < pres.count_planes; p++) {
			struct drm_mode_get_plane gp = { .plane_id = planes[p] };
			xioctl(fd, DRM_IOCTL_MODE_GETPLANE, &gp);
			uint32_t fmts[64] = {0};
			gp.format_type_ptr = (uintptr_t)fmts;
			xioctl(fd, DRM_IOCTL_MODE_GETPLANE, &gp);
			for (uint32_t f = 0; f < gp.count_format_types; f++) {
				if (fmts[f] == DRM_FORMAT_NV12) {
					*nv12_plane_id = planes[p];
					printf("  plane %u: supports NV12\n", planes[p]);
					break;
				}
			}
		}
		if (*nv12_plane_id) {
			printf("DRM %s: %ux%u, selected NV12 plane=%u crtc=%u\n",
			       path, *disp_w, *disp_h, *nv12_plane_id, *crtc_id);
			return fd;
		}
		printf("DRM %s: %u planes, none had NV12\n", path, pres.count_planes);
		close(fd);
	}
	return -1;
}

int main(int argc, char **argv) {
	const char *h264_path = argc > 1 ? argv[1] : "/tmp/test_h264.h264";
	cpu_set_t cs; CPU_ZERO(&cs); CPU_SET(0, &cs); sched_setaffinity(0, sizeof(cs), &cs);

	FILE *fp = fopen(h264_path, "rb");
	if (!fp) { perror(h264_path); return 1; }
	fseek(fp, 0, SEEK_END); size_t fsize = ftell(fp); fseek(fp, 0, SEEK_SET);
	uint8_t *bs = malloc(fsize);
	if (fread(bs, 1, fsize, fp) != fsize) { perror("fread"); return 1; }
	fclose(fp);

	if (wvdrm_init()) return 1;

	int svp_fd = open("/dev/exynos_svp", O_RDWR);
	if (svp_fd < 0) { perror("/dev/exynos_svp"); return 1; }
	struct exynos_svp_staging_info st = { .size = 1024 * 1024 };
	if (xioctl(svp_fd, EXYNOS_SVP_IOC_ALLOC_STAGING, &st) < 0) { perror("ALLOC_STAGING"); return 1; }
	void *stage_va = mmap(NULL, st.size, PROT_READ | PROT_WRITE, MAP_SHARED, svp_fd, 0);
	if (stage_va == MAP_FAILED) { perror("mmap staging"); return 1; }
	printf("Staging buffer: phys=0x%llx size=%u\n", (unsigned long long)st.phys, st.size);

	uint32_t crtc_id = 0, conn_id = 0, plane_id = 0, disp_w = 0, disp_h = 0;
	int drm_fd = open_exynos_drm(&crtc_id, &conn_id, &plane_id, &disp_w, &disp_h);
	if (drm_fd < 0)
		printf("No exynos DRM NV12 plane; running secure decode-only mode\n");

	int vfd = open("/dev/video0", O_RDWR | O_NONBLOCK);
	if (vfd < 0) { perror("open /dev/video0"); return 1; }

	struct v4l2_format ofmt = {0};
	ofmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	ofmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
	ofmt.fmt.pix_mp.num_planes = 1;
	ofmt.fmt.pix_mp.plane_fmt[0].sizeimage = 1024 * 1024;
	if (xioctl(vfd, VIDIOC_S_FMT, &ofmt) < 0) { perror("S_FMT OUTPUT"); return 1; }

	int obuf_fds[4];
	struct exynos_svp_buf_info obuf_info[4];
	for (int i = 0; i < 4; i++) {
		obuf_fds[i] = heap_alloc("/dev/dma_heap/vstream_heap", 1024 * 1024);
		if (obuf_fds[i] < 0 || get_svp_info(svp_fd, obuf_fds[i], &obuf_info[i])) return 1;
		printf("vstream[%d]: fd=%d phys=0x%llx iova=0x%x size=%u\n",
		       i, obuf_fds[i], (unsigned long long)obuf_info[i].phys, obuf_info[i].iova, obuf_info[i].size);
	}

	struct v4l2_requestbuffers oreq = { .count = 4, .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_DMABUF };
	if (xioctl(vfd, VIDIOC_REQBUFS, &oreq) < 0) { perror("REQBUFS OUTPUT DMABUF"); return 1; }

	size_t pos = 0, end = next_au(bs, fsize, pos);
	if (wvdrm_copy(svp_fd, stage_va, st.phys, bs + pos, end - pos, obuf_info[0].phys)) return 1;
	struct v4l2_plane op0 = { .bytesused = end - pos, .length = obuf_info[0].size, .m.fd = obuf_fds[0] };
	struct v4l2_buffer ob0 = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_DMABUF, .index = 0, .m.planes = &op0, .length = 1 };
	if (xioctl(vfd, VIDIOC_QBUF, &ob0) < 0) { perror("QBUF OUTPUT 0"); return 1; }
	pos = end;

	enum v4l2_buf_type otype = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	if (xioctl(vfd, VIDIOC_STREAMON, &otype) < 0) { perror("STREAMON OUTPUT"); return 1; }

	struct v4l2_format cfmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
	for (int t = 0; t < 100; t++) {
		if (xioctl(vfd, VIDIOC_G_FMT, &cfmt) == 0 && cfmt.fmt.pix_mp.width > 0) break;
		usleep(10000);
	}
	uint32_t vid_w = cfmt.fmt.pix_mp.width, vid_h = cfmt.fmt.pix_mp.height;
	printf("SECURE MFC stream header parsed: %ux%u pitches=(%u,%u) sizes=(%u,%u)\n",
	       vid_w, vid_h,
	       cfmt.fmt.pix_mp.plane_fmt[0].bytesperline, cfmt.fmt.pix_mp.plane_fmt[1].bytesperline,
	       cfmt.fmt.pix_mp.plane_fmt[0].sizeimage, cfmt.fmt.pix_mp.plane_fmt[1].sizeimage);
	if (!vid_w || !vid_h) { fprintf(stderr, "Failed to parse stream header in secure mode\n"); return 1; }

	struct v4l2_control ctrl = { .id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE };
	int cap_cnt = 8;
	if (xioctl(vfd, VIDIOC_G_CTRL, &ctrl) == 0 && ctrl.value > 0) cap_cnt = ctrl.value + 2;
	if (cap_cnt > 12) cap_cnt = 12;

	struct v4l2_requestbuffers creq = { .count = cap_cnt, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_DMABUF };
	if (xioctl(vfd, VIDIOC_REQBUFS, &creq) < 0) { perror("REQBUFS CAPTURE DMABUF"); return 1; }

	int cbuf_fds[16][2];
	uint32_t fb_ids[16] = {0};
	uint32_t y_sz = (cfmt.fmt.pix_mp.plane_fmt[0].sizeimage + 0xffffU) & ~0xffffU;
	uint32_t c_sz = (cfmt.fmt.pix_mp.plane_fmt[1].sizeimage + 0xffffU) & ~0xffffU;

	for (unsigned i = 0; i < creq.count; i++) {
		cbuf_fds[i][0] = heap_alloc("/dev/dma_heap/vframe_heap", y_sz);
		cbuf_fds[i][1] = heap_alloc("/dev/dma_heap/vframe_heap", c_sz);
		if (cbuf_fds[i][0] < 0 || cbuf_fds[i][1] < 0) return 1;

		if (drm_fd >= 0) {
			uint32_t handles[4] = {0}, pitches[4] = {0}, offsets[4] = {0};
			for (int pl = 0; pl < 2; pl++) {
				struct drm_prime_handle ph = { .fd = cbuf_fds[i][pl] };
				if (xioctl(drm_fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &ph) < 0) { perror("PRIME_FD_TO_HANDLE"); return 1; }
				handles[pl] = ph.handle;
				pitches[pl] = cfmt.fmt.pix_mp.plane_fmt[pl].bytesperline;
			}
			struct drm_mode_fb_cmd2 fbcmd = { .width = vid_w, .height = vid_h, .pixel_format = DRM_FORMAT_NV12 };
			memcpy(fbcmd.handles, handles, sizeof(handles));
			memcpy(fbcmd.pitches, pitches, sizeof(pitches));
			memcpy(fbcmd.offsets, offsets, sizeof(offsets));
			if (xioctl(drm_fd, DRM_IOCTL_MODE_ADDFB2, &fbcmd) < 0) { perror("ADDFB2 NV12"); return 1; }
			fb_ids[i] = fbcmd.fb_id;
		}

		struct v4l2_plane cp[2] = {
			{ .length = y_sz, .m.fd = cbuf_fds[i][0] },
			{ .length = c_sz, .m.fd = cbuf_fds[i][1] },
		};
		struct v4l2_buffer cb = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_DMABUF, .index = i, .m.planes = cp, .length = 2 };
		if (xioctl(vfd, VIDIOC_QBUF, &cb) < 0) { perror("QBUF CAPTURE"); return 1; }
	}
	printf("Imported %u secure vframe_heap NV12M buffers into DECON DRM FBs!\n", creq.count);

	enum v4l2_buf_type ctype = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if (xioctl(vfd, VIDIOC_STREAMON, &ctype) < 0) { perror("STREAMON CAPTURE"); return 1; }

	for (int i = 1; i < 4 && pos < fsize; i++) {
		end = next_au(bs, fsize, pos);
		if (wvdrm_copy(svp_fd, stage_va, st.phys, bs + pos, end - pos, obuf_info[i].phys)) return 1;
		struct v4l2_plane op = { .bytesused = end - pos, .length = obuf_info[i].size, .m.fd = obuf_fds[i] };
		struct v4l2_buffer ob = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_DMABUF, .index = i, .m.planes = &op, .length = 1 };
		xioctl(vfd, VIDIOC_QBUF, &ob);
		pos = end;
	}

	uint32_t dst_w = disp_w;
	uint32_t dst_h = (uint32_t)((uint64_t)disp_w * vid_h / vid_w) & ~1U;
	uint32_t dst_y = (disp_h - dst_h) / 2;
	int displayed = 0, sent_stop = 0, got_last = 0;
	setvbuf(stdout, NULL, _IONBF, 0);

	while (!got_last) {
		struct pollfd pfd = { .fd = vfd, .events = POLLIN | POLLOUT };
		if (poll(&pfd, 1, 2000) <= 0 || (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) break;

		int did_work = 0;
		while (1) {
			struct v4l2_plane p = {0};
			struct v4l2_buffer b = { .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, .memory = V4L2_MEMORY_DMABUF, .m.planes = &p, .length = 1 };
			if (xioctl(vfd, VIDIOC_DQBUF, &b) < 0) break;
			did_work = 1;
			if (pos < fsize) {
				end = next_au(bs, fsize, pos);
				if (wvdrm_copy(svp_fd, stage_va, st.phys, bs + pos, end - pos, obuf_info[b.index].phys)) return 1;
				p.bytesused = end - pos;
				p.length = obuf_info[b.index].size;
				p.m.fd = obuf_fds[b.index];
				xioctl(vfd, VIDIOC_QBUF, &b);
				pos = end;
			} else if (!sent_stop) {
				struct v4l2_decoder_cmd cmd = { .cmd = V4L2_DEC_CMD_STOP };
				xioctl(vfd, VIDIOC_DECODER_CMD, &cmd);
				sent_stop = 1;
			}
		}

		while (1) {
			struct v4l2_plane cp[2] = {0};
			struct v4l2_buffer cb = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_DMABUF, .m.planes = cp, .length = 2 };
			if (xioctl(vfd, VIDIOC_DQBUF, &cb) < 0) {
				if (errno == EPIPE) got_last = 1;
				break;
			}
			did_work = 1;
			if (cp[0].bytesused > 0) {
				if (drm_fd >= 0) {
					struct drm_mode_set_plane sp = {
						.plane_id = plane_id,
						.crtc_id = crtc_id,
						.fb_id = fb_ids[cb.index],
						.crtc_x = 0, .crtc_y = dst_y,
						.crtc_w = dst_w, .crtc_h = dst_h,
						.src_x = 0, .src_y = 0,
						.src_w = vid_w << 16, .src_h = vid_h << 16,
					};
					if (xioctl(drm_fd, DRM_IOCTL_MODE_SETPLANE, &sp) < 0) {
						perror("SETPLANE");
						return 1;
					}
					usleep(33000);
				}
				displayed++;
				if (displayed <= 3 || displayed % 30 == 0)
					printf("SECURE %s frame #%d (y=%u uv=%u fb=%u)\n",
					       drm_fd >= 0 ? "DECODE+SCANOUT" : "DECODE",
					       displayed, cp[0].bytesused, cp[1].bytesused, fb_ids[cb.index]);
			}
			if (cb.flags & V4L2_BUF_FLAG_LAST) {
				got_last = 1;
				break;
			}
			if (sent_stop && cp[0].bytesused == 0) {
				got_last = 1;
				break;
			}
			cp[0].length = y_sz; cp[0].m.fd = cbuf_fds[cb.index][0];
			cp[1].length = c_sz; cp[1].m.fd = cbuf_fds[cb.index][1];
			xioctl(vfd, VIDIOC_QBUF, &cb);
		}
		if (!did_work && sent_stop)
			break;
	}

	printf("DONE! Securely decoded and scanned out %d frames!\n", displayed);
	sleep(1);
	return displayed > 0 ? 0 : 1;
}

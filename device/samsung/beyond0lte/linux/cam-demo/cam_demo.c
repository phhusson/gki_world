/*
 * Standalone Exynos9820 FIMC-IS2 front-camera (S5K3J1) capture demo for
 * Samsung Galaxy S10e (beyond0lte) on mainline Linux 7.2.
 *
 * Pipeline (matches stock Exynos9820 HAL topology):
 *   S5K3J1 -> CSIS2 -> PDP0 -> 3AA0 (OTF) -> 30P (/dev/video112, SBGGR12)
 *          -> I0S (/dev/video130, M2M) -> ISP0 -> I0C (/dev/video131, YUYV/NV16)
 *
 * Usage:
 *   cam_demo [nbufs] [yuyv|nv16] [auto]
 *
 * Writes /tmp/frame.raw12 (3648x2736 packed 12-bit Bayer) and
 * /tmp/frame.yuyv (or /tmp/frame.nv16, 3648x2736 16bpp).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/dma-buf.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
#define __packed __attribute__((packed))
#define _LINUX_TYPES_H
#include "fimc-is-metadata.h"

#define CID_IS_BASE		0x009a1000
#define CID_IS_S_STREAM		(CID_IS_BASE + 14)
#define CID_IS_END_OF_STREAM	(CID_IS_BASE + 58)
#define CID_IS_HAL_VERSION	(CID_IS_BASE + 902)

#define W 3648
#define H 2736

static uint32_t capfmt_g = V4L2_PIX_FMT_YUYV;
static int auto_awb_g = 0;

struct dma_heap_alloc_data {
	uint64_t len;
	uint32_t fd;
	uint32_t fd_flags;
	uint64_t heap_flags;
};
#define DMA_HEAP_IOC_MAGIC	'H'
#define DMA_HEAP_IOCTL_ALLOC	_IOWR(DMA_HEAP_IOC_MAGIC, 0x0, struct dma_heap_alloc_data)

struct node {
	const char *path;
	int fd;
	int type;
	int nplanes;
	int nbufs;
	int fds[16][8];
	void *addr[16][8];
	size_t len[16][8];
	int meta_plane;
};

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;
	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR);
	return r;
}

static void sync_buf(int fd, uint64_t flags)
{
	struct dma_buf_sync s = { .flags = flags };
	xioctl(fd, DMA_BUF_IOCTL_SYNC, &s);
}

static int alloc_dmabuf(const char *heap, size_t size, int *fd_out, void **addr_out)
{
	int hfd = open(heap, O_RDWR | O_CLOEXEC);
	if (hfd < 0) {
		fprintf(stderr, "open %s failed: %s\n", heap, strerror(errno));
		return -1;
	}
	struct dma_heap_alloc_data d;
	memset(&d, 0, sizeof(d));
	d.len = (size + 4095) & ~4095ULL;
	d.fd_flags = O_RDWR | O_CLOEXEC;
	if (xioctl(hfd, DMA_HEAP_IOCTL_ALLOC, &d) < 0) {
		fprintf(stderr, "DMA_HEAP_ALLOC %s len=%llu failed: %s\n",
			heap, (unsigned long long)d.len, strerror(errno));
		close(hfd);
		return -1;
	}
	close(hfd);
	void *a = mmap(NULL, d.len, PROT_READ | PROT_WRITE, MAP_SHARED, d.fd, 0);
	if (a == MAP_FAILED) {
		fprintf(stderr, "mmap failed: %s\n", strerror(errno));
		close(d.fd);
		return -1;
	}
	*fd_out = d.fd;
	*addr_out = a;
	return (int)d.len;
}

static int open_node(struct node *n, const char *path, int type, int nplanes, int meta_plane)
{
	memset(n, 0, sizeof(*n));
	n->path = path;
	n->type = type;
	n->nplanes = nplanes;
	n->meta_plane = meta_plane;
	n->fd = open(path, O_RDWR | O_NONBLOCK);
	if (n->fd < 0) {
		fprintf(stderr, "open %s failed: %s\n", path, strerror(errno));
		return -1;
	}
	return 0;
}

static int set_fmt(struct node *n, uint32_t pixfmt, int w, int h)
{
	struct v4l2_format f;
	memset(&f, 0, sizeof(f));
	f.type = n->type;
	f.fmt.pix_mp.width = w;
	f.fmt.pix_mp.height = h;
	f.fmt.pix_mp.pixelformat = pixfmt;
	f.fmt.pix_mp.field = V4L2_FIELD_NONE;
	f.fmt.pix_mp.num_planes = n->nplanes;
	int r = xioctl(n->fd, VIDIOC_S_FMT, &f);
	if (r < 0)
		fprintf(stderr, "%s S_FMT fail: %s\n", n->path, strerror(errno));
	return r;
}

static int reqbufs(struct node *n, int count)
{
	struct v4l2_requestbuffers rb;
	memset(&rb, 0, sizeof(rb));
	rb.count = count;
	rb.type = n->type;
	rb.memory = V4L2_MEMORY_DMABUF;
	int r = xioctl(n->fd, VIDIOC_REQBUFS, &rb);
	if (r == 0)
		n->nbufs = rb.count;
	else
		fprintf(stderr, "%s REQBUFS fail: %s\n", n->path, strerror(errno));
	return r;
}

static int alloc_bufs(struct node *n, const char *img_heap, size_t img_size, int fill_val)
{
	for (int i = 0; i < n->nbufs; i++) {
		for (int p = 0; p < n->nplanes; p++) {
			int is_meta = (p == n->meta_plane);
			const char *heap = is_meta ? "/dev/dma_heap/system" : img_heap;
			size_t sz = is_meta ? 65536 : img_size;
			int r = alloc_dmabuf(heap, sz, &n->fds[i][p], &n->addr[i][p]);
			if (r < 0)
				return -1;
			n->len[i][p] = r;
			if (!is_meta && fill_val >= 0) {
				sync_buf(n->fds[i][p], DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
				memset(n->addr[i][p], fill_val, r);
				sync_buf(n->fds[i][p], DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
			}
		}
	}
	return 0;
}

static int qbuf(struct node *n, int idx)
{
	struct v4l2_buffer b;
	struct v4l2_plane planes[8];
	memset(&b, 0, sizeof(b));
	memset(planes, 0, sizeof(planes));
	b.type = n->type;
	b.memory = V4L2_MEMORY_DMABUF;
	b.index = idx;
	b.length = n->nplanes;
	b.m.planes = planes;
	for (int p = 0; p < n->nplanes; p++) {
		planes[p].length = n->len[idx][p];
		planes[p].m.fd = n->fds[idx][p];
	}
	int r = xioctl(n->fd, VIDIOC_QBUF, &b);
	if (r < 0)
		fprintf(stderr, "%s QBUF %d fail: %s\n", n->path, idx, strerror(errno));
	return r;
}

static int dqbuf_nb(struct node *n, int *idx_out, uint32_t *seq_out, uint32_t *flags_out)
{
	struct v4l2_buffer b;
	struct v4l2_plane planes[8];
	memset(&b, 0, sizeof(b));
	memset(planes, 0, sizeof(planes));
	b.type = n->type;
	b.memory = V4L2_MEMORY_DMABUF;
	b.length = n->nplanes;
	b.m.planes = planes;
	if (xioctl(n->fd, VIDIOC_DQBUF, &b) < 0)
		return -1;
	*idx_out = b.index;
	if (seq_out)
		*seq_out = b.sequence;
	if (flags_out)
		*flags_out = b.flags;
	return 0;
}

static int streamon(struct node *n)  { int t = n->type; return xioctl(n->fd, VIDIOC_STREAMON, &t); }
static int streamoff(struct node *n) { int t = n->type; return xioctl(n->fd, VIDIOC_STREAMOFF, &t); }
static int s_ctrl(int fd, unsigned id, int val)
{
	struct v4l2_control c = { .id = id, .value = val };
	return xioctl(fd, VIDIOC_S_CTRL, &c);
}
static int s_input(int fd, unsigned val) { return xioctl(fd, VIDIOC_S_INPUT, &val); }
static void set_crop(uint32_t c[4], uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	c[0] = x; c[1] = y; c[2] = w; c[3] = h;
}

static void fill_common(struct camera2_shot_ext *ext, int fc)
{
	memset(ext, 0, sizeof(*ext));
	ext->setfile = 0;
	ext->drc_bypass = 1;
	ext->dis_bypass = 1;
	ext->dnr_bypass = 1;
	ext->fd_bypass = 1;

	ext->shot.ctl.color.mode = auto_awb_g ? COLORCORRECTION_MODE_FAST
					      : COLORCORRECTION_MODE_TRANSFORM_MATRIX;
	for (int r = 0; r < 9; r++) {
		ext->shot.ctl.color.transform[r].num = (r % 4 == 0) ? 1 : 0;
		ext->shot.ctl.color.transform[r].den = 1;
	}
	ext->shot.ctl.color.gains[0] = 1.8f;
	ext->shot.ctl.color.gains[1] = 1.0f;
	ext->shot.ctl.color.gains[2] = 1.0f;
	ext->shot.ctl.color.gains[3] = 1.5f;
	ext->shot.ctl.color.vendor_saturation = 3;

	ext->shot.ctl.aa.captureIntent = AA_CAPTURE_INTENT_PREVIEW;
	ext->shot.ctl.aa.mode = AA_CONTROL_AUTO;
	ext->shot.ctl.aa.effectMode = AA_EFFECT_OFF;
	ext->shot.ctl.aa.sceneMode = AA_SCENE_MODE_DISABLED;
	ext->shot.ctl.aa.aeMode = AA_AEMODE_ON;
	ext->shot.ctl.aa.aeAntibandingMode = 4;
	ext->shot.ctl.aa.aeTargetFpsRange[0] = 15;
	ext->shot.ctl.aa.aeTargetFpsRange[1] = 30;
	ext->shot.ctl.aa.awbMode = auto_awb_g ? AA_AWBMODE_WB_AUTO : AA_AWBMODE_OFF;
	ext->shot.ctl.aa.afMode = AA_AFMODE_OFF;
	ext->shot.ctl.aa.vendor_isoMode = AA_ISOMODE_AUTO;
	ext->shot.ctl.aa.aeRegions[2] = W; ext->shot.ctl.aa.aeRegions[3] = H; ext->shot.ctl.aa.aeRegions[4] = 1000;
	ext->shot.ctl.aa.awbRegions[2] = W; ext->shot.ctl.aa.awbRegions[3] = H; ext->shot.ctl.aa.awbRegions[4] = 1000;
	ext->shot.ctl.aa.afRegions[2] = W; ext->shot.ctl.aa.afRegions[3] = H; ext->shot.ctl.aa.afRegions[4] = 1000;

	ext->shot.ctl.demosaic.mode = PROCESSING_MODE_FAST;
	ext->shot.ctl.hotpixel.mode = PROCESSING_MODE_FAST;
	ext->shot.ctl.shading.mode = PROCESSING_MODE_FAST;
	ext->shot.ctl.tonemap.mode = TONEMAP_MODE_FAST;
	ext->shot.ctl.edge.mode = PROCESSING_MODE_FAST;
	ext->shot.ctl.edge.strength = 5;
	ext->shot.ctl.noise.mode = PROCESSING_MODE_FAST;
	ext->shot.ctl.noise.strength = 5;
	ext->shot.ctl.request.frameCount = fc;
	ext->shot.ctl.request.metadataMode = METADATA_MODE_FULL;
	set_crop(ext->shot.ctl.scaler.cropRegion, 0, 0, W, H);
	ext->shot.ctl.sensor.exposureTime = 16666667ULL;
	ext->shot.ctl.sensor.frameDuration = 33333333ULL;
	ext->shot.ctl.sensor.sensitivity = 100;
	ext->shot.dm.request.frameCount = fc;
	ext->shot.magicNumber = 0x23456789;
}

static void fill_sen_shot(void *meta, int fc)
{
	struct camera2_shot_ext *ext = meta;
	fill_common(ext, fc);
	ext->node_group.leader.vid = 2; /* SS1 */
	ext->node_group.leader.request = 1;
	set_crop(ext->node_group.leader.input.cropRegion, 0, 0, W, H);
	set_crop(ext->node_group.leader.output.cropRegion, 0, 0, W, H);

	ext->node_group.capture[0].vid = 114; /* SS1VC0 */
	ext->node_group.capture[0].request = 1;
	set_crop(ext->node_group.capture[0].input.cropRegion, 0, 0, W, H);
	set_crop(ext->node_group.capture[0].output.cropRegion, 0, 0, W, H);

	ext->node_group.capture[1].vid = 10; /* 30S */
	ext->node_group.capture[1].request = 1;
	set_crop(ext->node_group.capture[1].input.cropRegion, 0, 0, W, H);
	set_crop(ext->node_group.capture[1].output.cropRegion, 0, 0, W, H);

	ext->node_group.capture[2].vid = 12; /* 30P */
	ext->node_group.capture[2].request = 1;
	set_crop(ext->node_group.capture[2].input.cropRegion, 0, 0, W, H);
	set_crop(ext->node_group.capture[2].output.cropRegion, 0, 0, W, H);
	ext->node_group.capture[2].pixelformat = V4L2_PIX_FMT_SBGGR12;
}

static void fill_isp_shot(void *meta, int fc)
{
	struct camera2_shot_ext *ext = meta;
	fill_common(ext, fc);
	ext->node_group.leader.vid = 30; /* I0S */
	ext->node_group.leader.request = 1;
	set_crop(ext->node_group.leader.input.cropRegion, 0, 0, W, H);
	set_crop(ext->node_group.leader.output.cropRegion, 0, 0, W, H);
	ext->node_group.leader.pixelformat = V4L2_PIX_FMT_SBGGR12;

	ext->node_group.capture[0].vid = 31; /* I0C */
	ext->node_group.capture[0].request = 1;
	set_crop(ext->node_group.capture[0].input.cropRegion, 0, 0, W, H);
	set_crop(ext->node_group.capture[0].output.cropRegion, 0, 0, W, H);
	ext->node_group.capture[0].pixelformat = capfmt_g;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	int nb = 4;
	if (argc > 1)
		nb = atoi(argv[1]);
	if (argc > 2 && strstr(argv[2], "nv16"))
		capfmt_g = V4L2_PIX_FMT_NV16;
	if (argc > 3 && strstr(argv[3], "auto"))
		auto_awb_g = 1;

	const char *cma = "/dev/dma_heap/linux,cma";
	printf("cam_demo nb=%d capfmt=0x%x auto_awb=%d\n", nb, capfmt_g, auto_awb_g);

	struct node sen, vc0, aa, aap, isp, ispc;
	if (open_node(&sen,  "/dev/video102", V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,  2, 1) < 0) return 1;
	if (open_node(&vc0,  "/dev/video214", V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 2, 1) < 0) return 1;
	if (open_node(&aa,   "/dev/video110", V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,  2, 1) < 0) return 1;
	if (open_node(&aap,  "/dev/video112", V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 2, 1) < 0) return 1;
	if (open_node(&isp,  "/dev/video130", V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,  2, 1) < 0) return 1;
	if (open_node(&ispc, "/dev/video131", V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 2, 1) < 0) return 1;
	(void)vc0;

	s_ctrl(aa.fd, CID_IS_END_OF_STREAM, 0);
	s_ctrl(aa.fd, CID_IS_HAL_VERSION, 1);

	/* SS1 -> OTF -> 3AA0 -> 30P (SBGGR12); I0S (M2M from 30P) -> ISP0 -> I0C */
	s_input(sen.fd, 0x00010200);
	s_input(aa.fd,  0x00017210);
	s_input(isp.fd, 0x00010c00);

	set_fmt(&sen,  V4L2_PIX_FMT_SBGGR10, W, H);
	set_fmt(&aa,   V4L2_PIX_FMT_SGRBG8,  W, H);
	set_fmt(&aap,  V4L2_PIX_FMT_SBGGR12, W, H);
	set_fmt(&isp,  V4L2_PIX_FMT_SBGGR12, W, H);
	set_fmt(&ispc, capfmt_g,             W, H);

	reqbufs(&aa, 1);
	reqbufs(&aap, nb);
	if (alloc_bufs(&aap, cma, 16 * 1024 * 1024, 0x5a) < 0)
		return 1;

	reqbufs(&isp, nb);
	for (int i = 0; i < nb; i++) {
		isp.fds[i][0] = aap.fds[i][0];
		isp.addr[i][0] = aap.addr[i][0];
		isp.len[i][0] = aap.len[i][0];
		int r = alloc_dmabuf("/dev/dma_heap/system", 65536, &isp.fds[i][1], &isp.addr[i][1]);
		if (r < 0)
			return 1;
		isp.len[i][1] = r;
	}

	reqbufs(&ispc, nb);
	if (alloc_bufs(&ispc, cma, 20 * 1024 * 1024, 0x5a) < 0)
		return 1;
	reqbufs(&sen, nb);
	if (alloc_bufs(&sen, "/dev/dma_heap/system", 16 * 1024 * 1024, -1) < 0)
		return 1;

	streamon(&aap);
	streamon(&aa);
	streamon(&ispc);
	streamon(&isp);
	streamon(&sen);
	s_ctrl(sen.fd, CID_IS_S_STREAM, 1);

	for (int i = 0; i < nb; i++) {
		qbuf(&aap, i);
		qbuf(&ispc, i);
	}
	int fc = 1;
	for (int i = 0; i < nb; i++) {
		fill_sen_shot(sen.addr[i][1], fc++);
		qbuf(&sen, i);
	}

	uint32_t last_sen_fc = 0;
	int n_aap = 0, n_ispc = 0, n_sen = 0, saved_raw = 0, saved_yuv = 0;

	for (int step = 0; step < 2000; step++) {
		usleep(5000);
		int idx;
		uint32_t seq, fl;

		while (dqbuf_nb(&sen, &idx, &seq, &fl) == 0) {
			n_sen++;
			struct camera2_shot_ext *sm = sen.addr[idx][1];
			if (sm->shot.dm.request.frameCount > 0)
				last_sen_fc = sm->shot.dm.request.frameCount;
			fill_sen_shot(sen.addr[idx][1], fc++);
			qbuf(&sen, idx);
		}

		while (dqbuf_nb(&aap, &idx, &seq, &fl) == 0) {
			n_aap++;
			sync_buf(aap.fds[idx][0], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
			unsigned char *raw = aap.addr[idx][0];
			int ok = !(fl & V4L2_BUF_FLAG_ERROR) &&
				 !(raw[0] == 0x5a && raw[1] == 0x5a && raw[2] == 0x5a);
			if (ok && !saved_raw && n_aap >= 8) {
				int ofd = open("/tmp/frame.raw12", O_WRONLY | O_CREAT | O_TRUNC, 0644);
				if (ofd >= 0) {
					ssize_t wr = write(ofd, raw, (size_t)W * H * 3 / 2);
					close(ofd);
					printf("SAVED /tmp/frame.raw12 (%zd bytes)\n", wr);
					saved_raw = 1;
				}
			}
			sync_buf(aap.fds[idx][0], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
			if (ok) {
				uint32_t isp_fc = seq ? seq : (last_sen_fc ? last_sen_fc : (uint32_t)n_aap);
				fill_isp_shot(isp.addr[idx][1], isp_fc);
				qbuf(&isp, idx);
			} else {
				qbuf(&aap, idx);
			}
		}

		while (dqbuf_nb(&isp, &idx, &seq, &fl) == 0)
			qbuf(&aap, idx);

		while (dqbuf_nb(&ispc, &idx, &seq, &fl) == 0) {
			n_ispc++;
			sync_buf(ispc.fds[idx][0], DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
			unsigned char *img = ispc.addr[idx][0];
			int ymin = 255, ymax = 0, umin = 255, umax = 0, vmin = 255, vmax = 0;
			if (capfmt_g == V4L2_PIX_FMT_YUYV) {
				for (size_t k = 0; k < (size_t)W * H * 2; k += 64) {
					int y = img[k], u = img[k + 1], v = img[k + 3];
					if (y < ymin) ymin = y;
					if (y > ymax) ymax = y;
					if (u < umin) umin = u;
					if (u > umax) umax = u;
					if (v < vmin) vmin = v;
					if (v > vmax) vmax = v;
				}
			}
			printf("I0C #%d idx=%d Y=[%d..%d] U=[%d..%d] V=[%d..%d]\n",
			       n_ispc, idx, ymin, ymax, umin, umax, vmin, vmax);
			if (!saved_yuv && n_ispc >= 8) {
				const char *out = (capfmt_g == V4L2_PIX_FMT_YUYV)
						  ? "/tmp/frame.yuyv" : "/tmp/frame.nv16";
				int ofd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
				if (ofd >= 0) {
					ssize_t wr = write(ofd, img, (size_t)W * H * 2);
					close(ofd);
					printf("SAVED %s (%zd bytes)\n", out, wr);
					saved_yuv = 1;
				}
			}
			sync_buf(ispc.fds[idx][0], DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
			qbuf(&ispc, idx);
		}

		if (saved_yuv && n_ispc >= 10)
			break;
	}

	printf("done 30p=%d i0c=%d sen=%d\n", n_aap, n_ispc, n_sen);
	s_ctrl(sen.fd, CID_IS_S_STREAM, 0);
	streamoff(&sen);
	streamoff(&ispc);
	streamoff(&isp);
	streamoff(&aap);
	streamoff(&aa);
	return 0;
}

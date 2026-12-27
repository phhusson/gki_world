/* Standalone DB8500 SVA MMDSP H.264 HW decode -> STE YUV420MB untile -> MCDE KMS display demo.
 *
 * Uses u8500_cm.ko directly (no Android userspace, no libste_dec_h264.so, no hwmem).
 * Auto-detects the connected DRM/KMS panel (/dev/dri/card*).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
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

#include "cmioctl.h"

#ifndef V4L2_PIX_FMT_YUV420MB
#define V4L2_PIX_FMT_YUV420MB v4l2_fourcc('S', 'T', '1', '2')
#endif

struct b2r2_buf_phys {
	uint32_t index;
	uint32_t phys_addr;
};
#define VIDIOC_B2R2_GET_OUT_PHYS _IOWR('B', 1, struct b2r2_buf_phys)

#define REPO "/system/usr/share/nmf/repository/mmdsp_8500_v2"

#define DMA_BASE     0x0c000000u
#define DMA_SIZE     0x00c00000u
#define OFF_BS_IN    0x000000u
#define OFF_BS_OUT   0x200000u
#define OFF_INT_BUF  0x500000u
#define OFF_SLICE_IN 0x600000u
#define OFF_DEBLOCK  0x700000u
#define OFF_MV_BUF   0x780000u
#define OFF_PARAM    0x800000u
#define OFF_FB0      0x880000u

static inline uint32_t swap16(uint32_t v)
{
	return (v << 16) | (v >> 16);
}

static void *load_file(const char *path, size_t *out_sz)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) return NULL;
	off_t sz = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	void *buf = malloc((size_t)sz + 64);
	if (!buf) { close(fd); return NULL; }
	ssize_t n = read(fd, buf, (size_t)sz);
	close(fd);
	if (n < 0) { free(buf); return NULL; }
	*out_sz = (size_t)n;
	return buf;
}

/* ---- Minimal H.264 bitstream reader for slice headers ---- */
struct br {
	const uint8_t *d;
	size_t len;
	size_t p;
};

static uint32_t br_u(struct br *b, int n)
{
	uint32_t v = 0;
	for (int i = 0; i < n; i++) {
		size_t bi = b->p >> 3;
		int sh = 7 - (int)(b->p & 7);
		uint32_t bit = (bi < b->len) ? ((b->d[bi] >> sh) & 1u) : 0u;
		v = (v << 1) | bit;
		b->p++;
	}
	return v;
}

static uint32_t br_ue(struct br *b)
{
	int z = 0;
	while (b->p < b->len * 8 && br_u(b, 1) == 0)
		z++;
	if (z == 0) return 0;
	return ((1u << z) - 1u) + br_u(b, z);
}

static int32_t br_se(struct br *b)
{
	uint32_t v = br_ue(b);
	return (v & 1u) ? (int32_t)((v + 1u) >> 1) : -(int32_t)(v >> 1);
}

struct nal_frame {
	size_t off;
	size_t len;
	int nal_type;
};

struct h264_sps {
	int valid;
	int profile_idc;
	int level_idc;
	int log2_max_frame_num;
	int poc_type;
	int log2_max_poc_lsb;
	int delta_pic_order_always_zero;
	int max_num_ref_frames;
	int pic_width_in_mbs;
	int pic_height_in_map_units;
	int frame_mbs_only;
	int direct_8x8_inference;
	int crop_left, crop_right, crop_top, crop_bottom;
	int seq_scaling_matrix_present;
	uint8_t scaling_4x4[6][16];
	uint8_t scaling_8x8[2][64];
};

struct h264_pps {
	int valid;
	int entropy_coding_mode;
	int bottom_field_pic_order_present;
	int num_ref_idx_l0_default_m1;
	int num_ref_idx_l1_default_m1;
	int weighted_pred_flag;
	int weighted_bipred_idc;
	int pic_init_qp;
	int chroma_qp_index_offset;
	int second_chroma_qp_index_offset;
	int deblk_filter_ctrl_present;
	int constrained_intra_pred;
	int redundant_pic_cnt_present;
	int transform_8x8_mode;
	int pic_scaling_matrix_present;
	uint8_t scaling_4x4[6][16];
	uint8_t scaling_8x8[2][64];
};

/* H.264 default scaling lists (ISO/IEC 14496-10 Table 7-3 / 7-4) */
static const uint8_t default_4x4_intra[16] = {
	 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42
};
static const uint8_t default_4x4_inter[16] = {
	10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34
};
static const uint8_t default_8x8_intra[64] = {
	 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
	23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
	27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
	31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42
};
static const uint8_t default_8x8_inter[64] = {
	 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
	21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
	24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
	27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35
};

static void read_scaling_list(struct br *b, uint8_t *out, int sz,
			      const uint8_t *def_list)
{
	int last = 8, next = 8;
	for (int j = 0; j < sz; j++) {
		if (next != 0)
			next = (last + br_se(b) + 256) % 256;
		if (j == 0 && next == 0) {
			memcpy(out, def_list, (size_t)sz);
			return;
		}
		out[j] = (uint8_t)(next == 0 ? last : next);
		last = out[j];
	}
}

static size_t remove_epb(const uint8_t *nal, size_t len, uint8_t *out, size_t max_out)
{
	size_t cl = 0;
	for (size_t i = 1; i < len && cl < max_out; i++) {
		if (i >= 3 && nal[i] == 3 && nal[i - 1] == 0 && nal[i - 2] == 0)
			continue;
		out[cl++] = nal[i];
	}
	return cl;
}

static int parse_sps(const uint8_t *nal, size_t len, struct h264_sps *s)
{
	uint8_t clean[256];
	size_t cl = remove_epb(nal, len, clean, sizeof(clean));
	struct br b = { clean, cl, 0 };
	memset(s, 0, sizeof(*s));
	memset(s->scaling_4x4, 16, sizeof(s->scaling_4x4));
	memset(s->scaling_8x8, 16, sizeof(s->scaling_8x8));
	s->profile_idc = (int)br_u(&b, 8);
	(void)br_u(&b, 8); /* constraint flags */
	s->level_idc = (int)br_u(&b, 8);
	(void)br_ue(&b); /* sps_id */
	if (s->profile_idc == 100 || s->profile_idc == 110 ||
	    s->profile_idc == 122 || s->profile_idc == 244 ||
	    s->profile_idc == 44  || s->profile_idc == 83  ||
	    s->profile_idc == 86  || s->profile_idc == 118) {
		uint32_t chroma_fmt = br_ue(&b);
		if (chroma_fmt == 3) (void)br_u(&b, 1);
		(void)br_ue(&b); /* bit_depth_luma_minus8 */
		(void)br_ue(&b); /* bit_depth_chroma_minus8 */
		(void)br_u(&b, 1); /* qpprime_y_zero_transform_bypass */
		if (br_u(&b, 1)) { /* seq_scaling_matrix_present_flag */
			int n = (chroma_fmt != 3) ? 8 : 12;
			s->seq_scaling_matrix_present = 1;
			for (int i = 0; i < n; i++) {
				if (br_u(&b, 1)) {
					if (i < 6) {
						read_scaling_list(&b, s->scaling_4x4[i], 16,
								  i < 3 ? default_4x4_intra : default_4x4_inter);
					} else if (i < 8) {
						read_scaling_list(&b, s->scaling_8x8[i - 6], 64,
								  i == 6 ? default_8x8_intra : default_8x8_inter);
					} else {
						uint8_t dummy[64];
						read_scaling_list(&b, dummy, 64, default_8x8_intra);
					}
				} else {
					if (i == 0) memcpy(s->scaling_4x4[0], default_4x4_intra, 16);
					else if (i == 3) memcpy(s->scaling_4x4[3], default_4x4_inter, 16);
					else if (i < 6) memcpy(s->scaling_4x4[i], s->scaling_4x4[i - 1], 16);
					else if (i == 6) memcpy(s->scaling_8x8[0], default_8x8_intra, 64);
					else if (i == 7) memcpy(s->scaling_8x8[1], default_8x8_inter, 64);
				}
			}
		}
	}
	s->log2_max_frame_num = (int)br_ue(&b) + 4;
	s->poc_type = (int)br_ue(&b);
	if (s->poc_type == 0) {
		s->log2_max_poc_lsb = (int)br_ue(&b) + 4;
	} else if (s->poc_type == 1) {
		s->delta_pic_order_always_zero = (int)br_u(&b, 1);
		(void)br_se(&b);
		(void)br_se(&b);
		uint32_t n = br_ue(&b);
		for (uint32_t i = 0; i < n; i++) (void)br_se(&b);
	}
	s->max_num_ref_frames = (int)br_ue(&b); /* max_num_ref_frames */
	(void)br_u(&b, 1); /* gaps_in_frame_num_value_allowed */
	s->pic_width_in_mbs = (int)br_ue(&b) + 1;
	s->pic_height_in_map_units = (int)br_ue(&b) + 1;
	s->frame_mbs_only = (int)br_u(&b, 1);
	if (!s->frame_mbs_only) (void)br_u(&b, 1);
	s->direct_8x8_inference = (int)br_u(&b, 1);
	if (br_u(&b, 1)) {
		s->crop_left = (int)br_ue(&b);
		s->crop_right = (int)br_ue(&b);
		s->crop_top = (int)br_ue(&b);
		s->crop_bottom = (int)br_ue(&b);
	}
	s->valid = 1;
	return 0;
}

static int more_rbsp_data(const struct br *b)
{
	if (b->p >= b->len * 8) return 0;
	/* Find the last set bit in the RBSP (the rbsp_stop_one_bit). */
	for (size_t i = b->len; i > 0; i--) {
		uint8_t byte = b->d[i - 1];
		if (byte == 0) continue;
		for (int bit = 0; bit < 8; bit++) {
			if (byte & (1u << bit)) {
				size_t stop_pos = (i - 1) * 8 + (size_t)(7 - bit);
				return b->p < stop_pos;
			}
		}
	}
	return 0;
}

static int parse_pps(const uint8_t *nal, size_t len, const struct h264_sps *sps,
		     struct h264_pps *p)
{
	uint8_t clean[256];
	size_t cl = remove_epb(nal, len, clean, sizeof(clean));
	struct br b = { clean, cl, 0 };
	memset(p, 0, sizeof(*p));
	(void)br_ue(&b); /* pps_id */
	(void)br_ue(&b); /* sps_id */
	p->entropy_coding_mode = (int)br_u(&b, 1);
	p->bottom_field_pic_order_present = (int)br_u(&b, 1);
	uint32_t nsg = br_ue(&b); /* num_slice_groups_minus1 */
	(void)nsg;
	p->num_ref_idx_l0_default_m1 = (int)br_ue(&b);
	p->num_ref_idx_l1_default_m1 = (int)br_ue(&b);
	p->weighted_pred_flag = (int)br_u(&b, 1);
	p->weighted_bipred_idc = (int)br_u(&b, 2);
	p->pic_init_qp = 26 + br_se(&b);
	(void)br_se(&b); /* pic_init_qs_minus26 */
	p->chroma_qp_index_offset = br_se(&b);
	p->second_chroma_qp_index_offset = p->chroma_qp_index_offset;
	p->deblk_filter_ctrl_present = (int)br_u(&b, 1);
	p->constrained_intra_pred = (int)br_u(&b, 1);
	p->redundant_pic_cnt_present = (int)br_u(&b, 1);
	memcpy(p->scaling_4x4, sps->scaling_4x4, sizeof(p->scaling_4x4));
	memcpy(p->scaling_8x8, sps->scaling_8x8, sizeof(p->scaling_8x8));
	if (more_rbsp_data(&b)) { /* High Profile extensions */
		p->transform_8x8_mode = (int)br_u(&b, 1);
		if (br_u(&b, 1)) { /* pic_scaling_matrix_present_flag */
			int n = 6 + (p->transform_8x8_mode ? 2 : 0);
			p->pic_scaling_matrix_present = 1;
			for (int i = 0; i < n; i++) {
				if (br_u(&b, 1)) {
					if (i < 6)
						read_scaling_list(&b, p->scaling_4x4[i], 16,
								  i < 3 ? default_4x4_intra : default_4x4_inter);
					else
						read_scaling_list(&b, p->scaling_8x8[i - 6], 64,
								  i == 6 ? default_8x8_intra : default_8x8_inter);
				} else if (!sps->seq_scaling_matrix_present) {
					if (i == 0) memcpy(p->scaling_4x4[0], default_4x4_intra, 16);
					else if (i == 3) memcpy(p->scaling_4x4[3], default_4x4_inter, 16);
					else if (i < 6) memcpy(p->scaling_4x4[i], p->scaling_4x4[i - 1], 16);
					else if (i == 6) memcpy(p->scaling_8x8[0], default_8x8_intra, 64);
					else if (i == 7) memcpy(p->scaling_8x8[1], default_8x8_inter, 64);
				}
			}
		}
		p->second_chroma_qp_index_offset = br_se(&b);
	}
	p->valid = 1;
	return 0;
}

static int parse_slice_hdr(const uint8_t *nal, size_t len, int nal_type,
			   const struct h264_sps *sps, const struct h264_pps *pps,
			   int *out_type, int *out_fnum, int *out_poc_lsb,
			   int *out_direct_spatial, int *out_qp, int *out_hdr_bits)
{
	uint8_t clean[48];
	size_t cl = remove_epb(nal, len, clean, sizeof(clean));
	struct br b = { clean, cl, 0 };
	(void)br_ue(&b); /* first_mb_in_slice */
	uint32_t st = br_ue(&b); /* slice_type */
	int st5 = (int)(st % 5);
	(void)br_ue(&b); /* pps_id */
	uint32_t fn = br_u(&b, sps->log2_max_frame_num);
	if (nal_type == 5)
		(void)br_ue(&b); /* idr_pic_id (MUST precede pic_order_cnt_lsb!) */
	uint32_t poc_lsb = 0;
	uint32_t direct_sp = 0;
	if (sps->poc_type == 0) {
		poc_lsb = br_u(&b, sps->log2_max_poc_lsb);
		if (pps->bottom_field_pic_order_present)
			(void)br_se(&b);
	} else if (sps->poc_type == 1 && !sps->delta_pic_order_always_zero) {
		(void)br_se(&b);
		if (pps->bottom_field_pic_order_present)
			(void)br_se(&b);
	}
	if (pps->redundant_pic_cnt_present)
		(void)br_ue(&b);
	if (st5 == 1) /* B-slice direct_spatial_mv_pred_flag */
		direct_sp = br_u(&b, 1);
	if (st5 == 0 || st5 == 1 || st5 == 3) { /* P / B / SP */
		if (br_u(&b, 1)) { /* num_ref_idx_active_override_flag */
			(void)br_ue(&b); /* num_ref_idx_l0_active_minus1 */
			if (st5 == 1) (void)br_ue(&b); /* l1 */
		}
	}
	if (nal_type == 5) {
		(void)br_u(&b, 2); /* no_output_of_prior_pics, long_term_reference_flag */
	} else {
		if (st5 != 2 && st5 != 4) {
			if (br_u(&b, 1)) { /* ref_pic_list_modification_flag_l0 */
				for (int k = 0; k < 4; k++) {
					uint32_t idc = br_ue(&b);
					if (idc == 3) break;
					(void)br_ue(&b);
				}
			}
		}
		if (st5 == 1 && br_u(&b, 1)) { /* l1 */
			for (int k = 0; k < 4; k++) {
				uint32_t idc = br_ue(&b);
				if (idc == 3) break;
				(void)br_ue(&b);
			}
		}
		if ((nal[0] >> 5) & 3) { /* nal_ref_idc != 0 */
			if (br_u(&b, 1)) { /* adaptive_ref_pic_marking_mode_flag */
				for (int k = 0; k < 8; k++) {
					uint32_t op = br_ue(&b);
					if (op == 0) break;
					(void)br_ue(&b);
					if (op == 3) (void)br_ue(&b);
				}
			}
		}
	}
	if (pps->entropy_coding_mode && st5 != 2 && st5 != 4)
		(void)br_ue(&b); /* cabac_init_idc */
	int32_t qpd = br_se(&b);
	if (pps->deblk_filter_ctrl_present) {
		uint32_t dblk_idc = br_ue(&b);
		if (dblk_idc != 1) {
			(void)br_se(&b);
			(void)br_se(&b);
		}
	}
	*out_type = (int)st;
	*out_fnum = (int)fn;
	*out_poc_lsb = (int)poc_lsb;
	*out_direct_spatial = (int)direct_sp;
	*out_qp = pps->pic_init_qp + qpd;
	*out_hdr_bits = (int)b.p;
	return 0;
}

/* ---- NMF / CM helpers ---- */
static volatile int got_end = 0;
static volatile uint32_t end_status = 0;
static volatile int stop_reader = 0;
static int ch_fd = -1;

static void *channel_reader(void *arg)
{
	(void)arg;
	uint32_t buf[64];
	while (!stop_reader) {
		ssize_t n = read(ch_fd, buf, sizeof(buf));
		if (n >= 16) {
			end_status = buf[4];
			got_end = 1;
		} else {
			usleep(500);
		}
	}
	return NULL;
}

static int push_comp(int fd, const char *name, const char *path)
{
	size_t sz = 0;
	void *data = load_file(path, &sz);
	if (!data) return -1;
	CM_PushComponent_t p = { .in = { (char *)name, data, sz } };
	int rc = ioctl(fd, CM_PUSHCOMPONENT, &p);
	free(data);
	return rc;
}

static t_cm_instance_handle inst_comp(int fd, t_cm_domain_id dom,
				      const char *tmpl, const char *name,
				      const char *path, int prio)
{
	size_t sz = 0;
	void *data = load_file(path, &sz);
	if (!data) { fprintf(stderr, "missing %s\n", path); exit(1); }
	CM_InstantiateComponent_t ic = {
		.in = { (char *)tmpl, dom, prio, (char *)name, data, sz }
	};
	int rc = ioctl(fd, CM_INSTANTIATECOMPONENT, &ic);
	free(data);
	if (rc < 0 || ic.out.error != 0) {
		fprintf(stderr, "inst %s failed rc=%d err=%d\n", name, rc, ic.out.error);
		exit(1);
	}
	return ic.out.component;
}

static void bind_sync(int fd, t_cm_instance_handle c, const char *ci,
		      t_cm_instance_handle s, const char *si)
{
	CM_BindComponent_t b = { .in = { c, (char *)ci, s, (char *)si } };
	if (ioctl(fd, CM_BINDCOMPONENT, &b) < 0 || b.out.error != 0) {
		fprintf(stderr, "bind_sync %s->%s failed\n", ci, si);
		exit(1);
	}
}

static void bind_async(int fd, t_cm_instance_handle c, const char *ci,
		       t_cm_instance_handle s, const char *si,
		       uint32_t depth, const char *ev_path)
{
	size_t sz = 0;
	void *data = load_file(ev_path, &sz);
	if (!data) { fprintf(stderr, "missing %s\n", ev_path); exit(1); }
	CM_BindComponentAsynchronous_t b = {
		.in = { c, (char *)ci, s, (char *)si, depth, CM_MM_MPC_SDRAM24, data, sz, NULL, 0 }
	};
	int rc = ioctl(fd, CM_BINDCOMPONENTASYNCHRONOUS, &b);
	free(data);
	if (rc < 0 || b.out.error != 0) {
		fprintf(stderr, "bind_async %s->%s failed\n", ci, si);
		exit(1);
	}
}

static void start_comp(int fd, t_cm_instance_handle h)
{
	CM_StartComponent_t st = { .in = { h } };
	ioctl(fd, CM_STARTCOMPONENT, &st);
}

/* ---- DRM/KMS helpers (double-buffered + PRIME DMABUF export) ---- */
struct drm_disp {
	int fd;
	uint32_t crtc_id;
	uint32_t conn_id;
	uint32_t fb_id[2];
	uint32_t handle[2];
	int dmabuf_fd[2];
	uint32_t pitch;
	uint32_t w, h;
	uint64_t size;
	uint32_t *map[2];
	int front, back;
	int flip_pending;
	int use_page_flip;
	struct drm_mode_modeinfo mode;
};

static void kms_wait_flip(struct drm_disp *disp)
{
	if (!disp->flip_pending) return;
	struct pollfd pfd = { .fd = disp->fd, .events = POLLIN };
	if (poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLIN)) {
		uint8_t ev[64];
		(void)read(disp->fd, ev, sizeof(ev));
	}
	disp->flip_pending = 0;
}

static void kms_present(struct drm_disp *disp)
{
	int next = disp->back;
	if (disp->use_page_flip) {
		kms_wait_flip(disp);
		struct drm_mode_crtc_page_flip pf = {
			.crtc_id = disp->crtc_id,
			.fb_id = disp->fb_id[next],
			.flags = DRM_MODE_PAGE_FLIP_EVENT,
			.user_data = (uint64_t)next,
		};
		if (ioctl(disp->fd, DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0) {
			disp->flip_pending = 1;
			disp->front = next;
			disp->back = next ^ 1;
			return;
		}
		disp->use_page_flip = 0;
	}
	struct drm_mode_crtc crtc = {
		.crtc_id = disp->crtc_id,
		.fb_id = disp->fb_id[next],
		.set_connectors_ptr = (uint64_t)(uintptr_t)&disp->conn_id,
		.count_connectors = 1,
		.mode = disp->mode,
		.mode_valid = 1,
	};
	ioctl(disp->fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
	disp->front = next;
	disp->back = next ^ 1;
}

static int open_kms_display(struct drm_disp *disp)
{
	memset(disp, 0, sizeof(*disp));
	disp->fd = -1;
	for (int idx = 0; idx < 4; idx++) {
		char path[32];
		snprintf(path, sizeof(path), "/dev/dri/card%d", idx);
		int fd = open(path, O_RDWR);
		if (fd < 0) continue;

		struct drm_mode_card_res res = {0};
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0 ||
		    res.count_connectors == 0 || res.count_crtcs == 0) {
			close(fd);
			continue;
		}
		uint32_t conns[8] = {0}, crtcs[8] = {0}, encs[8] = {0};
		res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
		res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
		res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
		if (res.count_connectors > 8) res.count_connectors = 8;
		if (res.count_crtcs > 8) res.count_crtcs = 8;
		if (res.count_encoders > 8) res.count_encoders = 8;
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
			close(fd);
			continue;
		}

		for (uint32_t i = 0; i < res.count_connectors; i++) {
			struct drm_mode_get_connector gc = {0};
			struct drm_mode_modeinfo modes[8];
			uint32_t cencs[4];
			gc.connector_id = conns[i];
			if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) < 0) continue;
			if (gc.connection != 1 || gc.count_modes == 0) continue;
			if (gc.count_modes > 8) gc.count_modes = 8;
			if (gc.count_encoders > 4) gc.count_encoders = 4;
			gc.modes_ptr = (uint64_t)(uintptr_t)modes;
			gc.encoders_ptr = (uint64_t)(uintptr_t)cencs;
			gc.props_ptr = 0;
			gc.prop_values_ptr = 0;
			gc.count_props = 0;
			if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &gc) < 0) continue;

			disp->fd = fd;
			disp->conn_id = conns[i];
			disp->crtc_id = crtcs[0];
			disp->mode = modes[0];
			disp->w = modes[0].hdisplay;
			disp->h = modes[0].vdisplay;
			printf("KMS: %s conn=%u crtc=%u mode=%ux%u\n",
			       path, disp->conn_id, disp->crtc_id, disp->w, disp->h);
			break;
		}
		if (disp->fd >= 0) break;
		close(fd);
	}
	if (disp->fd < 0) {
		fprintf(stderr, "No connected KMS display found\n");
		return -1;
	}

	disp->dmabuf_fd[0] = -1;
	disp->dmabuf_fd[1] = -1;
	disp->use_page_flip = 1;
	for (int b = 0; b < 2; b++) {
		struct drm_mode_create_dumb cd = { .width = disp->w, .height = disp->h, .bpp = 32 };
		if (ioctl(disp->fd, DRM_IOCTL_MODE_CREATE_DUMB, &cd) < 0) {
			perror("CREATE_DUMB");
			return -1;
		}
		disp->handle[b] = cd.handle;
		disp->pitch = cd.pitch;
		disp->size = cd.size;

		struct drm_mode_fb_cmd fb = {
			.width = disp->w, .height = disp->h,
			.pitch = disp->pitch, .bpp = 32, .depth = 24,
			.handle = disp->handle[b],
		};
		if (ioctl(disp->fd, DRM_IOCTL_MODE_ADDFB, &fb) < 0) {
			perror("ADDFB");
			return -1;
		}
		disp->fb_id[b] = fb.fb_id;

		struct drm_mode_map_dumb md = { .handle = disp->handle[b] };
		if (ioctl(disp->fd, DRM_IOCTL_MODE_MAP_DUMB, &md) < 0) {
			perror("MAP_DUMB");
			return -1;
		}
		disp->map[b] = mmap(NULL, disp->size, PROT_READ | PROT_WRITE, MAP_SHARED, disp->fd, md.offset);
		if (disp->map[b] == MAP_FAILED) {
			perror("mmap dumb");
			return -1;
		}
		memset(disp->map[b], 0x08, disp->size);

		struct drm_prime_handle ph = {
			.handle = disp->handle[b],
			.flags = DRM_CLOEXEC | DRM_RDWR,
			.fd = -1,
		};
		if (ioctl(disp->fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph) == 0 && ph.fd >= 0)
			disp->dmabuf_fd[b] = ph.fd;
	}
	disp->front = 0;
	disp->back = 1;
	printf("KMS: double-buffered fb=%u,%u pitch=%u prime_fd=%d,%d\n",
	       disp->fb_id[0], disp->fb_id[1], disp->pitch,
	       disp->dmabuf_fd[0], disp->dmabuf_fd[1]);

	struct drm_mode_crtc crtc = {
		.crtc_id = disp->crtc_id,
		.fb_id = disp->fb_id[0],
		.set_connectors_ptr = (uint64_t)(uintptr_t)&disp->conn_id,
		.count_connectors = 1,
		.mode = disp->mode,
		.mode_valid = 1,
	};
	if (ioctl(disp->fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) {
		perror("SETCRTC");
		return -1;
	}
	return 0;
}

static inline uint8_t clamp_u8(int v)
{
	return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

/* Untile STE interlaced 8x16 YUV420MB (w x h) and blit aspect-fitted centered to KMS */
static void blit_yuv420mb_to_kms(const uint8_t *src, int vid_w, int vid_h, struct drm_disp *disp)
{
	static uint32_t *rgb_buf = NULL;
	static uint8_t *y_lin = NULL, *u_lin = NULL, *v_lin = NULL;
	static int buf_w = 0, buf_h = 0;
	int mb_w = vid_w / 16, mb_h = vid_h / 16;

	if (vid_w != buf_w || vid_h != buf_h) {
		free(rgb_buf); free(y_lin); free(u_lin); free(v_lin);
		rgb_buf = malloc((size_t)vid_w * vid_h * sizeof(uint32_t));
		y_lin = malloc((size_t)vid_w * vid_h);
		u_lin = malloc((size_t)(vid_w / 2) * (vid_h / 2));
		v_lin = malloc((size_t)(vid_w / 2) * (vid_h / 2));
		buf_w = vid_w; buf_h = vid_h;
	}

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

	for (int y = 0; y < vid_h; y++) {
		int cy = (y >> 1) * (vid_w / 2);
		for (int x = 0; x < vid_w; x++) {
			int Y = (int)y_lin[y * vid_w + x] - 16;
			int U = (int)u_lin[cy + (x >> 1)] - 128;
			int V = (int)v_lin[cy + (x >> 1)] - 128;
			int c = (298 * Y + 128) >> 8;
			uint8_t R = clamp_u8(c + ((409 * V) >> 8));
			uint8_t G = clamp_u8(c - ((100 * U + 208 * V) >> 8));
			uint8_t B = clamp_u8(c + ((516 * U) >> 8));
			rgb_buf[y * vid_w + x] = ((uint32_t)R << 16) | ((uint32_t)G << 8) | B;
		}
	}

	uint32_t stride_px = disp->pitch / 4;
	uint32_t out_w = disp->w;
	uint32_t out_h = (out_w * (uint32_t)vid_h) / (uint32_t)vid_w;
	if (out_h > disp->h) out_h = disp->h;
	uint32_t y_off = (disp->h - out_h) / 2;

	for (uint32_t dy = 0; dy < out_h; dy++) {
		uint32_t sy = (dy * (uint32_t)vid_h) / out_h;
		uint32_t *dst = disp->map[disp->back] + (y_off + dy) * stride_px;
		const uint32_t *srow = rgb_buf + sy * (uint32_t)vid_w;
		for (uint32_t dx = 0; dx < out_w; dx++) {
			dst[dx] = srow[(dx * (uint32_t)vid_w) / out_w];
		}
	}
	kms_present(disp);
}

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* ---- B2R2 V4L2 M2M HW untile/CSC/scale ---- */
#define B2R2_MAX_IN_BUFS 4
struct b2r2_ctx {
	int fd;
	int in_w, in_h;
	int out_w, out_h;
	uint32_t in_sz, out_sz;
	uint32_t out_bpl;
	int in_count;
	int in_zc;
	int dmabuf_cap;
	uint8_t *in_maps[B2R2_MAX_IN_BUFS];
	uint32_t in_phys[B2R2_MAX_IN_BUFS];
	uint32_t in_len;
	uint8_t *out_map;
};

static void b2r2_close(struct b2r2_ctx *b)
{
	if (b->fd < 0) return;
	enum v4l2_buf_type t;
	t = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	ioctl(b->fd, VIDIOC_STREAMOFF, &t);
	t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	ioctl(b->fd, VIDIOC_STREAMOFF, &t);
	for (int i = 0; i < b->in_count; i++) {
		if (b->in_maps[i] && b->in_maps[i] != MAP_FAILED)
			munmap(b->in_maps[i], b->in_len ? b->in_len : b->in_sz);
	}
	if (b->out_map && b->out_map != MAP_FAILED) munmap(b->out_map, b->out_sz);
	close(b->fd);
	memset(b, 0, sizeof(*b));
	b->fd = -1;
}

static int b2r2_init(struct b2r2_ctx *b, int in_w, int in_h, struct drm_disp *disp)
{
	int disp_w = (int)disp->w, disp_h = (int)disp->h;
	memset(b, 0, sizeof(*b));
	b->fd = -1;

	for (int i = 0; i < 8; i++) {
		char path[32];
		snprintf(path, sizeof(path), "/dev/video%d", i);
		int fd = open(path, O_RDWR);
		if (fd < 0) continue;
		struct v4l2_capability cap = {0};
		if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0 &&
		    strcmp((const char *)cap.driver, "u8500-b2r2") == 0) {
			b->fd = fd;
			printf("B2R2: using %s (%s)\n", path, cap.card);
			break;
		}
		close(fd);
	}
	if (b->fd < 0) return -1;

	int out_w = (disp_w + 15) & ~15;
	if (out_w > disp_w) out_w = disp_w & ~15;
	int out_h = (out_w * in_h) / in_w;
	out_h = (out_h + 1) & ~1;
	if (out_h > disp_h) out_h = disp_h & ~1;

	struct v4l2_format fmt = {0};
	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	fmt.fmt.pix.width = (uint32_t)in_w;
	fmt.fmt.pix.height = (uint32_t)in_h;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUV420MB;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	if (ioctl(b->fd, VIDIOC_S_FMT, &fmt) < 0) {
		perror("B2R2 S_FMT OUTPUT");
		b2r2_close(b);
		return -1;
	}
	b->in_w = (int)fmt.fmt.pix.width;
	b->in_h = (int)fmt.fmt.pix.height;
	b->in_sz = fmt.fmt.pix.sizeimage;

	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	fmt.fmt.pix.width = (uint32_t)out_w;
	fmt.fmt.pix.height = (uint32_t)out_h;
	fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_XRGB32;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	if (ioctl(b->fd, VIDIOC_S_FMT, &fmt) < 0) {
		perror("B2R2 S_FMT CAPTURE");
		b2r2_close(b);
		return -1;
	}
	b->out_w = (int)fmt.fmt.pix.width;
	b->out_h = (int)fmt.fmt.pix.height;
	b->out_bpl = fmt.fmt.pix.bytesperline;
	b->out_sz = fmt.fmt.pix.sizeimage;

	struct v4l2_requestbuffers req = {0};
	req.count = B2R2_MAX_IN_BUFS;
	req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	req.memory = V4L2_MEMORY_MMAP;
	if (ioctl(b->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 1) {
		perror("B2R2 REQBUFS OUTPUT");
		b2r2_close(b);
		return -1;
	}
	b->in_count = (int)(req.count < B2R2_MAX_IN_BUFS ? req.count : B2R2_MAX_IN_BUFS);
	struct v4l2_buffer buf = {0};
	int all_zc = (b->in_count >= B2R2_MAX_IN_BUFS);
	for (int i = 0; i < b->in_count; i++) {
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = (uint32_t)i;
		if (ioctl(b->fd, VIDIOC_QUERYBUF, &buf) < 0) {
			perror("B2R2 QUERYBUF OUTPUT");
			b2r2_close(b);
			return -1;
		}
		b->in_len = buf.length;
		b->in_maps[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, buf.m.offset);
		if (b->in_maps[i] == MAP_FAILED) {
			perror("B2R2 mmap OUTPUT");
			b2r2_close(b);
			return -1;
		}
		b->in_phys[i] = 0;
		struct b2r2_buf_phys bp = { .index = (uint32_t)i, .phys_addr = 0 };
		if (ioctl(b->fd, VIDIOC_B2R2_GET_OUT_PHYS, &bp) == 0 && bp.phys_addr != 0)
			b->in_phys[i] = bp.phys_addr;
		if (b->in_phys[i] == 0)
			all_zc = 0;
	}
	b->in_zc = all_zc;

	memset(&req, 0, sizeof(req));
	if (disp->dmabuf_fd[0] >= 0 && disp->dmabuf_fd[1] >= 0 && b->out_bpl == disp->pitch) {
		req.count = 2;
		req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		req.memory = V4L2_MEMORY_DMABUF;
		if (ioctl(b->fd, VIDIOC_REQBUFS, &req) == 0 && req.count >= 2) {
			b->dmabuf_cap = 1;
		}
	}
	if (!b->dmabuf_cap) {
		memset(&req, 0, sizeof(req));
		req.count = 1;
		req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		req.memory = V4L2_MEMORY_MMAP;
		if (ioctl(b->fd, VIDIOC_REQBUFS, &req) < 0) {
			perror("B2R2 REQBUFS CAPTURE");
			b2r2_close(b);
			return -1;
		}
		memset(&buf, 0, sizeof(buf));
		buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		buf.memory = V4L2_MEMORY_MMAP;
		buf.index = 0;
		if (ioctl(b->fd, VIDIOC_QUERYBUF, &buf) < 0) {
			perror("B2R2 QUERYBUF CAPTURE");
			b2r2_close(b);
			return -1;
		}
		b->out_map = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, buf.m.offset);
		if (b->out_map == MAP_FAILED) {
			perror("B2R2 mmap CAPTURE");
			b2r2_close(b);
			return -1;
		}
	}

	enum v4l2_buf_type t;
	t = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	if (ioctl(b->fd, VIDIOC_STREAMON, &t) < 0) {
		perror("B2R2 STREAMON OUTPUT");
		b2r2_close(b);
		return -1;
	}
	t = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (ioctl(b->fd, VIDIOC_STREAMON, &t) < 0) {
		perror("B2R2 STREAMON CAPTURE");
		b2r2_close(b);
		return -1;
	}
	printf("B2R2: %dx%d ST12 (%s) -> %dx%d XRGB32 (bpl=%u, cap=%s)\n",
	       b->in_w, b->in_h,
	       b->in_zc ? "SVA zero-copy" : "MMAP copy",
	       b->out_w, b->out_h, b->out_bpl,
	       b->dmabuf_cap ? "DMABUF zero-copy" : "MMAP");
	return 0;
}

static int b2r2_blit_to_kms(struct b2r2_ctx *b, int slot, const uint8_t *src, size_t src_bytes,
			    struct drm_disp *disp)
{
	size_t n = (src_bytes < b->in_sz ? src_bytes : b->in_sz);
	int in_idx = 0;
	if (b->in_zc && slot >= 0 && slot < b->in_count) {
		in_idx = slot;
	} else {
		/* Word-safe copy from O_SYNC device memory into B2R2 coherent buffer */
		const volatile uint32_t *s32 = (const volatile uint32_t *)src;
		volatile uint32_t *d32 = (volatile uint32_t *)b->in_maps[0];
		size_t nw = n / 4;
		for (size_t i = 0; i < nw; i++)
			d32[i] = s32[i];
	}

	int back = disp->back;
	struct v4l2_buffer qin = {0}, qout = {0};
	qin.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	qin.memory = V4L2_MEMORY_MMAP;
	qin.index = (uint32_t)in_idx;
	qin.bytesused = (uint32_t)n;
	qout.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (b->dmabuf_cap) {
		qout.memory = V4L2_MEMORY_DMABUF;
		qout.index = (uint32_t)back;
		qout.m.fd = disp->dmabuf_fd[back];
		qout.length = (uint32_t)disp->size;
	} else {
		qout.memory = V4L2_MEMORY_MMAP;
		qout.index = 0;
	}
	if (ioctl(b->fd, VIDIOC_QBUF, &qout) < 0) return -1;
	if (ioctl(b->fd, VIDIOC_QBUF, &qin) < 0) return -1;
	if (ioctl(b->fd, VIDIOC_DQBUF, &qin) < 0) return -1;
	if (ioctl(b->fd, VIDIOC_DQBUF, &qout) < 0) return -1;

	if (!b->dmabuf_cap) {
		uint32_t copy_w = (uint32_t)b->out_w < disp->w ? (uint32_t)b->out_w : disp->w;
		uint32_t copy_h = (uint32_t)b->out_h < disp->h ? (uint32_t)b->out_h : disp->h;
		uint32_t y_off = (disp->h - copy_h) / 2;
		uint32_t stride_px = disp->pitch / 4;
		uint32_t s_stride_px = b->out_bpl / 4;
		const uint32_t *rgb = (const uint32_t *)b->out_map;
		for (uint32_t y = 0; y < copy_h; y++) {
			uint32_t *dst = disp->map[back] + (y_off + y) * stride_px;
			const uint32_t *sr = rgb + y * s_stride_px;
			for (uint32_t x = 0; x < copy_w; x++)
				dst[x] = sr[x];
		}
	}
	kms_present(disp);
	return 0;
}

int main(int argc, char **argv)
{
	const char *h264_path = (argc > 1) ? argv[1] : "/tmp/test.h264";
	int max_frames = (argc > 2) ? atoi(argv[2]) : 0; /* 0 = infinite loop */
	setvbuf(stdout, NULL, _IONBF, 0);

	size_t bs_sz = 0;
	uint8_t *bs = load_file(h264_path, &bs_sz);
	if (!bs) { perror(h264_path); return 1; }

	/* Parse SPS (type=7), PPS (type=8), and all VCL NALs (IDR=5, P/B=1) */
	struct h264_sps sps = {0};
	struct h264_pps pps = {0};
	struct nal_frame nals[1024];
	int nnals = 0;
	for (size_t i = 0; i + 4 < bs_sz && nnals < 1024; i++) {
		if (bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 1) {
			nals[nnals].off = i + 3;
			nals[nnals].nal_type = bs[i + 3] & 0x1f;
			nals[nnals].len = 0;
			nnals++;
			i += 2;
		}
	}
	for (int f = 0; f < nnals; f++) {
		size_t end = bs_sz;
		if (f + 1 < nnals) {
			size_t nx = nals[f + 1].off - 3;
			if (nx > 0 && bs[nx - 1] == 0) nx--;
			end = nx;
		}
		nals[f].len = end - nals[f].off;
	}

	struct nal_frame frames[512];
	int nframes = 0;
	for (int f = 0; f < nnals; f++) {
		if (nals[f].nal_type == 7 && !sps.valid)
			parse_sps(bs + nals[f].off, nals[f].len, &sps);
		else if (nals[f].nal_type == 8 && !pps.valid && sps.valid)
			parse_pps(bs + nals[f].off, nals[f].len, &sps, &pps);
		else if ((nals[f].nal_type == 1 || nals[f].nal_type == 5) && nframes < 512)
			frames[nframes++] = nals[f];
	}
	if (!sps.valid || !pps.valid || nframes == 0) {
		fprintf(stderr, "Missing SPS/PPS/frames (sps=%d pps=%d frames=%d)\n",
			sps.valid, pps.valid, nframes);
		return 1;
	}
	int mb_w = sps.pic_width_in_mbs;
	int mb_h = sps.pic_height_in_map_units * (sps.frame_mbs_only ? 1 : 2);
	int vid_w = mb_w * 16;
	int vid_h = mb_h * 16;
	uint32_t fb_bytes = (uint32_t)vid_w * (uint32_t)vid_h * 3u / 2u;
	uint32_t fb_stride = (fb_bytes + 0xffffu) & ~0xffffu;
	uint32_t off_fb0 = OFF_FB0;
	uint32_t off_fb1 = off_fb0 + fb_stride;
	if (off_fb1 + fb_stride > DMA_SIZE) {
		fprintf(stderr, "Resolution %dx%d exceeds DMA pool (%u bytes)\n",
			vid_w, vid_h, DMA_SIZE - off_fb0);
		return 1;
	}
	printf("Loaded %s (%zu bytes, %d frames)\n", h264_path, bs_sz, nframes);
	printf("SPS: profile=%d level=%d %dx%d (%dx%d MBs) log2fn=%d poc_type=%d fmo=%d d8x8=%d\n",
	       sps.profile_idc, sps.level_idc, vid_w, vid_h, mb_w, mb_h,
	       sps.log2_max_frame_num, sps.poc_type, sps.frame_mbs_only, sps.direct_8x8_inference);
	printf("PPS: cabac=%d t8x8=%d smat=%d/%d init_qp=%d chroma_qp=%d/%d deblk_ctrl=%d\n",
	       pps.entropy_coding_mode, pps.transform_8x8_mode,
	       sps.seq_scaling_matrix_present, pps.pic_scaling_matrix_present,
	       pps.pic_init_qp, pps.chroma_qp_index_offset,
	       pps.second_chroma_qp_index_offset, pps.deblk_filter_ctrl_present);

	/* Open KMS display */
	struct drm_disp disp;
	if (open_kms_display(&disp) < 0) return 1;

	/* Open B2R2 HW blitter (falls back to CPU untile/CSC/scale if unavailable) */
	struct b2r2_ctx b2r2 = { .fd = -1 };
	int use_b2r2 = (getenv("NO_B2R2") == NULL) &&
		       (b2r2_init(&b2r2, vid_w, vid_h, &disp) == 0);
	if (!use_b2r2)
		printf("Blit: CPU fallback (YUV420MB untile/CSC/scale)\n");

	/* Map DMA pool and open CM */
	int mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
	uint8_t *dma = mmap(NULL, DMA_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, DMA_BASE);
	if (dma == MAP_FAILED) { perror("mmap DMA"); return 1; }
	memset(dma + OFF_BS_OUT, 0, 0x300000);
	memset(dma + OFF_INT_BUF, 0, 0x300000);
	memset(dma + OFF_PARAM, 0, 0x10000);
	memset(dma + off_fb0, 0x10, fb_stride);
	memset(dma + off_fb1, 0x10, fb_stride);
	memcpy(dma + OFF_BS_IN, bs, bs_sz);

	int ctrl_fd = open("/dev/cm_control", O_RDWR);
	ch_fd = open("/dev/cm_channel", O_RDWR);
	if (ctrl_fd < 0 || ch_fd < 0) { perror("open cm"); return 1; }
	pthread_t tid;
	pthread_create(&tid, NULL, channel_reader, NULL);

	push_comp(ctrl_fd, "hybrid_hsem", REPO "/hybrid_hsem.elf4nmf");
	t_cm_domain_memory dom_mem = {
		.coreId = SVA_CORE_ID,
		.esramCode = { 0, 0x20000 },
		.esramData = { 0, 0x44c00 },
		.sdramCode = { 0, 0x200000 },
		.sdramData = { 0, 0x200000 },
	};
	CM_CreateMemoryDomain_t cdom = { .in = { .domain = &dom_mem, .client = NMF_CURRENT_CLIENT } };
	if (ioctl(ctrl_fd, CM_CREATEMEMORYDOMAIN, &cdom) < 0 || cdom.out.error != 0) return 1;
	t_cm_domain_id dom = cdom.out.handle;

	t_cm_instance_handle cH264 = inst_comp(ctrl_fd, dom, "h264dec.mpc.h264dec", "cH264dec",
					       REPO "/h264dec/mpc/h264dec.elf4nmf", NMF_SCHED_NORMAL);
	t_cm_instance_handle cDdep = inst_comp(ctrl_fd, dom, "h264dec.mpc.ddep", "cDdep",
					       REPO "/h264dec/mpc/ddep.elf4nmf", NMF_SCHED_URGENT);
	t_cm_instance_handle cAdap = inst_comp(ctrl_fd, dom, "h264dec.mpc.adapter", "cAdapter",
					       REPO "/h264dec/mpc/adapter.elf4nmf", NMF_SCHED_URGENT);
	t_cm_instance_handle cCab  = inst_comp(ctrl_fd, dom, "h264dec.mpc.cabac", "cCabac",
					       REPO "/h264dec/mpc/cabac.elf4nmf", NMF_SCHED_URGENT);
	t_cm_instance_handle cRM   = inst_comp(ctrl_fd, dom, "resource_manager", "cResource_manager",
					       REPO "/resource_manager.elf4nmf", NMF_SCHED_URGENT);
	t_cm_instance_handle cOst  = inst_comp(ctrl_fd, dom, "osttrace.mmdsp", "osttracedsp",
					       REPO "/osttrace/mmdsp.elf4nmf", NMF_SCHED_NORMAL);
	t_cm_instance_handle cPrf  = inst_comp(ctrl_fd, dom, "debug.mpc.dsp_printf", "dsp_printf",
					       REPO "/debug/mpc/dsp_printf.elf4nmf", NMF_SCHED_NORMAL);

	bind_sync(ctrl_fd, cCab,  "osttrace",          cOst,  "osttrace");
	bind_sync(ctrl_fd, cDdep, "osttrace",          cOst,  "osttrace");
	bind_sync(ctrl_fd, cAdap, "iStartCodec16bits", cDdep, "iStartCodec");
	bind_sync(ctrl_fd, cDdep, "iEndCodec",         cAdap, "iEndCodec16bits");
	bind_async(ctrl_fd, cDdep, "iSendLogEvent",    cDdep, "iGetLogEvent", 8,
		   REPO "/_ev/h264dec/mpc/ddep/api/log_event.elf4nmf");
	bind_async(ctrl_fd, cDdep, "iAlgo",            cH264, "iAlgo",        8,
		   REPO "/_ev/h264dec/mpc/api/algo.elf4nmf");
	bind_async(ctrl_fd, cDdep, "iResource",        cRM,   "iResource",    8,
		   REPO "/_ev/resource_manager/api/resource.elf4nmf");
	bind_async(ctrl_fd, cDdep, "iSleep",           cRM,   "iSleep",       8,
		   REPO "/_ev/resource_manager/api/sleep.elf4nmf");
	bind_async(ctrl_fd, cDdep, "iCabac",           cCab,  "iCabac",       8,
		   REPO "/_ev/h264dec/mpc/api/cabac.elf4nmf");
	bind_sync(ctrl_fd, cCab,  "iMtf",              cRM,   "iMtf");
	bind_sync(ctrl_fd, cCab,  "iInterrupt",        cRM,   "iInterrupt");
	bind_sync(ctrl_fd, cH264, "iBuffer",           cRM,   "iBuffer");
	bind_sync(ctrl_fd, cH264, "iMtf",              cRM,   "iMtf");
	bind_sync(ctrl_fd, cDdep, "oPrintf",           cPrf,  "iPrintf");
	bind_sync(ctrl_fd, cCab,  "oPrintf",           cPrf,  "iPrintf");
	bind_sync(ctrl_fd, cH264, "oPrintf",           cPrf,  "iPrintf");

	size_t sz_sk = 0, sz_st = 0;
	void *sk = load_file(REPO "/_sk/h264dec/mpc/ddep/api/start_codec.elf4nmf", &sz_sk);
	void *st = load_file(REPO "/_st/h264dec/mpc/ddep/api/end_codec.elf4nmf", &sz_st);
	CM_BindComponentFromCMCore_t b_start = {
		.in = { cAdap, "iStartCodec24bits", 8, CM_MM_MPC_SDRAM24, sk, sz_sk }
	};
	ioctl(ctrl_fd, CM_BINDCOMPONENTFROMCMCORE, &b_start);
	CM_BindComponentToCMCore_t b_end = {
		.in = { cAdap, "iEndCodec24bits", 8, 0x3001, st, sz_st }
	};
	ioctl(ch_fd, CM_BINDCOMPONENTTOCMCORE, &b_end);

	start_comp(ctrl_fd, cH264);
	start_comp(ctrl_fd, cDdep);
	start_comp(ctrl_fd, cAdap);
	start_comp(ctrl_fd, cCab);
	start_comp(ctrl_fd, cRM);
	start_comp(ctrl_fd, cOst);
	start_comp(ctrl_fd, cPrf);

	/* Allocate INT_B[2] properly via CM_ALLOCMPCMEMORY (SDRAM24) */
	uint32_t int2_phys = DMA_BASE + OFF_INT_BUF;
	CM_AllocMpcMemory_t ai2 = { .in = { dom, 4 /* CM_MM_MPC_SDRAM24 */, 0x012c, 0x3f } };
	if (ioctl(ctrl_fd, CM_ALLOCMPCMEMORY, &ai2) == 0 && ai2.out.error == 0) {
		CM_PrivGetMPCMemoryDesc_t d2 = { .in = { ai2.out.pHandle } };
		if (ioctl(ctrl_fd, CM_PRIVGETMPCMEMORYDESC, &d2) == 0)
			int2_phys = (uint32_t)d2.out.physAddr;
	}
	uint32_t mv_esram_phys = 0;
	CM_AllocMpcMemory_t amv = { .in = { dom, 2 /* CM_MM_MPC_ESRAM24 */, 0x4b00, 0x1ff } };
	if (ioctl(ctrl_fd, CM_ALLOCMPCMEMORY, &amv) == 0 && amv.out.error == 0) {
		CM_PrivGetMPCMemoryDesc_t dm = { .in = { amv.out.pHandle } };
		if (ioctl(ctrl_fd, CM_PRIVGETMPCMEMORYDESC, &dm) == 0)
			mv_esram_phys = (uint32_t)dm.out.physAddr;
	}
	uint32_t int0_esram_phys = 0;
	CM_AllocMpcMemory_t ai0 = { .in = { dom, 2 /* CM_MM_MPC_ESRAM24 */, 0x0400, 0x1ff } };
	if (ioctl(ctrl_fd, CM_ALLOCMPCMEMORY, &ai0) == 0 && ai0.out.error == 0) {
		CM_PrivGetMPCMemoryDesc_t d0 = { .in = { ai0.out.pHandle } };
		if (ioctl(ctrl_fd, CM_PRIVGETMPCMEMORYDESC, &d0) == 0)
			int0_esram_phys = (uint32_t)d0.out.physAddr;
	}
	printf("CM_ALLOC INT_B[2]=0x%08x MV_ESRAM=0x%08x INT0_ESRAM=0x%08x\n",
	       int2_phys, mv_esram_phys, int0_esram_phys);

	uint32_t p_fb_in  = DMA_BASE + OFF_PARAM + 0x0000;
	uint32_t p_fb_out = DMA_BASE + OFF_PARAM + 0x0040;
	uint32_t p_int    = DMA_BASE + OFF_PARAM + 0x0080;
	uint32_t p_bs_in  = DMA_BASE + OFF_PARAM + 0x00c0;
	uint32_t p_bs_il  = DMA_BASE + OFF_PARAM + 0x0100;
	uint32_t p_bs_out = DMA_BASE + OFF_PARAM + 0x0140;
	uint32_t p_bs_ol  = DMA_BASE + OFF_PARAM + 0x0180;
	uint32_t p_pin    = DMA_BASE + OFF_PARAM + 0x0200;
	uint32_t p_slice  = DMA_BASE + OFF_PARAM + 0x0400;
	uint32_t p_sbs    = DMA_BASE + OFF_PARAM + 0x0600;
	uint32_t p_smat   = DMA_BASE + OFF_PARAM + 0x0700;
	uint32_t p_pout   = DMA_BASE + OFF_PARAM + 0x0a00;

	uint32_t *fb_in  = (uint32_t *)(dma + OFF_PARAM + 0x0000);
	uint32_t *fb_out = (uint32_t *)(dma + OFF_PARAM + 0x0040);
	uint32_t *int_b  = (uint32_t *)(dma + OFF_PARAM + 0x0080);
	uint32_t *bs_in  = (uint32_t *)(dma + OFF_PARAM + 0x00c0);
	uint32_t *bs_il  = (uint32_t *)(dma + OFF_PARAM + 0x0100);
	uint32_t *bs_out = (uint32_t *)(dma + OFF_PARAM + 0x0140);
	uint32_t *bs_ol  = (uint32_t *)(dma + OFF_PARAM + 0x0180);
	uint32_t *p32    = (uint32_t *)(dma + OFF_PARAM + 0x0200);
	volatile uint16_t *p16 = (volatile uint16_t *)(dma + OFF_PARAM + 0x0200);
	uint32_t *sl32   = (uint32_t *)(dma + OFF_PARAM + 0x0400);
	volatile uint16_t *sl16 = (volatile uint16_t *)(dma + OFF_PARAM + 0x0400);
	uint32_t *sbs    = (uint32_t *)(dma + OFF_PARAM + 0x0600);
	volatile uint16_t *smat16 = (volatile uint16_t *)(dma + OFF_PARAM + 0x0700);
	uint16_t *pout16 = (uint16_t *)(dma + OFF_PARAM + 0x0a00);

	int use_scaling = sps.seq_scaling_matrix_present || pps.pic_scaling_matrix_present;
	if (use_scaling) {
		for (int i = 0; i < 6; i++)
			for (int j = 0; j < 16; j++)
				smat16[i * 16 + j] = pps.scaling_4x4[i][j];
		for (int i = 0; i < 2; i++)
			for (int j = 0; j < 64; j++)
				smat16[96 + i * 64 + j] = pps.scaling_8x8[i][j];
	}

	static const uint32_t omx_pin[68] = {
		0x00020004, 0x00000000, 0x000f0014, 0x00000001,
		0x00000001, 0x00000001, 0x00000000, 0x00000000,
		0x00000004, 0x00005000, 0x00000200, 0x00000000,
		0x00080000, 0x00000010, 0x00000000, 0x00000000,
		0x00000000, 0x00000000, 0x00090000, 0x00000004,
		0x08000000, 0x00000000, 0x00000000, 0x00000000,
		0x00000000, 0x00000004, 0x00000001, 0x00000000,
		0x00020000, 0x00010000, 0x00000000, 0x00000000,
		0x00080080, 0x00001000, 0x00000000, 0x00080000,
		0x00000000, 0x00000000, 0x01008000, 0x00400000,
		0x00000000, 0x00000000, 0x00000200, 0x00000008,
		0x00000200, 0x00000000, 0x00000000, 0x00000000,
		0x00000000, 0x00000000, 0x80000000, 0x00000008,
		0x00001000, 0x00008000, 0x00000000, 0x00000001,
		0x00000040, 0x00000000, 0x00000000, 0x00000000,
		0xfffe0017, 0x00000001, 0xfffe0000, 0x00010003,
		0x00000000, 0x00000000, 0x00000000, 0x00000000,
	};

	/* 4-slot DPB inside DMA pool (supports I/P/B with POC reordering) */
#define MAX_DPB 4
	uint32_t fb_phys[MAX_DPB];
	uint8_t *fb_virt[MAX_DPB];
	uint32_t mv_phys[MAX_DPB];
	int dpb_poc[MAX_DPB];
	int dpb_used[MAX_DPB];
	int dpb_is_ref[MAX_DPB];
	for (int s = 0; s < MAX_DPB; s++) {
		if (use_b2r2 && b2r2.in_zc) {
			fb_phys[s] = b2r2.in_phys[s];
			fb_virt[s] = b2r2.in_maps[s];
		} else {
			fb_phys[s] = DMA_BASE + off_fb0 + (uint32_t)s * fb_stride;
			fb_virt[s] = dma + off_fb0 + (uint32_t)s * fb_stride;
		}
		mv_phys[s] = DMA_BASE + OFF_MV_BUF + (uint32_t)s * 0x10000u;
		dpb_poc[s] = 0;
		dpb_used[s] = 0;
		dpb_is_ref[s] = 0;
	}
	if (use_b2r2 && b2r2.in_zc)
		printf("DPB: zero-copy B2R2 OUTPUT phys=0x%08x,0x%08x,0x%08x,0x%08x\n",
		       fb_phys[0], fb_phys[1], fb_phys[2], fb_phys[3]);
	int max_ref = (sps.max_num_ref_frames >= 1 && sps.max_num_ref_frames <= 3) ? sps.max_num_ref_frames : 1;
	int ref_l0_slot = 0, ref_l1_slot = 0;
	int prev_poc_msb = 0, prev_poc_lsb = 0;
	int poc_max = 1 << (sps.log2_max_poc_lsb ? sps.log2_max_poc_lsb : 4);

	/* Simple POC reorder queue (display lowest POC first) */
	struct { int valid, poc, slot; } dispq[4] = {{0}};

	/* Send preventSleep (method 4) once */
	CM_PushEventWithSize_t ev4 = { .in = { b_start.out.host2mpcId, 0, 0, 4 } };
	ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev4);
	usleep(10000);

	uint64_t t0 = now_ms();
	int decoded = 0;
	int fidx = 0;
	int disp_cnt = 0;

	for (;;) {
		struct nal_frame *fr = &frames[fidx];
		fidx = (fidx + 1) % nframes;

		int sl_type = 7, fnum = 0, poc_lsb = 0, direct_sp = 0, qp = pps.pic_init_qp, hdr_bits = 24;
		parse_slice_hdr(bs + fr->off, fr->len, fr->nal_type, &sps, &pps,
				&sl_type, &fnum, &poc_lsb, &direct_sp, &qp, &hdr_bits);
		int st5 = sl_type % 5;
		int is_idr = (fr->nal_type == 5);
		int is_b = (st5 == 1);
		int is_ref = ((bs[fr->off] >> 5) & 3) != 0;

		/* Compute POC */
		int poc = 0;
		if (sps.poc_type == 0) {
			if (is_idr) {
				prev_poc_msb = 0; prev_poc_lsb = 0; poc = 0;
			} else {
				int poc_msb = prev_poc_msb;
				if (poc_lsb < prev_poc_lsb && (prev_poc_lsb - poc_lsb) >= poc_max / 2)
					poc_msb += poc_max;
				else if (poc_lsb > prev_poc_lsb && (poc_lsb - prev_poc_lsb) > poc_max / 2)
					poc_msb -= poc_max;
				poc = poc_msb + poc_lsb;
				if (is_ref) { prev_poc_msb = poc_msb; prev_poc_lsb = poc_lsb; }
			}
		} else {
			poc = is_idr ? 0 : (fnum * 2);
		}

		/* Pick DPB slot */
		int cur = 0;
		int l0 = ref_l0_slot, l1 = ref_l1_slot;
		if (is_idr) {
			/* Flush reorder queue on IDR */
			for (int k = 0; k < 4; k++) {
				int best = -1;
				for (int q = 0; q < 4; q++)
					if (dispq[q].valid && (best < 0 || dispq[q].poc < dispq[best].poc))
						best = q;
				if (best < 0) break;
				if (!use_b2r2 || b2r2_blit_to_kms(&b2r2, dispq[best].slot, fb_virt[dispq[best].slot], fb_bytes, &disp) < 0)
					blit_yuv420mb_to_kms(fb_virt[dispq[best].slot], vid_w, vid_h, &disp);
				dispq[best].valid = 0;
			}
			for (int s = 0; s < MAX_DPB; s++) { dpb_used[s] = 0; dpb_is_ref[s] = 0; dpb_poc[s] = 0; }
			cur = 0; l0 = 0; l1 = 0;
		} else if (is_b) {
			cur = 2; /* Non-ref scratch slot for B-frames */
			/* Find nearest past (L0) and future (L1) ref slots by POC */
			int best_l0 = -1, best_l1 = -1;
			for (int s = 0; s < 2; s++) {
				if (!dpb_used[s]) continue;
				if (dpb_poc[s] <= poc) {
					if (best_l0 < 0 || dpb_poc[s] > dpb_poc[best_l0]) best_l0 = s;
				} else {
					if (best_l1 < 0 || dpb_poc[s] < dpb_poc[best_l1]) best_l1 = s;
				}
			}
			l0 = (best_l0 >= 0) ? best_l0 : 0;
			l1 = (best_l1 >= 0) ? best_l1 : l0;
		} else {
			/* P-frame: ping-pong between ref slots 0 and 1 */
			cur = (ref_l1_slot == 0) ? 1 : 0;
			l0 = ref_l1_slot;
			l1 = cur;
		}
		dpb_used[cur] = 1;
		dpb_is_ref[cur] = is_ref;
		dpb_poc[cur] = poc;

		int dpb_cnt = 0;
		for (int s = 0; s < MAX_DPB; s++) if (dpb_used[s]) dpb_cnt++;

		uint32_t bs_start_phys = DMA_BASE + OFF_BS_IN + (uint32_t)fr->off;
		uint32_t bs_aligned = bs_start_phys & ~15u;
		uint32_t bs_bit_off = (bs_start_phys - bs_aligned) * 8u + 8u + (uint32_t)hdr_bits;
		uint32_t bs_in_start = (bs_start_phys > DMA_BASE + OFF_BS_IN + 3) ? (bs_start_phys - 3) : bs_start_phys;
		uint32_t bs_in_end = bs_start_phys + (uint32_t)fr->len;
		uint32_t sl_bs_end = bs_start_phys + (uint32_t)fr->len + 0x800;

		fb_in[0]  = swap16(fb_phys[l0]);
		fb_out[0] = swap16(fb_phys[cur]);
		fb_out[1] = swap16(DMA_BASE + OFF_DEBLOCK);
		fb_out[5] = swap16(mv_esram_phys ? mv_esram_phys : mv_phys[0]);

		int_b[0] = swap16(int0_esram_phys ? int0_esram_phys : (DMA_BASE + OFF_SLICE_IN));
		int_b[2] = swap16(int2_phys);
		int_b[3] = 0x00097e78;
		int_b[7] = 0x00100800;

		bs_il[0] = swap16(bs_in_start);
		bs_il[1] = swap16(bs_in_end);
		bs_il[2] = bs_il[0];
		bs_il[3] = bs_il[1];
		bs_in[0] = swap16(p_bs_il | 1);

		bs_ol[0] = swap16(DMA_BASE + OFF_BS_OUT);
		bs_ol[1] = swap16(DMA_BASE + OFF_BS_OUT + 0x235c80);
		bs_ol[2] = bs_ol[0];
		bs_ol[3] = bs_ol[1];
		bs_out[0] = swap16(p_bs_ol | 1);
		bs_out[1] = swap16(DMA_BASE + OFF_BS_OUT + 0xff00);
		bs_out[3] = swap16(0x1000);

		sbs[0] = swap16(bs_start_phys + 3);
		sbs[1] = swap16(sl_bs_end);
		sbs[2] = sbs[0];
		sbs[3] = sbs[1];

		memcpy(p32, omx_pin, sizeof(omx_pin));
		p16[0x00 / 2] = (uint16_t)sps.log2_max_frame_num;
		p16[0x02 / 2] = (uint16_t)sps.poc_type;
		p16[0x04 / 2] = (sps.poc_type == 0) ? (uint16_t)sps.log2_max_poc_lsb : 0;
		p16[0x06 / 2] = (uint16_t)sps.delta_pic_order_always_zero;
		p16[0x08 / 2] = (uint16_t)mb_w;
		p16[0x0a / 2] = (uint16_t)mb_h;
		p16[0x0c / 2] = (uint16_t)sps.frame_mbs_only;
		p16[0x10 / 2] = (uint16_t)sps.direct_8x8_inference;
		p16[0x14 / 2] = (uint16_t)max_ref;
		p16[0x16 / 2] = (uint16_t)cur;
		for (int s = 0; s < MAX_DPB; s++) {
			p32[(0x18 + s * 4) / 4] = dpb_used[s] ? swap16(fb_phys[s]) : 0;
			p32[(0x5c + s * 4) / 4] = dpb_used[s] ? swap16(mv_phys[s]) : 0;
			p32[(0xa0 + s * 4) / 4] = dpb_used[s] ? swap16((uint32_t)(uint16_t)dpb_poc[s]) : 0;
		}
		p16[0xe4 / 2] = (uint16_t)pps.entropy_coding_mode;
		p16[0xe6 / 2] = (uint16_t)pps.bottom_field_pic_order_present;
		p16[0xe8 / 2] = (uint16_t)pps.num_ref_idx_l0_default_m1;
		p16[0xea / 2] = (uint16_t)pps.num_ref_idx_l1_default_m1;
		p16[0xec / 2] = (uint16_t)pps.weighted_pred_flag;
		p16[0xee / 2] = (uint16_t)pps.weighted_bipred_idc;
		p16[0xf0 / 2] = (uint16_t)pps.pic_init_qp;
		p16[0xf2 / 2] = (uint16_t)(int16_t)pps.chroma_qp_index_offset;
		p16[0xf4 / 2] = (uint16_t)pps.deblk_filter_ctrl_present;
		p16[0xf6 / 2] = (uint16_t)pps.constrained_intra_pred;
		p16[0xf8 / 2] = (uint16_t)pps.transform_8x8_mode;
		p16[0xfa / 2] = (uint16_t)(int16_t)pps.second_chroma_qp_index_offset;
		p16[0xfc / 2] = 3;
		p16[0xfe / 2] = (uint16_t)dpb_cnt;
		p16[0x100 / 2] = (mv_esram_phys && int0_esram_phys) ? 3 : 0; /* ESRAM HED/CABAC mode */
		p32[0x104 / 4] = use_scaling ? swap16(p_smat) : 0;
		p32[0x108 / 4] = swap16(p_slice | 1);

		memset(sl32, 0, 0x60);
		sl16[0x04 / 2] = is_idr ? 7 : (is_b ? 6 : 5); /* 7=I, 5=P, 6=B */
		sl16[0x06 / 2] = 0;
		sl16[0x08 / 2] = (uint16_t)direct_sp;
		sl16[0x0e / 2] = (uint16_t)qp;
		sl16[0x16 / 2] = (uint16_t)hdr_bits;
		sl16[0x18 / 2] = is_b ? (uint16_t)((l1 << 8) | l0) : (is_idr ? 0 : (uint16_t)l0);
		sl32[0x1c / 4] = 0x00000008;
		sl32[0x20 / 4] = 0x00000100;
		sl32[0x28 / 4] = 0x02000000;
		sl32[0x2c / 4] = 0x00000040;
		sl32[0x40 / 4] = swap16(p_sbs | 1);
		sl32[0x44 / 4] = swap16(bs_aligned);
		sl32[0x48 / 4] = swap16(bs_bit_off);
		if (pps.entropy_coding_mode) {
			sbs[0] = swap16(bs_start_phys + 4u);
			sbs[2] = sbs[0];
			sl32[0x4c / 4] = swap16((uint32_t)fr->len - 4u);
		} else {
			sbs[0] = swap16(bs_start_phys + 3u);
			sbs[2] = sbs[0];
			sl32[0x4c / 4] = swap16((uint32_t)fr->len + 1u);
		}
		sl32[0x50 / 4] = 0;

		memset(pout16, 0, 0x40);
		got_end = 0;

		uint32_t mb_dim = (((uint32_t)(mb_w * mb_h - 1)) << 16) | (uint32_t)mb_w;
		uint32_t hed_cfg =
			((uint32_t)(sps.direct_8x8_inference & 1) << 30) |
			((uint32_t)(pps.transform_8x8_mode & 1) << 27) |
			((uint32_t)(pps.pic_init_qp & 0x3f) << 21) |
			((uint32_t)(pps.num_ref_idx_l1_default_m1 & 0x1f) << 16) |
			((uint32_t)(pps.num_ref_idx_l0_default_m1 & 0x1f) << 11) |
			((uint32_t)(pps.deblk_filter_ctrl_present & 1) << 10) |
			((uint32_t)(pps.weighted_bipred_idc & 1) << 9) |
			((uint32_t)(pps.weighted_pred_flag & 1) << 8) |
			((uint32_t)(sps.delta_pic_order_always_zero & 1) << 6) |
			((uint32_t)(pps.bottom_field_pic_order_present & 1) << 5) |
			((uint32_t)(sps.poc_type & 3) << 3) |
			((uint32_t)(sps.frame_mbs_only & 1) << 2) |
			((uint32_t)(pps.entropy_coding_mode & 1) << 1);
		uint32_t hed_arg15 = (((uint32_t)(sps.poc_type == 0 ? sps.log2_max_poc_lsb : 0)) << 5) | 4u;
		uint32_t args[16] = {
			p_fb_in | 1, p_fb_out | 1, p_int | 1, p_bs_in | 1, p_bs_out | 1,
			p_pin | 1, p_pout | 1, 0,
			0, 0x00000003u,
			bs_in_start, bs_in_end,
			DMA_BASE + OFF_BS_OUT, hed_cfg, mb_dim, hed_arg15
		};
		CM_PushEventWithSize_t ev = {
			.in = { b_start.out.host2mpcId, (t_event_params_handle)args, sizeof(args), 0 }
		};
		ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev);

		for (int i = 0; i < 200 && !got_end; i++)
			usleep(500);

		if (got_end) {
			if (!is_b) { ref_l0_slot = ref_l1_slot; ref_l1_slot = cur; }
			/* Queue into POC reorder buffer */
			int qslot = -1;
			for (int q = 0; q < 4; q++) if (!dispq[q].valid) { qslot = q; break; }
			if (qslot < 0) qslot = 0;
			dispq[qslot].valid = 1; dispq[qslot].poc = poc; dispq[qslot].slot = cur;
			int qcnt = 0;
			for (int q = 0; q < 4; q++) if (dispq[q].valid) qcnt++;
			if (qcnt >= 3 || sps.poc_type != 0 || max_ref == 1) {
				int best = -1;
				for (int q = 0; q < 4; q++)
					if (dispq[q].valid && (best < 0 || dispq[q].poc < dispq[best].poc))
						best = q;
				if (best >= 0) {
					if (!use_b2r2 || b2r2_blit_to_kms(&b2r2, dispq[best].slot, fb_virt[dispq[best].slot], fb_bytes, &disp) < 0)
						blit_yuv420mb_to_kms(fb_virt[dispq[best].slot], vid_w, vid_h, &disp);
					dispq[best].valid = 0;
					disp_cnt++;
				}
			}
			decoded++;
			if (max_frames > 0 && (decoded == 1 || decoded == 2 || decoded == 3 || decoded == 4 || decoded == 35)) {
				char sp[32];
				snprintf(sp, sizeof(sp), "/tmp/demo_f%d.raw", decoded);
				int sfd = open(sp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
				if (sfd >= 0) { (void)write(sfd, fb_virt[cur], fb_bytes); close(sfd); }
			}
			if (decoded <= 6 || decoded % 30 == 0) {
				uint64_t dt = now_ms() - t0;
				uint8_t mn = 255, mx = 0;
				for (int k = 0; k < vid_w * vid_h; k++) {
					uint8_t v = fb_virt[cur][k];
					if (v < mn) mn = v;
					if (v > mx) mx = v;
				}
				printf("frame=%d %s poc=%d fnum=%d qp=%d hb=%d err=%u p1=%d p2=%d Y=[%u..%u] %.1f fps\n",
				       decoded, is_idr ? "I" : (is_b ? "B" : "P"), poc, fnum, qp, hdr_bits,
				       pout16[0], (int16_t)pout16[1], (int16_t)pout16[2],
				       mn, mx,
				       dt ? (decoded * 1000.0 / (double)dt) : 0.0);
				fflush(stdout);
			}
		} else {
			fprintf(stderr, "timeout on frame %d (%s poc=%d fnum=%d)\n",
				decoded, is_idr ? "I" : (is_b ? "B" : "P"), poc, fnum);
		}
		if (max_frames > 0 && decoded >= max_frames)
			break;
		usleep(20000);
	}

	CM_PushEventWithSize_t ev2 = { .in = { b_start.out.host2mpcId, 0, 0, 2 } };
	ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev2);

	t_cm_instance_handle comps[] = { cAdap, cDdep, cCab, cH264, cRM, cOst, cPrf };
	for (size_t i = 0; i < 7; i++) {
		CM_StopComponent_t stp = { .in = { comps[i] } };
		ioctl(ctrl_fd, CM_STOPCOMPONENT, &stp);
	}
	stop_reader = 1;
	kms_wait_flip(&disp);
	b2r2_close(&b2r2);
	close(ch_fd);
	close(ctrl_fd);
	free(bs);
	return 0;
}

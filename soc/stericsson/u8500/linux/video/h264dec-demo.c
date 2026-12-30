/* Standalone DB8500 SVA MMDSP H.264 High Profile HW decode -> B2R2 -> MCDE KMS demo.
 *
 * Uses u8500_cm.ko directly (no Android userspace, no libste_dec_h264.so, no hwmem).
 * Supports Baseline, Main, and High Profile (CABAC/CAVLC, 8x8 transform, custom
 * scaling lists, weighted prediction, B-frames & B-pyramid, 17-slot multi-ref DPB,
 * ref_pic_list_modification, MMCO, multi-slice per frame, cropping, up to 1080p).
 *
 * Usage:
 *   h264dec-demo <file.h264> [max_frames] [--no-kms] [--dump <out.yuv>]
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

/* 40 MiB DMA pool inside reserved hwmem window (0x0c000000..0x0e800000) */
#define DMA_BASE      0x0c000000u
#define DMA_SIZE      0x02800000u
#define OFF_BS_IN     0x00000000u /*  4.0 MiB: Annex-B bitstream input */
#define BS_IN_MAX     0x00400000u
#define OFF_BS_OUT    0x00400000u /*  2.5 MiB: HED intermediate CABAC buffer (> 0x235c80) */
#define BS_OUT_SZ     0x00280000u
#define OFF_INT_BUF   0x00680000u /* 512 KiB: internal scratch */
#define OFF_SLICE_IN  0x00700000u /* 512 KiB: slice scratch */
#define OFF_DEBLOCK   0x00780000u /* 512 KiB: deblocking line buffer (mb_w*mb_h*16 <= 131 KiB) */
#define OFF_PARAM     0x00800000u /* 512 KiB: HAMAC params, slice list, wt tables */
#define OFF_DPB       0x00880000u /* 31.5 MiB: per-slot DPB frame + CupContext MV buffers */

#define MAX_DPB       17
#define MAX_SLICES    64
#define MAX_RPLM      32
#define MAX_MMCO      32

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

/* ---- H.264 bitstream reader ---- */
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
	if (z == 0 || z >= 31) return 0;
	return ((1u << z) - 1u) + br_u(b, z);
}

static int32_t br_se(struct br *b)
{
	uint32_t v = br_ue(b);
	return (v & 1u) ? (int32_t)((v + 1u) >> 1) : -(int32_t)(v >> 1);
}

static int more_rbsp_data(const struct br *b)
{
	if (b->p >= b->len * 8) return 0;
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

/* Strip EPB (0x00 0x00 0x03) starting from nal[1], optionally recording raw NAL offset per byte */
static size_t remove_epb(const uint8_t *nal, size_t len, uint8_t *out,
			 size_t *raw_off, size_t max_out)
{
	size_t cl = 0;
	int zeros = 0;
	for (size_t i = 1; i < len && cl < max_out; i++) {
		uint8_t v = nal[i];
		if (zeros >= 2 && v == 3) {
			zeros = 0;
			continue;
		}
		if (raw_off) raw_off[cl] = i;
		out[cl++] = v;
		zeros = (v == 0) ? (zeros + 1) : 0;
	}
	return cl;
}

struct nal_unit {
	size_t off;
	size_t len;
	int nal_type;
	int nal_ref_idc;
};

struct h264_sps {
	int valid;
	int sps_id;
	int profile_idc;
	int level_idc;
	int chroma_format_idc;
	int log2_max_frame_num;
	int poc_type;
	int log2_max_poc_lsb;
	int delta_pic_order_always_zero;
	int32_t offset_for_non_ref_pic;
	int32_t offset_for_top_to_bottom_field;
	int num_ref_frames_in_poc_cycle;
	int32_t offset_for_ref_frame[256];
	int max_num_ref_frames;
	int pic_width_in_mbs;
	int pic_height_in_map_units;
	int frame_mbs_only;
	int mb_adaptive_frame_field;
	int direct_8x8_inference;
	int crop_left, crop_right, crop_top, crop_bottom;
	int seq_scaling_matrix_present;
	uint8_t scaling_4x4[6][16];
	uint8_t scaling_8x8[2][64];
};

struct h264_pps {
	int valid;
	int pps_id;
	int sps_id;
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

struct rplm_cmd {
	uint8_t idc;
	uint32_t val;
};

struct mmco_cmd {
	uint8_t op;
	uint32_t arg1;
	uint32_t arg2;
};

struct pred_wt {
	uint16_t luma_log2_denom;
	uint16_t chroma_log2_denom;
	int16_t luma_w[2][16];
	int16_t luma_o[2][16];
	int16_t chroma_w[2][16][2];
	int16_t chroma_o[2][16][2];
};

struct h264_slice {
	size_t nal_off;
	size_t nal_len;
	int nal_type;
	int nal_ref_idc;

	int first_mb_in_slice;
	int slice_type; /* raw 0..9 */
	int st5;        /* 0=P, 1=B, 2=I, 3=SP, 4=SI */
	int pps_id;
	int frame_num;
	int idr_pic_id;
	int poc_lsb;
	int32_t delta_poc[2];
	int direct_spatial;
	int num_ref_l0_m1;
	int num_ref_l1_m1;

	int nrplm_l0;
	struct rplm_cmd rplm_l0[MAX_RPLM];
	int nrplm_l1;
	struct rplm_cmd rplm_l1[MAX_RPLM];

	int has_wt;
	struct pred_wt wt;

	int no_output_of_prior_pics;
	int long_term_ref_flag;
	int adaptive_marking;
	int nmmco;
	struct mmco_cmd mmco[MAX_MMCO];

	int cabac_init_idc;
	int qp;
	int deblk_idc;
	int alpha_c0_div2;
	int beta_div2;

	/* Exact raw NAL byte/bit boundary right after slice_header */
	size_t raw_data_byte;
	int raw_data_bit;
	int raw_hdr_bits;
};

/* H.264 zigzag scan tables (zigzag index -> raster index) matching SVA ScalingList() */
static const uint8_t scan_4x4[16] = {
	0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const uint8_t scan_8x8[64] = {
	 0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
	12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

/* H.264 default scaling lists in zigzag order (ISO/IEC 14496-10 Table 7-3 / 7-4) */
static const uint8_t default_4x4_intra_zz[16] = {
	 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42
};
static const uint8_t default_4x4_inter_zz[16] = {
	10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34
};
static const uint8_t default_8x8_intra_zz[64] = {
	 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
	23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
	27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
	31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42
};
static const uint8_t default_8x8_inter_zz[64] = {
	 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
	21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
	24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
	27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35
};

static void copy_zz_to_raster(uint8_t *out, const uint8_t *zz, int sz)
{
	const uint8_t *scan = (sz == 16) ? scan_4x4 : scan_8x8;
	for (int j = 0; j < sz; j++)
		out[scan[j]] = zz[j];
}

static void read_scaling_list(struct br *b, uint8_t *out, int sz,
			      const uint8_t *def_zz)
{
	const uint8_t *scan = (sz == 16) ? scan_4x4 : scan_8x8;
	int last = 8, next = 8;
	for (int j = 0; j < sz; j++) {
		if (next != 0)
			next = (last + br_se(b) + 256) % 256;
		if (j == 0 && next == 0) {
			copy_zz_to_raster(out, def_zz, sz);
			return;
		}
		uint8_t val = (uint8_t)(next == 0 ? last : next);
		out[scan[j]] = val;
		last = val;
	}
}

static int parse_sps(const uint8_t *nal, size_t len, struct h264_sps *s)
{
	uint8_t clean[512];
	size_t cl = remove_epb(nal, len, clean, NULL, sizeof(clean));
	struct br b = { clean, cl, 0 };
	memset(s, 0, sizeof(*s));
	s->chroma_format_idc = 1;
	memset(s->scaling_4x4, 16, sizeof(s->scaling_4x4));
	memset(s->scaling_8x8, 16, sizeof(s->scaling_8x8));
	s->profile_idc = (int)br_u(&b, 8);
	(void)br_u(&b, 8); /* constraint flags */
	s->level_idc = (int)br_u(&b, 8);
	s->sps_id = (int)br_ue(&b) & 31;
	if (s->profile_idc == 100 || s->profile_idc == 110 ||
	    s->profile_idc == 122 || s->profile_idc == 244 ||
	    s->profile_idc == 44  || s->profile_idc == 83  ||
	    s->profile_idc == 86  || s->profile_idc == 118 ||
	    s->profile_idc == 128) {
		s->chroma_format_idc = (int)br_ue(&b);
		if (s->chroma_format_idc == 3) (void)br_u(&b, 1);
		(void)br_ue(&b); /* bit_depth_luma_minus8 */
		(void)br_ue(&b); /* bit_depth_chroma_minus8 */
		(void)br_u(&b, 1); /* qpprime_y_zero_transform_bypass */
		if (br_u(&b, 1)) { /* seq_scaling_matrix_present_flag */
			int n = (s->chroma_format_idc != 3) ? 8 : 12;
			s->seq_scaling_matrix_present = 1;
			for (int i = 0; i < n; i++) {
				if (br_u(&b, 1)) {
					if (i < 6) {
						read_scaling_list(&b, s->scaling_4x4[i], 16,
								  i < 3 ? default_4x4_intra_zz : default_4x4_inter_zz);
					} else if (i < 8) {
						read_scaling_list(&b, s->scaling_8x8[i - 6], 64,
								  i == 6 ? default_8x8_intra_zz : default_8x8_inter_zz);
					} else {
						uint8_t dummy[64];
						read_scaling_list(&b, dummy, 64, default_8x8_intra_zz);
					}
				} else {
					if (i == 0) copy_zz_to_raster(s->scaling_4x4[0], default_4x4_intra_zz, 16);
					else if (i == 3) copy_zz_to_raster(s->scaling_4x4[3], default_4x4_inter_zz, 16);
					else if (i < 6) memcpy(s->scaling_4x4[i], s->scaling_4x4[i - 1], 16);
					else if (i == 6) copy_zz_to_raster(s->scaling_8x8[0], default_8x8_intra_zz, 64);
					else if (i == 7) copy_zz_to_raster(s->scaling_8x8[1], default_8x8_inter_zz, 64);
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
		s->offset_for_non_ref_pic = br_se(&b);
		s->offset_for_top_to_bottom_field = br_se(&b);
		uint32_t n = br_ue(&b);
		s->num_ref_frames_in_poc_cycle = (n < 256) ? (int)n : 255;
		for (uint32_t i = 0; i < n; i++) {
			int32_t off = br_se(&b);
			if (i < 256) s->offset_for_ref_frame[i] = off;
		}
	}
	s->max_num_ref_frames = (int)br_ue(&b);
	(void)br_u(&b, 1); /* gaps_in_frame_num_value_allowed */
	s->pic_width_in_mbs = (int)br_ue(&b) + 1;
	s->pic_height_in_map_units = (int)br_ue(&b) + 1;
	s->frame_mbs_only = (int)br_u(&b, 1);
	if (!s->frame_mbs_only)
		s->mb_adaptive_frame_field = (int)br_u(&b, 1);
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

static int parse_pps(const uint8_t *nal, size_t len, const struct h264_sps sps_tbl[32],
		     struct h264_pps *p)
{
	uint8_t clean[512];
	size_t cl = remove_epb(nal, len, clean, NULL, sizeof(clean));
	struct br b = { clean, cl, 0 };
	memset(p, 0, sizeof(*p));
	p->pps_id = (int)br_ue(&b) & 255;
	p->sps_id = (int)br_ue(&b) & 31;
	const struct h264_sps *sps = &sps_tbl[p->sps_id];
	if (!sps->valid) return -1;
	p->entropy_coding_mode = (int)br_u(&b, 1);
	p->bottom_field_pic_order_present = (int)br_u(&b, 1);
	uint32_t nsg = br_ue(&b); /* num_slice_groups_minus1 */
	if (nsg > 0) {
		uint32_t sg_type = br_ue(&b);
		if (sg_type == 0) {
			for (uint32_t i = 0; i <= nsg; i++) (void)br_ue(&b);
		} else if (sg_type == 2) {
			for (uint32_t i = 0; i < nsg; i++) { (void)br_ue(&b); (void)br_ue(&b); }
		} else if (sg_type >= 3 && sg_type <= 5) {
			(void)br_u(&b, 1); (void)br_ue(&b);
		} else if (sg_type == 6) {
			uint32_t psz = br_ue(&b) + 1;
			int bits = 1;
			while ((1u << bits) <= nsg) bits++;
			for (uint32_t i = 0; i < psz; i++) (void)br_u(&b, bits);
		}
	}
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
	if (more_rbsp_data(&b)) {
		p->transform_8x8_mode = (int)br_u(&b, 1);
		if (br_u(&b, 1)) {
			int n = 6 + (p->transform_8x8_mode ? (sps->chroma_format_idc != 3 ? 2 : 6) : 0);
			p->pic_scaling_matrix_present = 1;
			for (int i = 0; i < n; i++) {
				if (br_u(&b, 1)) {
					if (i < 6) {
						read_scaling_list(&b, p->scaling_4x4[i], 16,
								  i < 3 ? default_4x4_intra_zz : default_4x4_inter_zz);
					} else if (i < 8) {
						read_scaling_list(&b, p->scaling_8x8[i - 6], 64,
								  i == 6 ? default_8x8_intra_zz : default_8x8_inter_zz);
					} else {
						uint8_t dummy[64];
						read_scaling_list(&b, dummy, 64, default_8x8_intra_zz);
					}
				} else if (!sps->seq_scaling_matrix_present) {
					if (i == 0) copy_zz_to_raster(p->scaling_4x4[0], default_4x4_intra_zz, 16);
					else if (i == 3) copy_zz_to_raster(p->scaling_4x4[3], default_4x4_inter_zz, 16);
					else if (i < 6) memcpy(p->scaling_4x4[i], p->scaling_4x4[i - 1], 16);
					else if (i == 6) copy_zz_to_raster(p->scaling_8x8[0], default_8x8_intra_zz, 64);
					else if (i == 7) copy_zz_to_raster(p->scaling_8x8[1], default_8x8_inter_zz, 64);
				} else {
					/* Fallback rule B: inherit i=0,3,6,7 from SPS, others from i-1 */
					if (i == 0) memcpy(p->scaling_4x4[0], sps->scaling_4x4[0], 16);
					else if (i == 3) memcpy(p->scaling_4x4[3], sps->scaling_4x4[3], 16);
					else if (i < 6) memcpy(p->scaling_4x4[i], p->scaling_4x4[i - 1], 16);
					else if (i == 6) memcpy(p->scaling_8x8[0], sps->scaling_8x8[0], 64);
					else if (i == 7) memcpy(p->scaling_8x8[1], sps->scaling_8x8[1], 64);
				}
			}
		}
		p->second_chroma_qp_index_offset = br_se(&b);
	}
	p->valid = 1;
	return 0;
}

static void parse_pred_weight_table(struct br *b, int chroma_fmt, int st5,
				    int l0_m1, int l1_m1, struct pred_wt *wt)
{
	memset(wt, 0, sizeof(*wt));
	wt->luma_log2_denom = (uint16_t)br_ue(b);
	if (chroma_fmt != 0)
		wt->chroma_log2_denom = (uint16_t)br_ue(b);
	int16_t def_luma = (int16_t)(1 << wt->luma_log2_denom);
	int16_t def_chroma = (int16_t)(1 << wt->chroma_log2_denom);

	for (int list = 0; list < 2; list++) {
		for (int i = 0; i < 16; i++) {
			wt->luma_w[list][i] = def_luma;
			wt->luma_o[list][i] = 0;
			wt->chroma_w[list][i][0] = def_chroma;
			wt->chroma_w[list][i][1] = def_chroma;
			wt->chroma_o[list][i][0] = 0;
			wt->chroma_o[list][i][1] = 0;
		}
	}

	int nlists = (st5 == 1) ? 2 : 1;
	for (int list = 0; list < nlists; list++) {
		int cnt = (list == 0 ? l0_m1 : l1_m1) + 1;
		for (int i = 0; i < cnt; i++) {
			if (br_u(b, 1)) {
				int16_t w = (int16_t)br_se(b);
				int16_t o = (int16_t)br_se(b);
				if (i < 16) { wt->luma_w[list][i] = w; wt->luma_o[list][i] = o; }
			}
			if (chroma_fmt != 0 && br_u(b, 1)) {
				for (int c = 0; c < 2; c++) {
					int16_t w = (int16_t)br_se(b);
					int16_t o = (int16_t)br_se(b);
					if (i < 16) { wt->chroma_w[list][i][c] = w; wt->chroma_o[list][i][c] = o; }
				}
			}
		}
	}
}

static int parse_slice_hdr(const uint8_t *bs, const struct nal_unit *nu,
			   const struct h264_sps sps_tbl[32],
			   const struct h264_pps pps_tbl[256],
			   struct h264_slice *sl)
{
	const uint8_t *nal = bs + nu->off;
	uint8_t clean[512];
	size_t raw_off[512];
	size_t cl = remove_epb(nal, nu->len, clean, raw_off, sizeof(clean));
	struct br b = { clean, cl, 0 };

	memset(sl, 0, sizeof(*sl));
	sl->nal_off = nu->off;
	sl->nal_len = nu->len;
	sl->nal_type = nu->nal_type;
	sl->nal_ref_idc = nu->nal_ref_idc;

	sl->first_mb_in_slice = (int)br_ue(&b);
	sl->slice_type = (int)br_ue(&b);
	sl->st5 = sl->slice_type % 5;
	sl->pps_id = (int)br_ue(&b) & 255;

	const struct h264_pps *pps = &pps_tbl[sl->pps_id];
	if (!pps->valid) return -1;
	const struct h264_sps *sps = &sps_tbl[pps->sps_id];
	if (!sps->valid) return -1;

	sl->frame_num = (int)br_u(&b, sps->log2_max_frame_num);
	if (!sps->frame_mbs_only) {
		if (br_u(&b, 1)) /* field_pic_flag */
			(void)br_u(&b, 1); /* bottom_field_flag */
	}
	if (nu->nal_type == 5)
		sl->idr_pic_id = (int)br_ue(&b);

	if (sps->poc_type == 0) {
		sl->poc_lsb = (int)br_u(&b, sps->log2_max_poc_lsb);
		if (pps->bottom_field_pic_order_present)
			sl->delta_poc[0] = br_se(&b);
	} else if (sps->poc_type == 1 && !sps->delta_pic_order_always_zero) {
		sl->delta_poc[0] = br_se(&b);
		if (pps->bottom_field_pic_order_present)
			sl->delta_poc[1] = br_se(&b);
	}
	if (pps->redundant_pic_cnt_present)
		(void)br_ue(&b);

	if (sl->st5 == 1)
		sl->direct_spatial = (int)br_u(&b, 1);

	sl->num_ref_l0_m1 = (sl->st5 == 0 || sl->st5 == 1 || sl->st5 == 3)
			    ? pps->num_ref_idx_l0_default_m1 : 0;
	sl->num_ref_l1_m1 = (sl->st5 == 1) ? pps->num_ref_idx_l1_default_m1 : 0;

	if (sl->st5 == 0 || sl->st5 == 1 || sl->st5 == 3) {
		if (br_u(&b, 1)) { /* num_ref_idx_active_override_flag */
			sl->num_ref_l0_m1 = (int)br_ue(&b);
			if (sl->st5 == 1)
				sl->num_ref_l1_m1 = (int)br_ue(&b);
		}
	}

	/* ref_pic_list_modification */
	if (sl->st5 != 2 && sl->st5 != 4) {
		if (br_u(&b, 1)) {
			while (b.p < b.len * 8) {
				uint32_t idc = br_ue(&b);
				if (idc == 3) break;
				uint32_t val = br_ue(&b);
				if (sl->nrplm_l0 < MAX_RPLM) {
					sl->rplm_l0[sl->nrplm_l0].idc = (uint8_t)idc;
					sl->rplm_l0[sl->nrplm_l0].val = val;
					sl->nrplm_l0++;
				}
			}
		}
	}
	if (sl->st5 == 1) {
		if (br_u(&b, 1)) {
			while (b.p < b.len * 8) {
				uint32_t idc = br_ue(&b);
				if (idc == 3) break;
				uint32_t val = br_ue(&b);
				if (sl->nrplm_l1 < MAX_RPLM) {
					sl->rplm_l1[sl->nrplm_l1].idc = (uint8_t)idc;
					sl->rplm_l1[sl->nrplm_l1].val = val;
					sl->nrplm_l1++;
				}
			}
		}
	}

	/* pred_weight_table */
	if ((pps->weighted_pred_flag && (sl->st5 == 0 || sl->st5 == 3)) ||
	    (pps->weighted_bipred_idc == 1 && sl->st5 == 1)) {
		sl->has_wt = 1;
		parse_pred_weight_table(&b, sps->chroma_format_idc, sl->st5,
					sl->num_ref_l0_m1, sl->num_ref_l1_m1, &sl->wt);
	}

	/* dec_ref_pic_marking */
	if (nu->nal_ref_idc != 0) {
		if (nu->nal_type == 5) {
			sl->no_output_of_prior_pics = (int)br_u(&b, 1);
			sl->long_term_ref_flag = (int)br_u(&b, 1);
		} else {
			sl->adaptive_marking = (int)br_u(&b, 1);
			if (sl->adaptive_marking) {
				while (b.p < b.len * 8) {
					uint32_t op = br_ue(&b);
					if (op == 0) break;
					uint32_t a1 = 0, a2 = 0;
					if (op == 1 || op == 3) a1 = br_ue(&b);
					if (op == 2) a1 = br_ue(&b);
					if (op == 3) a2 = br_ue(&b);
					if (op == 4 || op == 6) a1 = br_ue(&b);
					if (sl->nmmco < MAX_MMCO) {
						sl->mmco[sl->nmmco].op = (uint8_t)op;
						sl->mmco[sl->nmmco].arg1 = a1;
						sl->mmco[sl->nmmco].arg2 = a2;
						sl->nmmco++;
					}
				}
			}
		}
	}

	if (pps->entropy_coding_mode && sl->st5 != 2 && sl->st5 != 4)
		sl->cabac_init_idc = (int)br_ue(&b);

	sl->qp = pps->pic_init_qp + br_se(&b);
	if (sl->st5 == 3 || sl->st5 == 4) {
		if (sl->st5 == 3) (void)br_u(&b, 1);
		(void)br_se(&b);
	}

	if (pps->deblk_filter_ctrl_present) {
		sl->deblk_idc = (int)br_ue(&b);
		if (sl->deblk_idc != 1) {
			sl->alpha_c0_div2 = br_se(&b);
			sl->beta_div2 = br_se(&b);
		}
	}

	size_t clean_byte = b.p >> 3;
	int bit_in_byte = (int)(b.p & 7);
	size_t raw_byte = (clean_byte < cl) ? raw_off[clean_byte] : nu->len;
	sl->raw_data_byte = raw_byte;
	sl->raw_data_bit = bit_in_byte;
	sl->raw_hdr_bits = (int)b.p;
	return 0;
}

/* ---- 17-slot H.264 DPB engine ---- */
struct dpb_slot {
	int in_use;
	int is_ref;           /* 0=unused, 1=short-term, 2=long-term */
	int needs_output;
	int frame_num;
	int frame_num_wrap;
	int pic_num;
	int long_term_frame_idx;
	int32_t poc;
	uint32_t fb_phys;
	uint8_t *fb_virt;
	uint32_t mv_phys;
};

struct dpb_state {
	struct dpb_slot slot[MAX_DPB];
	int cap;              /* usable slots (<= MAX_DPB) */
	int max_lt_idx;       /* -1 = no long-term frames allowed */
	int32_t prev_poc_msb;
	int32_t prev_poc_lsb;
	int prev_frame_num;
	int32_t prev_frame_num_offset;
};

static int32_t compute_poc(struct dpb_state *d, const struct h264_sps *sps,
			   const struct h264_slice *sl)
{
	int is_idr = (sl->nal_type == 5);
	int max_fn = 1 << sps->log2_max_frame_num;
	if (sps->poc_type == 0) {
		int32_t max_poc_lsb = 1 << sps->log2_max_poc_lsb;
		int32_t poc_msb;
		if (is_idr) {
			d->prev_poc_msb = 0;
			d->prev_poc_lsb = 0;
			poc_msb = 0;
		} else {
			if (sl->poc_lsb < d->prev_poc_lsb &&
			    (d->prev_poc_lsb - sl->poc_lsb) >= (max_poc_lsb / 2))
				poc_msb = d->prev_poc_msb + max_poc_lsb;
			else if (sl->poc_lsb > d->prev_poc_lsb &&
				 (sl->poc_lsb - d->prev_poc_lsb) > (max_poc_lsb / 2))
				poc_msb = d->prev_poc_msb - max_poc_lsb;
			else
				poc_msb = d->prev_poc_msb;
		}
		int32_t poc = poc_msb + sl->poc_lsb;
		if (sl->nal_ref_idc != 0) {
			d->prev_poc_msb = poc_msb;
			d->prev_poc_lsb = sl->poc_lsb;
		}
		return poc;
	} else if (sps->poc_type == 1) {
		int32_t fn_off = is_idr ? 0 :
			((d->prev_frame_num > sl->frame_num) ? d->prev_frame_num_offset + max_fn : d->prev_frame_num_offset);
		int32_t abs_fn = (sps->num_ref_frames_in_poc_cycle != 0) ? (fn_off + sl->frame_num) : 0;
		if (sl->nal_ref_idc == 0 && abs_fn > 0) abs_fn--;
		int32_t expected = 0;
		if (abs_fn > 0 && sps->num_ref_frames_in_poc_cycle > 0) {
			int32_t exp_cycle = 0;
			for (int i = 0; i < sps->num_ref_frames_in_poc_cycle; i++)
				exp_cycle += sps->offset_for_ref_frame[i];
			int32_t cycles = (abs_fn - 1) / sps->num_ref_frames_in_poc_cycle;
			int32_t rem = (abs_fn - 1) % sps->num_ref_frames_in_poc_cycle;
			expected = cycles * exp_cycle;
			for (int i = 0; i <= rem; i++)
				expected += sps->offset_for_ref_frame[i];
		}
		if (sl->nal_ref_idc == 0)
			expected += sps->offset_for_non_ref_pic;
		d->prev_frame_num = sl->frame_num;
		d->prev_frame_num_offset = fn_off;
		return expected + sl->delta_poc[0];
	} else {
		int32_t fn_off = is_idr ? 0 :
			((d->prev_frame_num > sl->frame_num) ? d->prev_frame_num_offset + max_fn : d->prev_frame_num_offset);
		int32_t poc = is_idr ? 0 :
			((sl->nal_ref_idc == 0) ? (2 * (fn_off + sl->frame_num) - 1) : (2 * (fn_off + sl->frame_num)));
		d->prev_frame_num = sl->frame_num;
		d->prev_frame_num_offset = fn_off;
		return poc;
	}
}

static void dpb_update_pic_nums(struct dpb_state *d, const struct h264_sps *sps, int cur_fn)
{
	int max_fn = 1 << sps->log2_max_frame_num;
	for (int s = 0; s < d->cap; s++) {
		if (!d->slot[s].in_use || d->slot[s].is_ref != 1) continue;
		int fnw = (d->slot[s].frame_num > cur_fn) ? (d->slot[s].frame_num - max_fn) : d->slot[s].frame_num;
		d->slot[s].frame_num_wrap = fnw;
		d->slot[s].pic_num = fnw;
	}
}

static void build_ref_lists(const struct dpb_state *d, const struct h264_sps *sps,
			    const struct h264_slice *sl, int cur_slot, int32_t cur_poc,
			    int ref_l0[16], int ref_l1[16])
{
	int n0 = 0, n1 = 0;
	for (int i = 0; i < 16; i++) { ref_l0[i] = 0; ref_l1[i] = 0; }
	if (sl->st5 == 2 || sl->st5 == 4) return;

	if (sl->st5 == 0 || sl->st5 == 3) {
		/* P-slice: short-term descending pic_num, then long-term ascending lt_idx */
		int st[MAX_DPB], nst = 0, lt[MAX_DPB], nlt = 0;
		for (int s = 0; s < d->cap; s++) {
			if (s == cur_slot || !d->slot[s].in_use) continue;
			if (d->slot[s].is_ref == 1) st[nst++] = s;
			else if (d->slot[s].is_ref == 2) lt[nlt++] = s;
		}
		for (int i = 0; i < nst; i++)
			for (int j = i + 1; j < nst; j++)
				if (d->slot[st[j]].pic_num > d->slot[st[i]].pic_num) {
					int t = st[i]; st[i] = st[j]; st[j] = t;
				}
		for (int i = 0; i < nlt; i++)
			for (int j = i + 1; j < nlt; j++)
				if (d->slot[lt[j]].long_term_frame_idx < d->slot[lt[i]].long_term_frame_idx) {
					int t = lt[i]; lt[i] = lt[j]; lt[j] = t;
				}
		for (int i = 0; i < nst && n0 < 16; i++) ref_l0[n0++] = st[i];
		for (int i = 0; i < nlt && n0 < 16; i++) ref_l0[n0++] = lt[i];
	} else {
		/* B-slice: L0 = past desc + future asc + LT; L1 = future asc + past desc + LT */
		int past[MAX_DPB], np = 0, fut[MAX_DPB], nf = 0, lt[MAX_DPB], nlt = 0;
		for (int s = 0; s < d->cap; s++) {
			if (s == cur_slot || !d->slot[s].in_use) continue;
			if (d->slot[s].is_ref == 1) {
				if (d->slot[s].poc <= cur_poc) past[np++] = s;
				else fut[nf++] = s;
			} else if (d->slot[s].is_ref == 2) {
				lt[nlt++] = s;
			}
		}
		for (int i = 0; i < np; i++)
			for (int j = i + 1; j < np; j++)
				if (d->slot[past[j]].poc > d->slot[past[i]].poc) {
					int t = past[i]; past[i] = past[j]; past[j] = t;
				}
		for (int i = 0; i < nf; i++)
			for (int j = i + 1; j < nf; j++)
				if (d->slot[fut[j]].poc < d->slot[fut[i]].poc) {
					int t = fut[i]; fut[i] = fut[j]; fut[j] = t;
				}
		for (int i = 0; i < nlt; i++)
			for (int j = i + 1; j < nlt; j++)
				if (d->slot[lt[j]].long_term_frame_idx < d->slot[lt[i]].long_term_frame_idx) {
					int t = lt[i]; lt[i] = lt[j]; lt[j] = t;
				}
		for (int i = 0; i < np && n0 < 16; i++) ref_l0[n0++] = past[i];
		for (int i = 0; i < nf && n0 < 16; i++) ref_l0[n0++] = fut[i];
		for (int i = 0; i < nlt && n0 < 16; i++) ref_l0[n0++] = lt[i];

		for (int i = 0; i < nf && n1 < 16; i++) ref_l1[n1++] = fut[i];
		for (int i = 0; i < np && n1 < 16; i++) ref_l1[n1++] = past[i];
		for (int i = 0; i < nlt && n1 < 16; i++) ref_l1[n1++] = lt[i];

		/* Clause 8.2.4.2.3: if L1 == L0 and >1 entries, swap L1[0] and L1[1] */
		if (n1 > 1 && n1 == n0) {
			int same = 1;
			for (int i = 0; i < n1; i++)
				if (ref_l1[i] != ref_l0[i]) { same = 0; break; }
			if (same) {
				int t = ref_l1[0]; ref_l1[0] = ref_l1[1]; ref_l1[1] = t;
			}
		}
	}

	/* Apply ref_pic_list_modification (Clause 8.2.4.3.1) */
	int max_fn = 1 << sps->log2_max_frame_num;
	for (int list = 0; list < (sl->st5 == 1 ? 2 : 1); list++) {
		int ncmd = (list == 0) ? sl->nrplm_l0 : sl->nrplm_l1;
		const struct rplm_cmd *cmds = (list == 0) ? sl->rplm_l0 : sl->rplm_l1;
		int *rlist = (list == 0) ? ref_l0 : ref_l1;
		int active = ((list == 0) ? sl->num_ref_l0_m1 : sl->num_ref_l1_m1) + 1;
		if (active > 16) active = 16;
		int pic_num_pred = sl->frame_num;
		for (int c = 0; c < ncmd && c < active; c++) {
			int target = -1;
			if (cmds[c].idc == 0 || cmds[c].idc == 1) {
				int diff = (int)cmds[c].val + 1;
				int pn_no_wrap = (cmds[c].idc == 0) ? (pic_num_pred - diff) : (pic_num_pred + diff);
				if (pn_no_wrap < 0) pn_no_wrap += max_fn;
				else if (pn_no_wrap >= max_fn) pn_no_wrap -= max_fn;
				pic_num_pred = pn_no_wrap;
				int target_pn = (pn_no_wrap > sl->frame_num) ? (pn_no_wrap - max_fn) : pn_no_wrap;
				for (int s = 0; s < d->cap; s++) {
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 1 && d->slot[s].pic_num == target_pn) {
						target = s;
						break;
					}
				}
			} else if (cmds[c].idc == 2) {
				int lt_pn = (int)cmds[c].val;
				for (int s = 0; s < d->cap; s++) {
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 2 && d->slot[s].long_term_frame_idx == lt_pn) {
						target = s;
						break;
					}
				}
			}
			if (target >= 0) {
				int tmp[17];
				for (int i = 0; i < 16; i++) tmp[i] = rlist[i];
				rlist[c] = target;
				int dst = c + 1;
				for (int i = c; i < active && dst < 16; i++) {
					if (tmp[i] != target)
						rlist[dst++] = tmp[i];
				}
			}
		}
	}
}

static void dpb_mark_picture(struct dpb_state *d, const struct h264_sps *sps,
			     const struct h264_slice *sl, int cur_slot)
{
	if (sl->nal_ref_idc == 0) {
		d->slot[cur_slot].is_ref = 0;
		return;
	}
	if (sl->nal_type == 5) {
		for (int s = 0; s < d->cap; s++) {
			if (s != cur_slot) d->slot[s].is_ref = 0;
		}
		if (sl->long_term_ref_flag) {
			d->slot[cur_slot].is_ref = 2;
			d->slot[cur_slot].long_term_frame_idx = 0;
			d->max_lt_idx = 0;
		} else {
			d->slot[cur_slot].is_ref = 1;
			d->max_lt_idx = -1;
		}
		return;
	}

	int cur_marked_lt = 0;
	if (sl->adaptive_marking) {
		for (int i = 0; i < sl->nmmco; i++) {
			uint8_t op = sl->mmco[i].op;
			if (op == 1) {
				int pn = sl->frame_num - ((int)sl->mmco[i].arg1 + 1);
				for (int s = 0; s < d->cap; s++)
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 1 && d->slot[s].pic_num == pn)
						d->slot[s].is_ref = 0;
			} else if (op == 2) {
				int ltpn = (int)sl->mmco[i].arg1;
				for (int s = 0; s < d->cap; s++)
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 2 && d->slot[s].long_term_frame_idx == ltpn)
						d->slot[s].is_ref = 0;
			} else if (op == 3) {
				int pn = sl->frame_num - ((int)sl->mmco[i].arg1 + 1);
				int lt_idx = (int)sl->mmco[i].arg2;
				for (int s = 0; s < d->cap; s++)
					if (d->slot[s].in_use && d->slot[s].is_ref == 2 &&
					    d->slot[s].long_term_frame_idx == lt_idx)
						d->slot[s].is_ref = 0;
				for (int s = 0; s < d->cap; s++)
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 1 && d->slot[s].pic_num == pn) {
						d->slot[s].is_ref = 2;
						d->slot[s].long_term_frame_idx = lt_idx;
					}
			} else if (op == 4) {
				d->max_lt_idx = (int)sl->mmco[i].arg1 - 1;
				for (int s = 0; s < d->cap; s++)
					if (d->slot[s].in_use && d->slot[s].is_ref == 2 &&
					    d->slot[s].long_term_frame_idx > d->max_lt_idx)
						d->slot[s].is_ref = 0;
			} else if (op == 5) {
				for (int s = 0; s < d->cap; s++)
					if (s != cur_slot) d->slot[s].is_ref = 0;
				d->max_lt_idx = -1;
				d->prev_poc_msb = 0;
				d->prev_poc_lsb = 0;
				d->slot[cur_slot].frame_num = 0;
				d->slot[cur_slot].poc = 0;
			} else if (op == 6) {
				int lt_idx = (int)sl->mmco[i].arg1;
				for (int s = 0; s < d->cap; s++)
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 2 && d->slot[s].long_term_frame_idx == lt_idx)
						d->slot[s].is_ref = 0;
				d->slot[cur_slot].is_ref = 2;
				d->slot[cur_slot].long_term_frame_idx = lt_idx;
				cur_marked_lt = 1;
			}
		}
	} else {
		/* Sliding window: if refs >= max_num_ref_frames, unmark oldest short-term ref */
		int max_ref = sps->max_num_ref_frames > 0 ? sps->max_num_ref_frames : 1;
		int nref = 0;
		for (int s = 0; s < d->cap; s++)
			if (s != cur_slot && d->slot[s].in_use && d->slot[s].is_ref)
				nref++;
		while (nref >= max_ref) {
			int oldest = -1;
			for (int s = 0; s < d->cap; s++) {
				if (s != cur_slot && d->slot[s].in_use && d->slot[s].is_ref == 1) {
					if (oldest < 0 || d->slot[s].frame_num_wrap < d->slot[oldest].frame_num_wrap)
						oldest = s;
				}
			}
			if (oldest < 0) break;
			d->slot[oldest].is_ref = 0;
			nref--;
		}
	}

	if (!cur_marked_lt)
		d->slot[cur_slot].is_ref = 1;

	/* Free any slots that are neither referenced nor pending output */
	for (int s = 0; s < d->cap; s++) {
		if (d->slot[s].in_use && !d->slot[s].is_ref && !d->slot[s].needs_output)
			d->slot[s].in_use = 0;
	}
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
	if (disp->fd < 0 || !disp->flip_pending) return;
	struct pollfd pfd = { .fd = disp->fd, .events = POLLIN };
	if (poll(&pfd, 1, 100) > 0 && (pfd.revents & POLLIN)) {
		uint8_t ev[64];
		if (read(disp->fd, ev, sizeof(ev)) < 0) {}
	}
	disp->flip_pending = 0;
}

static void kms_present(struct drm_disp *disp)
{
	if (disp->fd < 0) return;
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

/* Untile STE interlaced 8x16 YUV420MB (vid_w x vid_h) into linear Y, U, V */
static void untile_yuv420mb(const uint8_t *src, int vid_w, int vid_h,
			    uint8_t *y_lin, uint8_t *u_lin, uint8_t *v_lin)
{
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
}

static void dump_cropped_yuv420p(int fd, const uint8_t *src, int vid_w, int vid_h,
				 int cl, int ct, int cw, int ch)
{
	static uint8_t *y_lin = NULL, *u_lin = NULL, *v_lin = NULL;
	static int bw = 0, bh = 0;
	if (vid_w != bw || vid_h != bh) {
		free(y_lin); free(u_lin); free(v_lin);
		y_lin = malloc((size_t)vid_w * vid_h);
		u_lin = malloc((size_t)(vid_w / 2) * (vid_h / 2));
		v_lin = malloc((size_t)(vid_w / 2) * (vid_h / 2));
		bw = vid_w; bh = vid_h;
	}
	untile_yuv420mb(src, vid_w, vid_h, y_lin, u_lin, v_lin);
	for (int y = 0; y < ch; y++)
		if (write(fd, y_lin + (ct + y) * vid_w + cl, (size_t)cw) < 0) break;
	for (int y = 0; y < ch / 2; y++)
		if (write(fd, u_lin + (ct / 2 + y) * (vid_w / 2) + cl / 2, (size_t)(cw / 2)) < 0) break;
	for (int y = 0; y < ch / 2; y++)
		if (write(fd, v_lin + (ct / 2 + y) * (vid_w / 2) + cl / 2, (size_t)(cw / 2)) < 0) break;
}

static void blit_yuv420mb_to_kms(const uint8_t *src, int vid_w, int vid_h,
				 int cl, int ct, int cw, int ch, struct drm_disp *disp)
{
	static uint32_t *rgb_buf = NULL;
	static uint8_t *y_lin = NULL, *u_lin = NULL, *v_lin = NULL;
	static int buf_w = 0, buf_h = 0;

	if (vid_w != buf_w || vid_h != buf_h) {
		free(rgb_buf); free(y_lin); free(u_lin); free(v_lin);
		rgb_buf = malloc((size_t)vid_w * vid_h * sizeof(uint32_t));
		y_lin = malloc((size_t)vid_w * vid_h);
		u_lin = malloc((size_t)(vid_w / 2) * (vid_h / 2));
		v_lin = malloc((size_t)(vid_w / 2) * (vid_h / 2));
		buf_w = vid_w; buf_h = vid_h;
	}

	untile_yuv420mb(src, vid_w, vid_h, y_lin, u_lin, v_lin);

	for (int y = ct; y < ct + ch; y++) {
		int cy = (y >> 1) * (vid_w / 2);
		for (int x = cl; x < cl + cw; x++) {
			int Y = (int)y_lin[y * vid_w + x] - 16;
			int U = (int)u_lin[cy + (x >> 1)] - 128;
			int V = (int)v_lin[cy + (x >> 1)] - 128;
			int c = (298 * Y + 128) >> 8;
			uint8_t R = clamp_u8(c + ((409 * V) >> 8));
			uint8_t G = clamp_u8(c - ((100 * U + 208 * V) >> 8));
			uint8_t B = clamp_u8(c + ((516 * U) >> 8));
			rgb_buf[(y - ct) * cw + (x - cl)] = ((uint32_t)R << 16) | ((uint32_t)G << 8) | B;
		}
	}

	uint32_t stride_px = disp->pitch / 4;
	uint32_t out_w = disp->w;
	uint32_t out_h = (out_w * (uint32_t)ch) / (uint32_t)cw;
	if (out_h > disp->h) out_h = disp->h;
	uint32_t y_off = (disp->h - out_h) / 2;

	for (uint32_t dy = 0; dy < out_h; dy++) {
		uint32_t sy = (dy * (uint32_t)ch) / out_h;
		uint32_t *dst = disp->map[disp->back] + (y_off + dy) * stride_px;
		const uint32_t *srow = rgb_buf + sy * (uint32_t)cw;
		for (uint32_t dx = 0; dx < out_w; dx++)
			dst[dx] = srow[(dx * (uint32_t)cw) / out_w];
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

static int b2r2_init(struct b2r2_ctx *b, int in_w, int in_h, int disp_ar_w, int disp_ar_h,
		     struct drm_disp *disp, int want_zc)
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

	int out_w = disp_w & ~15;
	int out_h = (out_w * disp_ar_h) / disp_ar_w;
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
	req.count = want_zc ? B2R2_MAX_IN_BUFS : 1;
	req.type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	req.memory = V4L2_MEMORY_MMAP;
	if (ioctl(b->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 1) {
		perror("B2R2 REQBUFS OUTPUT");
		b2r2_close(b);
		return -1;
	}
	b->in_count = (int)(req.count < B2R2_MAX_IN_BUFS ? req.count : B2R2_MAX_IN_BUFS);
	struct v4l2_buffer buf = {0};
	int all_zc = want_zc && (b->in_count >= B2R2_MAX_IN_BUFS);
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
		if (ioctl(b->fd, VIDIOC_REQBUFS, &req) == 0 && req.count >= 2)
			b->dmabuf_cap = 1;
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

struct access_unit {
	int first_nal;
	int nslices;
	int pps_id;
	struct h264_slice slices[MAX_SLICES];
};

static int is_new_pic(const struct h264_slice *a, const struct h264_slice *b,
		      const struct h264_sps *sps)
{
	if (b->first_mb_in_slice == 0) return 1;
	if (a->frame_num != b->frame_num) return 1;
	if (a->pps_id != b->pps_id) return 1;
	if ((a->nal_ref_idc == 0) != (b->nal_ref_idc == 0)) return 1;
	if ((a->nal_type == 5) != (b->nal_type == 5)) return 1;
	if (a->nal_type == 5 && a->idr_pic_id != b->idr_pic_id) return 1;
	if (sps->poc_type == 0 && (a->poc_lsb != b->poc_lsb || a->delta_poc[0] != b->delta_poc[0]))
		return 1;
	if (sps->poc_type == 1 && (a->delta_poc[0] != b->delta_poc[0] || a->delta_poc[1] != b->delta_poc[1]))
		return 1;
	return 0;
}

struct out_ctx {
	int use_kms;
	int use_b2r2;
	struct drm_disp *disp;
	struct b2r2_ctx *b2r2;
	int dump_fd;
	int vid_w, vid_h;
	int crop_l, crop_t, crop_w, crop_h;
	uint32_t fb_bytes;
	int disp_cnt;
};

static void present_slot(struct out_ctx *o, struct dpb_state *dpb, int s)
{
	if (o->dump_fd >= 0) {
		dump_cropped_yuv420p(o->dump_fd, dpb->slot[s].fb_virt,
				     o->vid_w, o->vid_h,
				     o->crop_l, o->crop_t, o->crop_w, o->crop_h);
	}
	if (o->use_kms) {
		if (!o->use_b2r2 ||
		    b2r2_blit_to_kms(o->b2r2, s, dpb->slot[s].fb_virt, o->fb_bytes, o->disp) < 0)
			blit_yuv420mb_to_kms(dpb->slot[s].fb_virt, o->vid_w, o->vid_h,
					     o->crop_l, o->crop_t, o->crop_w, o->crop_h, o->disp);
	}
	dpb->slot[s].needs_output = 0;
	if (!dpb->slot[s].is_ref)
		dpb->slot[s].in_use = 0;
	o->disp_cnt++;
}

static int flush_one_lowest_poc(struct out_ctx *o, struct dpb_state *dpb)
{
	int best = -1;
	for (int s = 0; s < dpb->cap; s++) {
		if (dpb->slot[s].in_use && dpb->slot[s].needs_output) {
			if (best < 0 || dpb->slot[s].poc < dpb->slot[best].poc)
				best = s;
		}
	}
	if (best < 0) return 0;
	present_slot(o, dpb, best);
	return 1;
}

static void flush_all_output(struct out_ctx *o, struct dpb_state *dpb)
{
	while (flush_one_lowest_poc(o, dpb))
		;
}

static int count_pending_output(const struct dpb_state *dpb)
{
	int n = 0;
	for (int s = 0; s < dpb->cap; s++)
		if (dpb->slot[s].in_use && dpb->slot[s].needs_output)
			n++;
	return n;
}

static int alloc_dpb_slot(struct out_ctx *o, struct dpb_state *dpb)
{
	for (int s = 0; s < dpb->cap; s++)
		if (!dpb->slot[s].in_use)
			return s;
	/* Flush oldest pending output to reclaim a non-ref slot */
	while (flush_one_lowest_poc(o, dpb)) {
		for (int s = 0; s < dpb->cap; s++)
			if (!dpb->slot[s].in_use)
				return s;
	}
	/* Last resort: evict oldest short-term ref */
	int victim = 0;
	for (int s = 1; s < dpb->cap; s++)
		if (dpb->slot[s].poc < dpb->slot[victim].poc)
			victim = s;
	if (dpb->slot[victim].needs_output)
		present_slot(o, dpb, victim);
	dpb->slot[victim].in_use = 0;
	dpb->slot[victim].is_ref = 0;
	return victim;
}

int main(int argc, char **argv)
{
	const char *h264_path = NULL;
	int max_frames = 0; /* 0 = infinite loop (unless --dump given, then 1 pass) */
	int no_kms = 0;
	const char *dump_path = NULL;

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--no-kms") == 0) {
			no_kms = 1;
		} else if (strcmp(argv[i], "--dump") == 0 && i + 1 < argc) {
			dump_path = argv[++i];
		} else if (!h264_path) {
			h264_path = argv[i];
		} else if (max_frames == 0) {
			max_frames = atoi(argv[i]);
		}
	}
	if (!h264_path) h264_path = "/tmp/test.h264";
	setvbuf(stdout, NULL, _IONBF, 0);

	size_t bs_sz = 0;
	uint8_t *bs = load_file(h264_path, &bs_sz);
	if (!bs) { perror(h264_path); return 1; }
	if (bs_sz + 0x1000 > BS_IN_MAX) {
		fprintf(stderr, "Bitstream %zu bytes exceeds BS_IN_MAX (%u)\n", bs_sz, BS_IN_MAX);
		return 1;
	}

	/* Scan Annex-B start codes dynamically */
	size_t nal_cap = 2048, nnals = 0;
	struct nal_unit *nals = malloc(nal_cap * sizeof(*nals));
	if (!nals) return 1;
	for (size_t i = 0; i + 4 < bs_sz; i++) {
		if (bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 1) {
			if (nnals == nal_cap) {
				nal_cap *= 2;
				nals = realloc(nals, nal_cap * sizeof(*nals));
				if (!nals) return 1;
			}
			nals[nnals].off = i + 3;
			nals[nnals].nal_type = bs[i + 3] & 0x1f;
			nals[nnals].nal_ref_idc = (bs[i + 3] >> 5) & 3;
			nals[nnals].len = 0;
			nnals++;
			i += 2;
		}
	}
	for (size_t f = 0; f < nnals; f++) {
		size_t end = bs_sz;
		if (f + 1 < nnals) {
			size_t nx = nals[f + 1].off - 3;
			while (nx > nals[f].off && bs[nx - 1] == 0) nx--;
			end = nx;
		}
		nals[f].len = end - nals[f].off;
	}

	/* Parse SPS/PPS tables and group VCL slices into Access Units (pictures) */
	struct h264_sps sps_tbl[32];
	struct h264_pps pps_tbl[256];
	memset(sps_tbl, 0, sizeof(sps_tbl));
	memset(pps_tbl, 0, sizeof(pps_tbl));
	int first_sps_id = -1, first_pps_id = -1;

	size_t au_cap = 1024, naus = 0;
	struct access_unit *aus = calloc(au_cap, sizeof(*aus));
	if (!aus) return 1;

	for (size_t f = 0; f < nnals; f++) {
		if (nals[f].nal_type == 7) {
			struct h264_sps tmp;
			if (parse_sps(bs + nals[f].off, nals[f].len, &tmp) == 0) {
				sps_tbl[tmp.sps_id] = tmp;
				if (first_sps_id < 0) first_sps_id = tmp.sps_id;
			}
		} else if (nals[f].nal_type == 8) {
			struct h264_pps tmp;
			if (parse_pps(bs + nals[f].off, nals[f].len, sps_tbl, &tmp) == 0) {
				pps_tbl[tmp.pps_id] = tmp;
				if (first_pps_id < 0) first_pps_id = tmp.pps_id;
			}
		} else if (nals[f].nal_type == 1 || nals[f].nal_type == 5) {
			struct h264_slice sl;
			if (parse_slice_hdr(bs, &nals[f], sps_tbl, pps_tbl, &sl) < 0)
				continue;
			const struct h264_sps *s = &sps_tbl[pps_tbl[sl.pps_id].sps_id];
			if (naus == 0 || is_new_pic(&aus[naus - 1].slices[0], &sl, s)) {
				if (naus == au_cap) {
					au_cap *= 2;
					aus = realloc(aus, au_cap * sizeof(*aus));
					if (!aus) return 1;
				}
				memset(&aus[naus], 0, sizeof(aus[naus]));
				aus[naus].first_nal = (int)f;
				aus[naus].pps_id = sl.pps_id;
				aus[naus].slices[0] = sl;
				aus[naus].nslices = 1;
				naus++;
			} else if (aus[naus - 1].nslices < MAX_SLICES) {
				aus[naus - 1].slices[aus[naus - 1].nslices++] = sl;
			}
		}
	}

	if (first_sps_id < 0 || first_pps_id < 0 || naus == 0) {
		fprintf(stderr, "Missing SPS/PPS/frames (sps=%d pps=%d aus=%zu)\n",
			first_sps_id, first_pps_id, naus);
		return 1;
	}
	if (dump_path && max_frames == 0)
		max_frames = (int)naus;

	const struct h264_sps *sps0 = &sps_tbl[first_sps_id];
	const struct h264_pps *pps0 = &pps_tbl[first_pps_id];
	int mb_w = sps0->pic_width_in_mbs;
	int mb_h = sps0->pic_height_in_map_units * (sps0->frame_mbs_only ? 1 : 2);
	int vid_w = mb_w * 16;
	int vid_h = mb_h * 16;
	int crop_unit_x = (sps0->chroma_format_idc == 1 || sps0->chroma_format_idc == 2) ? 2 : 1;
	int crop_unit_y = ((sps0->chroma_format_idc == 1) ? 2 : 1) * (2 - sps0->frame_mbs_only);
	int crop_l = sps0->crop_left * crop_unit_x;
	int crop_r = sps0->crop_right * crop_unit_x;
	int crop_t = sps0->crop_top * crop_unit_y;
	int crop_b = sps0->crop_bottom * crop_unit_y;
	int crop_w = vid_w - crop_l - crop_r;
	int crop_h = vid_h - crop_t - crop_b;
	if (crop_w <= 0 || crop_h <= 0) { crop_l = crop_t = 0; crop_w = vid_w; crop_h = vid_h; }

	uint32_t fb_bytes = (uint32_t)vid_w * (uint32_t)vid_h * 3u / 2u;
	uint32_t fb_stride = (fb_bytes + 0xffffu) & ~0xffffu;
	/* CupContext MV buffer: mb_w * mb_h * 192 bytes (AllocCupContextArray) */
	uint32_t mv_stride = (((uint32_t)mb_w * (uint32_t)mb_h * 192u) + 0xfffu) & ~0xfffu;
	if (mv_stride < 0x10000u) mv_stride = 0x10000u;
	uint32_t slot_stride = (fb_stride + mv_stride + 0xffffu) & ~0xffffu;

	int dpb_cap = (int)((DMA_SIZE - OFF_DPB) / slot_stride);
	if (dpb_cap > MAX_DPB) dpb_cap = MAX_DPB;
	if (dpb_cap < 2) {
		fprintf(stderr, "Resolution %dx%d exceeds DMA pool (%u bytes)\n",
			vid_w, vid_h, DMA_SIZE - OFF_DPB);
		return 1;
	}
	int max_slices_seen = 1;
	int has_b = 0, has_wt = 0;
	for (size_t i = 0; i < naus; i++) {
		if (aus[i].nslices > max_slices_seen) max_slices_seen = aus[i].nslices;
		if (aus[i].slices[0].st5 == 1) has_b = 1;
		if (aus[i].slices[0].has_wt) has_wt = 1;
	}
	printf("Loaded %s (%zu bytes, %zu frames, max_slices=%d, B=%d, wt=%d)\n",
	       h264_path, bs_sz, naus, max_slices_seen, has_b, has_wt);
	printf("SPS: profile=%d level=%d %dx%d (crop %dx%d) (%dx%d MBs) refs=%d dpb_cap=%d log2fn=%d poc_type=%d fmo=%d d8x8=%d\n",
	       sps0->profile_idc, sps0->level_idc, vid_w, vid_h, crop_w, crop_h, mb_w, mb_h,
	       sps0->max_num_ref_frames, dpb_cap, sps0->log2_max_frame_num,
	       sps0->poc_type, sps0->frame_mbs_only, sps0->direct_8x8_inference);
	printf("PPS: cabac=%d t8x8=%d smat=%d/%d wp=%d wb=%d init_qp=%d chroma_qp=%d/%d deblk_ctrl=%d l0/l1_def=%d/%d\n",
	       pps0->entropy_coding_mode, pps0->transform_8x8_mode,
	       sps0->seq_scaling_matrix_present, pps0->pic_scaling_matrix_present,
	       pps0->weighted_pred_flag, pps0->weighted_bipred_idc,
	       pps0->pic_init_qp, pps0->chroma_qp_index_offset,
	       pps0->second_chroma_qp_index_offset, pps0->deblk_filter_ctrl_present,
	       pps0->num_ref_idx_l0_default_m1 + 1, pps0->num_ref_idx_l1_default_m1 + 1);

	/* Open KMS display (unless --no-kms) */
	struct drm_disp disp = { .fd = -1 };
	if (!no_kms && open_kms_display(&disp) < 0) return 1;

	/* Use B2R2 zero-copy OUTPUT buffers only if entire DPB fits in B2R2_MAX_IN_BUFS */
	int want_b2r2_zc = (!no_kms) && (sps0->max_num_ref_frames + 2 <= B2R2_MAX_IN_BUFS) && !has_b;
	struct b2r2_ctx b2r2 = { .fd = -1 };
	int use_b2r2 = (!no_kms) && (getenv("NO_B2R2") == NULL) &&
		       (b2r2_init(&b2r2, vid_w, vid_h, crop_w, crop_h, &disp, want_b2r2_zc) == 0);
	if (!no_kms && !use_b2r2)
		printf("Blit: CPU fallback (YUV420MB untile/CSC/scale)\n");

	int dump_fd = -1;
	if (dump_path) {
		dump_fd = open(dump_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (dump_fd < 0) { perror(dump_path); return 1; }
		printf("Dump: writing cropped %dx%d YUV420P to %s\n", crop_w, crop_h, dump_path);
	}

	/* Map 40 MiB DMA pool and open CM */
	int mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
	uint8_t *dma = mmap(NULL, DMA_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, DMA_BASE);
	if (dma == MAP_FAILED) { perror("mmap DMA"); return 1; }
	memset(dma + OFF_INT_BUF, 0, 0x200000);
	memset(dma + OFF_PARAM, 0, 0x10000);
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

	/* MbSliceMap: mb_w * mb_h 16-bit entries in CM SDRAM16, zeroed for single slice group */
	uint32_t int2_words = (uint32_t)mb_w * (uint32_t)mb_h;
	if (int2_words < 0x012cu) int2_words = 0x012cu;
	uint32_t int2_phys = DMA_BASE + OFF_INT_BUF;
	CM_AllocMpcMemory_t ai2 = { .in = { dom, 4 /* CM_MM_MPC_SDRAM16 */, int2_words, 0x3f } };
	if (ioctl(ctrl_fd, CM_ALLOCMPCMEMORY, &ai2) == 0 && ai2.out.error == 0) {
		CM_PrivGetMPCMemoryDesc_t d2 = { .in = { ai2.out.pHandle } };
		if (ioctl(ctrl_fd, CM_PRIVGETMPCMEMORYDESC, &d2) == 0) {
			int2_phys = (uint32_t)d2.out.physAddr;
			uint32_t pg_base = int2_phys & ~0xfffu;
			uint32_t pg_off = int2_phys & 0xfffu;
			size_t map_len = (pg_off + int2_words * 2u + 0xfffu) & ~0xfffu;
			uint8_t *m = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, pg_base);
			if (m != MAP_FAILED) {
				memset(m + pg_off, 0, int2_words * 2u);
				munmap(m, map_len);
			}
		}
	}
	/* ESRAM line buffer: mb_w * 1920 bytes = mb_w * 960 16-bit ESRAM16 words (AllocateESRAM) */
	uint32_t mv_esram_words = (uint32_t)mb_w * 960u;
	uint32_t mv_esram_phys = 0;
	CM_AllocMpcMemory_t amv = { .in = { dom, 2 /* CM_MM_MPC_ESRAM16 */, mv_esram_words, 0x1ff } };
	if (ioctl(ctrl_fd, CM_ALLOCMPCMEMORY, &amv) == 0 && amv.out.error == 0) {
		CM_PrivGetMPCMemoryDesc_t dm = { .in = { amv.out.pHandle } };
		if (ioctl(ctrl_fd, CM_PRIVGETMPCMEMORYDESC, &dm) == 0)
			mv_esram_phys = (uint32_t)dm.out.physAddr;
	}
	uint32_t int0_esram_phys = 0;
	CM_AllocMpcMemory_t ai0 = { .in = { dom, 2 /* CM_MM_MPC_ESRAM16 */, 0x0400, 0x1ff } };
	if (ioctl(ctrl_fd, CM_ALLOCMPCMEMORY, &ai0) == 0 && ai0.out.error == 0) {
		CM_PrivGetMPCMemoryDesc_t d0 = { .in = { ai0.out.pHandle } };
		if (ioctl(ctrl_fd, CM_PRIVGETMPCMEMORYDESC, &d0) == 0)
			int0_esram_phys = (uint32_t)d0.out.physAddr;
	}
	printf("CM_ALLOC INT_B[2]=0x%08x (%u w) MV_ESRAM=0x%08x (%u w) INT0_ESRAM=0x%08x\n",
	       int2_phys, int2_words, mv_esram_phys, mv_esram_words, int0_esram_phys);

	/* Parameter block layout inside OFF_PARAM (512 KiB) */
	uint32_t p_fb_in  = DMA_BASE + OFF_PARAM + 0x0000;
	uint32_t p_fb_out = DMA_BASE + OFF_PARAM + 0x0040;
	uint32_t p_int    = DMA_BASE + OFF_PARAM + 0x0080;
	uint32_t p_bs_in  = DMA_BASE + OFF_PARAM + 0x00c0;
	uint32_t p_bs_il  = DMA_BASE + OFF_PARAM + 0x0100;
	uint32_t p_bs_out = DMA_BASE + OFF_PARAM + 0x0140;
	uint32_t p_bs_ol  = DMA_BASE + OFF_PARAM + 0x0180;
	uint32_t p_pin    = DMA_BASE + OFF_PARAM + 0x0200;
	uint32_t p_smat   = DMA_BASE + OFF_PARAM + 0x0700;
	uint32_t p_pout   = DMA_BASE + OFF_PARAM + 0x0a00;
	uint32_t p_sl_base  = DMA_BASE + OFF_PARAM + 0x1000; /* 64 * 0x60 = 0x1800 */
	uint32_t p_sbs_base = DMA_BASE + OFF_PARAM + 0x3000; /* 64 * 0x10 = 0x0400 */
	uint32_t p_wt_base  = DMA_BASE + OFF_PARAM + 0x4000; /* 64 * 0x190 = 0x6400 */

	uint32_t *fb_in  = (uint32_t *)(dma + OFF_PARAM + 0x0000);
	uint32_t *fb_out = (uint32_t *)(dma + OFF_PARAM + 0x0040);
	uint32_t *int_b  = (uint32_t *)(dma + OFF_PARAM + 0x0080);
	uint32_t *bs_in  = (uint32_t *)(dma + OFF_PARAM + 0x00c0);
	uint32_t *bs_il  = (uint32_t *)(dma + OFF_PARAM + 0x0100);
	uint32_t *bs_out = (uint32_t *)(dma + OFF_PARAM + 0x0140);
	uint32_t *bs_ol  = (uint32_t *)(dma + OFF_PARAM + 0x0180);
	uint32_t *p32    = (uint32_t *)(dma + OFF_PARAM + 0x0200);
	volatile uint16_t *p16 = (volatile uint16_t *)(dma + OFF_PARAM + 0x0200);
	volatile uint16_t *smat16 = (volatile uint16_t *)(dma + OFF_PARAM + 0x0700);
	volatile uint16_t *pout16 = (volatile uint16_t *)(dma + OFF_PARAM + 0x0a00);

	/* Initialize DPB slots */
	struct dpb_state dpb;
	memset(&dpb, 0, sizeof(dpb));
	dpb.cap = (use_b2r2 && b2r2.in_zc) ? B2R2_MAX_IN_BUFS : dpb_cap;
	dpb.max_lt_idx = -1;
	for (int s = 0; s < dpb.cap; s++) {
		uint32_t s_off = OFF_DPB + (uint32_t)s * slot_stride;
		if (use_b2r2 && b2r2.in_zc) {
			dpb.slot[s].fb_phys = b2r2.in_phys[s];
			dpb.slot[s].fb_virt = b2r2.in_maps[s];
		} else {
			dpb.slot[s].fb_phys = DMA_BASE + s_off;
			dpb.slot[s].fb_virt = dma + s_off;
		}
		dpb.slot[s].mv_phys = DMA_BASE + s_off + fb_stride;
	}

	struct out_ctx out = {
		.use_kms = !no_kms,
		.use_b2r2 = use_b2r2,
		.disp = &disp,
		.b2r2 = &b2r2,
		.dump_fd = dump_fd,
		.vid_w = vid_w,
		.vid_h = vid_h,
		.crop_l = crop_l,
		.crop_t = crop_t,
		.crop_w = crop_w,
		.crop_h = crop_h,
		.fb_bytes = fb_bytes,
	};

	/* Send preventSleep (method 4) once */
	CM_PushEventWithSize_t ev4 = { .in = { b_start.out.host2mpcId, 0, 0, 4 } };
	ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev4);
	usleep(10000);

	uint64_t t0 = now_ms();
	int decoded = 0;
	size_t fidx = 0;
	int reorder_depth = has_b ? (sps0->max_num_ref_frames + 1) : 1;
	if (reorder_depth > dpb.cap - 1) reorder_depth = dpb.cap - 1;
	if (reorder_depth < 1) reorder_depth = 1;

	for (;;) {
		const struct access_unit *au = &aus[fidx];
		fidx = (fidx + 1) % naus;

		const struct h264_slice *sl0 = &au->slices[0];
		const struct h264_pps *pps = &pps_tbl[au->pps_id];
		const struct h264_sps *sps = &sps_tbl[pps->sps_id];
		int is_idr = (sl0->nal_type == 5);
		int is_b = (sl0->st5 == 1);

		/* IDR resets DPB and flushes prior output frames in POC order */
		if (is_idr) {
			if (!sl0->no_output_of_prior_pics)
				flush_all_output(&out, &dpb);
			for (int s = 0; s < dpb.cap; s++) {
				dpb.slot[s].in_use = 0;
				dpb.slot[s].is_ref = 0;
				dpb.slot[s].needs_output = 0;
			}
			dpb.max_lt_idx = -1;
		}

		int32_t poc = compute_poc(&dpb, sps, sl0);
		dpb_update_pic_nums(&dpb, sps, sl0->frame_num);

		int cur = alloc_dpb_slot(&out, &dpb);
		dpb.slot[cur].in_use = 1;
		dpb.slot[cur].is_ref = (sl0->nal_ref_idc != 0) ? 1 : 0;
		dpb.slot[cur].needs_output = 1;
		dpb.slot[cur].frame_num = sl0->frame_num;
		dpb.slot[cur].frame_num_wrap = sl0->frame_num;
		dpb.slot[cur].pic_num = sl0->frame_num;
		dpb.slot[cur].poc = poc;

		/* Compute highest active DPB index and long-term ref bitmask */
		int dpb_max_idx = cur;
		uint32_t lt_mask = 0;
		for (int s = 0; s < dpb.cap; s++) {
			if (dpb.slot[s].in_use) {
				if (s > dpb_max_idx) dpb_max_idx = s;
				if (s != cur && dpb.slot[s].is_ref == 2)
					lt_mask |= (1u << s);
			}
		}

		/* Bitstream input window spans start code of first slice through end of last slice */
		const struct h264_slice *sll = &au->slices[au->nslices - 1];
		uint32_t bs_in_start = DMA_BASE + OFF_BS_IN + (uint32_t)(sl0->nal_off >= 3 ? sl0->nal_off - 3 : sl0->nal_off);
		uint32_t bs_in_end = DMA_BASE + OFF_BS_IN + (uint32_t)(sll->nal_off + sll->nal_len);

		/* Scaling matrices (16-bit entries, 6*16 4x4 then 2*64 8x8) */
		int use_scaling = sps->seq_scaling_matrix_present || pps->pic_scaling_matrix_present;
		if (use_scaling) {
			for (int i = 0; i < 6; i++)
				for (int j = 0; j < 16; j++)
					smat16[i * 16 + j] = pps->scaling_4x4[i][j];
			for (int i = 0; i < 2; i++)
				for (int j = 0; j < 64; j++)
					smat16[96 + i * 64 + j] = pps->scaling_8x8[i][j];
		}

		/* Fill per-slice structs + bitstream descriptors + weighted pred tables */
		int first_l0_slot = cur;
		for (int k = 0; k < au->nslices; k++) {
			const struct h264_slice *sl = &au->slices[k];
			uint32_t sl_off = OFF_PARAM + 0x1000u + (uint32_t)k * 0x60u;
			uint32_t sbs_off = OFF_PARAM + 0x3000u + (uint32_t)k * 0x10u;
			uint32_t wt_off = OFF_PARAM + 0x4000u + (uint32_t)k * 0x190u;

			uint32_t *sl32 = (uint32_t *)(dma + sl_off);
			volatile uint16_t *sl16 = (volatile uint16_t *)(dma + sl_off);
			uint32_t *sbs = (uint32_t *)(dma + sbs_off);
			volatile int16_t *wt16 = (volatile int16_t *)(dma + wt_off);

			int ref_l0[16], ref_l1[16];
			build_ref_lists(&dpb, sps, sl, cur, poc, ref_l0, ref_l1);
			if (k == 0 && sl->st5 != 2 && sl->st5 != 4)
				first_l0_slot = ref_l0[0];

			memset(sl32, 0, 0x60);
			sl16[0x00 / 2] = 0; /* 0 = valid slice (nonzero = conceal!) */
			sl16[0x02 / 2] = (uint16_t)sl->first_mb_in_slice;
			sl16[0x04 / 2] = (uint16_t)sl->slice_type;
			sl16[0x06 / 2] = (uint16_t)k; /* 0-indexed slice_num (slice_hdr+0x140) */
			sl16[0x08 / 2] = (sl->st5 == 1) ? (uint16_t)sl->direct_spatial : 0;
			sl16[0x0a / 2] = (sl->st5 == 0 || sl->st5 == 1 || sl->st5 == 3)
					 ? (uint16_t)sl->num_ref_l0_m1 : 0;
			sl16[0x0c / 2] = (sl->st5 == 1) ? (uint16_t)sl->num_ref_l1_m1 : 0;
			sl16[0x0e / 2] = (uint16_t)sl->qp;
			sl16[0x10 / 2] = (uint16_t)sl->deblk_idc;
			sl16[0x12 / 2] = (uint16_t)(int16_t)sl->alpha_c0_div2;
			sl16[0x14 / 2] = (uint16_t)(int16_t)sl->beta_div2;
			sl16[0x16 / 2] = (uint16_t)sl->raw_hdr_bits;

			if (sl->st5 == 0 || sl->st5 == 3) {
				for (int i = 0; i < 16; i++)
					sl16[0x18 / 2 + i] = (uint16_t)ref_l0[i];
			} else if (sl->st5 == 1) {
				for (int i = 0; i < 16; i++)
					sl16[0x18 / 2 + i] = (uint16_t)(((ref_l1[i] & 0xff) << 8) | (ref_l0[i] & 0xff));
			}

			sl32[0x38 / 4] = swap16(lt_mask);

			if (sl->has_wt) {
				memset((void *)wt16, 0, 0x190);
				wt16[0x00 / 2] = (int16_t)sl->wt.luma_log2_denom;
				wt16[0x02 / 2] = (int16_t)sl->wt.chroma_log2_denom;
				for (int i = 0; i < 16; i++) {
					wt16[(0x010 + i * 6) / 2 + 0] = sl->wt.luma_w[0][i];
					wt16[(0x010 + i * 6) / 2 + 1] = sl->wt.chroma_w[0][i][0];
					wt16[(0x010 + i * 6) / 2 + 2] = sl->wt.chroma_w[0][i][1];

					wt16[(0x070 + i * 6) / 2 + 0] = sl->wt.luma_o[0][i];
					wt16[(0x070 + i * 6) / 2 + 1] = sl->wt.chroma_o[0][i][0];
					wt16[(0x070 + i * 6) / 2 + 2] = sl->wt.chroma_o[0][i][1];

					wt16[(0x0d0 + i * 6) / 2 + 0] = sl->wt.luma_w[1][i];
					wt16[(0x0d0 + i * 6) / 2 + 1] = sl->wt.chroma_w[1][i][0];
					wt16[(0x0d0 + i * 6) / 2 + 2] = sl->wt.chroma_w[1][i][1];

					wt16[(0x130 + i * 6) / 2 + 0] = sl->wt.luma_o[1][i];
					wt16[(0x130 + i * 6) / 2 + 1] = sl->wt.chroma_o[1][i][0];
					wt16[(0x130 + i * 6) / 2 + 2] = sl->wt.chroma_o[1][i][1];
				}
				sl32[0x3c / 4] = swap16(p_wt_base + (uint32_t)k * 0x190u);
			} else {
				sl32[0x3c / 4] = 0;
			}

			/* Bitstream position right after slice_header (HamacFillBitstreamParameter) */
			uint32_t nal_phys = DMA_BASE + OFF_BS_IN + (uint32_t)sl->nal_off;
			uint32_t cur_phys = nal_phys + (uint32_t)sl->raw_data_byte;
			uint32_t end_phys = nal_phys + (uint32_t)sl->nal_len;
			if (pps->entropy_coding_mode && sl->raw_data_bit > 0) {
				/* Ensure cabac_alignment_one_bit bits are 1 (matches HamacFillSliceParameterIn) */
				uint8_t mask = (uint8_t)(0xffu >> sl->raw_data_bit);
				dma[OFF_BS_IN + sl->nal_off + sl->raw_data_byte] |= mask;
			}
			uint32_t bs_aligned = cur_phys & ~15u;
			uint32_t bs_bit_off = (cur_phys - bs_aligned) * 8u + (uint32_t)sl->raw_data_bit;
			uint32_t rem_bytes = (end_phys > cur_phys) ? (end_phys - cur_phys) : 0;

			sbs[0] = swap16(cur_phys);
			sbs[1] = swap16(end_phys + 0x800u);
			sbs[2] = sbs[0];
			sbs[3] = sbs[1];

			sl32[0x40 / 4] = swap16((p_sbs_base + (uint32_t)k * 0x10u) | 1u);
			sl32[0x44 / 4] = swap16(bs_aligned);
			sl32[0x48 / 4] = swap16(bs_bit_off);
			sl32[0x4c / 4] = swap16(rem_bytes);
			sl32[0x50 / 4] = (k + 1 < au->nslices)
					 ? swap16((p_sl_base + (uint32_t)(k + 1) * 0x60u) | 1u)
					 : 0;
		}

		/* Frame & internal buffer descriptors */
		memset(fb_in, 0, 0x40);
		memset(fb_out, 0, 0x40);
		memset(int_b, 0, 0x40);
		fb_in[0]  = swap16(dpb.slot[first_l0_slot].fb_phys);
		fb_out[0] = swap16(dpb.slot[cur].fb_phys);
		fb_out[1] = swap16(DMA_BASE + OFF_DEBLOCK);
		fb_out[5] = swap16(mv_esram_phys ? mv_esram_phys : (DMA_BASE + OFF_INT_BUF + 0x40000u));

		int_b[0] = swap16(int0_esram_phys ? int0_esram_phys : (DMA_BASE + OFF_SLICE_IN));
		int_b[2] = swap16(int2_phys);
		int_b[3] = 0x00097e78;
		int_b[7] = 0x00100800;

		bs_il[0] = swap16(bs_in_start);
		bs_il[1] = swap16(bs_in_end);
		bs_il[2] = bs_il[0];
		bs_il[3] = bs_il[1];
		bs_in[0] = swap16(p_bs_il | 1u);
		bs_in[1] = 0; bs_in[2] = 0; bs_in[3] = 0;

		bs_ol[0] = swap16(DMA_BASE + OFF_BS_OUT);
		bs_ol[1] = swap16(DMA_BASE + OFF_BS_OUT + BS_OUT_SZ - 0x1000u);
		bs_ol[2] = bs_ol[0];
		bs_ol[3] = bs_ol[1];
		bs_out[0] = swap16(p_bs_ol | 1u);
		bs_out[1] = swap16(DMA_BASE + OFF_BS_OUT + 0xff00u);
		bs_out[2] = 0;
		bs_out[3] = swap16(0x1000u);

		/* ts_t1xhv_vdc_h264_param_in (272 bytes) */
		memset(p32, 0, 272);
		p16[0x00 / 2] = (uint16_t)sps->log2_max_frame_num;
		p16[0x02 / 2] = (uint16_t)sps->poc_type;
		p16[0x04 / 2] = (sps->poc_type == 0) ? (uint16_t)sps->log2_max_poc_lsb : 0;
		p16[0x06 / 2] = (uint16_t)sps->delta_pic_order_always_zero;
		p16[0x08 / 2] = (uint16_t)mb_w;
		p16[0x0a / 2] = (uint16_t)mb_h;
		p16[0x0c / 2] = (uint16_t)sps->frame_mbs_only;
		p16[0x10 / 2] = (uint16_t)sps->direct_8x8_inference;
		p16[0x14 / 2] = (uint16_t)dpb_max_idx;
		p16[0x16 / 2] = (uint16_t)cur;
		for (int s = 0; s < MAX_DPB; s++) {
			int act = (s < dpb.cap && dpb.slot[s].in_use);
			p32[(0x18 + s * 4) / 4] = act ? swap16(dpb.slot[s].fb_phys) : 0;
			p32[(0x5c + s * 4) / 4] = act ? swap16(dpb.slot[s].mv_phys) : 0;
			p32[(0xa0 + s * 4) / 4] = act ? swap16((uint32_t)dpb.slot[s].poc) : 0;
		}
		p16[0xe4 / 2] = (uint16_t)pps->entropy_coding_mode;
		p16[0xe6 / 2] = (uint16_t)pps->bottom_field_pic_order_present;
		p16[0xe8 / 2] = (uint16_t)pps->num_ref_idx_l0_default_m1;
		p16[0xea / 2] = (uint16_t)pps->num_ref_idx_l1_default_m1;
		p16[0xec / 2] = (uint16_t)pps->weighted_pred_flag;
		p16[0xee / 2] = (uint16_t)pps->weighted_bipred_idc;
		p16[0xf0 / 2] = (uint16_t)pps->pic_init_qp;
		p16[0xf2 / 2] = (uint16_t)(int16_t)pps->chroma_qp_index_offset;
		p16[0xf4 / 2] = (uint16_t)pps->deblk_filter_ctrl_present;
		p16[0xf6 / 2] = (uint16_t)pps->constrained_intra_pred;
		p16[0xf8 / 2] = (uint16_t)pps->transform_8x8_mode;
		p16[0xfa / 2] = (uint16_t)(int16_t)pps->second_chroma_qp_index_offset;
		p16[0xfc / 2] = 3;
		p16[0xfe / 2] = is_idr ? 1 : (is_b ? 3 : 2); /* conceal mode */
		p16[0x100 / 2] = (mv_esram_phys && int0_esram_phys) ? 3 : 0;
		p32[0x104 / 4] = use_scaling ? swap16(p_smat) : 0;
		p32[0x108 / 4] = swap16(p_sl_base | 1u);

		memset((void *)pout16, 0, 0x40);
		got_end = 0;

		uint32_t mb_dim = (((uint32_t)(mb_w * mb_h - 1)) << 16) | (uint32_t)mb_w;
		uint32_t hed_cfg =
			((uint32_t)(sps->direct_8x8_inference & 1) << 30) |
			((uint32_t)(pps->transform_8x8_mode & 1) << 27) |
			((uint32_t)(pps->pic_init_qp & 0x3f) << 21) |
			((uint32_t)(pps->num_ref_idx_l1_default_m1 & 0x1f) << 16) |
			((uint32_t)(pps->num_ref_idx_l0_default_m1 & 0x1f) << 11) |
			((uint32_t)(pps->deblk_filter_ctrl_present & 1) << 10) |
			((uint32_t)(pps->weighted_bipred_idc & 1) << 9) |
			((uint32_t)(pps->weighted_pred_flag & 1) << 8) |
			((uint32_t)(sps->delta_pic_order_always_zero & 1) << 6) |
			((uint32_t)(pps->bottom_field_pic_order_present & 1) << 5) |
			((uint32_t)(sps->poc_type & 3) << 3) |
			((uint32_t)(sps->frame_mbs_only & 1) << 2) |
			((uint32_t)(pps->entropy_coding_mode & 1) << 1);
		uint32_t hed_arg15 =
			(((uint32_t)(sps->poc_type == 0 ? sps->log2_max_poc_lsb : 0)) << 5) |
			((uint32_t)sps->log2_max_frame_num & 0x1fu);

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

		for (int i = 0; i < 1000 && !got_end; i++)
			usleep(500);

		if (got_end) {
			/* Apply dec_ref_pic_marking after decode completes */
			dpb_mark_picture(&dpb, sps, sl0, cur);

			/* Flush lowest-POC frame once reorder buffer exceeds reorder_depth */
			while (count_pending_output(&dpb) > reorder_depth)
				flush_one_lowest_poc(&out, &dpb);
			if (!has_b)
				flush_one_lowest_poc(&out, &dpb);

			decoded++;
			if (decoded <= 8 || decoded % 30 == 0 || (max_frames > 0 && decoded == max_frames)) {
				uint64_t dt = now_ms() - t0;
				printf("frame=%d %s%s sl=%d slot=%d poc=%d fn=%d qp=%d wt=%d err=%u %.1f fps\n",
				       decoded, is_idr ? "I" : (is_b ? "B" : "P"),
				       (is_b && sl0->nal_ref_idc) ? "r" : "",
				       au->nslices, cur, poc, sl0->frame_num, sl0->qp, sl0->has_wt,
				       pout16[0], dt ? (decoded * 1000.0 / (double)dt) : 0.0);
			}
		} else {
			fprintf(stderr, "timeout on frame %d (%s sl=%d poc=%d fn=%d)\n",
				decoded + 1, is_idr ? "I" : (is_b ? "B" : "P"),
				au->nslices, poc, sl0->frame_num);
			break;
		}
		if (max_frames > 0 && decoded >= max_frames)
			break;
	}

	/* Flush remaining reordered frames at end of stream */
	flush_all_output(&out, &dpb);
	printf("Done: decoded=%d displayed=%d\n", decoded, out.disp_cnt);

	if (dump_fd >= 0) close(dump_fd);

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
	free(aus);
	free(nals);
	free(bs);
	return 0;
}

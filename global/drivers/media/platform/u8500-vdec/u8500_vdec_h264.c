// SPDX-License-Identifier: GPL-2.0-only
/*
 * H.264 Baseline/Main/High Profile (L4.0) Annex-B bitstream parser and
 * 17-slot DPB reference picture manager for ST-Ericsson DB8500 SVA MMDSP.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include "u8500_vdec_h264.h"

struct br {
	const u8 *d;
	size_t len;
	size_t p;
};

static u32 br_u(struct br *b, int n)
{
	u32 v = 0;
	int i;

	for (i = 0; i < n; i++) {
		size_t bi = b->p >> 3;
		int sh = 7 - (int)(b->p & 7);
		u32 bit = (bi < b->len) ? ((b->d[bi] >> sh) & 1u) : 0u;

		v = (v << 1) | bit;
		b->p++;
	}
	return v;
}

static u32 br_ue(struct br *b)
{
	int z = 0;

	while (b->p < b->len * 8 && br_u(b, 1) == 0)
		z++;
	if (z == 0 || z >= 31)
		return 0;
	return ((1u << z) - 1u) + br_u(b, z);
}

static s32 br_se(struct br *b)
{
	u32 v = br_ue(b);

	return (v & 1u) ? (s32)((v + 1u) >> 1) : -(s32)(v >> 1);
}

static bool more_rbsp_data(const struct br *b)
{
	size_t i;
	int bit;

	if (b->p >= b->len * 8)
		return false;
	for (i = b->len; i > 0; i--) {
		u8 byte = b->d[i - 1];

		if (byte == 0)
			continue;
		for (bit = 0; bit < 8; bit++) {
			if (byte & (1u << bit)) {
				size_t stop_pos = (i - 1) * 8 + (size_t)(7 - bit);

				return b->p < stop_pos;
			}
		}
	}
	return false;
}

static size_t remove_epb(const u8 *nal, size_t len, u8 *out,
			 size_t *raw_off, size_t max_out)
{
	size_t cl = 0, i;
	int zeros = 0;

	for (i = 1; i < len && cl < max_out; i++) {
		u8 v = nal[i];

		if (zeros >= 2 && v == 3) {
			zeros = 0;
			continue;
		}
		if (raw_off)
			raw_off[cl] = i;
		out[cl++] = v;
		zeros = (v == 0) ? (zeros + 1) : 0;
	}
	return cl;
}

/* Zigzag -> raster tables matching SVA ScalingList() */
static const u8 scan_4x4[16] = {
	0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15
};
static const u8 scan_8x8[64] = {
	 0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
	12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
	35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
	58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

static const u8 default_4x4_intra_zz[16] = {
	 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42
};
static const u8 default_4x4_inter_zz[16] = {
	10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34
};
static const u8 default_8x8_intra_zz[64] = {
	 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23,
	23, 23, 23, 23, 23, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27,
	27, 27, 27, 27, 29, 29, 29, 29, 29, 29, 29, 31, 31, 31, 31, 31,
	31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42
};
static const u8 default_8x8_inter_zz[64] = {
	 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21,
	21, 21, 21, 21, 21, 22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24,
	24, 24, 24, 24, 25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27,
	27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35
};

static void copy_zz_to_raster(u8 *out, const u8 *zz, int sz)
{
	const u8 *scan = (sz == 16) ? scan_4x4 : scan_8x8;
	int j;

	for (j = 0; j < sz; j++)
		out[scan[j]] = zz[j];
}

static void read_scaling_list(struct br *b, u8 *out, int sz, const u8 *def_zz)
{
	const u8 *scan = (sz == 16) ? scan_4x4 : scan_8x8;
	int last = 8, next = 8, j;

	for (j = 0; j < sz; j++) {
		u8 val;

		if (next != 0)
			next = (last + br_se(b) + 256) % 256;
		if (j == 0 && next == 0) {
			copy_zz_to_raster(out, def_zz, sz);
			return;
		}
		val = (u8)(next == 0 ? last : next);
		out[scan[j]] = val;
		last = val;
	}
}

int u8500_h264_parse_sps(const u8 *nal, size_t len,
			 struct u8500_h264_scratch *sc,
			 struct u8500_h264_sps *s)
{
	size_t cl = remove_epb(nal, len, sc->clean, NULL, sizeof(sc->clean));
	struct br b = { sc->clean, cl, 0 };
	int i;

	if (cl < 4)
		return -EINVAL;

	memset(s, 0, sizeof(*s));
	s->chroma_format_idc = 1;
	memset(s->scaling_4x4, 16, sizeof(s->scaling_4x4));
	memset(s->scaling_8x8, 16, sizeof(s->scaling_8x8));

	s->profile_idc = (u8)br_u(&b, 8);
	(void)br_u(&b, 8);
	s->level_idc = (u8)br_u(&b, 8);
	s->sps_id = (u8)(br_ue(&b) & 31);

	if (s->profile_idc == 100 || s->profile_idc == 110 ||
	    s->profile_idc == 122 || s->profile_idc == 244 ||
	    s->profile_idc == 44  || s->profile_idc == 83  ||
	    s->profile_idc == 86  || s->profile_idc == 118 ||
	    s->profile_idc == 128) {
		s->chroma_format_idc = (u8)br_ue(&b);
		if (s->chroma_format_idc == 3)
			(void)br_u(&b, 1);
		(void)br_ue(&b);
		(void)br_ue(&b);
		(void)br_u(&b, 1);
		if (br_u(&b, 1)) {
			int n = (s->chroma_format_idc != 3) ? 8 : 12;

			s->seq_scaling_matrix_present = 1;
			for (i = 0; i < n; i++) {
				if (br_u(&b, 1)) {
					if (i < 6) {
						read_scaling_list(&b, s->scaling_4x4[i], 16,
								  i < 3 ? default_4x4_intra_zz : default_4x4_inter_zz);
					} else if (i < 8) {
						read_scaling_list(&b, s->scaling_8x8[i - 6], 64,
								  i == 6 ? default_8x8_intra_zz : default_8x8_inter_zz);
					} else {
						u8 dummy[64];

						read_scaling_list(&b, dummy, 64, default_8x8_intra_zz);
					}
				} else {
					if (i == 0)
						copy_zz_to_raster(s->scaling_4x4[0], default_4x4_intra_zz, 16);
					else if (i == 3)
						copy_zz_to_raster(s->scaling_4x4[3], default_4x4_inter_zz, 16);
					else if (i < 6)
						memcpy(s->scaling_4x4[i], s->scaling_4x4[i - 1], 16);
					else if (i == 6)
						copy_zz_to_raster(s->scaling_8x8[0], default_8x8_intra_zz, 64);
					else if (i == 7)
						copy_zz_to_raster(s->scaling_8x8[1], default_8x8_inter_zz, 64);
				}
			}
		}
	}

	s->log2_max_frame_num = (u8)(br_ue(&b) + 4);
	s->poc_type = (u8)br_ue(&b);
	if (s->poc_type == 0) {
		s->log2_max_poc_lsb = (u8)(br_ue(&b) + 4);
	} else if (s->poc_type == 1) {
		u32 n, k;

		s->delta_pic_order_always_zero = (u8)br_u(&b, 1);
		s->offset_for_non_ref_pic = br_se(&b);
		s->offset_for_top_to_bottom_field = br_se(&b);
		n = br_ue(&b);
		s->num_ref_frames_in_poc_cycle = (u16)(n < 256 ? n : 255);
		for (k = 0; k < n; k++) {
			s32 off = br_se(&b);

			if (k < 256)
				s->offset_for_ref_frame[k] = off;
		}
	}
	s->max_num_ref_frames = (u8)br_ue(&b);
	(void)br_u(&b, 1);
	s->pic_width_in_mbs = (u16)(br_ue(&b) + 1);
	s->pic_height_in_map_units = (u16)(br_ue(&b) + 1);
	s->frame_mbs_only = (u8)br_u(&b, 1);
	if (!s->frame_mbs_only)
		s->mb_adaptive_frame_field = (u8)br_u(&b, 1);
	s->direct_8x8_inference = (u8)br_u(&b, 1);
	if (br_u(&b, 1)) {
		s->crop_left = (u16)br_ue(&b);
		s->crop_right = (u16)br_ue(&b);
		s->crop_top = (u16)br_ue(&b);
		s->crop_bottom = (u16)br_ue(&b);
	}

	if (s->pic_width_in_mbs == 0 || s->pic_width_in_mbs > 128 ||
	    s->pic_height_in_map_units == 0 || s->pic_height_in_map_units > 128)
		return -EINVAL;

	s->valid = true;
	return 0;
}

int u8500_h264_parse_pps(const u8 *nal, size_t len,
			 const struct u8500_h264_sps sps_tbl[U8500_H264_MAX_SPS],
			 struct u8500_h264_scratch *sc,
			 struct u8500_h264_pps *p)
{
	size_t cl = remove_epb(nal, len, sc->clean, NULL, sizeof(sc->clean));
	struct br b = { sc->clean, cl, 0 };
	const struct u8500_h264_sps *sps;
	u32 nsg;
	int i;

	if (cl < 2)
		return -EINVAL;

	memset(p, 0, sizeof(*p));
	p->pps_id = (u8)(br_ue(&b) & 255);
	p->sps_id = (u8)(br_ue(&b) & 31);
	sps = &sps_tbl[p->sps_id];
	if (!sps->valid)
		return -ENOENT;

	p->entropy_coding_mode = (u8)br_u(&b, 1);
	p->bottom_field_pic_order_present = (u8)br_u(&b, 1);
	nsg = br_ue(&b);
	if (nsg > 0) {
		u32 sg_type = br_ue(&b);
		u32 k;

		if (sg_type == 0) {
			for (k = 0; k <= nsg; k++)
				(void)br_ue(&b);
		} else if (sg_type == 2) {
			for (k = 0; k < nsg; k++) {
				(void)br_ue(&b);
				(void)br_ue(&b);
			}
		} else if (sg_type >= 3 && sg_type <= 5) {
			(void)br_u(&b, 1);
			(void)br_ue(&b);
		} else if (sg_type == 6) {
			u32 psz = br_ue(&b) + 1;
			int bits = 1;

			while ((1u << bits) <= nsg)
				bits++;
			for (k = 0; k < psz; k++)
				(void)br_u(&b, bits);
		}
	}

	p->num_ref_idx_l0_default_m1 = (u8)br_ue(&b);
	p->num_ref_idx_l1_default_m1 = (u8)br_ue(&b);
	p->weighted_pred_flag = (u8)br_u(&b, 1);
	p->weighted_bipred_idc = (u8)br_u(&b, 2);
	p->pic_init_qp = (s16)(26 + br_se(&b));
	(void)br_se(&b);
	p->chroma_qp_index_offset = (s16)br_se(&b);
	p->second_chroma_qp_index_offset = p->chroma_qp_index_offset;
	p->deblk_filter_ctrl_present = (u8)br_u(&b, 1);
	p->constrained_intra_pred = (u8)br_u(&b, 1);
	p->redundant_pic_cnt_present = (u8)br_u(&b, 1);

	memcpy(p->scaling_4x4, sps->scaling_4x4, sizeof(p->scaling_4x4));
	memcpy(p->scaling_8x8, sps->scaling_8x8, sizeof(p->scaling_8x8));

	if (more_rbsp_data(&b)) {
		p->transform_8x8_mode = (u8)br_u(&b, 1);
		if (br_u(&b, 1)) {
			int n = 6 + (p->transform_8x8_mode ?
				     (sps->chroma_format_idc != 3 ? 2 : 6) : 0);

			p->pic_scaling_matrix_present = 1;
			for (i = 0; i < n; i++) {
				if (br_u(&b, 1)) {
					if (i < 6) {
						read_scaling_list(&b, p->scaling_4x4[i], 16,
								  i < 3 ? default_4x4_intra_zz : default_4x4_inter_zz);
					} else if (i < 8) {
						read_scaling_list(&b, p->scaling_8x8[i - 6], 64,
								  i == 6 ? default_8x8_intra_zz : default_8x8_inter_zz);
					} else {
						u8 dummy[64];

						read_scaling_list(&b, dummy, 64, default_8x8_intra_zz);
					}
				} else if (!sps->seq_scaling_matrix_present) {
					if (i == 0)
						copy_zz_to_raster(p->scaling_4x4[0], default_4x4_intra_zz, 16);
					else if (i == 3)
						copy_zz_to_raster(p->scaling_4x4[3], default_4x4_inter_zz, 16);
					else if (i < 6)
						memcpy(p->scaling_4x4[i], p->scaling_4x4[i - 1], 16);
					else if (i == 6)
						copy_zz_to_raster(p->scaling_8x8[0], default_8x8_intra_zz, 64);
					else if (i == 7)
						copy_zz_to_raster(p->scaling_8x8[1], default_8x8_inter_zz, 64);
				} else {
					if (i == 0)
						memcpy(p->scaling_4x4[0], sps->scaling_4x4[0], 16);
					else if (i == 3)
						memcpy(p->scaling_4x4[3], sps->scaling_4x4[3], 16);
					else if (i < 6)
						memcpy(p->scaling_4x4[i], p->scaling_4x4[i - 1], 16);
					else if (i == 6)
						memcpy(p->scaling_8x8[0], sps->scaling_8x8[0], 64);
					else if (i == 7)
						memcpy(p->scaling_8x8[1], sps->scaling_8x8[1], 64);
				}
			}
		}
		p->second_chroma_qp_index_offset = (s16)br_se(&b);
	}

	p->valid = true;
	return 0;
}

static void parse_pred_weight_table(struct br *b, int chroma_fmt, int st5,
				    int l0_m1, int l1_m1,
				    struct u8500_h264_pred_wt *wt)
{
	s16 def_luma, def_chroma;
	int list, i, c, nlists;

	memset(wt, 0, sizeof(*wt));
	wt->luma_log2_denom = (u16)br_ue(b);
	if (chroma_fmt != 0)
		wt->chroma_log2_denom = (u16)br_ue(b);
	def_luma = (s16)(1 << wt->luma_log2_denom);
	def_chroma = (s16)(1 << wt->chroma_log2_denom);

	for (list = 0; list < 2; list++) {
		for (i = 0; i < 16; i++) {
			wt->luma_w[list][i] = def_luma;
			wt->luma_o[list][i] = 0;
			wt->chroma_w[list][i][0] = def_chroma;
			wt->chroma_w[list][i][1] = def_chroma;
			wt->chroma_o[list][i][0] = 0;
			wt->chroma_o[list][i][1] = 0;
		}
	}

	nlists = (st5 == 1) ? 2 : 1;
	for (list = 0; list < nlists; list++) {
		int cnt = (list == 0 ? l0_m1 : l1_m1) + 1;

		for (i = 0; i < cnt; i++) {
			if (br_u(b, 1)) {
				s16 w = (s16)br_se(b);
				s16 o = (s16)br_se(b);

				if (i < 16) {
					wt->luma_w[list][i] = w;
					wt->luma_o[list][i] = o;
				}
			}
			if (chroma_fmt != 0 && br_u(b, 1)) {
				for (c = 0; c < 2; c++) {
					s16 w = (s16)br_se(b);
					s16 o = (s16)br_se(b);

					if (i < 16) {
						wt->chroma_w[list][i][c] = w;
						wt->chroma_o[list][i][c] = o;
					}
				}
			}
		}
	}
}

int u8500_h264_parse_slice_hdr(const u8 *bs, const struct u8500_h264_nal *nu,
			       const struct u8500_h264_sps sps_tbl[U8500_H264_MAX_SPS],
			       const struct u8500_h264_pps pps_tbl[U8500_H264_MAX_PPS],
			       struct u8500_h264_scratch *sc,
			       struct u8500_h264_slice *sl)
{
	const u8 *nal = bs + nu->off;
	size_t cl = remove_epb(nal, nu->len, sc->clean, sc->raw_off, sizeof(sc->clean));
	struct br b = { sc->clean, cl, 0 };
	const struct u8500_h264_pps *pps;
	const struct u8500_h264_sps *sps;
	size_t clean_byte;

	if (cl < 2)
		return -EINVAL;

	memset(sl, 0, sizeof(*sl));
	sl->nal_off = nu->off;
	sl->nal_len = nu->len;
	sl->nal_type = nu->nal_type;
	sl->nal_ref_idc = nu->nal_ref_idc;

	sl->first_mb_in_slice = (u16)br_ue(&b);
	sl->slice_type = (u8)br_ue(&b);
	sl->st5 = sl->slice_type % 5;
	sl->pps_id = (u8)(br_ue(&b) & 255);

	pps = &pps_tbl[sl->pps_id];
	if (!pps->valid)
		return -ENOENT;
	sps = &sps_tbl[pps->sps_id];
	if (!sps->valid)
		return -ENOENT;

	sl->frame_num = (u16)br_u(&b, sps->log2_max_frame_num);
	if (!sps->frame_mbs_only) {
		if (br_u(&b, 1))
			(void)br_u(&b, 1);
	}
	if (nu->nal_type == 5)
		sl->idr_pic_id = (u16)br_ue(&b);

	if (sps->poc_type == 0) {
		sl->poc_lsb = br_u(&b, sps->log2_max_poc_lsb);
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
		sl->direct_spatial = (u8)br_u(&b, 1);

	sl->num_ref_l0_m1 = (sl->st5 == 0 || sl->st5 == 1 || sl->st5 == 3)
			    ? pps->num_ref_idx_l0_default_m1 : 0;
	sl->num_ref_l1_m1 = (sl->st5 == 1) ? pps->num_ref_idx_l1_default_m1 : 0;

	if (sl->st5 == 0 || sl->st5 == 1 || sl->st5 == 3) {
		if (br_u(&b, 1)) {
			sl->num_ref_l0_m1 = (u8)br_ue(&b);
			if (sl->st5 == 1)
				sl->num_ref_l1_m1 = (u8)br_ue(&b);
		}
	}

	if (sl->st5 != 2 && sl->st5 != 4) {
		if (br_u(&b, 1)) {
			while (b.p < b.len * 8) {
				u32 idc = br_ue(&b);
				u32 val;

				if (idc == 3)
					break;
				val = br_ue(&b);
				if (sl->nrplm_l0 < U8500_H264_MAX_RPLM) {
					sl->rplm_l0[sl->nrplm_l0].idc = (u8)idc;
					sl->rplm_l0[sl->nrplm_l0].val = val;
					sl->nrplm_l0++;
				}
			}
		}
	}
	if (sl->st5 == 1) {
		if (br_u(&b, 1)) {
			while (b.p < b.len * 8) {
				u32 idc = br_ue(&b);
				u32 val;

				if (idc == 3)
					break;
				val = br_ue(&b);
				if (sl->nrplm_l1 < U8500_H264_MAX_RPLM) {
					sl->rplm_l1[sl->nrplm_l1].idc = (u8)idc;
					sl->rplm_l1[sl->nrplm_l1].val = val;
					sl->nrplm_l1++;
				}
			}
		}
	}

	if ((pps->weighted_pred_flag && (sl->st5 == 0 || sl->st5 == 3)) ||
	    (pps->weighted_bipred_idc == 1 && sl->st5 == 1)) {
		sl->has_wt = 1;
		parse_pred_weight_table(&b, sps->chroma_format_idc, sl->st5,
					sl->num_ref_l0_m1, sl->num_ref_l1_m1,
					&sl->wt);
	}

	if (nu->nal_ref_idc != 0) {
		if (nu->nal_type == 5) {
			sl->no_output_of_prior_pics = (u8)br_u(&b, 1);
			sl->long_term_ref_flag = (u8)br_u(&b, 1);
		} else {
			sl->adaptive_marking = (u8)br_u(&b, 1);
			if (sl->adaptive_marking) {
				while (b.p < b.len * 8) {
					u32 op = br_ue(&b);
					u32 a1 = 0, a2 = 0;

					if (op == 0)
						break;
					if (op == 1 || op == 3)
						a1 = br_ue(&b);
					if (op == 2)
						a1 = br_ue(&b);
					if (op == 3)
						a2 = br_ue(&b);
					if (op == 4 || op == 6)
						a1 = br_ue(&b);
					if (sl->nmmco < U8500_H264_MAX_MMCO) {
						sl->mmco[sl->nmmco].op = (u8)op;
						sl->mmco[sl->nmmco].arg1 = a1;
						sl->mmco[sl->nmmco].arg2 = a2;
						sl->nmmco++;
					}
				}
			}
		}
	}

	if (pps->entropy_coding_mode && sl->st5 != 2 && sl->st5 != 4)
		sl->cabac_init_idc = (u8)br_ue(&b);

	sl->qp = (s16)(pps->pic_init_qp + br_se(&b));
	if (sl->st5 == 3 || sl->st5 == 4) {
		if (sl->st5 == 3)
			(void)br_u(&b, 1);
		(void)br_se(&b);
	}

	if (pps->deblk_filter_ctrl_present) {
		sl->deblk_idc = (u8)br_ue(&b);
		if (sl->deblk_idc != 1) {
			sl->alpha_c0_div2 = (s8)br_se(&b);
			sl->beta_div2 = (s8)br_se(&b);
		}
	}

	clean_byte = b.p >> 3;
	sl->raw_data_byte = (clean_byte < cl) ? sc->raw_off[clean_byte] : nu->len;
	sl->raw_data_bit = (u8)(b.p & 7);
	sl->raw_hdr_bits = (u16)b.p;
	return 0;
}

s32 u8500_h264_compute_poc(struct u8500_h264_dpb *d,
			   const struct u8500_h264_sps *sps,
			   const struct u8500_h264_slice *sl)
{
	bool is_idr = (sl->nal_type == 5);
	int max_fn = 1 << sps->log2_max_frame_num;

	if (sps->poc_type == 0) {
		s32 max_poc_lsb = 1 << sps->log2_max_poc_lsb;
		s32 poc_msb, poc;

		if (is_idr) {
			d->prev_poc_msb = 0;
			d->prev_poc_lsb = 0;
			poc_msb = 0;
		} else {
			if ((s32)sl->poc_lsb < d->prev_poc_lsb &&
			    (d->prev_poc_lsb - (s32)sl->poc_lsb) >= (max_poc_lsb / 2))
				poc_msb = d->prev_poc_msb + max_poc_lsb;
			else if ((s32)sl->poc_lsb > d->prev_poc_lsb &&
				 ((s32)sl->poc_lsb - d->prev_poc_lsb) > (max_poc_lsb / 2))
				poc_msb = d->prev_poc_msb - max_poc_lsb;
			else
				poc_msb = d->prev_poc_msb;
		}
		poc = poc_msb + (s32)sl->poc_lsb;
		if (sl->nal_ref_idc != 0) {
			d->prev_poc_msb = poc_msb;
			d->prev_poc_lsb = (s32)sl->poc_lsb;
		}
		return poc;
	} else if (sps->poc_type == 1) {
		s32 fn_off = is_idr ? 0 :
			((d->prev_frame_num > sl->frame_num) ?
			 d->prev_frame_num_offset + max_fn : d->prev_frame_num_offset);
		s32 abs_fn = (sps->num_ref_frames_in_poc_cycle != 0) ?
			     (fn_off + sl->frame_num) : 0;
		s32 expected = 0;

		if (sl->nal_ref_idc == 0 && abs_fn > 0)
			abs_fn--;
		if (abs_fn > 0 && sps->num_ref_frames_in_poc_cycle > 0) {
			s32 exp_cycle = 0, cycles, rem;
			int i;

			for (i = 0; i < sps->num_ref_frames_in_poc_cycle; i++)
				exp_cycle += sps->offset_for_ref_frame[i];
			cycles = (abs_fn - 1) / sps->num_ref_frames_in_poc_cycle;
			rem = (abs_fn - 1) % sps->num_ref_frames_in_poc_cycle;
			expected = cycles * exp_cycle;
			for (i = 0; i <= rem; i++)
				expected += sps->offset_for_ref_frame[i];
		}
		if (sl->nal_ref_idc == 0)
			expected += sps->offset_for_non_ref_pic;
		d->prev_frame_num = sl->frame_num;
		d->prev_frame_num_offset = fn_off;
		return expected + sl->delta_poc[0];
	} else {
		s32 fn_off = is_idr ? 0 :
			((d->prev_frame_num > sl->frame_num) ?
			 d->prev_frame_num_offset + max_fn : d->prev_frame_num_offset);
		s32 poc = is_idr ? 0 :
			((sl->nal_ref_idc == 0) ?
			 (2 * (fn_off + sl->frame_num) - 1) :
			 (2 * (fn_off + sl->frame_num)));

		d->prev_frame_num = sl->frame_num;
		d->prev_frame_num_offset = fn_off;
		return poc;
	}
}

void u8500_h264_dpb_update_pic_nums(struct u8500_h264_dpb *d,
				    const struct u8500_h264_sps *sps,
				    int cur_fn)
{
	int max_fn = 1 << sps->log2_max_frame_num;
	int s;

	for (s = 0; s < d->cap; s++) {
		int fnw;

		if (!d->slot[s].in_use || d->slot[s].is_ref != 1)
			continue;
		fnw = (d->slot[s].frame_num > cur_fn) ?
		      (d->slot[s].frame_num - max_fn) : d->slot[s].frame_num;
		d->slot[s].frame_num_wrap = fnw;
		d->slot[s].pic_num = fnw;
	}
}

void u8500_h264_build_ref_lists(const struct u8500_h264_dpb *d,
				const struct u8500_h264_sps *sps,
				const struct u8500_h264_slice *sl,
				int cur_slot, s32 cur_poc,
				int ref_l0[16], int ref_l1[16])
{
	int n0 = 0, n1 = 0, i, j, s, list;
	int max_fn = 1 << sps->log2_max_frame_num;

	for (i = 0; i < 16; i++) {
		ref_l0[i] = 0;
		ref_l1[i] = 0;
	}
	if (sl->st5 == 2 || sl->st5 == 4)
		return;

	if (sl->st5 == 0 || sl->st5 == 3) {
		int st[U8500_H264_MAX_DPB], nst = 0;
		int lt[U8500_H264_MAX_DPB], nlt = 0;

		for (s = 0; s < d->cap; s++) {
			if (s == cur_slot || !d->slot[s].in_use)
				continue;
			if (d->slot[s].is_ref == 1)
				st[nst++] = s;
			else if (d->slot[s].is_ref == 2)
				lt[nlt++] = s;
		}
		for (i = 0; i < nst; i++)
			for (j = i + 1; j < nst; j++)
				if (d->slot[st[j]].pic_num > d->slot[st[i]].pic_num)
					swap(st[i], st[j]);
		for (i = 0; i < nlt; i++)
			for (j = i + 1; j < nlt; j++)
				if (d->slot[lt[j]].long_term_frame_idx < d->slot[lt[i]].long_term_frame_idx)
					swap(lt[i], lt[j]);
		for (i = 0; i < nst && n0 < 16; i++)
			ref_l0[n0++] = st[i];
		for (i = 0; i < nlt && n0 < 16; i++)
			ref_l0[n0++] = lt[i];
	} else {
		int past[U8500_H264_MAX_DPB], np = 0;
		int fut[U8500_H264_MAX_DPB], nf = 0;
		int lt[U8500_H264_MAX_DPB], nlt = 0;

		for (s = 0; s < d->cap; s++) {
			if (s == cur_slot || !d->slot[s].in_use)
				continue;
			if (d->slot[s].is_ref == 1) {
				if (d->slot[s].poc <= cur_poc)
					past[np++] = s;
				else
					fut[nf++] = s;
			} else if (d->slot[s].is_ref == 2) {
				lt[nlt++] = s;
			}
		}
		for (i = 0; i < np; i++)
			for (j = i + 1; j < np; j++)
				if (d->slot[past[j]].poc > d->slot[past[i]].poc)
					swap(past[i], past[j]);
		for (i = 0; i < nf; i++)
			for (j = i + 1; j < nf; j++)
				if (d->slot[fut[j]].poc < d->slot[fut[i]].poc)
					swap(fut[i], fut[j]);
		for (i = 0; i < nlt; i++)
			for (j = i + 1; j < nlt; j++)
				if (d->slot[lt[j]].long_term_frame_idx < d->slot[lt[i]].long_term_frame_idx)
					swap(lt[i], lt[j]);

		for (i = 0; i < np && n0 < 16; i++)
			ref_l0[n0++] = past[i];
		for (i = 0; i < nf && n0 < 16; i++)
			ref_l0[n0++] = fut[i];
		for (i = 0; i < nlt && n0 < 16; i++)
			ref_l0[n0++] = lt[i];

		for (i = 0; i < nf && n1 < 16; i++)
			ref_l1[n1++] = fut[i];
		for (i = 0; i < np && n1 < 16; i++)
			ref_l1[n1++] = past[i];
		for (i = 0; i < nlt && n1 < 16; i++)
			ref_l1[n1++] = lt[i];

		if (n1 > 1 && n1 == n0) {
			bool same = true;

			for (i = 0; i < n1; i++)
				if (ref_l1[i] != ref_l0[i]) {
					same = false;
					break;
				}
			if (same)
				swap(ref_l1[0], ref_l1[1]);
		}
	}

	for (list = 0; list < (sl->st5 == 1 ? 2 : 1); list++) {
		int ncmd = (list == 0) ? sl->nrplm_l0 : sl->nrplm_l1;
		const struct u8500_h264_rplm *cmds = (list == 0) ? sl->rplm_l0 : sl->rplm_l1;
		int *rlist = (list == 0) ? ref_l0 : ref_l1;
		int active = min_t(int, ((list == 0) ? sl->num_ref_l0_m1 : sl->num_ref_l1_m1) + 1, 16);
		int pic_num_pred = sl->frame_num;
		int c;

		for (c = 0; c < ncmd && c < active; c++) {
			int target = -1;

			if (cmds[c].idc == 0 || cmds[c].idc == 1) {
				int diff = (int)cmds[c].val + 1;
				int pn_no_wrap = (cmds[c].idc == 0) ?
						 (pic_num_pred - diff) : (pic_num_pred + diff);
				int target_pn;

				if (pn_no_wrap < 0)
					pn_no_wrap += max_fn;
				else if (pn_no_wrap >= max_fn)
					pn_no_wrap -= max_fn;
				pic_num_pred = pn_no_wrap;
				target_pn = (pn_no_wrap > sl->frame_num) ?
					    (pn_no_wrap - max_fn) : pn_no_wrap;
				for (s = 0; s < d->cap; s++) {
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 1 &&
					    d->slot[s].pic_num == target_pn) {
						target = s;
						break;
					}
				}
			} else if (cmds[c].idc == 2) {
				int lt_pn = (int)cmds[c].val;

				for (s = 0; s < d->cap; s++) {
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 2 &&
					    d->slot[s].long_term_frame_idx == lt_pn) {
						target = s;
						break;
					}
				}
			}
			if (target >= 0) {
				int tmp[16], dst;

				memcpy(tmp, rlist, sizeof(tmp));
				rlist[c] = target;
				dst = c + 1;
				for (i = c; i < active && dst < 16; i++)
					if (tmp[i] != target)
						rlist[dst++] = tmp[i];
			}
		}
	}
}

void u8500_h264_dpb_mark_picture(struct u8500_h264_dpb *d,
				 const struct u8500_h264_sps *sps,
				 const struct u8500_h264_slice *sl,
				 int cur_slot)
{
	int s, i;
	bool cur_marked_lt = false;

	if (sl->nal_ref_idc == 0) {
		d->slot[cur_slot].is_ref = 0;
		goto sweep;
	}
	if (sl->nal_type == 5) {
		for (s = 0; s < d->cap; s++)
			if (s != cur_slot)
				d->slot[s].is_ref = 0;
		if (sl->long_term_ref_flag) {
			d->slot[cur_slot].is_ref = 2;
			d->slot[cur_slot].long_term_frame_idx = 0;
			d->max_lt_idx = 0;
		} else {
			d->slot[cur_slot].is_ref = 1;
			d->max_lt_idx = -1;
		}
		goto sweep;
	}

	if (sl->adaptive_marking) {
		for (i = 0; i < sl->nmmco; i++) {
			u8 op = sl->mmco[i].op;

			if (op == 1) {
				int pn = sl->frame_num - ((int)sl->mmco[i].arg1 + 1);

				for (s = 0; s < d->cap; s++)
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 1 &&
					    d->slot[s].pic_num == pn)
						d->slot[s].is_ref = 0;
			} else if (op == 2) {
				int ltpn = (int)sl->mmco[i].arg1;

				for (s = 0; s < d->cap; s++)
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 2 &&
					    d->slot[s].long_term_frame_idx == ltpn)
						d->slot[s].is_ref = 0;
			} else if (op == 3) {
				int pn = sl->frame_num - ((int)sl->mmco[i].arg1 + 1);
				int lt_idx = (int)sl->mmco[i].arg2;

				for (s = 0; s < d->cap; s++)
					if (d->slot[s].in_use && d->slot[s].is_ref == 2 &&
					    d->slot[s].long_term_frame_idx == lt_idx)
						d->slot[s].is_ref = 0;
				for (s = 0; s < d->cap; s++)
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 1 &&
					    d->slot[s].pic_num == pn) {
						d->slot[s].is_ref = 2;
						d->slot[s].long_term_frame_idx = lt_idx;
					}
			} else if (op == 4) {
				d->max_lt_idx = (int)sl->mmco[i].arg1 - 1;
				for (s = 0; s < d->cap; s++)
					if (d->slot[s].in_use && d->slot[s].is_ref == 2 &&
					    d->slot[s].long_term_frame_idx > d->max_lt_idx)
						d->slot[s].is_ref = 0;
			} else if (op == 5) {
				for (s = 0; s < d->cap; s++)
					if (s != cur_slot)
						d->slot[s].is_ref = 0;
				d->max_lt_idx = -1;
				d->prev_poc_msb = 0;
				d->prev_poc_lsb = 0;
				d->slot[cur_slot].frame_num = 0;
				d->slot[cur_slot].poc = 0;
			} else if (op == 6) {
				int lt_idx = (int)sl->mmco[i].arg1;

				for (s = 0; s < d->cap; s++)
					if (s != cur_slot && d->slot[s].in_use &&
					    d->slot[s].is_ref == 2 &&
					    d->slot[s].long_term_frame_idx == lt_idx)
						d->slot[s].is_ref = 0;
				d->slot[cur_slot].is_ref = 2;
				d->slot[cur_slot].long_term_frame_idx = lt_idx;
				cur_marked_lt = true;
			}
		}
	} else {
		int max_ref = sps->max_num_ref_frames > 0 ? sps->max_num_ref_frames : 1;
		int nref = 0;

		for (s = 0; s < d->cap; s++)
			if (s != cur_slot && d->slot[s].in_use && d->slot[s].is_ref)
				nref++;
		while (nref >= max_ref) {
			int oldest = -1;

			for (s = 0; s < d->cap; s++) {
				if (s != cur_slot && d->slot[s].in_use &&
				    d->slot[s].is_ref == 1) {
					if (oldest < 0 ||
					    d->slot[s].frame_num_wrap < d->slot[oldest].frame_num_wrap)
						oldest = s;
				}
			}
			if (oldest < 0)
				break;
			d->slot[oldest].is_ref = 0;
			nref--;
		}
	}

	if (!cur_marked_lt)
		d->slot[cur_slot].is_ref = 1;

sweep:
	for (s = 0; s < d->cap; s++) {
		if (d->slot[s].in_use && !d->slot[s].is_ref && !d->slot[s].needs_output) {
			d->slot[s].in_use = false;
			d->slot[s].cap_idx = -1;
		}
	}
}

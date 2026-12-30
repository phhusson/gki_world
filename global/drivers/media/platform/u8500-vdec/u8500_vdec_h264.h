/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * H.264 Baseline/Main/High Profile (L4.0) Annex-B bitstream parser and
 * 17-slot DPB reference picture manager for ST-Ericsson DB8500 SVA MMDSP.
 */
#ifndef U8500_VDEC_H264_H
#define U8500_VDEC_H264_H

#include <linux/types.h>

#define U8500_H264_MAX_DPB		17
#define U8500_H264_MAX_SLICES		64
#define U8500_H264_MAX_RPLM		32
#define U8500_H264_MAX_MMCO		32
#define U8500_H264_MAX_SPS		32
#define U8500_H264_MAX_PPS		256
#define U8500_H264_CLEAN_MAX		512

struct u8500_h264_nal {
	size_t off;
	size_t len;
	u8 nal_type;
	u8 nal_ref_idc;
};

struct u8500_h264_sps {
	bool valid;
	u8 sps_id;
	u8 profile_idc;
	u8 level_idc;
	u8 chroma_format_idc;
	u8 log2_max_frame_num;
	u8 poc_type;
	u8 log2_max_poc_lsb;
	u8 delta_pic_order_always_zero;
	s32 offset_for_non_ref_pic;
	s32 offset_for_top_to_bottom_field;
	u16 num_ref_frames_in_poc_cycle;
	s32 offset_for_ref_frame[256];
	u8 max_num_ref_frames;
	u16 pic_width_in_mbs;
	u16 pic_height_in_map_units;
	u8 frame_mbs_only;
	u8 mb_adaptive_frame_field;
	u8 direct_8x8_inference;
	u16 crop_left, crop_right, crop_top, crop_bottom;
	u8 seq_scaling_matrix_present;
	u8 scaling_4x4[6][16];
	u8 scaling_8x8[2][64];
};

struct u8500_h264_pps {
	bool valid;
	u8 pps_id;
	u8 sps_id;
	u8 entropy_coding_mode;
	u8 bottom_field_pic_order_present;
	u8 num_ref_idx_l0_default_m1;
	u8 num_ref_idx_l1_default_m1;
	u8 weighted_pred_flag;
	u8 weighted_bipred_idc;
	s16 pic_init_qp;
	s16 chroma_qp_index_offset;
	s16 second_chroma_qp_index_offset;
	u8 deblk_filter_ctrl_present;
	u8 constrained_intra_pred;
	u8 redundant_pic_cnt_present;
	u8 transform_8x8_mode;
	u8 pic_scaling_matrix_present;
	u8 scaling_4x4[6][16];
	u8 scaling_8x8[2][64];
};

struct u8500_h264_rplm {
	u8 idc;
	u32 val;
};

struct u8500_h264_mmco {
	u8 op;
	u32 arg1;
	u32 arg2;
};

struct u8500_h264_pred_wt {
	u16 luma_log2_denom;
	u16 chroma_log2_denom;
	s16 luma_w[2][16];
	s16 luma_o[2][16];
	s16 chroma_w[2][16][2];
	s16 chroma_o[2][16][2];
};

struct u8500_h264_slice {
	size_t nal_off;
	size_t nal_len;
	u8 nal_type;
	u8 nal_ref_idc;

	u16 first_mb_in_slice;
	u8 slice_type;
	u8 st5;		/* 0=P, 1=B, 2=I, 3=SP, 4=SI */
	u8 pps_id;
	u16 frame_num;
	u16 idr_pic_id;
	u32 poc_lsb;
	s32 delta_poc[2];
	u8 direct_spatial;
	u8 num_ref_l0_m1;
	u8 num_ref_l1_m1;

	u8 nrplm_l0;
	struct u8500_h264_rplm rplm_l0[U8500_H264_MAX_RPLM];
	u8 nrplm_l1;
	struct u8500_h264_rplm rplm_l1[U8500_H264_MAX_RPLM];

	u8 has_wt;
	struct u8500_h264_pred_wt wt;

	u8 no_output_of_prior_pics;
	u8 long_term_ref_flag;
	u8 adaptive_marking;
	u8 nmmco;
	struct u8500_h264_mmco mmco[U8500_H264_MAX_MMCO];

	u8 cabac_init_idc;
	s16 qp;
	u8 deblk_idc;
	s8 alpha_c0_div2;
	s8 beta_div2;

	size_t raw_data_byte;
	u8 raw_data_bit;
	u16 raw_hdr_bits;
};

struct u8500_h264_dpb_slot {
	bool in_use;
	u8 is_ref;		/* 0=unused, 1=short-term, 2=long-term */
	bool needs_output;
	int cap_idx;		/* V4L2 CAPTURE buffer index (-1 if none) */
	int frame_num;
	int frame_num_wrap;
	int pic_num;
	int long_term_frame_idx;
	s32 poc;
	u32 fb_phys;
	u32 mv_phys;
	u64 timestamp;
	u32 field_flags;
};

struct u8500_h264_dpb {
	struct u8500_h264_dpb_slot slot[U8500_H264_MAX_DPB];
	int cap;
	int max_lt_idx;
	s32 prev_poc_msb;
	s32 prev_poc_lsb;
	int prev_frame_num;
	s32 prev_frame_num_offset;
};

struct u8500_h264_scratch {
	u8 clean[U8500_H264_CLEAN_MAX];
	size_t raw_off[U8500_H264_CLEAN_MAX];
};

int u8500_h264_parse_sps(const u8 *nal, size_t len,
			 struct u8500_h264_scratch *sc,
			 struct u8500_h264_sps *s);
int u8500_h264_parse_pps(const u8 *nal, size_t len,
			 const struct u8500_h264_sps sps_tbl[U8500_H264_MAX_SPS],
			 struct u8500_h264_scratch *sc,
			 struct u8500_h264_pps *p);
int u8500_h264_parse_slice_hdr(const u8 *bs, const struct u8500_h264_nal *nu,
			       const struct u8500_h264_sps sps_tbl[U8500_H264_MAX_SPS],
			       const struct u8500_h264_pps pps_tbl[U8500_H264_MAX_PPS],
			       struct u8500_h264_scratch *sc,
			       struct u8500_h264_slice *sl);

s32 u8500_h264_compute_poc(struct u8500_h264_dpb *d,
			   const struct u8500_h264_sps *sps,
			   const struct u8500_h264_slice *sl);
void u8500_h264_dpb_update_pic_nums(struct u8500_h264_dpb *d,
				    const struct u8500_h264_sps *sps,
				    int cur_fn);
void u8500_h264_build_ref_lists(const struct u8500_h264_dpb *d,
				const struct u8500_h264_sps *sps,
				const struct u8500_h264_slice *sl,
				int cur_slot, s32 cur_poc,
				int ref_l0[16], int ref_l1[16]);
void u8500_h264_dpb_mark_picture(struct u8500_h264_dpb *d,
				 const struct u8500_h264_sps *sps,
				 const struct u8500_h264_slice *sl,
				 int cur_slot);

#endif /* U8500_VDEC_H264_H */

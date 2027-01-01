// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek VDEC (MT6739/MT8163): HEVC register programming.
 *
 * The decoder has no firmware. For every picture the CPU resets the core,
 * points the bitstream window at the OUTPUT buffer and walks the first
 * slice segment header through the hardware bit reader (HEVC_VLD). The
 * walk positions the reader on the first bit of slice_segment_data() and
 * issues the hardware parse commands for ref_pic_lists_modification() and
 * pred_weight_table() at the points the hardware expects them. The CPU then
 * programs the SPS, PPS, slice, reference and output registers from the V4L2
 * controls and starts the decode. The hardware decodes every slice of the
 * access unit from that single start.
 *
 * Supported: frame-based decoding with Annex-B start codes, the whole access
 * unit in one OUTPUT buffer starting with the first slice's start code,
 * Main profile, 8-bit 4:2:0, CTB 16 to 64, at most 17 capture buffers.
 * Everything else is rejected with -EINVAL before the decoder starts.
 *
 * Register meanings come from reverse engineering. The programming sequence
 * matches the vendor driver write for write on Main 8-bit 4:2:0 streams with
 * P and I slices, explicit slice RPS, WPP and pred_weight_table. B slices,
 * long-term references, tiles, scaling lists, list modification, PCM and
 * unaligned bitstream starts follow the same model but were not exercised.
 */

#include <linux/bits.h>
#include <linux/iopoll.h>
#include <linux/limits.h>
#include <linux/log2.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <media/videobuf2-dma-contig.h>

#include "mtk-vdec.h"

/* HEVC_VLD bit reader */
#define HVLD_PEEK		0x00	/* 32-bit window, no shift */
#define HVLD_SHIFT(n)		(4 * (n))	/* shift n = 1..32 bits */
#define HVLD_STATUS		0x84	/* write: bitstream mode; [10:8] bit phase */
#define HVLD_BITCNT		0x88	/* bit8 pulse resets the bit counter */
#define HVLD_START		0x90
#define HVLD_CMD		0x94
#define HVLD_CMD_PWT		BIT(0)	/* parse pred_weight_table() */
#define HVLD_CMD_RPL		BIT(4)	/* parse ref_pic_lists_modification() */
#define HVLD_UE			0x98
#define HVLD_SE			0x9c

#define VLD_STATUS		0xf4
#define VLD_FETCH_STATUS	0xe8
#define VLD_CTRL		0x108

#define HEVC_SLICE_B		V4L2_HEVC_SLICE_TYPE_B
#define HEVC_SLICE_P		V4L2_HEVC_SLICE_TYPE_P
#define HEVC_SLICE_I		V4L2_HEVC_SLICE_TYPE_I

#define HEVC_NAL_IDR_W_RADL	19
#define HEVC_NAL_IDR_N_LP	20

#define HEVC_MAX_REFS		16
/* NumPicTotalCurr: at most 8 in Main; HEVC_VLD+0xCC holds 4 bits. */
#define HEVC_MAX_TOTAL_CURR	8
#define HEVC_BITMAP_WORDS	17	/* 0x140..0x17c + 0x1c0 (rows likewise) */

/* Collocated MV buffer: 64 bytes per 16x16 block, plus a 512-byte tail. */
size_t mvdec_hevc_mv_size(unsigned int width, unsigned int height)
{
	return PAGE_ALIGN((ALIGN(width, 64) / 16) * (ALIGN(height, 64) / 16) * 64 +
			  512);
}

/* A capture buffer as the decoder sees it. */
struct mvdec_hevc_buf {
	u32 y;
	u32 c;
	u32 mv;
	s32 poc;
	u8 slot;
	u8 lt;
};

struct mvdec_hevc_pic {
	struct mvdec_dev *vdev;
	const struct v4l2_ctrl_hevc_sps *sps;
	const struct v4l2_ctrl_hevc_pps *pps;
	const struct v4l2_ctrl_hevc_slice_params *sl;
	const struct v4l2_ctrl_hevc_decode_params *dec;
	unsigned int ctb_log2;
	unsigned int ctb;
	unsigned int w, h;
	unsigned int wc, hc;
	bool idr;
	unsigned int n;			/* NumPicTotalCurr */
	struct mvdec_hevc_buf cur;
	struct mvdec_hevc_buf ec;
	struct mvdec_hevc_buf l0[HEVC_MAX_REFS];
	struct mvdec_hevc_buf l1[HEVC_MAX_REFS];
	u8 lt_slots[V4L2_HEVC_DPB_ENTRIES_NUM_MAX];
	unsigned int num_lt_slots;
};

/* Values only the slice header walk can provide (absent from V4L2). */
struct mvdec_hevc_walk {
	int rps_count;		/* num_negative+num_positive of an explicit RPS */
	u32 rps_ref_ndp;	/* NumDeltaPocs[RefRpsIdx] of a predicted RPS */
	u32 nlt_sps;
	u32 nlt_pics;
};

static bool sps_flag(const struct mvdec_hevc_pic *p, u64 flag)
{
	return p->sps->flags & flag;
}

static bool pps_flag(const struct mvdec_hevc_pic *p, u64 flag)
{
	return p->pps->flags & flag;
}

static bool sl_flag(const struct mvdec_hevc_pic *p, u64 flag)
{
	return p->sl->flags & flag;
}

/* Clipped POC distance, as the MV registers take it. */
static s32 poc_diff(s32 cur, s32 ref)
{
	return clamp_t(s64, (s64)cur - ref, -128, 127);
}

static void hvld_write(struct mvdec_dev *vdev, u32 off, u32 val)
{
	mvdec_write(vdev, MVDEC_HEVC_VLD(vdev) + off, val);
}

static int mvdec_poll(struct mvdec_dev *vdev, u32 off, u32 mask, u32 want,
		      unsigned int timeout_us)
{
	u32 val;

	return readl_poll_timeout_atomic(vdev->base + off, val,
					 (val & mask) == want, 1, timeout_us);
}

/* ---- hardware bit reader ---------------------------------------------- */

static void br_skip(struct mvdec_dev *vdev, unsigned int n)
{
	for (; n >= 32; n -= 32)
		mvdec_read(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_SHIFT(32));
	if (n)
		mvdec_read(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_SHIFT(n));
}

/* u(n), n = 0..32: peek the window, then shift. */
static u32 br_u(struct mvdec_dev *vdev, unsigned int n)
{
	u32 v;

	if (!n)
		return 0;
	v = mvdec_read(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_PEEK);
	if (n < 32)
		v >>= 32 - n;
	br_skip(vdev, n);
	return v;
}

static u32 br_ue(struct mvdec_dev *vdev)
{
	return mvdec_read(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_UE);
}

static s32 br_se(struct mvdec_dev *vdev)
{
	return (s32)mvdec_read(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_SE);
}

/* ---- register values derived from the controls ------------------------- */

static u32 reg_bc(const struct mvdec_hevc_pic *p)
{
	/* dependent_slice_segment_flag (bit 30) is 0 for the first segment. */
	return (p->idr ? BIT(31) : 0) | (p->sl->slice_type & 3) << 28 |
	       (order_base_2(p->wc * p->hc) & 0x1f) << 20;
}

static u32 reg_c4_early(const struct mvdec_hevc_pic *p)
{
	u32 st = p->sl->slice_type;
	u32 l0 = st != HEVC_SLICE_I ? p->sl->num_ref_idx_l0_active_minus1 + 1 : 0;
	u32 l1 = st == HEVC_SLICE_B ? p->sl->num_ref_idx_l1_active_minus1 + 1 : 0;

	/* An absent list encodes as 0xf. */
	return ((l1 - 1) & 0xf) << 4 | ((l0 - 1) & 0xf);
}

static u32 reg_cc(unsigned int n)
{
	return (order_base_2(n) & 7) << 4 | (n & 0xf);
}

static u32 reg_c0(const struct mvdec_hevc_pic *p)
{
	const struct v4l2_ctrl_hevc_slice_params *sl = p->sl;
	bool sao = sps_flag(p, V4L2_HEVC_SPS_FLAG_SAMPLE_ADAPTIVE_OFFSET);
	int qp = 26 + p->pps->init_qp_minus26 + sl->slice_qp_delta;
	int cb = sl->slice_cb_qp_offset + p->pps->pps_cb_qp_offset;
	int cr = sl->slice_cr_qp_offset + p->pps->pps_cr_qp_offset;
	u32 v = 0;

	if (sao && sl_flag(p, V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_SAO_LUMA))
		v |= BIT(5);
	if (sao && sl_flag(p, V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_SAO_CHROMA))
		v |= BIT(6);
	if (sl_flag(p, V4L2_HEVC_SLICE_PARAMS_FLAG_CABAC_INIT))
		v |= BIT(7);
	return v | ((u32)qp & 0x7f) << 8 | ((u32)cb & 0x1f) << 16 |
	       ((u32)cr & 0x1f) << 24;
}

static u32 reg_c4(const struct mvdec_hevc_pic *p)
{
	const struct v4l2_ctrl_hevc_slice_params *sl = p->sl;
	u32 st = sl->slice_type;
	u32 merge = st == HEVC_SLICE_I ? 0 : 5 - sl->five_minus_max_num_merge_cand;
	u32 coll = st == HEVC_SLICE_I ? 0 : sl->collocated_ref_idx;
	bool tmvp = !p->idr &&
		    sl_flag(p, V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_TEMPORAL_MVP_ENABLED);
	bool col_l0 = st != HEVC_SLICE_B ||
		      sl_flag(p, V4L2_HEVC_SLICE_PARAMS_FLAG_COLLOCATED_FROM_L0);
	bool mvd_l1_zero = st == HEVC_SLICE_B &&
			   sl_flag(p, V4L2_HEVC_SLICE_PARAMS_FLAG_MVD_L1_ZERO);
	bool dis = false;
	s32 beta = 0, tc = 0;
	u32 v;

	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT)) {
		dis = sl_flag(p, V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_DEBLOCKING_FILTER_DISABLED);
		beta = sl->slice_beta_offset_div2;
		tc = sl->slice_tc_offset_div2;
	}
	v = reg_c4_early(p) | (coll & 0xf) << 8 | (merge & 7) << 12 |
	    ((u32)beta & 0x1f) << 16 | ((u32)tc & 0x1f) << 21;
	if (tmvp)
		v |= BIT(26);
	if (col_l0)
		v |= BIT(27);
	if (mvd_l1_zero)
		v |= BIT(28);
	if (sl_flag(p, V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_LOOP_FILTER_ACROSS_SLICES_ENABLED))
		v |= BIT(29);
	if (dis)
		v |= BIT(30);
	return v;
}

static u32 reg_c8(const struct mvdec_hevc_walk *w, u32 last_rps_count)
{
	return (w->rps_ref_ndp & 0x1f) | (last_rps_count & 0x3f) << 8 |
	       ((w->nlt_sps + w->nlt_pics) & 0x1f) << 16 |
	       (w->nlt_sps & 0x1f) << 24;
}

static u32 reg_a0(const struct mvdec_hevc_pic *p)
{
	const struct v4l2_ctrl_hevc_sps *sps = p->sps;
	bool pcm = sps_flag(p, V4L2_HEVC_SPS_FLAG_PCM_ENABLED);
	/* Without PCM the vendor programs its default sample depth, 7. */
	u32 bl = pcm ? sps->pcm_sample_bit_depth_luma_minus1 : 7;
	u32 bc = pcm ? sps->pcm_sample_bit_depth_chroma_minus1 : 7;
	u32 v = sps->chroma_format_idc & 3;

	if (pcm)
		v |= BIT(2);
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_LISTS_MODIFICATION_PRESENT))
		v |= BIT(3);
	if (sps_flag(p, V4L2_HEVC_SPS_FLAG_AMP_ENABLED))
		v |= BIT(4);
	if (sps_flag(p, V4L2_HEVC_SPS_FLAG_SAMPLE_ADAPTIVE_OFFSET))
		v |= BIT(5);
	if (sps_flag(p, V4L2_HEVC_SPS_FLAG_PCM_LOOP_FILTER_DISABLED))
		v |= BIT(6);
	if (sps_flag(p, V4L2_HEVC_SPS_FLAG_SPS_TEMPORAL_MVP_ENABLED))
		v |= BIT(7);
	if (sps_flag(p, V4L2_HEVC_SPS_FLAG_LONG_TERM_REF_PICS_PRESENT))
		v |= BIT(22);
	return v | (bl & 0xf) << 8 | (bc & 0xf) << 12 |
	       (sps->num_long_term_ref_pics_sps & 0x3f) << 16 |
	       (sps->num_short_term_ref_pic_sets & 0x7f) << 24;
}

static u32 reg_a4(const struct mvdec_hevc_pic *p)
{
	const struct v4l2_ctrl_hevc_sps *sps = p->sps;
	u32 lt = max_t(u32, 1, order_base_2(sps->num_long_term_ref_pics_sps & 0x3f));
	u32 st = max_t(u32, 1, order_base_2(sps->num_short_term_ref_pic_sets & 0x7f));
	u32 v = (lt & 7) << 12 | (st & 7) << 8 |
		((sps->log2_max_pic_order_cnt_lsb_minus4 + 4) & 0x1f);

	if (sps_flag(p, V4L2_HEVC_SPS_FLAG_STRONG_INTRA_SMOOTHING_ENABLED))
		v |= BIT(16);
	return v;
}

static u32 reg_a8(const struct mvdec_hevc_pic *p)
{
	const struct v4l2_ctrl_hevc_sps *sps = p->sps;
	u32 mintb = sps->log2_min_luma_transform_block_size_minus2 + 2;
	u32 maxtb = mintb + sps->log2_diff_max_min_luma_transform_block_size;
	u32 minpcm = 7, maxpcm = 5;	/* vendor defaults without PCM */

	if (sps_flag(p, V4L2_HEVC_SPS_FLAG_PCM_ENABLED)) {
		minpcm = sps->log2_min_pcm_luma_coding_block_size_minus3 + 3;
		maxpcm = minpcm + sps->log2_diff_max_min_pcm_luma_coding_block_size;
	}
	return ((sps->log2_min_luma_coding_block_size_minus3 + 3) & 7) |
	       (p->ctb_log2 & 7) << 4 | (mintb & 7) << 8 | (maxtb & 7) << 12 |
	       (minpcm & 7) << 16 | (maxpcm & 7) << 20 |
	       (sps->max_transform_hierarchy_depth_inter & 7) << 24 |
	       (sps->max_transform_hierarchy_depth_intra & 7) << 28;
}

static u32 reg_ac(const struct mvdec_hevc_pic *p)
{
	static const u64 bits[] = {
		V4L2_HEVC_PPS_FLAG_SIGN_DATA_HIDING_ENABLED,
		V4L2_HEVC_PPS_FLAG_CABAC_INIT_PRESENT,
		V4L2_HEVC_PPS_FLAG_CONSTRAINED_INTRA_PRED,
		V4L2_HEVC_PPS_FLAG_TRANSFORM_SKIP_ENABLED,
		V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED,
		V4L2_HEVC_PPS_FLAG_WEIGHTED_BIPRED,
		V4L2_HEVC_PPS_FLAG_OUTPUT_FLAG_PRESENT,
		V4L2_HEVC_PPS_FLAG_TRANSQUANT_BYPASS_ENABLED,
		V4L2_HEVC_PPS_FLAG_DEPENDENT_SLICE_SEGMENT_ENABLED,
		V4L2_HEVC_PPS_FLAG_ENTROPY_CODING_SYNC_ENABLED,
		0,	/* bit 10 unused */
		V4L2_HEVC_PPS_FLAG_SLICE_SEGMENT_HEADER_EXTENSION_PRESENT,
	};
	const struct v4l2_ctrl_hevc_pps *pps = p->pps;
	unsigned int i;
	u32 v = 0;

	for (i = 0; i < ARRAY_SIZE(bits); i++)
		if (bits[i] && pps_flag(p, bits[i]))
			v |= BIT(i);
	return v | (pps->num_ref_idx_l0_default_active_minus1 & 0xf) << 16 |
	       (pps->num_ref_idx_l1_default_active_minus1 & 0xf) << 20 |
	       ((pps->log2_parallel_merge_level_minus2 + 2) & 7) << 24 |
	       (pps->num_extra_slice_header_bits & 7) << 28;
}

static u32 reg_b0(const struct mvdec_hevc_pic *p)
{
	const struct v4l2_ctrl_hevc_pps *pps = p->pps;
	u32 v = ((p->ctb_log2 - pps->diff_cu_qp_delta_depth) & 7) << 4 |
		((u32)(26 + pps->init_qp_minus26) & 0x7f) << 8 |
		((u32)pps->pps_cb_qp_offset & 0x1f) << 16 |
		((u32)pps->pps_cr_qp_offset & 0x1f) << 24;

	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_CU_QP_DELTA_ENABLED))
		v |= BIT(0);
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_PPS_SLICE_CHROMA_QP_OFFSETS_PRESENT))
		v |= BIT(1);
	return v;
}

static u32 reg_b4(const struct mvdec_hevc_pic *p)
{
	bool tiles = pps_flag(p, V4L2_HEVC_PPS_FLAG_TILES_ENABLED);
	/* Loop filtering across tiles reads as enabled without tiles. */
	bool lfat = !tiles ||
		    pps_flag(p, V4L2_HEVC_PPS_FLAG_LOOP_FILTER_ACROSS_TILES_ENABLED);

	return (tiles ? BIT(0) : 0) | (p->pps->num_tile_columns_minus1 & 0x1f) << 8 |
	       (p->pps->num_tile_rows_minus1 & 0x1f) << 16 | (lfat ? BIT(24) : 0);
}

static u32 reg_b8(const struct mvdec_hevc_pic *p)
{
	u32 v = ((u32)p->pps->pps_beta_offset_div2 & 0x1f) << 4 |
		((u32)p->pps->pps_tc_offset_div2 & 0x1f) << 9;

	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_PPS_LOOP_FILTER_ACROSS_SLICES_ENABLED))
		v |= BIT(0);
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT))
		v |= BIT(1);
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_OVERRIDE_ENABLED))
		v |= BIT(2);
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_PPS_DISABLE_DEBLOCKING_FILTER))
		v |= BIT(3);
	return v;
}

/*
 * Tile boundary bitmap: bit k is set when a tile column (row) ends at CTB
 * column (row) k. Without tiles the picture is one tile. Checked against
 * the picture size in mvdec_hevc_check().
 */
static void tile_bitmap(u32 *map, unsigned int ctbs, unsigned int num,
			const u8 *size_minus1, bool uniform)
{
	unsigned int i, end = 0;

	memset(map, 0, HEVC_BITMAP_WORDS * sizeof(*map));
	for (i = 0; i < num; i++) {
		if (uniform)
			end = ((i + 1) * ctbs) / num;
		else if (i < num - 1)
			end += size_minus1[i] + 1;
		else
			end = ctbs;
		map[(end - 1) / 32] |= BIT((end - 1) % 32);
	}
}

/* ---- slice segment header walk ------------------------------------------ */

static int walk_st_rps(struct mvdec_hevc_pic *p, struct mvdec_hevc_walk *w)
{
	struct mvdec_dev *vdev = p->vdev;
	u32 idx = p->sps->num_short_term_ref_pic_sets;
	u32 i, nn, np;

	if (idx && br_u(vdev, 1)) {
		/* inter_ref_pic_set_prediction_flag */
		u32 nref = p->dec->num_delta_pocs_of_ref_rps_idx;

		if (br_ue(vdev) >= idx)		/* delta_idx_minus1 */
			return -EINVAL;
		if (nref > 2 * V4L2_HEVC_DPB_ENTRIES_NUM_MAX)
			return -EINVAL;
		br_u(vdev, 1);			/* delta_rps_sign */
		br_ue(vdev);			/* abs_delta_rps_minus1 */
		for (i = 0; i <= nref; i++)
			if (!br_u(vdev, 1))	/* used_by_curr_pic_flag */
				br_u(vdev, 1);	/* use_delta_flag */
		w->rps_ref_ndp = nref;
		return 0;
	}
	nn = br_ue(vdev);
	np = br_ue(vdev);
	if (nn > V4L2_HEVC_DPB_ENTRIES_NUM_MAX || np > V4L2_HEVC_DPB_ENTRIES_NUM_MAX)
		return -EINVAL;
	for (i = 0; i < nn + np; i++) {
		br_ue(vdev);			/* delta_poc_sX_minus1 */
		br_u(vdev, 1);			/* used_by_curr_pic_sX_flag */
	}
	w->rps_count = nn + np;
	return 0;
}

/*
 * Read the first slice segment header through the hardware reader, in syntax
 * order, and leave the reader on the first bit of slice_segment_data(). The
 * SPS/PPS controls decide which fields are present; the values come from the
 * reader. The hardware parses ref_pic_lists_modification() and
 * pred_weight_table() itself when commanded at their first bit.
 */
static int mvdec_hevc_walk(struct mvdec_hevc_pic *p, struct mvdec_hevc_walk *w)
{
	struct mvdec_dev *vdev = p->vdev;
	const struct v4l2_ctrl_hevc_sps *sps = p->sps;
	const struct v4l2_ctrl_hevc_pps *pps = p->pps;
	u32 nal = p->sl->nal_unit_type;
	u32 lsb_bits = sps->log2_max_pic_order_cnt_lsb_minus4 + 4;
	bool tmvp = false, sao_l = false, sao_c = false, dis = false;
	u32 i, n, st, len, nl0 = 0, nl1 = 0;
	int ret;

	memset(w, 0, sizeof(*w));
	w->rps_count = -1;

	hvld_write(vdev, HVLD_BITCNT, 0x100);
	hvld_write(vdev, HVLD_BITCNT, 0);

	/* first_slice_segment_in_pic_flag: frame-based decoding needs it set. */
	if (!br_u(vdev, 1))
		return -EINVAL;
	if (nal >= 16 && nal <= 23)
		br_u(vdev, 1);			/* no_output_of_prior_pics_flag */
	br_ue(vdev);				/* slice_pic_parameter_set_id */
	for (i = 0; i < pps->num_extra_slice_header_bits; i++)
		br_u(vdev, 1);			/* slice_reserved_flag */
	st = br_ue(vdev);
	if (st != p->sl->slice_type)
		return -EINVAL;
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_OUTPUT_FLAG_PRESENT))
		br_u(vdev, 1);			/* pic_output_flag */
	hvld_write(vdev, 0xbc, reg_bc(p));
	/* separate_colour_plane_flag is rejected, so no colour_plane_id. */

	if (!p->idr) {
		br_u(vdev, lsb_bits);		/* slice_pic_order_cnt_lsb */
		if (!br_u(vdev, 1)) {		/* short_term_ref_pic_set_sps_flag */
			ret = walk_st_rps(p, w);
			if (ret)
				return ret;
		} else if (sps->num_short_term_ref_pic_sets > 1) {
			br_u(vdev, order_base_2(sps->num_short_term_ref_pic_sets));
		}
		if (sps_flag(p, V4L2_HEVC_SPS_FLAG_LONG_TERM_REF_PICS_PRESENT)) {
			if (sps->num_long_term_ref_pics_sps)
				w->nlt_sps = br_ue(vdev);
			w->nlt_pics = br_ue(vdev);
			if (w->nlt_sps > sps->num_long_term_ref_pics_sps ||
			    w->nlt_pics > 32 || w->nlt_sps + w->nlt_pics > 32)
				return -EINVAL;
			for (i = 0; i < w->nlt_sps + w->nlt_pics; i++) {
				if (i < w->nlt_sps) {
					/* lt_idx_sps */
					br_u(vdev, order_base_2(sps->num_long_term_ref_pics_sps));
				} else {
					br_u(vdev, lsb_bits);	/* poc_lsb_lt */
					br_u(vdev, 1);	/* used_by_curr_pic_lt_flag */
				}
				if (br_u(vdev, 1))	/* delta_poc_msb_present_flag */
					br_ue(vdev);	/* delta_poc_msb_cycle_lt */
			}
		}
		if (sps_flag(p, V4L2_HEVC_SPS_FLAG_SPS_TEMPORAL_MVP_ENABLED))
			tmvp = br_u(vdev, 1);	/* slice_temporal_mvp_enabled_flag */
	}
	if (sps_flag(p, V4L2_HEVC_SPS_FLAG_SAMPLE_ADAPTIVE_OFFSET)) {
		sao_l = br_u(vdev, 1);
		if (sps->chroma_format_idc)
			sao_c = br_u(vdev, 1);
	}
	if (st != HEVC_SLICE_I) {
		nl0 = pps->num_ref_idx_l0_default_active_minus1 + 1;
		if (st == HEVC_SLICE_B)
			nl1 = pps->num_ref_idx_l1_default_active_minus1 + 1;
		if (br_u(vdev, 1)) {		/* num_ref_idx_active_override_flag */
			nl0 = br_ue(vdev) + 1;
			if (st == HEVC_SLICE_B)
				nl1 = br_ue(vdev) + 1;
		}
		if (nl0 > 15 || nl1 > 15)
			return -EINVAL;
		hvld_write(vdev, 0xc4, reg_c4_early(p));
		if (p->n > 1 &&
		    pps_flag(p, V4L2_HEVC_PPS_FLAG_LISTS_MODIFICATION_PRESENT)) {
			hvld_write(vdev, 0xcc, reg_cc(p->n));
			hvld_write(vdev, HVLD_CMD, HVLD_CMD_RPL);
			ret = mvdec_poll(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_CMD,
					 HVLD_CMD_RPL, 0, 1500);
			if (ret)
				return ret;
		}
		if (st == HEVC_SLICE_B)
			br_u(vdev, 1);		/* mvd_l1_zero_flag */
		if (pps_flag(p, V4L2_HEVC_PPS_FLAG_CABAC_INIT_PRESENT))
			br_u(vdev, 1);		/* cabac_init_flag */
		if (tmvp) {
			bool col_l0 = true;

			if (st == HEVC_SLICE_B)
				col_l0 = br_u(vdev, 1);
			if ((col_l0 && nl0 > 1) || (!col_l0 && nl1 > 1))
				br_ue(vdev);	/* collocated_ref_idx */
		}
		if ((pps_flag(p, V4L2_HEVC_PPS_FLAG_WEIGHTED_PRED) && st == HEVC_SLICE_P) ||
		    (pps_flag(p, V4L2_HEVC_PPS_FLAG_WEIGHTED_BIPRED) && st == HEVC_SLICE_B)) {
			hvld_write(vdev, HVLD_CMD, HVLD_CMD_PWT);
			ret = mvdec_poll(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_CMD,
					 HVLD_CMD_PWT, 0, 1500);
			if (ret)
				return ret;
		}
		br_ue(vdev);			/* five_minus_max_num_merge_cand */
	}
	br_se(vdev);				/* slice_qp_delta */
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_PPS_SLICE_CHROMA_QP_OFFSETS_PRESENT)) {
		br_se(vdev);
		br_se(vdev);
	}
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT)) {
		dis = pps_flag(p, V4L2_HEVC_PPS_FLAG_PPS_DISABLE_DEBLOCKING_FILTER);
		if (pps_flag(p, V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_OVERRIDE_ENABLED) &&
		    br_u(vdev, 1)) {		/* deblocking_filter_override_flag */
			dis = br_u(vdev, 1);
			if (!dis) {
				br_se(vdev);	/* slice_beta_offset_div2 */
				br_se(vdev);	/* slice_tc_offset_div2 */
			}
		}
	}
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_PPS_LOOP_FILTER_ACROSS_SLICES_ENABLED) &&
	    (sao_l || sao_c || !dis))
		br_u(vdev, 1);	/* slice_loop_filter_across_slices_enabled_flag */
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_TILES_ENABLED) ||
	    pps_flag(p, V4L2_HEVC_PPS_FLAG_ENTROPY_CODING_SYNC_ENABLED)) {
		/* Entry points are read and dropped; the hardware finds them. */
		n = br_ue(vdev);
		if (n >= p->wc * p->hc)
			return -EINVAL;
		if (n) {
			len = br_ue(vdev) + 1;
			if (len > 32)
				return -EINVAL;
			for (i = 0; i < n; i++)
				br_u(vdev, len);
		}
	}
	if (pps_flag(p, V4L2_HEVC_PPS_FLAG_SLICE_SEGMENT_HEADER_EXTENSION_PRESENT)) {
		n = br_ue(vdev);
		if (n > 256)
			return -EINVAL;
		for (i = 0; i < n; i++)
			br_u(vdev, 8);
	}
	/* byte_alignment(): at least one bit, up to the next byte boundary. */
	n = (mvdec_read(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_STATUS) >> 8) & 7;
	br_skip(vdev, 8 - n);
	return 0;
}

/* ---- buffers ------------------------------------------------------------ */

static int mvdec_hevc_buf(struct mvdec_ctx *ctx, struct vb2_buffer *vb,
			  struct mvdec_hevc_buf *b)
{
	dma_addr_t y, c;

	/* The slot id is 5 bits and is programmed as slot + 1. */
	if (vb->index >= MVDEC_HEVC_SLOTS || !ctx->mv[vb->index].cpu)
		return -EINVAL;
	y = vb2_dma_contig_plane_dma_addr(vb, 0);
	c = vb2_dma_contig_plane_dma_addr(vb, 1);
	/* MC+0x224 takes Y >> 9 and MC+0x228 C >> 8. */
	if (y & 0x1ff || c & 0xff)
		return -EINVAL;
	b->y = lower_32_bits(y);
	b->c = lower_32_bits(c);
	b->mv = lower_32_bits(ctx->mv[vb->index].dma);
	b->slot = vb->index;
	b->lt = 0;
	return 0;
}

static int mvdec_hevc_ref(struct mvdec_ctx *ctx, struct mvdec_hevc_pic *p,
			  unsigned int idx, struct mvdec_hevc_buf *b)
{
	struct vb2_queue *vq = v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx);
	const struct v4l2_hevc_dpb_entry *e;
	struct vb2_buffer *vb;
	int ret;

	if (idx >= p->dec->num_active_dpb_entries)
		return -EINVAL;
	e = &p->dec->dpb[idx];
	/* A missing reference rejects the picture. */
	vb = vb2_find_buffer(vq, e->timestamp);
	if (!vb)
		return -EINVAL;
	ret = mvdec_hevc_buf(ctx, vb, b);
	if (ret)
		return ret;
	b->poc = e->pic_order_cnt_val;
	b->lt = !!(e->flags & V4L2_HEVC_DPB_ENTRY_LONG_TERM_REFERENCE);
	return 0;
}

/*
 * Reference lists as the hardware wants them: the initial lists
 * (RefPicListTemp0/1) cycled to 16 entries,
 *   L0 = StCurrBefore, StCurrAfter, LtCurr
 *   L1 = StCurrAfter, StCurrBefore, LtCurr.
 * The hardware applies list_entry_lX from the bitstream itself.
 */
static int mvdec_hevc_lists(struct mvdec_ctx *ctx, struct mvdec_hevc_pic *p)
{
	const struct v4l2_ctrl_hevc_decode_params *dec = p->dec;
	unsigned int nb = dec->num_poc_st_curr_before;
	unsigned int na = dec->num_poc_st_curr_after;
	unsigned int nl = dec->num_poc_lt_curr;
	struct mvdec_hevc_buf t[HEVC_MAX_TOTAL_CURR];
	unsigned int i, j, k = 0;
	int ret = 0;

	if (dec->num_active_dpb_entries > V4L2_HEVC_DPB_ENTRIES_NUM_MAX)
		return -EINVAL;
	p->n = nb + na + nl;
	if (p->n > HEVC_MAX_TOTAL_CURR)
		return -EINVAL;
	for (i = 0; i < nb && !ret; i++)
		ret = mvdec_hevc_ref(ctx, p, dec->poc_st_curr_before[i], &t[k++]);
	for (i = 0; i < na && !ret; i++)
		ret = mvdec_hevc_ref(ctx, p, dec->poc_st_curr_after[i], &t[k++]);
	for (i = 0; i < nl && !ret; i++)
		ret = mvdec_hevc_ref(ctx, p, dec->poc_lt_curr[i], &t[k++]);
	if (ret)
		return ret;
	for (i = 0; p->n && i < HEVC_MAX_REFS; i++) {
		j = i % p->n;
		p->l0[i] = t[j];
		if (j < na)
			p->l1[i] = t[nb + j];
		else if (j < na + nb)
			p->l1[i] = t[j - na];
		else
			p->l1[i] = t[j];
	}

	/* Slots of every long-term picture in the DPB, for MV+0x328. */
	p->num_lt_slots = 0;
	for (i = 0; i < dec->num_active_dpb_entries; i++) {
		struct mvdec_hevc_buf b;

		if (!(dec->dpb[i].flags & V4L2_HEVC_DPB_ENTRY_LONG_TERM_REFERENCE))
			continue;
		ret = mvdec_hevc_ref(ctx, p, i, &b);
		if (ret)
			return ret;
		p->lt_slots[p->num_lt_slots++] = b.slot;
	}
	return 0;
}

/*
 * Error-concealment reference (driver policy): among the other capture
 * buffers that hold a decoded picture, the one with the nearest POC, the
 * lowest index winning ties; otherwise the current buffer.
 */
static void mvdec_hevc_choose_ec(struct mvdec_ctx *ctx, struct mvdec_hevc_pic *p)
{
	struct vb2_queue *vq = v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx);
	struct mvdec_hevc_state *s = &ctx->hevc;
	s64 best_d = S64_MAX;
	unsigned int i;

	p->ec = p->cur;
	for (i = 0; i < MVDEC_HEVC_SLOTS; i++) {
		struct mvdec_hevc_buf b;
		struct vb2_buffer *vb;
		s64 d;

		if (i == p->cur.slot || !(s->held & BIT(i)))
			continue;
		vb = vb2_get_buffer(vq, i);
		if (!vb || mvdec_hevc_buf(ctx, vb, &b))
			continue;
		d = abs((s64)p->dec->pic_order_cnt_val - s->poc[i]);
		if (d < best_d) {
			best_d = d;
			p->ec = b;
		}
	}
}

/* ---- validation --------------------------------------------------------- */

static int mvdec_hevc_check(struct mvdec_ctx *ctx, const struct mvdec_hevc_run *run)
{
	const struct v4l2_ctrl_hevc_sps *sps = run->sps;
	const struct v4l2_ctrl_hevc_pps *pps = run->pps;
	const struct v4l2_ctrl_hevc_slice_params *sl = run->slices;
	unsigned int min_cb, ctb_log2, ctb, wc, hc, i, sum;

	if (!sps || !pps || !sl || !run->num_slices || !run->decode)
		return -EINVAL;
	if (sps->flags & V4L2_HEVC_SPS_FLAG_SCALING_LIST_ENABLED && !run->scaling)
		return -EINVAL;
	/* 8-bit 4:2:0 only: no 10-bit, 4:0:0, 4:2:2, 4:4:4 or colour planes. */
	if (sps->chroma_format_idc != 1 || sps->bit_depth_luma_minus8 ||
	    sps->bit_depth_chroma_minus8 ||
	    sps->flags & V4L2_HEVC_SPS_FLAG_SEPARATE_COLOUR_PLANE)
		return -EINVAL;
	if (!sps->pic_width_in_luma_samples || !sps->pic_height_in_luma_samples ||
	    sps->pic_width_in_luma_samples > ctx->dst_fmt.width ||
	    sps->pic_height_in_luma_samples > ctx->dst_fmt.height)
		return -EINVAL;
	min_cb = sps->log2_min_luma_coding_block_size_minus3 + 3;
	ctb_log2 = min_cb + sps->log2_diff_max_min_luma_coding_block_size;
	if (ctb_log2 < 4 || ctb_log2 > 6)
		return -EINVAL;
	if (sps->log2_max_pic_order_cnt_lsb_minus4 > 12 ||
	    sps->num_short_term_ref_pic_sets > 64 ||
	    sps->num_long_term_ref_pics_sps > 32 ||
	    pps->num_extra_slice_header_bits > 7)
		return -EINVAL;

	ctb = 1 << ctb_log2;
	wc = DIV_ROUND_UP(sps->pic_width_in_luma_samples, ctb);
	hc = DIV_ROUND_UP(sps->pic_height_in_luma_samples, ctb);
	if (pps->flags & V4L2_HEVC_PPS_FLAG_TILES_ENABLED) {
		/* Tile bitmaps are ported but untested on hardware. */
		if (pps->num_tile_columns_minus1 >= min_t(unsigned int, wc, 20) ||
		    pps->num_tile_rows_minus1 >= min_t(unsigned int, hc, 22))
			return -EINVAL;
		if (!(pps->flags & V4L2_HEVC_PPS_FLAG_UNIFORM_SPACING)) {
			for (i = 0, sum = 0; i < pps->num_tile_columns_minus1; i++)
				sum += pps->column_width_minus1[i] + 1;
			if (sum >= wc)
				return -EINVAL;
			for (i = 0, sum = 0; i < pps->num_tile_rows_minus1; i++)
				sum += pps->row_height_minus1[i] + 1;
			if (sum >= hc)
				return -EINVAL;
		}
	}

	/* VCL NAL unit types 0..9 and 16..21 only. */
	if ((sl->nal_unit_type > 9 && sl->nal_unit_type < 16) ||
	    sl->nal_unit_type > 21 || sl->slice_type > HEVC_SLICE_I)
		return -EINVAL;
	return 0;
}

/* ---- programming -------------------------------------------------------- */

static void mvdec_hevc_reset(struct mvdec_dev *vdev)
{
	const struct mvdec_hevc_reset_cfg *cfg = &vdev->soc->hevc;

	mvdec_write(vdev, MVDEC_VLD(vdev) + VLD_CTRL, 0x101);
	mvdec_write(vdev, MVDEC_MISC(vdev) + 0xf4, 0);
	mvdec_write(vdev, MVDEC_VLD(vdev) + VLD_CTRL, 0x101);
	mvdec_write(vdev, MVDEC_MISC(vdev) + 0xc8, cfg->misc_c8);
	mvdec_write(vdev, MVDEC_MISC(vdev) + 0xcc, cfg->misc_cc);
	mvdec_write(vdev, MVDEC_MISC(vdev) + 0x178, cfg->misc_178);
	mvdec_write(vdev, MVDEC_MISC(vdev) + 0x84, 2);
	mvdec_write(vdev, MVDEC_VLD(vdev) + VLD_CTRL, 0);
	if (cfg->gcon_18)
		mvdec_write(vdev, MVDEC_GCON(vdev) + 0x18, 1);
	mvdec_write(vdev, MVDEC_MISC(vdev) + 0xec, 1);
	mvdec_write(vdev, MVDEC_MISC(vdev) + 0x04, cfg->misc_04);
}

/* Wait for the VLD SRAM: when bit 15 is set, until bit 0 is set. */
static int mvdec_hevc_sram_wait(struct mvdec_dev *vdev)
{
	if (!(mvdec_read(vdev, MVDEC_VLD(vdev) + VLD_STATUS) & BIT(15)))
		return 0;
	return mvdec_poll(vdev, MVDEC_VLD(vdev) + VLD_STATUS, BIT(0), BIT(0), 50000);
}

/*
 * Bitstream window over the OUTPUT buffer and the barrel shifter on the
 * first slice's start code, then past the start code and NAL header.
 */
static int mvdec_hevc_bitstream(struct mvdec_hevc_pic *p, u32 pa, u32 len)
{
	struct mvdec_dev *vdev = p->vdev;
	u32 end = pa + len + 0x200;
	u32 win, i;
	int ret;

	hvld_write(vdev, HVLD_STATUS, 1);	/* HEVC bitstream mode */
	mvdec_write(vdev, MVDEC_VLD(vdev) + 0xec, 0x10000000);
	mvdec_write(vdev, MVDEC_VLD(vdev) + 0xb4, pa >> 6);	/* VFIFO start */
	mvdec_write(vdev, MVDEC_VLD(vdev) + 0xb8, end >> 6);	/* VFIFO end */
	ret = mvdec_hevc_sram_wait(vdev);
	if (ret)
		return ret;
	mvdec_write(vdev, MVDEC_VLD(vdev) + 0xb0, pa);	/* read pointer */
	mvdec_write(vdev, MVDEC_VLD(vdev) + 0x110, end & ~0x3f);	/* write pointer */
	mvdec_write(vdev, MVDEC_VLD(vdev) + VLD_CTRL, 0x100);
	mvdec_write(vdev, MVDEC_VLD(vdev) + VLD_CTRL, 0);
	mvdec_write(vdev, MVDEC_VLD(vdev) + 0x8c, 0x100000);	/* initial fetch */
	ret = mvdec_poll(vdev, MVDEC_VLD(vdev) + VLD_FETCH_STATUS, BIT(0), BIT(0),
			 50000);
	dev_dbg(vdev->dev,
		"hevc fetch: vld f4=%08x e8=%08x b0=%08x 110=%08x ec=%08x ret=%d\n",
		readl(vdev->base + MVDEC_VLD(vdev) + 0xf4),
		readl(vdev->base + MVDEC_VLD(vdev) + VLD_FETCH_STATUS),
		readl(vdev->base + MVDEC_VLD(vdev) + 0xb0),
		readl(vdev->base + MVDEC_VLD(vdev) + 0x110),
		readl(vdev->base + MVDEC_VLD(vdev) + 0xec), ret);
	if (ret)
		return ret;
	mvdec_write(vdev, MVDEC_VLD(vdev) + 0x8c, 0x800000);	/* load the shifter */

	/*
	 * The shifter loads from a 16-byte boundary: drop the bytes before
	 * the read pointer. Untested: the vendor also consults
	 * HEVC_VLD+0x84[27:24] here, and every traced buffer was aligned.
	 */
	for (i = 0; i < (pa & 0xf); i++)
		mvdec_read(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_SHIFT(8));

	/* 4-byte (00 00 00 01) or 3-byte (00 00 01) start code at offset 0. */
	win = mvdec_read(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_PEEK);
	if (win == 0x00000001)
		br_skip(vdev, 8);
	else if (win >> 8 != 0x000001)
		return -EINVAL;
	br_skip(vdev, 8);
	/* Check the NAL header against the controls before the walk. */
	win = mvdec_read(vdev, MVDEC_HEVC_VLD(vdev) + HVLD_PEEK);
	if (((win >> 9) & 0x3f) != p->sl->nal_unit_type)
		return -EINVAL;
	br_skip(vdev, 32);
	return 0;
}

static void mvdec_hevc_write_refs(struct mvdec_hevc_pic *p, u32 len)
{
	struct mvdec_dev *vdev = p->vdev;
	const struct v4l2_ctrl_hevc_slice_params *sl = p->sl;
	s32 poc = p->dec->pic_order_cnt_val;
	unsigned int i, best = 0, nl0 = 0, nl1 = 0;
	s32 d, best_d = S32_MAX;
	u32 word;
	bool nobwd;

	mvdec_write(vdev, MVDEC_MC(vdev) + 0xa60, 0);		/* no UFO */

	/* Error-concealment preset: every list entry on the EC picture. */
	for (i = 0; i < HEVC_MAX_REFS; i++) {
		mvdec_write(vdev, MVDEC_MC(vdev) + 0x4dc + 4 * i, p->ec.y);
		mvdec_write(vdev, MVDEC_MC(vdev) + 0x45c + 4 * i, p->ec.y);
		mvdec_write(vdev, MVDEC_MC(vdev) + 0xbe0 + 4 * i, p->ec.c);
		mvdec_write(vdev, MVDEC_MC(vdev) + 0xc60 + 4 * i, p->ec.c);
		mvdec_write(vdev, MVDEC_MV(vdev) + 4 * i, p->ec.mv >> 4);
		mvdec_write(vdev, MVDEC_MV(vdev) + 0x40 + 4 * i, p->ec.mv >> 4);
	}
	hvld_write(vdev, 0xe0, 0xfffefffb);	/* error enable mask */
	/* Probably the data end for error detection; vendor-derived +6. */
	hvld_write(vdev, 0xd0, len + 6);
	hvld_write(vdev, 0xd4, 0x04011d01);
	mvdec_write(vdev, MVDEC_PP(vdev) + 0x40,
		    pps_flag(p, V4L2_HEVC_PPS_FLAG_TILES_ENABLED) ?
		    0x80004011 : 0x7011);

	/* L0 entry with the smallest clipped |POC difference|, first wins. */
	for (i = 0; i < p->n; i++) {
		d = abs(poc_diff(poc, p->l0[i].poc));
		if (d < best_d) {
			best_d = d;
			best = i;
		}
	}
	mvdec_write(vdev, MVDEC_MV(vdev) + 0x210, best << 4);

	/* 1 when no active reference follows the current picture. */
	if (sl->slice_type != HEVC_SLICE_I)
		nl0 = sl->num_ref_idx_l0_active_minus1 + 1;
	if (sl->slice_type == HEVC_SLICE_B)
		nl1 = sl->num_ref_idx_l1_active_minus1 + 1;
	nobwd = p->n;
	for (i = 0; nobwd && i < min_t(unsigned int, nl0, HEVC_MAX_REFS); i++)
		nobwd = p->l0[i].poc <= poc;
	for (i = 0; nobwd && i < min_t(unsigned int, nl1, HEVC_MAX_REFS); i++)
		nobwd = p->l1[i].poc <= poc;
	mvdec_write(vdev, MVDEC_MV(vdev) + 0x320, nobwd);

	if (p->n) {
		word = 0;
		for (i = 0; i < HEVC_MAX_REFS; i++)
			word |= (u32)p->l0[i].lt << i | (u32)p->l1[i].lt << (16 + i);
		mvdec_write(vdev, MVDEC_MV(vdev) + 0x324, word);
	}
	/* Long-term DPB slots, four per word (untested). */
	for (i = 0; i < p->num_lt_slots; i += 4) {
		unsigned int j;

		word = 0;
		for (j = 0; j < 4 && i + j < p->num_lt_slots; j++)
			word |= ((p->lt_slots[i + j] + 1) & 0x1f) << (8 * j);
		mvdec_write(vdev, MVDEC_MV(vdev) + 0x328 + i, word);
	}
	if (p->n) {
		for (i = 0; i < HEVC_MAX_REFS; i++)
			mvdec_write(vdev, MVDEC_MV(vdev) + 0x338 + 4 * i,
				    ((p->l0[i].slot + 1) & 0x1f) << 8 |
				    ((u32)poc_diff(poc, p->l0[i].poc) & 0xff));
		for (i = 0; i < HEVC_MAX_REFS; i++)
			mvdec_write(vdev, MVDEC_MV(vdev) + 0x378 + 4 * i,
				    ((p->l1[i].slot + 1) & 0x1f) << 8 |
				    ((u32)poc_diff(poc, p->l1[i].poc) & 0xff));
	}
	mvdec_write(vdev, MVDEC_MV(vdev) + 0x20c, p->cur.mv >> 4);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0xb5c, 1);
	if (!p->n)
		return;
	for (i = 0; i < HEVC_MAX_REFS; i++) {
		mvdec_write(vdev, MVDEC_MV(vdev) + 4 * i, p->l0[i].mv >> 4);
		mvdec_write(vdev, MVDEC_MC(vdev) + 0x45c + 4 * i, p->l0[i].y);
		mvdec_write(vdev, MVDEC_MC(vdev) + 0xbe0 + 4 * i, p->l0[i].c);
	}
	for (i = 0; i < HEVC_MAX_REFS; i++) {
		mvdec_write(vdev, MVDEC_MV(vdev) + 0x40 + 4 * i, p->l1[i].mv >> 4);
		mvdec_write(vdev, MVDEC_MC(vdev) + 0x4dc + 4 * i, p->l1[i].y);
		mvdec_write(vdev, MVDEC_MC(vdev) + 0xc60 + 4 * i, p->l1[i].c);
	}
}

static void mvdec_hevc_write_output(struct mvdec_hevc_pic *p, u32 pitch)
{
	struct mvdec_dev *vdev = p->vdev;
	u32 wpix = p->wc * p->ctb, hpix = p->hc * p->ctb;

	mvdec_write(vdev, MVDEC_MC(vdev) + 0xaf8,
		    mvdec_read(vdev, MVDEC_MC(vdev) + 0xaf8) | BIT(8));
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x208, p->w);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x20c, p->h);
	/* The vendor writes its fixed-buffer pitch first; it is the same. */
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x980, pitch >> 4);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x980, pitch >> 4);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x934, p->cur.c - p->cur.y);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x220, 1);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x224, p->cur.y >> 9);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x228, p->cur.c >> 8);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x22c, wpix >> 4);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x238, p->sps->chroma_format_idc ? 3 : 2);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x250, 1);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x260, (wpix >> 4) - 1);
	mvdec_write(vdev, MVDEC_MC(vdev) + 0x264, (hpix >> 4) - 1);
	/* 10-bit output (MC+0xCEC, PP+0xB8C/0xB90) is rejected earlier. */
}

static u32 sl_word(const u8 *r, unsigned int stride, unsigned int i)
{
	return r[i] | r[i + stride] << 8 | r[i + 2 * stride] << 16 |
	       (u32)r[i + 3 * stride] << 24;
}

static void sl_pair(struct mvdec_dev *vdev, unsigned int *idx, u32 word)
{
	mvdec_write(vdev, MVDEC_VLD(vdev) + 0x260, (*idx)++);
	mvdec_write(vdev, MVDEC_VLD(vdev) + 0x264, word);
}

/* 8x8 base matrices: each column of the top half, then of the bottom half. */
static void sl_write_8x8(struct mvdec_dev *vdev, unsigned int *idx,
			 const u8 (*mats)[64], unsigned int num)
{
	unsigned int i, j;

	for (j = 0; j < num; j++) {
		for (i = 0; i < 8; i++) {
			sl_pair(vdev, idx, sl_word(mats[j], 8, i));
			sl_pair(vdev, idx, sl_word(mats[j], 8, 32 + i));
		}
	}
}

/*
 * Scaling lists (untested). V4L2 supplies raster order; a 4x4 word holds a
 * column of the matrix. 248 index/data pairs cover sizeId 0..3.
 */
static void mvdec_hevc_write_scaling(struct mvdec_hevc_pic *p,
				     const struct v4l2_ctrl_hevc_scaling_matrix *m)
{
	struct mvdec_dev *vdev = p->vdev;
	bool en = sps_flag(p, V4L2_HEVC_SPS_FLAG_SCALING_LIST_ENABLED);
	unsigned int i, j, idx = 0;
	const u8 *dc16, *dc32;

	mvdec_write(vdev, MVDEC_PP(vdev) + 0x630, en);
	if (!en)
		return;
	dc16 = m->scaling_list_dc_coef_16x16;
	dc32 = m->scaling_list_dc_coef_32x32;
	mvdec_write(vdev, MVDEC_PP(vdev) + 0x634,
		    dc16[0] | dc16[1] << 8 | dc16[2] << 16 | (u32)dc16[3] << 24);
	mvdec_write(vdev, MVDEC_PP(vdev) + 0x638,
		    dc16[4] | dc16[5] << 8 | dc32[0] << 16 | (u32)dc32[1] << 24);
	mvdec_write(vdev, MVDEC_PP(vdev) + 0x504, 1);	/* open the SRAM */
	for (j = 0; j < 6; j++)
		for (i = 0; i < 4; i++)
			sl_pair(vdev, &idx, sl_word(m->scaling_list_4x4[j], 4, i));
	sl_write_8x8(vdev, &idx, m->scaling_list_8x8, 6);
	sl_write_8x8(vdev, &idx, m->scaling_list_16x16, 6);
	sl_write_8x8(vdev, &idx, m->scaling_list_32x32, 2);
	mvdec_write(vdev, MVDEC_PP(vdev) + 0x504, 0);
}

static void mvdec_hevc_write_params(struct mvdec_hevc_pic *p, u32 c8)
{
	struct mvdec_dev *vdev = p->vdev;
	const struct v4l2_ctrl_hevc_pps *pps = p->pps;
	bool tiles = pps_flag(p, V4L2_HEVC_PPS_FLAG_TILES_ENABLED);
	bool uniform = !tiles || pps_flag(p, V4L2_HEVC_PPS_FLAG_UNIFORM_SPACING);
	u32 col[HEVC_BITMAP_WORDS], row[HEVC_BITMAP_WORDS];
	unsigned int i;

	hvld_write(vdev, 0xc0, reg_c0(p));
	hvld_write(vdev, 0xc4, reg_c4(p));
	hvld_write(vdev, 0xc8, c8);
	hvld_write(vdev, 0xcc, reg_cc(p->n));
	hvld_write(vdev, 0xf4, 0xffff0015 | p->sl->nal_unit_type << 8);
	mvdec_write(vdev, MVDEC_VLD_TOP(vdev) + 0x68,
		    ((p->hc - 1) & 0xfff) << 16 | ((p->wc - 1) & 0xfff));
	mvdec_write(vdev, MVDEC_VLD_TOP(vdev) + 0x70, p->w | p->h << 16);
	mvdec_write(vdev, MVDEC_VLD_TOP(vdev) + 0x94,
		    (p->wc & 0xfff) | (p->hc & 0xfff) << 16);
	mvdec_write(vdev, MVDEC_VLD_TOP(vdev) + 0x100,
		    (p->sps->bit_depth_luma_minus8 & 0xf) |
		    (p->sps->bit_depth_chroma_minus8 & 0xf) << 4);
	hvld_write(vdev, 0xa0, reg_a0(p));
	hvld_write(vdev, 0xa4, reg_a4(p));
	hvld_write(vdev, 0xa8, reg_a8(p));
	hvld_write(vdev, 0xac, reg_ac(p));
	hvld_write(vdev, 0xb0, reg_b0(p));
	hvld_write(vdev, 0xb4, reg_b4(p));
	hvld_write(vdev, 0xb8, reg_b8(p));

	tile_bitmap(col, p->wc, tiles ? pps->num_tile_columns_minus1 + 1 : 1,
		    pps->column_width_minus1, uniform);
	tile_bitmap(row, p->hc, tiles ? pps->num_tile_rows_minus1 + 1 : 1,
		    pps->row_height_minus1, uniform);
	for (i = 0; i < 16; i++)
		hvld_write(vdev, 0x140 + 4 * i, col[i]);
	hvld_write(vdev, 0x1c0, col[16]);
	for (i = 0; i < 16; i++)
		hvld_write(vdev, 0x180 + 4 * i, row[i]);
	hvld_write(vdev, 0x1d0, row[16]);
}

int mvdec_hevc_run(struct mvdec_ctx *ctx, struct vb2_v4l2_buffer *src,
		   struct vb2_v4l2_buffer *dst, const struct mvdec_hevc_run *run)
{
	struct mvdec_dev *vdev = ctx->dev;
	struct mvdec_hevc_state *s = &ctx->hevc;
	struct mvdec_hevc_walk w;
	struct mvdec_hevc_pic *p;
	dma_addr_t src_pa;
	u32 len;
	int ret;

	ret = mvdec_hevc_check(ctx, run);
	if (ret) {
		dev_dbg(vdev->dev, "unsupported HEVC stream\n");
		return ret;
	}

	/* The OUTPUT buffer must cover the window end the decoder may fetch. */
	src_pa = vb2_dma_contig_plane_dma_addr(&src->vb2_buf, 0);
	len = vb2_get_plane_payload(&src->vb2_buf, 0);
	if (!len || len + 0x200 > vb2_plane_size(&src->vb2_buf, 0))
		return -EINVAL;

	p = kzalloc_obj(*p);
	if (!p)
		return -ENOMEM;
	p->vdev = vdev;
	p->sps = run->sps;
	p->pps = run->pps;
	p->sl = &run->slices[0];	/* later slices are parsed by the hardware */
	p->dec = run->decode;
	p->ctb_log2 = p->sps->log2_min_luma_coding_block_size_minus3 + 3 +
		      p->sps->log2_diff_max_min_luma_coding_block_size;
	p->ctb = 1 << p->ctb_log2;
	p->w = p->sps->pic_width_in_luma_samples;
	p->h = p->sps->pic_height_in_luma_samples;
	p->wc = DIV_ROUND_UP(p->w, p->ctb);
	p->hc = DIV_ROUND_UP(p->h, p->ctb);
	p->idr = p->sl->nal_unit_type == HEVC_NAL_IDR_W_RADL ||
		 p->sl->nal_unit_type == HEVC_NAL_IDR_N_LP;

	ret = mvdec_hevc_buf(ctx, &dst->vb2_buf, &p->cur);
	if (ret)
		goto out;
	ret = mvdec_hevc_lists(ctx, p);
	if (ret)
		goto out;
	mvdec_hevc_choose_ec(ctx, p);

	ret = mvdec_hevc_sram_wait(vdev);
	if (ret)
		goto out;
	ret = mvdec_lockhw(vdev);
	if (ret)
		goto out;
	mvdec_hevc_reset(vdev);
	ret = mvdec_hevc_bitstream(p, lower_32_bits(src_pa), len);
	if (ret)
		goto out;
	ret = mvdec_hevc_walk(p, &w);
	if (ret)
		goto out;

	/* HEVC_VLD+0xC8[13:8] keeps the last explicitly coded RPS size. */
	if (w.rps_count >= 0)
		s->last_rps_count = w.rps_count;

	mvdec_hevc_write_refs(p, len);
	mvdec_hevc_write_output(p, ctx->dst_fmt.plane_fmt[0].bytesperline);
	mvdec_hevc_write_scaling(p, run->scaling);
	mvdec_hevc_write_params(p, reg_c8(&w, s->last_rps_count));

	s->held |= BIT(p->cur.slot);
	s->poc[p->cur.slot] = p->dec->pic_order_cnt_val;
	hvld_write(vdev, HVLD_START, 1);
out:
	if (ret)
		dev_dbg(vdev->dev, "HEVC picture not started: %d\n", ret);
	kfree(p);
	return ret;
}

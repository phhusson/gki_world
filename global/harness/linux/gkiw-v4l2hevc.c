// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal V4L2 stateless HEVC decoder test for the MT6739 VDEC.
 *
 * Feeds two baked-in 64x64 IDR pictures (x265, all-intra) through the
 * request API and prints a checksum of each captured MM21 frame.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/media.h>
#include <linux/videodev2.h>
#include <linux/v4l2-controls.h>

#include "gkiw-v4l2hevc-stream.h"

#define MVDEC_MAX_SLICES 64

static int xioctl(int fd, unsigned long req, void *arg)
{
	int r;

	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR);
	return r;
}

static uint32_t checksum(const unsigned char *p, size_t n)
{
	uint32_t s = 0;
	size_t i;

	for (i = 0; i < n; i++)
		s = s * 31 + p[i];
	return s;
}

struct buf {
	void *p[2];
	size_t len[2];
};

static const struct v4l2_ctrl_hevc_sps hevc_sps = {
	.video_parameter_set_id = 0,
	.seq_parameter_set_id = 0,
	.pic_width_in_luma_samples = 64,
	.pic_height_in_luma_samples = 64,
	.bit_depth_luma_minus8 = 0,
	.bit_depth_chroma_minus8 = 0,
	.log2_max_pic_order_cnt_lsb_minus4 = 4,
	.sps_max_dec_pic_buffering_minus1 = 2,
	.sps_max_num_reorder_pics = 0,
	.sps_max_latency_increase_plus1 = 1,
	.log2_min_luma_coding_block_size_minus3 = 0,
	.log2_diff_max_min_luma_coding_block_size = 3,
	.log2_min_luma_transform_block_size_minus2 = 0,
	.log2_diff_max_min_luma_transform_block_size = 3,
	.max_transform_hierarchy_depth_inter = 0,
	.max_transform_hierarchy_depth_intra = 0,
	.chroma_format_idc = 1,
	.sps_max_sub_layers_minus1 = 0,
	.flags = V4L2_HEVC_SPS_FLAG_SPS_TEMPORAL_MVP_ENABLED |
		 V4L2_HEVC_SPS_FLAG_STRONG_INTRA_SMOOTHING_ENABLED,
};

static const struct v4l2_ctrl_hevc_pps hevc_pps = {
	.pic_parameter_set_id = 0,
	.num_extra_slice_header_bits = 0,
	.num_ref_idx_l0_default_active_minus1 = 0,
	.num_ref_idx_l1_default_active_minus1 = 0,
	.init_qp_minus26 = 0,
	.diff_cu_qp_delta_depth = 1,
	.pps_cb_qp_offset = 0,
	.pps_cr_qp_offset = 0,
	.num_tile_columns_minus1 = 0,
	.num_tile_rows_minus1 = 0,
	.pps_beta_offset_div2 = 0,
	.pps_tc_offset_div2 = 0,
	.log2_parallel_merge_level_minus2 = 0,
	.flags = V4L2_HEVC_PPS_FLAG_SIGN_DATA_HIDING_ENABLED |
		 V4L2_HEVC_PPS_FLAG_CU_QP_DELTA_ENABLED |
		 V4L2_HEVC_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT |
		 V4L2_HEVC_PPS_FLAG_PPS_DISABLE_DEBLOCKING_FILTER |
		 V4L2_HEVC_PPS_FLAG_PPS_LOOP_FILTER_ACROSS_SLICES_ENABLED,
};

static int set_frame_controls(int fd, int req_fd, int bit_size, int qp_delta)
{
	/* The driver exposes SLICE_PARAMS as a fixed 64-entry array. */
	static struct v4l2_ctrl_hevc_slice_params slices[MVDEC_MAX_SLICES];
	struct v4l2_ctrl_hevc_slice_params sl = {
		.bit_size = bit_size,
		.data_byte_offset = 2,
		.num_entry_point_offsets = 0,
		.nal_unit_type = 20,
		.nuh_temporal_id_plus1 = 1,
		.slice_type = V4L2_HEVC_SLICE_TYPE_I,
		.slice_pic_order_cnt = 0,
		.num_ref_idx_l0_active_minus1 = 0,
		.num_ref_idx_l1_active_minus1 = 0,
		.collocated_ref_idx = 0,
		.five_minus_max_num_merge_cand = 0,
		.slice_qp_delta = qp_delta,
		.slice_cb_qp_offset = 0,
		.slice_cr_qp_offset = 0,
		.slice_beta_offset_div2 = 0,
		.slice_tc_offset_div2 = 0,
		.pic_struct = 0,
		.slice_segment_addr = 0,
		.short_term_ref_pic_set_size = 0,
		.long_term_ref_pic_set_size = 0,
		.flags = V4L2_HEVC_SLICE_PARAMS_FLAG_SLICE_DEBLOCKING_FILTER_DISABLED,
	};
	struct v4l2_ctrl_hevc_decode_params dec = {
		.pic_order_cnt_val = 0,
		.num_active_dpb_entries = 0,
		.flags = V4L2_HEVC_DECODE_PARAM_FLAG_IRAP_PIC |
			 V4L2_HEVC_DECODE_PARAM_FLAG_IDR_PIC |
			 V4L2_HEVC_DECODE_PARAM_FLAG_NO_OUTPUT_OF_PRIOR,
	};
	struct v4l2_ext_control ctrls[4] = {
		{ .id = V4L2_CID_STATELESS_HEVC_SPS,
		  .size = sizeof(hevc_sps),
		  .ptr = (void *)&hevc_sps },
		{ .id = V4L2_CID_STATELESS_HEVC_PPS,
		  .size = sizeof(hevc_pps),
		  .ptr = (void *)&hevc_pps },
		{ .id = V4L2_CID_STATELESS_HEVC_SLICE_PARAMS,
		  .size = sizeof(slices), .ptr = slices },
		{ .id = V4L2_CID_STATELESS_HEVC_DECODE_PARAMS,
		  .size = sizeof(dec), .ptr = &dec },
	};
	struct v4l2_ext_controls ec = {
		.which = V4L2_CTRL_WHICH_REQUEST_VAL,
		.request_fd = req_fd,
		.count = 4,
		.controls = ctrls,
	};

	memset(slices, 0, sizeof(slices));
	slices[0] = sl;
	for (int i = 0; i < 4; i++) {
		struct v4l2_ext_controls one = ec;
		one.count = 1;
		one.controls = &ctrls[i];
		printf("gkiw-v4l2hevc: ctrl %d id %08x size %u -> ",
		       i, ctrls[i].id, ctrls[i].size);
		if (xioctl(fd, VIDIOC_S_EXT_CTRLS, &one) < 0)
			printf("err %d (%s)\n", errno, strerror(errno));
		else
			printf("ok\n");
	}
	return 0;
}

static int decode_frame(int fd, struct buf *out, int req_fd, int out_len,
			int frame)
{
	struct v4l2_plane planes[2];
	struct v4l2_buffer b;
	struct pollfd pfd;
	const unsigned char *data = frame ? hevc_slice1 : hevc_slice0;
	size_t size = frame ? sizeof(hevc_slice1) : sizeof(hevc_slice0);

	memcpy(out->p[0], data, size);
	memset(&b, 0, sizeof(b));
	memset(planes, 0, sizeof(planes));
	planes[0].bytesused = size;
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = 0;
	b.length = 1;
	b.m.planes = planes;
	b.flags |= V4L2_BUF_FLAG_REQUEST_FD;
	b.request_fd = req_fd;
	if (xioctl(fd, VIDIOC_QBUF, &b) < 0) {
		perror("QBUF output");
		return -1;
	}
	if (xioctl(req_fd, MEDIA_REQUEST_IOC_QUEUE, NULL) < 0) {
		perror("MEDIA_REQUEST_IOC_QUEUE");
		return -1;
	}
	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 5000) <= 0) {
		printf("gkiw-v4l2hevc: frame %d decode timeout\n", frame);
		return -1;
	}
	/* Return the OUTPUT buffer so the next frame can reuse it. */
	memset(&b, 0, sizeof(b));
	memset(planes, 0, sizeof(planes));
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	b.memory = V4L2_MEMORY_MMAP;
	b.length = 1;
	b.m.planes = planes;
	if (xioctl(fd, VIDIOC_DQBUF, &b) < 0) {
		perror("DQBUF output");
		return -1;
	}
	(void)out_len;
	return 0;
}

int main(void)
{
	struct v4l2_capability cap;
	struct v4l2_format f;
	struct v4l2_requestbuffers rb;
	struct buf out = {}, capb[2] = {};
	struct v4l2_plane planes[2];
	struct v4l2_buffer b;
	enum v4l2_buf_type type;
	int media_fd, req_fd[2] = {-1, -1}, fd = -1;
	int i, p, ret = 1;

	setvbuf(stdout, NULL, _IONBF, 0);
	media_fd = open("/dev/media0", O_RDWR);
	if (media_fd < 0) {
		perror("open /dev/media0");
		return 1;
	}
	for (i = 0; i < 2; i++) {
		if (xioctl(media_fd, MEDIA_IOC_REQUEST_ALLOC, &req_fd[i]) < 0) {
			perror("MEDIA_IOC_REQUEST_ALLOC");
			goto out;
		}
	}

	fd = open("/dev/video0", O_RDWR);
	if (fd < 0) {
		perror("open /dev/video0");
		goto out;
	}
	if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
		perror("VIDIOC_QUERYCAP");
		goto out;
	}
	printf("gkiw-v4l2hevc: %s / %s\n", cap.driver, cap.card);

	memset(&f, 0, sizeof(f));
	f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	f.fmt.pix_mp.width = 64;
	f.fmt.pix_mp.height = 64;
	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_HEVC_SLICE;
	f.fmt.pix_mp.num_planes = 1;
	f.fmt.pix_mp.plane_fmt[0].sizeimage = 1 << 16;
	if (xioctl(fd, VIDIOC_S_FMT, &f) < 0) {
		perror("S_FMT output");
		goto out;
	}

	memset(&f, 0, sizeof(f));
	f.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	f.fmt.pix_mp.width = 64;
	f.fmt.pix_mp.height = 64;
	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_MM21;
	f.fmt.pix_mp.num_planes = 2;
	f.fmt.pix_mp.plane_fmt[0].sizeimage = 64 * 64;
	f.fmt.pix_mp.plane_fmt[1].sizeimage = 64 * 64 / 2;
	if (xioctl(fd, VIDIOC_S_FMT, &f) < 0) {
		perror("S_FMT capture");
		goto out;
	}

	memset(&rb, 0, sizeof(rb));
	rb.count = 1;
	rb.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	rb.memory = V4L2_MEMORY_MMAP;
	if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0) {
		perror("REQBUFS output");
		goto out;
	}
	memset(&b, 0, sizeof(b));
	memset(planes, 0, sizeof(planes));
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = 0;
	b.length = 1;
	b.m.planes = planes;
	if (xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) {
		perror("QUERYBUF output");
		goto out;
	}
	out.len[0] = planes[0].length;
	out.p[0] = mmap(NULL, out.len[0], PROT_READ | PROT_WRITE, MAP_SHARED,
			fd, planes[0].m.mem_offset);
	if (out.p[0] == MAP_FAILED) {
		perror("mmap output");
		goto out;
	}

	memset(&rb, 0, sizeof(rb));
	rb.count = 2;
	rb.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	rb.memory = V4L2_MEMORY_MMAP;
	if (xioctl(fd, VIDIOC_REQBUFS, &rb) < 0) {
		perror("REQBUFS capture");
		goto out;
	}
	for (i = 0; i < 2; i++) {
		memset(&b, 0, sizeof(b));
		memset(planes, 0, sizeof(planes));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		b.length = 2;
		b.m.planes = planes;
		if (xioctl(fd, VIDIOC_QUERYBUF, &b) < 0) {
			perror("QUERYBUF capture");
			goto out;
		}
		for (p = 0; p < 2; p++) {
			capb[i].len[p] = planes[p].length;
			capb[i].p[p] = mmap(NULL, capb[i].len[p],
					    PROT_READ | PROT_WRITE, MAP_SHARED,
					    fd, planes[p].m.mem_offset);
			if (capb[i].p[p] == MAP_FAILED) {
				perror("mmap capture");
				goto out;
			}
		}
	}

	type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if (xioctl(fd, VIDIOC_STREAMON, &type) < 0) {
		perror("STREAMON capture");
		goto out;
	}
	type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	if (xioctl(fd, VIDIOC_STREAMON, &type) < 0) {
		perror("STREAMON output");
		goto out;
	}

	for (i = 0; i < 2; i++) {
		memset(&b, 0, sizeof(b));
		memset(planes, 0, sizeof(planes));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		b.length = 2;
		b.m.planes = planes;
		if (xioctl(fd, VIDIOC_QBUF, &b) < 0) {
			perror("QBUF capture");
			goto out;
		}
	}

	if (set_frame_controls(fd, req_fd[0], (sizeof(hevc_slice0) - 4) * 8,
			       -9) < 0)
		goto out;
	if (set_frame_controls(fd, req_fd[1], (sizeof(hevc_slice1) - 4) * 8,
			       -26) < 0)
		goto out;

	for (i = 0; i < 2; i++) {
		if (decode_frame(fd, &out, req_fd[i], out.len[0], i) < 0)
			goto out;

		memset(&b, 0, sizeof(b));
		memset(planes, 0, sizeof(planes));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		b.memory = V4L2_MEMORY_MMAP;
		b.length = 2;
		b.m.planes = planes;
		if (xioctl(fd, VIDIOC_DQBUF, &b) < 0) {
			perror("DQBUF capture");
			goto out;
		}
		printf("gkiw-v4l2hevc: frame %d, %u/%u bytes, sum %08x/%08x\n",
		       i, planes[0].bytesused, planes[1].bytesused,
		       checksum(capb[b.index].p[0], 64 * 64),
		       checksum(capb[b.index].p[1], 64 * 64 / 2));
	}
	ret = 0;

out:
	if (fd >= 0)
		close(fd);
	if (media_fd >= 0)
		close(media_fd);
	return ret;
}

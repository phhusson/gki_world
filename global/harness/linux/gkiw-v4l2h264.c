// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal V4L2 stateless H.264 decoder test for the MT6739 VDEC.
 *
 * Feeds a baked-in 64x64 Constrained Baseline IDR picture through the
 * request API and prints a checksum of the captured MM21 frame.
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

#include "gkiw-v4l2h264-stream.h"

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

int main(void)
{
	struct v4l2_capability cap;
	struct v4l2_format f;
	struct v4l2_requestbuffers rb;
	struct buf out = {}, capb[2] = {};
	struct v4l2_plane planes[2];
	struct v4l2_buffer b;
	struct v4l2_ctrl_h264_sps sps = {
		.profile_idc = 66,
		.constraint_set_flags = 0x3,
		.level_idc = 10,
		.chroma_format_idc = 1,
		.log2_max_frame_num_minus4 = 0,
		.pic_order_cnt_type = 2,
		.log2_max_pic_order_cnt_lsb_minus4 = 0,
		.max_num_ref_frames = 0,
		.pic_width_in_mbs_minus1 = 3,
		.pic_height_in_map_units_minus1 = 3,
		.flags = V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY |
			 V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE,
	};
	struct v4l2_ctrl_h264_pps pps = {
		.pic_parameter_set_id = 0,
		.seq_parameter_set_id = 0,
		.pic_init_qp_minus26 = -3,
		.chroma_qp_index_offset = -2,
		.second_chroma_qp_index_offset = -2,
		.flags = V4L2_H264_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT,
	};
	struct v4l2_ctrl_h264_decode_params dec = {
		.nal_ref_idc = 3,
		.flags = V4L2_H264_DECODE_PARAM_FLAG_IDR_PIC,
	};
	struct v4l2_ext_control ctrls[3] = {
		{ .id = V4L2_CID_STATELESS_H264_SPS, .size = sizeof(sps), .ptr = &sps },
		{ .id = V4L2_CID_STATELESS_H264_PPS, .size = sizeof(pps), .ptr = &pps },
		{ .id = V4L2_CID_STATELESS_H264_DECODE_PARAMS, .size = sizeof(dec), .ptr = &dec },
	};
	struct v4l2_ext_controls ec = {
		.which = V4L2_CTRL_WHICH_REQUEST_VAL,
		.request_fd = -1,
		.count = 3,
		.controls = ctrls,
	};
	struct pollfd pfd;
	enum v4l2_buf_type type;
	unsigned int off = 0;
	int media_fd, req_fd = -1, fd = -1, found = 0;
	int i, p, ret = 1;

	media_fd = open("/dev/media0", O_RDWR);
	if (media_fd < 0) {
		perror("open /dev/media0");
		return 1;
	}
	if (xioctl(media_fd, MEDIA_IOC_REQUEST_ALLOC, &req_fd) < 0) {
		perror("MEDIA_IOC_REQUEST_ALLOC");
		goto out;
	}
	ec.request_fd = req_fd;

	fd = open("/dev/video0", O_RDWR);
	if (fd < 0) {
		perror("open /dev/video0");
		goto out;
	}
	if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
		perror("VIDIOC_QUERYCAP");
		goto out;
	}
	printf("gkiw-v4l2h264: %s / %s\n", cap.driver, cap.card);

	memset(&f, 0, sizeof(f));
	f.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	f.fmt.pix_mp.width = 64;
	f.fmt.pix_mp.height = 64;
	f.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264_SLICE;
	f.fmt.pix_mp.num_planes = 1;
	f.fmt.pix_mp.plane_fmt[0].sizeimage = 1 << 20;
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

	for (i = 0; i + 4 < (int)sizeof(stream); i++) {
		if (stream[i] || stream[i + 1])
			continue;
		if (stream[i + 2] == 1 && (stream[i + 3] & 0x1f) == 5) {
			off = i;
			found = 1;
			break;
		}
		if (stream[i + 2] == 0 && stream[i + 3] == 1 &&
		    (stream[i + 4] & 0x1f) == 5) {
			off = i;
			found = 1;
			break;
		}
	}
	if (!found) {
		printf("gkiw-v4l2h264: no IDR NAL\n");
		goto out;
	}
	printf("gkiw-v4l2h264: IDR at %u, %u bytes\n", off,
	       (unsigned int)(sizeof(stream) - off));
	memcpy(out.p[0], stream + off, sizeof(stream) - off);

	if (xioctl(fd, VIDIOC_S_EXT_CTRLS, &ec) < 0) {
		perror("S_EXT_CTRLS");
		goto out;
	}

	memset(&b, 0, sizeof(b));
	memset(planes, 0, sizeof(planes));
	planes[0].bytesused = sizeof(stream) - off;
	b.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	b.memory = V4L2_MEMORY_MMAP;
	b.index = 0;
	b.length = 1;
	b.m.planes = planes;
	b.flags |= V4L2_BUF_FLAG_REQUEST_FD;
	b.request_fd = req_fd;
	if (xioctl(fd, VIDIOC_QBUF, &b) < 0) {
		perror("QBUF output");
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

	if (xioctl(req_fd, MEDIA_REQUEST_IOC_QUEUE, NULL) < 0) {
		perror("MEDIA_REQUEST_IOC_QUEUE");
		goto out;
	}

	pfd.fd = fd;
	pfd.events = POLLIN;
	if (poll(&pfd, 1, 5000) <= 0) {
		printf("gkiw-v4l2h264: decode timeout\n");
		goto out;
	}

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
	printf("gkiw-v4l2h264: frame %u, %u/%u bytes, sum %08x/%08x\n",
	       b.index, planes[0].bytesused, planes[1].bytesused,
	       checksum(capb[b.index].p[0], 64 * 64),
	       checksum(capb[b.index].p[1], 64 * 64 / 2));
	ret = 0;

out:
	if (fd >= 0)
		close(fd);
	if (media_fd >= 0)
		close(media_fd);
	return ret;
}

#include <errno.h>
#include <fcntl.h>
#include <linux/bsg.h>
#include <linux/types.h>
#include "qseecom_tee.h"
#include <scsi/sg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define QSEECOM_LST_BUF_SIZE     0x7000

#define RPMB_LISTENER_ID 0x2000
#define RPMB_SB_LEN      0x6400
#define RPMB_FRAME_SIZE  512

static int scsi_sec_proto(int fd, int is_in, uint8_t *buf, uint32_t len)
{
	uint8_t cdb[12] = {};
	uint8_t sense[32] = {};
	cdb[0] = is_in ? 0xa2 : 0xb5; /* SECURITY_PROTOCOL_IN / OUT */
	cdb[1] = 0xec;                /* UFS RPMB security protocol */
	cdb[2] = 0x00;
	cdb[3] = 0x01;                /* protocol specific: RPMB */
	cdb[6] = (uint8_t)((len >> 24) & 0xff);
	cdb[7] = (uint8_t)((len >> 16) & 0xff);
	cdb[8] = (uint8_t)((len >> 8) & 0xff);
	cdb[9] = (uint8_t)(len & 0xff);

	struct sg_io_v4 io = {};
	io.guard = 'Q';
	io.protocol = BSG_PROTOCOL_SCSI;
	io.subprotocol = BSG_SUB_PROTOCOL_SCSI_CMD;
	io.request_len = sizeof(cdb);
	io.request = (uint64_t)(uintptr_t)cdb;
	io.max_response_len = sizeof(sense);
	io.response = (uint64_t)(uintptr_t)sense;
	io.timeout = 5000;
	if (is_in) {
		io.din_xfer_len = len;
		io.din_xferp = (uint64_t)(uintptr_t)buf;
	} else {
		io.dout_xfer_len = len;
		io.dout_xferp = (uint64_t)(uintptr_t)buf;
	}

	if (ioctl(fd, SG_IO, &io) < 0) {
		perror("SG_IO");
		return -1;
	}
	if (io.device_status || io.transport_status || io.driver_status) {
		fprintf(stderr, "SG_IO err(in=%d len=%u): dev=0x%x trans=0x%x drv=0x%x sense=%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
			is_in, len, io.device_status, io.transport_status, io.driver_status,
			sense[0], sense[1], sense[2], sense[3], sense[4], sense[5], sense[6],
			sense[7], sense[8], sense[9], sense[10], sense[11], sense[12], sense[13]);
		return -1;
	}
	return 0;
}

static int handle_rpmb_read(int rfd, uint8_t *buf, uint32_t num_pkts,
			    uint32_t req_off, uint32_t *rsp_len_io)
{
	uint8_t *req_pkt = buf + req_off;
	uint8_t *rsp_pkt = buf + 0x14;
	uint32_t out_len = num_pkts * RPMB_FRAME_SIZE;

	if (req_off + RPMB_FRAME_SIZE > QSEECOM_LST_BUF_SIZE ||
	    0x14 + out_len > QSEECOM_LST_BUF_SIZE) {
		fprintf(stderr, "rpmb_read: bounds err num=%u off=%u\n", num_pkts, req_off);
		return -1;
	}

	printf("rpmb_read pkt: w1=0x%x rsp_len=%u off=0x%x blk_cnt=%u addr=%u type=0x%04x\n",
		num_pkts, *rsp_len_io, req_off,
		(req_pkt[506]<<8)|req_pkt[507], (req_pkt[504]<<8)|req_pkt[505], (req_pkt[510]<<8)|req_pkt[511]);
	fflush(stdout);
	if (scsi_sec_proto(rfd, 0, req_pkt, RPMB_FRAME_SIZE) < 0)
		return -1;
	if (scsi_sec_proto(rfd, 1, rsp_pkt, out_len) < 0)
		return -1;

	*rsp_len_io = out_len;
	printf("rpmb_read: num=%u off=0x%x -> OK (%u bytes)\n", num_pkts, req_off, out_len);
	fflush(stdout);
	return 0;
}

static int handle_rpmb_write(int rfd, uint8_t *buf, uint32_t num_pkts,
			     uint32_t req_off, uint32_t *rsp_len_io)
{
	uint8_t *req_pkt = buf + req_off;
	uint8_t *rsp_pkt = buf + 0x14;
	uint32_t in_len = num_pkts * RPMB_FRAME_SIZE;

	if (req_off + in_len > QSEECOM_LST_BUF_SIZE ||
	    0x14 + RPMB_FRAME_SIZE > QSEECOM_LST_BUF_SIZE) {
		fprintf(stderr, "rpmb_write: bounds err num=%u off=%u\n", num_pkts, req_off);
		return -1;
	}

	if (scsi_sec_proto(rfd, 0, req_pkt, in_len) < 0)
		return -1;

	uint8_t res_req[RPMB_FRAME_SIZE] = {};
	res_req[510] = 0x00;
	res_req[511] = 0x05; /* Result Read Request */
	if (scsi_sec_proto(rfd, 0, res_req, RPMB_FRAME_SIZE) < 0)
		return -1;
	if (scsi_sec_proto(rfd, 1, rsp_pkt, RPMB_FRAME_SIZE) < 0)
		return -1;

	*rsp_len_io = RPMB_FRAME_SIZE;
	printf("rpmb_write: num=%u off=0x%x -> OK\n", num_pkts, req_off);
	fflush(stdout);
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] :
		(getenv("WV_TEE_PRIV_PATH") && *getenv("WV_TEE_PRIV_PATH") ?
		 getenv("WV_TEE_PRIV_PATH") : "/dev/teepriv0");
	int qfd = open(dev, O_RDWR | O_CLOEXEC);
	if (qfd < 0) { perror(dev); return 1; }

	int rfd = open("/dev/bsg/0:0:0:49476", O_RDWR | O_CLOEXEC);
	if (rfd < 0)
		rfd = open("/dev/bsg/ufs-bsg0", O_RDWR | O_CLOEXEC);
	if (rfd < 0) { perror("open UFS BSG"); close(qfd); return 1; }

	uint8_t *buf = calloc(1, QSEECOM_LST_BUF_SIZE);
	if (!buf) { close(rfd); close(qfd); return 1; }

	fprintf(stderr, "rpmb-daemon: serving %s (RPMB listener 0x%x)\n",
		dev, RPMB_LISTENER_ID);
	for (;;) {
		uint8_t rbuf[256];
		struct tee_iocl_supp_recv_arg *ra = (void *)rbuf;
		struct tee_ioctl_buf_data bd;
		uint32_t sid;
		int ret = -1;
		int r;

		memset(rbuf, 0, sizeof(rbuf));
		memset(buf, 0, QSEECOM_LST_BUF_SIZE);
		ra->num_params = 1;
		ra->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT;
		ra->params[0].a = (uint64_t)(uintptr_t)buf;
		ra->params[0].b = QSEECOM_LST_BUF_SIZE;
		bd.buf_ptr = (uint64_t)(uintptr_t)rbuf;
		bd.buf_len = sizeof(*ra) + sizeof(struct tee_ioctl_param);
		r = ioctl(qfd, TEE_IOC_SUPPL_RECV, &bd);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			perror("TEE_IOC_SUPPL_RECV");
			break;
		}

		sid = ra->func;
		uint32_t *w = (uint32_t *)buf;
		uint32_t cmd = w[0];
		if (sid != RPMB_LISTENER_ID) {
			fprintf(stderr, "rpmb-daemon: ignoring listener id=0x%x cmd=0x%x\n",
				sid, cmd);
			w[1] = (uint32_t)-1;
			w[3] = 0x14;
		} else if (cmd == 0x101) {
			/* RPMB_INIT: return basic UFS RPMB geometry (16 MiB, rel_wr=1) */
			w[0] = 0x101;
			w[1] = 1;     /* version */
			w[2] = 0;     /* status = 0 */
			w[3] = 0x80;  /* size in 128KB units = 16 MiB */
			w[4] = 1;     /* rel_wr_sec_c */
			ret = 0;
		} else if (cmd == 0x102) {
			uint32_t num_pkts = w[1];
			uint32_t rsp_len = w[2];
			uint32_t req_off = w[3];
			ret = handle_rpmb_read(rfd, buf, num_pkts, req_off, &rsp_len);
			w[1] = (uint32_t)ret;
			w[2] = rsp_len;
			w[3] = 0x14;
		} else if (cmd == 0x103) {
			uint32_t num_pkts = w[1];
			uint32_t rsp_len = w[2];
			uint32_t req_off = w[3];
			ret = handle_rpmb_write(rfd, buf, num_pkts, req_off, &rsp_len);
			w[1] = (uint32_t)ret;
			w[2] = rsp_len;
			w[3] = 0x14;
		} else {
			fprintf(stderr, "rpmb-daemon: unknown cmd 0x%x\n", cmd);
			w[1] = (uint32_t)-1;
			w[3] = 0x14;
		}

		{
			uint8_t sbuf[256];
			struct tee_iocl_supp_send_arg *sa = (void *)sbuf;
			struct tee_ioctl_buf_data sbd;

			memset(sbuf, 0, sizeof(sbuf));
			sa->ret = ret < 0 ? (uint32_t)-1 : 0;
			sa->num_params = 1;
			sa->params[0].attr =
				TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT;
			sa->params[0].a = (uint64_t)(uintptr_t)buf;
			sa->params[0].b = QSEECOM_LST_BUF_SIZE;
			sbd.buf_ptr = (uint64_t)(uintptr_t)sbuf;
			sbd.buf_len = sizeof(*sa) +
				      sizeof(struct tee_ioctl_param);
			if (ioctl(qfd, TEE_IOC_SUPPL_SEND, &sbd) < 0) {
				perror("TEE_IOC_SUPPL_SEND");
				break;
			}
		}
	}

	free(buf);
	close(rfd);
	close(qfd);
	return 0;
}

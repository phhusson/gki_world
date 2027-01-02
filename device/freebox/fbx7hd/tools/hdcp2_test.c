#include <errno.h>
#include <fcntl.h>
#include <linux/i2c-dev.h>
#include <linux/i2c.h>
#include <linux/tee.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT	8
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT	9
#endif

#define QSEECOM_ALIGN(x) (((x) + 63) & ~63U)
#define MAX_TX_MESSAGE_SIZE 129
#define MAX_RX_MESSAGE_SIZE 534

#define HDCP_TXMTR_HDMI 0x8001
#define HDCP_TXMTR_INIT 0x1001
#define HDCP_TXMTR_DEINIT 0x1002
#define HDCP_TXMTR_PROCESS_RECEIVED_MESSAGE 0x1003
#define HDCP_TXMTR_SET_HW_KEY 0x1005
#define HDCP_LIB_INIT 0x100b
#define HDCP_LIB_DEINIT 0x100c
#define HDCP_SESSION_INIT 0x1010
#define HDCP_SESSION_DEINIT 0x1011
#define HDCP_TXMTR_START_AUTHENTICATE 0x1012

static const uint8_t uuid[16] = "QSEECOM-TEE-0001";

struct __attribute__((packed)) hdcp_lib_init_req { uint32_t commandid, clientversion; };
struct __attribute__((packed)) hdcp_lib_init_rsp { uint32_t status, commandid, appversion; };
struct __attribute__((packed)) hdcp_sess_init_req { uint32_t commandid, deviceid; };
struct __attribute__((packed)) hdcp_sess_init_rsp { uint32_t status, commandid, sessionid; };
struct __attribute__((packed)) hdcp_sess_deinit_req { uint32_t commandid, sessionid; };
struct __attribute__((packed)) hdcp_tx_init_req { uint32_t commandid, sessionid; };
struct __attribute__((packed)) hdcp_tx_init_rsp { uint32_t status, commandid, ctxhandle; };
struct __attribute__((packed)) hdcp_ctx_req { uint32_t commandid, ctxhandle; };
struct __attribute__((packed)) hdcp_start_auth_rsp {
	uint32_t status, commandid, ctxhandle, timeout, msglen;
	uint8_t message[MAX_TX_MESSAGE_SIZE];
};
struct __attribute__((packed)) hdcp_rcvd_msg_req {
	uint32_t commandid, ctxhandle, msglen;
	uint8_t msg[MAX_RX_MESSAGE_SIZE];
};
struct __attribute__((packed)) hdcp_rcvd_msg_rsp {
	uint32_t status, commandid, state, timeout, flag, msglen;
	uint8_t msg[MAX_TX_MESSAGE_SIZE];
};

static const char *msg_name(uint8_t id)
{
	switch (id) {
	case 2: return "AKE_Init";
	case 3: return "AKE_Send_Cert";
	case 4: return "AKE_No_Stored_km";
	case 5: return "AKE_Stored_km";
	case 7: return "AKE_Send_H_prime";
	case 8: return "AKE_Send_Pairing_Info";
	case 9: return "LC_Init";
	case 10: return "LC_Send_L_prime";
	case 11: return "SKE_Send_Eks";
	case 12: return "RepAuth_Send_ReceiverID_List";
	case 15: return "RepAuth_Send_Ack";
	case 16: return "RepAuth_Stream_Manage";
	case 17: return "RepAuth_Stream_Ready";
	default: return "UNKNOWN";
	}
}

static int ddc_read(int i2c_fd, uint8_t reg, uint8_t *buf, size_t len)
{
	struct i2c_msg msgs[2] = {
		{ .addr = 0x3a, .flags = 0, .len = 1, .buf = &reg },
		{ .addr = 0x3a, .flags = I2C_M_RD, .len = (uint16_t)len, .buf = buf },
	};
	struct i2c_rdwr_ioctl_data rdwr = { .msgs = msgs, .nmsgs = 2 };
	return ioctl(i2c_fd, I2C_RDWR, &rdwr);
}

static int ddc_write(int i2c_fd, uint8_t reg, const uint8_t *buf, size_t len)
{
	uint8_t tmp[MAX_TX_MESSAGE_SIZE + 1];
	if (len > MAX_TX_MESSAGE_SIZE) return -1;
	tmp[0] = reg;
	memcpy(tmp + 1, buf, len);
	struct i2c_msg msg = { .addr = 0x3a, .flags = 0, .len = (uint16_t)(len + 1), .buf = tmp };
	struct i2c_rdwr_ioctl_data rdwr = { .msgs = &msg, .nmsgs = 1 };
	return ioctl(i2c_fd, I2C_RDWR, &rdwr);
}

static int tee_open_by_name(int fd, const char *name, uint32_t *sess, uint64_t *app)
{
	uint8_t buf[512] = {0};
	struct tee_ioctl_open_session_arg *oa = (void *)buf;
	struct tee_ioctl_param *p = (void *)(oa + 1);
	struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)buf, .buf_len = sizeof(*oa) + 3 * sizeof(*p) };
	memcpy(oa->uuid, uuid, 16);
	oa->num_params = 3;
	p[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT;
	p[0].a = (uintptr_t)name; p[0].b = strlen(name) + 1;
	p[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
	p[1].a = 0;
	p[2].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;
	if (ioctl(fd, TEE_IOC_OPEN_SESSION, &bd) < 0 || oa->ret != 0)
		return -1;
	*sess = oa->session;
	*app = p[2].a;
	return 0;
}

static int tee_send(int fd, uint32_t sess, const void *req, size_t rlen, void *rsp, size_t rsplen)
{
	uint8_t buf[512] = {0};
	struct tee_ioctl_invoke_arg *ia = (void *)buf;
	struct tee_ioctl_param *p = (void *)(ia + 1);
	struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)buf, .buf_len = sizeof(*ia) + 2 * sizeof(*p) };
	ia->func = 0;
	ia->session = sess;
	ia->num_params = 2;
	p[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT;
	p[0].a = (uintptr_t)req; p[0].b = rlen;
	p[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT;
	p[1].a = (uintptr_t)rsp; p[1].b = rsplen;
	if (ioctl(fd, TEE_IOC_INVOKE, &bd) < 0 || ia->ret != 0)
		return -1;
	return 0;
}

static int ddc_wait_read(int i2c_fd, uint8_t *rx, uint32_t timeout_ms, uint8_t want_id)
{
	uint32_t waited = 0;
	while (waited <= timeout_ms) {
		uint8_t st[2] = {0};
		if (ddc_read(i2c_fd, 0x70, st, 2) >= 0) {
			uint16_t sz = (uint16_t)st[0] | ((uint16_t)(st[1] & 0x03) << 8);
			if (sz > 0 && sz <= MAX_RX_MESSAGE_SIZE) {
			if (ddc_read(i2c_fd, 0x80, rx, sz) >= 0) {
				int nz = 0;
				for (int j = 0; j < sz; j++) if (rx[j]) nz++;
				printf("  RX %s (id=%u, len=%u, nz=%d, waited=%ums)\n",
				       msg_name(rx[0]), rx[0], sz, nz, waited);
				for (int off = 0; off < sz; off += 128) {
					int s = off > 2 ? off - 2 : 0;
					printf("  @%3d: ", s);
					for (int j = s; j < s + 10 && j < sz; j++) printf("%02x", rx[j]);
					printf("\n");
				}
				printf("  @%3d: ", sz - 16);
				for (int j = sz - 16; j < sz; j++) printf("%02x", rx[j]);
				printf("\n");
				return (int)sz;
			}
			}
		}
		if (want_id == 3 && waited >= 100) {
			/* AKE_Send_Cert is fixed 534 bytes at 0x80; some sinks don't set RxStatus size */
			if (ddc_read(i2c_fd, 0x80, rx, 534) >= 0 && rx[0] == 3) {
				printf("  RX %s (id=%u, len=534, direct)\n", msg_name(rx[0]), rx[0]);
				return 534;
			}
		}
		if (want_id == 7 && waited >= 50) {
			if (ddc_read(i2c_fd, 0x80, rx, 33) >= 0 && rx[0] == 7) {
				printf("  RX %s (id=%u, len=33, direct)\n", msg_name(rx[0]), rx[0]);
				return 33;
			}
		}
		if (want_id == 10 && waited >= 20) {
			if (ddc_read(i2c_fd, 0x80, rx, 33) >= 0 && rx[0] == 10) {
				printf("  RX %s (id=%u, len=33, direct)\n", msg_name(rx[0]), rx[0]);
				return 33;
			}
		}
		usleep(5000);
		waited += 5;
	}
	printf("  RX timeout waiting for id=%u (%s) after %ums\n", want_id, msg_name(want_id), timeout_ms);
	return -1;
}

int main(void)
{
	int i2c = open("/dev/i2c-5", O_RDWR);
	if (i2c < 0) { perror("/dev/i2c-5"); return 1; }
	uint8_t bksv[5] = {0}, bcaps = 0, ver2 = 0;
	if (ddc_read(i2c, 0x00, bksv, 5) < 0)
		printf("DDC read Bksv failed: %s\n", strerror(errno));
	else
		printf("HDCP1.4 Bksv popcount=%d\n",
		       __builtin_popcount(bksv[0]) + __builtin_popcount(bksv[1]) +
		       __builtin_popcount(bksv[2]) + __builtin_popcount(bksv[3]) +
		       __builtin_popcount(bksv[4]));
	if (ddc_read(i2c, 0x40, &bcaps, 1) >= 0)
		printf("HDCP1.4 BCAPS=%#x (repeater=%d ready=%d)\n",
		       bcaps, !!(bcaps & 0x40), !!(bcaps & 0x20));
	if (ddc_read(i2c, 0x50, &ver2, 1) >= 0)
		printf("HDCP2Version=%#x (hdcp2.2=%d)\n", ver2, !!(ver2 & 0x04));

	if (!(ver2 & 0x04)) {
		printf("sink does not advertise HDCP 2.2\n");
		close(i2c);
		return 0;
	}

	int tfd = open("/dev/tee0", O_RDWR);
	uint32_t sess = 0;
	uint64_t app = 0;
	if (tfd < 0 || tee_open_by_name(tfd, "qcom.tz.hdcp2p2", &sess, &app) < 0) {
		printf("failed to open qcom.tz.hdcp2p2\n");
		return 1;
	}
	printf("qcom.tz.hdcp2p2 app=%llu\n", (unsigned long long)app);

	uint8_t reqbuf[QSEECOM_ALIGN(sizeof(struct hdcp_rcvd_msg_req))];
	uint8_t rspbuf[QSEECOM_ALIGN(sizeof(struct hdcp_rcvd_msg_rsp))];

	/* LIB_INIT */
	memset(reqbuf, 0, sizeof(reqbuf)); memset(rspbuf, 0, sizeof(rspbuf));
	struct hdcp_lib_init_req *li = (void *)reqbuf;
	struct hdcp_lib_init_rsp *lir = (void *)rspbuf;
	li->commandid = HDCP_LIB_INIT; li->clientversion = 0x20100;
	if (tee_send(tfd, sess, reqbuf, QSEECOM_ALIGN(sizeof(*li)), rspbuf, QSEECOM_ALIGN(sizeof(*lir))) < 0 || lir->status) {
		printf("LIB_INIT failed status=%u\n", lir->status);
		return 1;
	}
	printf("LIB_INIT ok appver=%#x\n", lir->appversion);

	/* SESSION_INIT */
	memset(reqbuf, 0, sizeof(reqbuf)); memset(rspbuf, 0, sizeof(rspbuf));
	struct hdcp_sess_init_req *si = (void *)reqbuf;
	struct hdcp_sess_init_rsp *sir = (void *)rspbuf;
	si->commandid = HDCP_SESSION_INIT; si->deviceid = HDCP_TXMTR_HDMI;
	if (tee_send(tfd, sess, reqbuf, QSEECOM_ALIGN(sizeof(*si)), rspbuf, QSEECOM_ALIGN(sizeof(*sir))) < 0 || sir->status) {
		printf("SESSION_INIT failed status=%u\n", sir->status);
		goto deinit_lib;
	}
	uint32_t h_sess = sir->sessionid;
	printf("SESSION_INIT ok sessionid=%u\n", h_sess);

	/* TXMTR_INIT */
	memset(reqbuf, 0, sizeof(reqbuf)); memset(rspbuf, 0, sizeof(rspbuf));
	struct hdcp_tx_init_req *ti = (void *)reqbuf;
	struct hdcp_tx_init_rsp *tir = (void *)rspbuf;
	ti->commandid = HDCP_TXMTR_INIT; ti->sessionid = h_sess;
	if (tee_send(tfd, sess, reqbuf, QSEECOM_ALIGN(sizeof(*ti)), rspbuf, QSEECOM_ALIGN(sizeof(*tir))) < 0 || tir->status) {
		printf("TXMTR_INIT failed status=%u\n", tir->status);
		goto deinit_sess;
	}
	uint32_t ctx = tir->ctxhandle;
	printf("TXMTR_INIT ok ctx=%#x\n", ctx);

	/* START_AUTHENTICATE -> AKE_Init */
	memset(reqbuf, 0, sizeof(reqbuf)); memset(rspbuf, 0, sizeof(rspbuf));
	struct hdcp_ctx_req *sa = (void *)reqbuf;
	struct hdcp_start_auth_rsp *sar = (void *)rspbuf;
	sa->commandid = HDCP_TXMTR_START_AUTHENTICATE; sa->ctxhandle = ctx;
	if (tee_send(tfd, sess, reqbuf, QSEECOM_ALIGN(sizeof(*sa)), rspbuf, QSEECOM_ALIGN(sizeof(*sar))) < 0 || sar->status) {
		printf("START_AUTH failed status=%u\n", sar->status);
		goto deinit_tx;
	}
	ctx = sar->ctxhandle;
	printf("TX %s (id=%u, len=%u, timeout=%ums)\n", msg_name(sar->message[0]), sar->message[0], sar->msglen, sar->timeout);
	if (ddc_write(i2c, 0x60, sar->message, sar->msglen) < 0) {
		printf("DDC write AKE_Init failed: %s\n", strerror(errno));
		goto deinit_tx;
	}

	uint8_t want = 3; /* AKE_Send_Cert */
	uint32_t tmo = sar->timeout ? sar->timeout : 1000;
	for (int step = 0; step < 8; step++) {
		uint8_t rx[MAX_RX_MESSAGE_SIZE] = {0};
		int rxlen = ddc_wait_read(i2c, rx, tmo, want);
		if (rxlen <= 0) break;

		memset(reqbuf, 0, sizeof(reqbuf)); memset(rspbuf, 0, sizeof(rspbuf));
		struct hdcp_rcvd_msg_req *rm = (void *)reqbuf;
		struct hdcp_rcvd_msg_rsp *rmr = (void *)rspbuf;
		rm->commandid = HDCP_TXMTR_PROCESS_RECEIVED_MESSAGE;
		rm->ctxhandle = ctx;
		rm->msglen = (uint32_t)rxlen;
		memcpy(rm->msg, rx, rxlen);
		if (tee_send(tfd, sess, reqbuf, QSEECOM_ALIGN(sizeof(*rm)), rspbuf, QSEECOM_ALIGN(sizeof(*rmr))) < 0 || rmr->status) {
			printf("PROCESS_MSG(%s) failed status=%u (state=%u)\n", msg_name(rx[0]), rmr->status, rmr->state);
			break;
		}
		printf("  TA state=%u flag=%u tx_len=%u timeout=%ums", rmr->state, rmr->flag, rmr->msglen, rmr->timeout);
		if (rmr->msglen > 0) {
			printf(" TX %s (id=%u)\n", msg_name(rmr->msg[0]), rmr->msg[0]);
			if (ddc_write(i2c, 0x60, rmr->msg, rmr->msglen) < 0) {
				printf("DDC write %s failed: %s\n", msg_name(rmr->msg[0]), strerror(errno));
				break;
			}
			if (rmr->msg[0] == 4 || rmr->msg[0] == 5) want = 7; /* H' */
			else if (rmr->msg[0] == 9) want = 10; /* L' */
			else if (rmr->msg[0] == 11) {
				printf("HDCP 2.2 SKE_Send_Eks SENT! Waiting 250ms then setting HW key...\n");
				usleep(250000);
				memset(reqbuf, 0, sizeof(reqbuf)); memset(rspbuf, 0, sizeof(rspbuf));
				struct hdcp_ctx_req *hk = (void *)reqbuf;
				struct hdcp_lib_init_rsp *hkr = (void *)rspbuf;
				hk->commandid = HDCP_TXMTR_SET_HW_KEY; hk->ctxhandle = ctx;
				if (tee_send(tfd, sess, reqbuf, QSEECOM_ALIGN(sizeof(*hk)), rspbuf, QSEECOM_ALIGN(sizeof(*hkr))) == 0 && hkr->status == 0)
					printf("HDCP 2.2 SET_HW_KEY SUCCESS!\n");
				else
					printf("HDCP 2.2 SET_HW_KEY failed status=%u\n", hkr->status);
				break;
			}
		} else {
			printf("\n");
			/* e.g. after AKE_Send_Pairing_Info, TZ may wait or emit LC_Init */
			if (rx[0] == 7) want = 8;
			else break;
		}
		tmo = rmr->timeout ? rmr->timeout : 1000;
	}

deinit_tx:
	memset(reqbuf, 0, sizeof(reqbuf)); memset(rspbuf, 0, sizeof(rspbuf));
	((struct hdcp_ctx_req *)reqbuf)->commandid = HDCP_TXMTR_DEINIT;
	((struct hdcp_ctx_req *)reqbuf)->ctxhandle = ctx;
	tee_send(tfd, sess, reqbuf, QSEECOM_ALIGN(sizeof(struct hdcp_ctx_req)), rspbuf, QSEECOM_ALIGN(sizeof(struct hdcp_lib_init_rsp)));
deinit_sess:
	memset(reqbuf, 0, sizeof(reqbuf)); memset(rspbuf, 0, sizeof(rspbuf));
	((struct hdcp_sess_deinit_req *)reqbuf)->commandid = HDCP_SESSION_DEINIT;
	((struct hdcp_sess_deinit_req *)reqbuf)->sessionid = h_sess;
	tee_send(tfd, sess, reqbuf, QSEECOM_ALIGN(sizeof(struct hdcp_sess_deinit_req)), rspbuf, QSEECOM_ALIGN(sizeof(struct hdcp_lib_init_rsp)));
deinit_lib:
	memset(reqbuf, 0, sizeof(reqbuf)); memset(rspbuf, 0, sizeof(rspbuf));
	((struct hdcp_ctx_req *)reqbuf)->commandid = HDCP_LIB_DEINIT;
	tee_send(tfd, sess, reqbuf, QSEECOM_ALIGN(sizeof(struct hdcp_ctx_req)), rspbuf, QSEECOM_ALIGN(sizeof(struct hdcp_lib_init_rsp)));
	close(tfd);
	close(i2c);
	return 0;
}

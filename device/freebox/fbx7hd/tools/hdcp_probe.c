#include <errno.h>
#include <fcntl.h>
#include <linux/tee.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT	8
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT	9
#endif

static const uint8_t uuid[16] = "QSEECOM-TEE-0001";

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
	p[1].a = 0; /* lookup by name */
	p[2].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;
	int r = ioctl(fd, TEE_IOC_OPEN_SESSION, &bd);
	if (r < 0 || oa->ret != 0) {
		printf("lookup %s failed: r=%d errno=%d ret=%#x\n", name, r, errno, oa->ret);
		return -1;
	}
	*sess = oa->session;
	*app = p[2].a;
	printf("lookup %s ok: sess=%u app=%llu\n", name, *sess, (unsigned long long)*app);
	return 0;
}

static int tee_send(int fd, uint32_t sess, uint32_t func, void *req, size_t rlen, void *rsp, size_t rsplen)
{
	uint8_t buf[512] = {0};
	struct tee_ioctl_invoke_arg *ia = (void *)buf;
	struct tee_ioctl_param *p = (void *)(ia + 1);
	struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)buf, .buf_len = sizeof(*ia) + 2 * sizeof(*p) };
	ia->func = func;
	ia->session = sess;
	ia->num_params = 2;
	p[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT;
	p[0].a = (uintptr_t)req; p[0].b = rlen;
	p[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT;
	p[1].a = (uintptr_t)rsp; p[1].b = rsplen;
	int r = ioctl(fd, TEE_IOC_INVOKE, &bd);
	if (r < 0 || ia->ret != 0) {
		printf("invoke func=%#x failed: r=%d errno=%d ret=%#x\n", func, r, errno, ia->ret);
		return -1;
	}
	return 0;
}

int main(void)
{
	int fd = open("/dev/tee0", O_RDWR);
	if (fd < 0) { perror("/dev/tee0"); return 1; }
	uint32_t s1 = 0, s2 = 0;
	uint64_t a1 = 0, a2 = 0;
	uint8_t req[64], rsp[64];

	if (tee_open_by_name(fd, "hdcp1", &s1, &a1) == 0) {
		memset(req, 0, sizeof(req));
		memset(rsp, 0, sizeof(rsp));
		uint32_t cmd = 202; /* HDCP1_SET_KEY_MESSAGE_ID */
		memcpy(req, &cmd, 4);
		if (tee_send(fd, s1, 0, req, 64, rsp, 64) == 0) {
			uint32_t rc_cmd, rc_ret;
			memcpy(&rc_cmd, rsp, 4);
			memcpy(&rc_ret, rsp + 4, 4);
			int ones = 0;
			uint64_t aksv = 0;
			for (int i = 0; i < 8; i++)
				ones += __builtin_popcount(rsp[8 + i]);
			for (int i = 3; i < 8; i++)
				aksv = (aksv << 8) | rsp[8 + i];
			printf("hdcp1 SET_KEY: cmd=%u ret=%u ksv_ones=%d\n", rc_cmd, rc_ret, ones);
			if (rc_ret == 0 && ones == 20) {
				int sfd = open("/sys/module/msm/parameters/hdcp_sw_aksv", O_WRONLY);
				if (sfd >= 0) {
					char abuf[32];
					int n = snprintf(abuf, sizeof(abuf), "%llx\n", (unsigned long long)aksv);
					int w = write(sfd, abuf, n);
					printf("registered hdcp_sw_aksv: w=%d errno=%d\n", w, w < 0 ? errno : 0);
					close(sfd);
				}
			}
		}
	}

	if (tee_open_by_name(fd, "qcom.tz.hdcp2p2", &s2, &a2) == 0 ||
	    tee_open_by_name(fd, "hdcp2p2", &s2, &a2) == 0) {
		memset(req, 0, sizeof(req));
		memset(rsp, 0, sizeof(rsp));
		uint32_t cmd = 0x100e; /* HDCP_TXMTR_GET_VERSION */
		memcpy(req, &cmd, 4);
		if (tee_send(fd, s2, 0, req, 64, rsp, 64) == 0) {
			uint32_t rc_cmd, rc_ret, ver;
			memcpy(&rc_cmd, rsp, 4);
			memcpy(&rc_ret, rsp + 4, 4);
			memcpy(&ver, rsp + 8, 4);
			printf("hdcp2p2 GET_VERSION: cmd=%#x ret=%u ver=%#x\n", rc_cmd, rc_ret, ver);
		}
		memset(req, 0, sizeof(req));
		memset(rsp, 0, sizeof(rsp));
		cmd = 0x100f; /* HDCP_TXMTR_VERIFY_KEY */
		memcpy(req, &cmd, 4);
		if (tee_send(fd, s2, 0, req, 64, rsp, 64) == 0) {
			uint32_t rc_cmd, rc_ret;
			memcpy(&rc_cmd, rsp, 4);
			memcpy(&rc_ret, rsp + 4, 4);
			printf("hdcp2p2 VERIFY_KEY: cmd=%#x ret=%u\n", rc_cmd, rc_ret);
		}
	}

	close(fd);
	return 0;
}

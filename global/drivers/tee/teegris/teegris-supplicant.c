// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal userspace supplicant daemon for Samsung TEEgris (/dev/teepriv0).
 *
 * Uses only the standard Linux TEE subsystem ioctls:
 *   TEE_IOC_VERSION, TEE_IOC_SUPPL_RECV, TEE_IOC_SUPPL_SEND.
 */

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define TEE_IOC_MAGIC			0xa4
#define TEE_IMPL_ID_TEEGRIS		5

#define TEE_IOCTL_PARAM_ATTR_TYPE_NONE		0
#define TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT	2
#define TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INOUT	3

#define TEEGRIS_SUPP_CMD_SOCK_LISTEN	1
#define TEEGRIS_SUPP_CMD_SOCK_SEND	2
#define TEEGRIS_SUPP_CMD_SOCK_RECV	3
#define TEEGRIS_SUPP_CMD_REE_TIME	4

#define TEEGRIS_SUPP_NUM_PARAMS		4

struct tee_ioctl_version_data {
	uint32_t impl_id;
	uint32_t impl_caps;
	uint32_t gen_caps;
};

struct tee_ioctl_buf_data {
	uint64_t buf_ptr;
	uint64_t buf_len;
};

struct tee_ioctl_param {
	uint64_t attr;
	uint64_t a;
	uint64_t b;
	uint64_t c;
};

struct tee_ioctl_supp_recv_arg {
	uint32_t func;
	uint32_t num_params;
	struct tee_ioctl_param params[];
};

struct tee_ioctl_supp_send_arg {
	uint32_t ret;
	uint32_t num_params;
	struct tee_ioctl_param params[];
};

#define TEE_IOC_VERSION		_IOR(TEE_IOC_MAGIC, 0, struct tee_ioctl_version_data)
#define TEE_IOC_SUPPL_RECV	_IOR(TEE_IOC_MAGIC, 6, struct tee_ioctl_buf_data)
#define TEE_IOC_SUPPL_SEND	_IOR(TEE_IOC_MAGIC, 7, struct tee_ioctl_buf_data)

static volatile sig_atomic_t g_stop;

static void handle_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint32_t handle_rpc(uint32_t func, uint32_t num_params,
			   struct tee_ioctl_param *params)
{
	switch (func) {
	case TEEGRIS_SUPP_CMD_REE_TIME: {
		struct timespec ts;

		if (num_params < 1)
			return (uint32_t)-EINVAL;
		if (clock_gettime(CLOCK_REALTIME, &ts) < 0)
			return (uint32_t)-errno;
		params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;
		params[0].a = (uint64_t)ts.tv_sec;
		params[0].b = (uint64_t)ts.tv_nsec;
		return 0;
	}
	default:
		fprintf(stderr, "teegris-supplicant: unhandled func=%u\n", func);
		return (uint32_t)-EOPNOTSUPP;
	}
}

int main(int argc, char **argv)
{
	const char *dev = (argc > 1) ? argv[1] : "/dev/teepriv0";
	struct tee_ioctl_version_data vers = {0};
	uint8_t rbuf[sizeof(struct tee_ioctl_supp_recv_arg) +
		     TEEGRIS_SUPP_NUM_PARAMS * sizeof(struct tee_ioctl_param)];
	uint8_t sbuf[sizeof(struct tee_ioctl_supp_send_arg) +
		     TEEGRIS_SUPP_NUM_PARAMS * sizeof(struct tee_ioctl_param)];
	int fd;

	struct sigaction sa = { .sa_handler = handle_sig };

	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror(dev);
		return 1;
	}

	if (ioctl(fd, TEE_IOC_VERSION, &vers) < 0) {
		perror("TEE_IOC_VERSION");
		close(fd);
		return 1;
	}
	if (vers.impl_id != TEE_IMPL_ID_TEEGRIS) {
		fprintf(stderr, "teegris-supplicant: unexpected impl_id=%u\n",
			vers.impl_id);
		close(fd);
		return 1;
	}

	printf("teegris-supplicant: ready on %s (impl_id=%u gen_caps=0x%x)\n",
	       dev, vers.impl_id, vers.gen_caps);
	fflush(stdout);

	while (!g_stop) {
		struct tee_ioctl_supp_recv_arg *rarg =
			(struct tee_ioctl_supp_recv_arg *)rbuf;
		struct tee_ioctl_supp_send_arg *sarg =
			(struct tee_ioctl_supp_send_arg *)sbuf;
		struct tee_ioctl_buf_data bd = {
			.buf_ptr = (uintptr_t)rbuf,
			.buf_len = sizeof(rbuf),
		};

		memset(rbuf, 0, sizeof(rbuf));
		rarg->num_params = TEEGRIS_SUPP_NUM_PARAMS;

		if (ioctl(fd, TEE_IOC_SUPPL_RECV, &bd) < 0) {
			if (errno == EINTR && g_stop)
				break;
			if (errno == EINTR || errno == EAGAIN)
				continue;
			perror("TEE_IOC_SUPPL_RECV");
			break;
		}

		memset(sbuf, 0, sizeof(sbuf));
		sarg->num_params = rarg->num_params;
		if (sarg->num_params > TEEGRIS_SUPP_NUM_PARAMS)
			sarg->num_params = TEEGRIS_SUPP_NUM_PARAMS;
		memcpy(sarg->params, rarg->params,
		       sarg->num_params * sizeof(struct tee_ioctl_param));
		sarg->ret = handle_rpc(rarg->func, sarg->num_params,
				       sarg->params);

		bd.buf_ptr = (uintptr_t)sbuf;
		bd.buf_len = sizeof(sbuf);
		if (ioctl(fd, TEE_IOC_SUPPL_SEND, &bd) < 0) {
			perror("TEE_IOC_SUPPL_SEND");
			break;
		}
	}

	close(fd);
	return 0;
}

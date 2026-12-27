// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal FLOSS replacement for Samsung TEEgris tzdaemon and tzts_daemon.
 *
 * Replaces stock /vendor/bin/tzdaemon, /vendor/bin/tzts_daemon, Android's
 * bootstrap linker64, and propshim2.so with a single static Linux binary:
 *
 *   - Invoked as .../tzdaemon (bind-mounted over /vendor/bin/tzdaemon so
 *     tz_cred.c computes UUIDv5("/vendor/bin/tzdaemon")):
 *       1. Connects to socket://root_task_iwd_sock, sends
 *          CMD_OPEN_TZDAEMON_CONNECTION (10), reads the 16-byte reply.
 *       2. Opens a TEE context and session to the built-in Trusted Storage TA
 *          (05000000-0500-0500-0505-050505050505) over /dev/tziwsock
 *          (no TA image upload needed) and notifies ACSD Ready.
 *       3. Serves/logs incoming requests from root_task.
 *
 *   - Invoked as .../tzts_daemon (bind-mounted over /vendor/bin/tzts_daemon
 *     so tz_cred.c computes UUIDv5("/vendor/bin/tzts_daemon")):
 *       connects to socket://acsd, keeps the connection open, and loads
 *       the driver TAs in /vendor/tee/driver/ via /dev/tee0.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define TZ_IOC_MAGIC			'c'
#define TZIO_UIWSOCK_CONNECT		_IOW(TZ_IOC_MAGIC, 130, int)
#define TZIO_UIWSOCK_SEND		_IOW(TZ_IOC_MAGIC, 132, int)
#define TZIO_UIWSOCK_RECV		_IOWR(TZ_IOC_MAGIC, 133, int)

#define TZ_UIWSOCK_MAX_NAME_LENGTH	256

struct tz_uiwsock_connection {
	char name[TZ_UIWSOCK_MAX_NAME_LENGTH];
};

struct tz_uiwsock_data {
	uint64_t buffer;
	uint64_t size;
	uint32_t flags;
} __attribute__((packed));

#define PROFILE_STR_LEN			17
#define IWD_TIMEOUT_INFINITY		((uint64_t)(-1))

#define CMD_INITIALIZE_CONTEXT		1
#define CMD_FINALIZE_CONTEXT		2
#define CMD_PREPARE_SESSION		4
#define CMD_OPEN_SESSION		5
#define CMD_CLOSE_SESSION		6
#define CMD_OPEN_TZDAEMON_CONNECTION	10

#define CMD_REPLY_INITIALIZE_CONTEXT	12
#define CMD_REPLY_PREPARE_SESSION	14
#define CMD_REPLY_OPEN_SESSION		16
#define CMD_REPLY_OPEN_TZDAEMON_CONN	20

struct tz_uuid {
	uint32_t time_low;
	uint16_t time_mid;
	uint16_t time_hi_and_version;
	uint8_t clock_seq_and_node[8];
} __attribute__((packed));

struct shared_buffer_description {
	uint32_t offset;
	uint32_t size;
	uint32_t id;
} __attribute__((packed));

struct entry_point_params {
	union {
		struct shared_buffer_description shm;
		struct { uint32_t a, b; } val;
	};
} __attribute__((packed));

struct tee_operation {
	uint32_t tee_param_types;
	struct entry_point_params tee_params[4];
} __attribute__((packed));

struct cmd_request {
	uint32_t cmd;
	uint32_t serial;
} __attribute__((packed));

struct cmd_reply {
	struct cmd_request base;
	uint32_t result;
	uint32_t origin;
} __attribute__((packed));

struct cmd_reply_initialize_context {
	struct cmd_reply base;
	uint32_t ctx_id;
	uint32_t group_id;
} __attribute__((packed));

struct cmd_prepare_session {
	struct cmd_request base;
	struct tz_uuid ta_uuid;
	uint32_t ctx_id;
	struct shared_buffer_description buf_desc;
} __attribute__((packed));

struct cmd_open_session {
	struct cmd_request base;
	uint32_t conn_meth;
	char conn_data[PROFILE_STR_LEN];
	uint32_t fips_enabled;
	struct tee_operation op;
	uint64_t cancel_time;
} __attribute__((packed));

struct cmd_reply_open_session {
	struct cmd_reply base;
	struct tz_uuid session_id;
	struct tee_operation op;
} __attribute__((packed));

/* Standard Linux TEE ioctls */
#define TEE_IOC_MAGIC			0xa4
#define TEE_IOCTL_UUID_LEN		16

struct tee_ioctl_param {
	uint64_t attr;
	uint64_t a;
	uint64_t b;
	uint64_t c;
};

struct tee_ioctl_open_session_arg {
	uint8_t uuid[TEE_IOCTL_UUID_LEN];
	uint8_t clnt_uuid[TEE_IOCTL_UUID_LEN];
	uint32_t clnt_login;
	uint32_t cancel_id;
	uint32_t session;
	uint32_t ret;
	uint32_t ret_origin;
	uint32_t num_params;
	struct tee_ioctl_param params[];
};

struct tee_ioctl_buf_data {
	uint64_t buf_ptr;
	uint64_t buf_len;
};

#define TEE_IOC_OPEN_SESSION	_IOR(TEE_IOC_MAGIC, 2, struct tee_ioctl_buf_data)

static volatile sig_atomic_t g_stop;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static int iwd_open_connect(const char *sock_name)
{
	struct tz_uiwsock_connection conn = {};
	int fd = open("/dev/tziwsock", O_RDWR);

	if (fd < 0)
		return -1;
	strncpy(conn.name, sock_name, sizeof(conn.name) - 1);
	if (ioctl(fd, TZIO_UIWSOCK_CONNECT, &conn) < 0) {
		int e = errno;
		close(fd);
		errno = e;
		return -1;
	}
	return fd;
}

static ssize_t iwd_send_all(int fd, const void *buf, size_t len)
{
	struct tz_uiwsock_data d = {
		.buffer = (uintptr_t)buf,
		.size = len,
		.flags = 0,
	};
	return ioctl(fd, TZIO_UIWSOCK_SEND, &d);
}

static ssize_t iwd_recv_some(int fd, void *buf, size_t len)
{
	struct tz_uiwsock_data d = {
		.buffer = (uintptr_t)buf,
		.size = len,
		.flags = 0,
	};
	return ioctl(fd, TZIO_UIWSOCK_RECV, &d);
}

static int parse_uuid(const char *s, uint8_t out[16])
{
	unsigned int b[16];

	if (sscanf(s,
		   "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
		   &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7],
		   &b[8], &b[9], &b[10], &b[11], &b[12], &b[13], &b[14],
		   &b[15]) != 16)
		return -1;
	for (int i = 0; i < 16; i++)
		out[i] = (uint8_t)b[i];
	return 0;
}

static void uuid_to_tz(struct tz_uuid *tz, const uint8_t u[16])
{
	tz->time_low = ((uint32_t)u[0] << 24) | ((uint32_t)u[1] << 16) |
		       ((uint32_t)u[2] << 8) | u[3];
	tz->time_mid = ((uint16_t)u[4] << 8) | u[5];
	tz->time_hi_and_version = ((uint16_t)u[6] << 8) | u[7];
	memcpy(tz->clock_seq_and_node, u + 8, 8);
}

static void *ts_ta_thread(void *arg)
{
	/* Built-in Trusted Storage TA UUID: 00000005-0005-0005-0505-050505050505 */
	static const uint8_t ts_uuid[16] = {
		0x00, 0x00, 0x00, 0x05, 0x00, 0x05, 0x00, 0x05,
		0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05,
	};
	int ctx_fd = -1, sess_fd = -1;
	struct cmd_request init_req = { .cmd = CMD_INITIALIZE_CONTEXT, .serial = 0 };
	struct cmd_reply_initialize_context init_rep = {};
	struct cmd_prepare_session prep_req = {};
	struct cmd_reply prep_rep = {};
	struct cmd_open_session open_req = {};
	struct cmd_reply_open_session open_rep = {};
	ssize_t n;
	(void)arg;

	ctx_fd = iwd_open_connect("socket://root_task_iwd_sock");
	if (ctx_fd < 0) {
		fprintf(stderr, "teegris-ts: connect ctx failed: %s\n", strerror(errno));
		return NULL;
	}
	n = iwd_send_all(ctx_fd, &init_req, sizeof(init_req));
	if (n != (ssize_t)sizeof(init_req)) {
		fprintf(stderr, "teegris-ts: send INIT_CTX failed: %zd\n", n);
		goto out;
	}
	n = iwd_recv_some(ctx_fd, &init_rep, sizeof(init_rep));
	if (n < (ssize_t)sizeof(init_rep) || init_rep.base.result) {
		fprintf(stderr, "teegris-ts: INIT_CTX reply n=%zd res=0x%x origin=%u\n",
			n, init_rep.base.result, init_rep.base.origin);
		goto out;
	}
	printf("teegris-ts: ctx_id=%u group_id=%u\n", init_rep.ctx_id, init_rep.group_id);

	for (int tries = 0; tries < 8 && !g_stop; tries++) {
		sess_fd = iwd_open_connect("socket://root_task_iwd_sock");
		if (sess_fd < 0) {
			fprintf(stderr, "teegris-ts: connect sess failed: %s\n", strerror(errno));
			break;
		}
		memset(&prep_req, 0, sizeof(prep_req));
		prep_req.base.cmd = CMD_PREPARE_SESSION;
		prep_req.base.serial = 0;
		uuid_to_tz(&prep_req.ta_uuid, ts_uuid);
		prep_req.ctx_id = init_rep.ctx_id;

		n = iwd_send_all(sess_fd, &prep_req, sizeof(prep_req));
		if (n != (ssize_t)sizeof(prep_req)) {
			fprintf(stderr, "teegris-ts: send PREPARE failed: %zd\n", n);
			close(sess_fd);
			sess_fd = -1;
			break;
		}
		memset(&prep_rep, 0, sizeof(prep_rep));
		n = iwd_recv_some(sess_fd, &prep_rep, sizeof(prep_rep));
		printf("teegris-ts: PREPARE[%d] n=%zd cmd=%u res=0x%x origin=%u\n",
		       tries, n, prep_rep.base.cmd, prep_rep.result, prep_rep.origin);
		if (n >= (ssize_t)sizeof(prep_rep) && prep_rep.result == 0) {
			memset(&open_req, 0, sizeof(open_req));
			open_req.base.cmd = CMD_OPEN_SESSION;
			open_req.base.serial = 1;
			open_req.cancel_time = IWD_TIMEOUT_INFINITY;
			n = iwd_send_all(sess_fd, &open_req, sizeof(open_req));
			memset(&open_rep, 0, sizeof(open_rep));
			n = iwd_recv_some(sess_fd, &open_rep, sizeof(open_rep));
			printf("teegris-ts: OPEN[%d] n=%zd cmd=%u res=0x%x origin=%u\n",
			       tries, n, open_rep.base.base.cmd,
			       open_rep.base.result, open_rep.base.origin);
			if (n >= (ssize_t)sizeof(open_rep) && open_rep.base.result == 0) {
				printf("teegris-ts: Trusted Storage TA session established!\n");
				break;
			}
		}
		close(sess_fd);
		sess_fd = -1;
		usleep(250000);
	}

	while (!g_stop && sess_fd >= 0)
		sleep(1);

out:
	if (sess_fd >= 0)
		close(sess_fd);
	if (ctx_fd >= 0)
		close(ctx_fd);
	return NULL;
}

static int load_driver_tas(const char *dir_path, int tee_fd)
{
	DIR *d = opendir(dir_path);
	struct dirent *de;
	int loaded = 0, busy = 0;

	if (!d)
		return -1;
	while ((de = readdir(d)) != NULL) {
		uint8_t uuid[16];
		struct tee_ioctl_open_session_arg open_arg = {};
		struct tee_ioctl_buf_data bd = {
			.buf_ptr = (uintptr_t)&open_arg,
			.buf_len = sizeof(open_arg),
		};

		if (strlen(de->d_name) < 36 || parse_uuid(de->d_name, uuid))
			continue;

		memcpy(open_arg.uuid, uuid, 16);
		if (ioctl(tee_fd, TEE_IOC_OPEN_SESSION, &bd) < 0) {
			printf("teegris-tzts: drv %s ioctl err: %s\n",
			       de->d_name, strerror(errno));
		} else if (open_arg.ret == 0xffff000d) {
			busy++;
		} else if (open_arg.ret) {
			printf("teegris-tzts: drv %s res=0x%x origin=%u\n",
			       de->d_name, open_arg.ret, open_arg.ret_origin);
		} else {
			printf("teegris-tzts: drv %s loaded (session=%u)\n",
			       de->d_name, open_arg.session);
			loaded++;
		}
	}
	closedir(d);
	return busy ? -EBUSY : loaded;
}

static int run_tzts(const char *drv_dir)
{
	int fd = -1, tee_fd = -1;

	for (int tries = 0; tries < 50 && !g_stop; tries++) {
		fd = iwd_open_connect("socket://acsd");
		if (fd >= 0)
			break;
		if (tries == 0 || (tries % 10) == 0)
			printf("teegris-tzts: waiting for socket://acsd (%s)\n",
			       strerror(errno));
		usleep(200000);
	}
	if (fd < 0) {
		fprintf(stderr, "teegris-tzts: connect socket://acsd failed: %s\n",
			strerror(errno));
		return 1;
	}
	printf("teegris-tzts: connected to socket://acsd (fd=%d)\n", fd);

	tee_fd = open("/dev/tee0", O_RDWR);
	if (tee_fd >= 0) {
		for (int i = 0; i < 20 && !g_stop; i++) {
			int r = load_driver_tas(drv_dir, tee_fd);
			if (r >= 0) {
				printf("teegris-tzts: %d driver TAs loaded\n", r);
				break;
			}
			if (r == -EBUSY) {
				if (i == 0 || (i % 5) == 0)
					printf("teegris-tzts: waiting for trusted storage (try %d)\n", i);
				usleep(250000);
			} else {
				break;
			}
		}
	} else {
		fprintf(stderr, "teegris-tzts: open(/dev/tee0): %s\n", strerror(errno));
	}

	printf("teegris-tzts: ready\n");
	while (!g_stop) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLHUP | POLLERR };
		int r = poll(&pfd, 1, 500);

		if (r <= 0)
			continue;
		if (pfd.revents & (POLLHUP | POLLERR)) {
			printf("teegris-tzts: acsd closed (revents=0x%x)\n", pfd.revents);
			break;
		}
		if (pfd.revents & POLLIN) {
			uint8_t buf[256];
			ssize_t n = iwd_recv_some(fd, buf, sizeof(buf));
			printf("teegris-tzts: acsd rx %zd bytes\n", n);
			if (n <= 0)
				break;
		}
	}
	if (tee_fd >= 0)
		close(tee_fd);
	close(fd);
	return 0;
}

static int run_tzdaemon(void)
{
	struct cmd_request req = {
		.cmd = CMD_OPEN_TZDAEMON_CONNECTION,
		.serial = 1,
	};
	struct cmd_reply rep = {};
	pthread_t th;
	int root_fd;
	ssize_t n;

	root_fd = iwd_open_connect("socket://root_task_iwd_sock");
	if (root_fd < 0) {
		fprintf(stderr, "teegris-tzdaemon: connect root_task failed: %s\n",
			strerror(errno));
		return 1;
	}
	printf("teegris-tzdaemon: connected to root_task (fd=%d)\n", root_fd);

	n = iwd_send_all(root_fd, &req, sizeof(req));
	if (n != (ssize_t)sizeof(req)) {
		fprintf(stderr, "teegris-tzdaemon: send failed: %zd (%s)\n",
			n, strerror(errno));
		close(root_fd);
		return 1;
	}
	n = iwd_recv_some(root_fd, &rep, sizeof(rep));
	if (n < (ssize_t)sizeof(rep)) {
		fprintf(stderr, "teegris-tzdaemon: recv failed: %zd (%s)\n",
			n, strerror(errno));
		close(root_fd);
		return 1;
	}
	printf("teegris-tzdaemon: root_task reply cmd=%u serial=%u result=0x%x origin=%u\n",
	       rep.base.cmd, rep.base.serial, rep.result, rep.origin);
	if (rep.result) {
		close(root_fd);
		return 1;
	}

	if (pthread_create(&th, NULL, ts_ta_thread, NULL) != 0)
		fprintf(stderr, "teegris-tzdaemon: ts_ta_thread failed\n");

	printf("teegris-tzdaemon: ready\n");
	while (!g_stop) {
		struct pollfd pfd = { .fd = root_fd, .events = POLLIN | POLLHUP | POLLERR };
		int r = poll(&pfd, 1, 500);

		if (r <= 0)
			continue;
		if (pfd.revents & (POLLHUP | POLLERR)) {
			printf("teegris-tzdaemon: root_task closed (revents=0x%x)\n",
			       pfd.revents);
			break;
		}
		if (pfd.revents & POLLIN) {
			uint8_t buf[512];
			ssize_t rx = iwd_recv_some(root_fd, buf, sizeof(buf));
			printf("teegris-tzdaemon: root_task rx %zd bytes", rx);
			if (rx >= 4) {
				uint32_t c;
				memcpy(&c, buf, 4);
				printf(" (cmd=%u)", c);
			}
			printf("\n");
			if (rx <= 0)
				break;
		}
	}
	g_stop = 1;
	pthread_join(th, NULL);
	close(root_fd);
	return 0;
}

int main(int argc, char **argv)
{
	struct sigaction sa = { .sa_handler = on_sig };
	const char *drv_dir = argc > 1 ? argv[1] : "/vendor/tee/driver";

	setvbuf(stdout, NULL, _IONBF, 0);
	setvbuf(stderr, NULL, _IONBF, 0);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	if (strstr(argv[0], "tzts"))
		return run_tzts(drv_dir);
	return run_tzdaemon();
}

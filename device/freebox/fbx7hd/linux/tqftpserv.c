// SPDX-License-Identifier: BSD-3-Clause
/*
 * Minimal Qualcomm TFTP-over-QRTR server (service 4096) for serving modem
 * firmware (e.g. /readonly/firmware/image/wlanmdsp.mbn) from the initramfs,
 * plus a `--ls` mode to list registered QRTR services.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#define TFTP_QRTR_SERVICE	4096

#define TFTP_OP_RRQ		1
#define TFTP_OP_WRQ		2
#define TFTP_OP_DATA		3
#define TFTP_OP_ACK		4
#define TFTP_OP_ERROR		5
#define TFTP_OP_OACK		6

#define TFTP_ERR_NOT_FOUND	1
#define TFTP_ERR_ACCESS		2
#define TFTP_ERR_ILLEGAL_OP	4

#define MAX_BLKSIZE		32768
#define MAX_WSIZE		16

static const char *g_fw_dir = "/lib/firmware/qcom/apq8098/freebox";
static FILE *g_log;

static void logmsg(const char *fmt, ...)
{
	va_list ap;
	FILE *out = g_log ? g_log : stderr;

	fprintf(out, "tqftpserv: ");
	va_start(ap, fmt);
	vfprintf(out, fmt, ap);
	va_end(ap);
	fputc('\n', out);
	fflush(out);
}

static uint16_t get_be16(const uint8_t *p)
{
	return ((uint16_t)p[0] << 8) | p[1];
}

static void put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)(v & 0xff);
}

static int qrtr_open_bound(struct sockaddr_qrtr *me)
{
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	socklen_t len = sizeof(*me);

	if (fd < 0)
		return -1;
	memset(me, 0, sizeof(*me));
	if (getsockname(fd, (struct sockaddr *)me, &len) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int qrtr_publish(int fd, const struct sockaddr_qrtr *me,
			uint32_t service, uint32_t instance)
{
	struct qrtr_ctrl_pkt pkt;
	struct sockaddr_qrtr ctrl = {
		.sq_family = AF_QIPCRTR,
		.sq_node = me->sq_node,
		.sq_port = QRTR_PORT_CTRL,
	};

	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = QRTR_TYPE_NEW_SERVER;
	pkt.server.service = service;
	pkt.server.instance = instance;
	pkt.server.node = me->sq_node;
	pkt.server.port = me->sq_port;

	if (sendto(fd, &pkt, sizeof(pkt), 0,
		   (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0)
		return -1;
	return 0;
}

static int qrtr_list_services(void)
{
	struct sockaddr_qrtr me, from;
	struct qrtr_ctrl_pkt pkt;
	int fd = qrtr_open_bound(&me);

	if (fd < 0) {
		perror("socket(AF_QIPCRTR)");
		return 1;
	}

	struct sockaddr_qrtr ctrl = {
		.sq_family = AF_QIPCRTR,
		.sq_node = me.sq_node,
		.sq_port = QRTR_PORT_CTRL,
	};

	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
	if (sendto(fd, &pkt, sizeof(pkt), 0,
		   (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
		perror("NEW_LOOKUP");
		close(fd);
		return 1;
	}

	printf("%-10s %-10s %-6s %-6s\n", "service", "instance", "node", "port");
	for (;;) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		socklen_t flen = sizeof(from);
		ssize_t n;

		if (poll(&pfd, 1, 2000) <= 0)
			break;
		n = recvfrom(fd, &pkt, sizeof(pkt), 0,
			     (struct sockaddr *)&from, &flen);
		if (n < (ssize_t)sizeof(pkt))
			continue;
		if (pkt.cmd != QRTR_TYPE_NEW_SERVER)
			continue;
		if (pkt.server.service == 0 && pkt.server.instance == 0 &&
		    pkt.server.node == 0 && pkt.server.port == 0)
			break;
		printf("0x%08x 0x%08x %-6u %-6u\n",
		       pkt.server.service, pkt.server.instance,
		       pkt.server.node, pkt.server.port);
	}
	close(fd);
	return 0;
}

static void send_error(int fd, const struct sockaddr_qrtr *peer,
		       uint16_t code, const char *msg)
{
	uint8_t buf[256];
	size_t mlen = strlen(msg);

	if (mlen > sizeof(buf) - 5)
		mlen = sizeof(buf) - 5;
	put_be16(buf, TFTP_OP_ERROR);
	put_be16(buf + 2, code);
	memcpy(buf + 4, msg, mlen + 1);
	sendto(fd, buf, 4 + mlen + 1, 0,
	       (const struct sockaddr *)peer, sizeof(*peer));
}

static int resolve_ro_path(const char *req, char *out, size_t outsz)
{
	const char *base = strrchr(req, '/');
	const char *name = base ? base + 1 : req;
	struct stat st;

	if (!name[0] || strstr(req, ".."))
		return -1;

	if (strncmp(req, "/readwrite/", 11) == 0) {
		snprintf(out, outsz, "/tmp/tftp-rw/%s", name);
		if (stat(out, &st) == 0 && S_ISREG(st.st_mode))
			return 0;
	}

	if (strncmp(req, "/readonly/firmware/image/", 25) == 0) {
		const char *rel = req + 25;

		snprintf(out, outsz, "%s/%s", g_fw_dir, rel);
		if (stat(out, &st) == 0 && S_ISREG(st.st_mode))
			return 0;

		snprintf(out, outsz, "/mnt/modem/image/%s", rel);
		if (stat(out, &st) == 0 && S_ISREG(st.st_mode))
			return 0;
	}

	snprintf(out, outsz, "%s/%s", g_fw_dir, name);
	if (stat(out, &st) == 0 && S_ISREG(st.st_mode))
		return 0;

	snprintf(out, outsz, "/lib/firmware/%s", name);
	if (stat(out, &st) == 0 && S_ISREG(st.st_mode))
		return 0;

	return -1;
}

static void append_opt(uint8_t *buf, size_t *pos, size_t cap,
		       const char *k, const char *v)
{
	size_t kl = strlen(k) + 1;
	size_t vl = strlen(v) + 1;

	if (*pos + kl + vl > cap)
		return;
	memcpy(buf + *pos, k, kl);
	*pos += kl;
	memcpy(buf + *pos, v, vl);
	*pos += vl;
}

static void handle_rrq(const struct sockaddr_qrtr *peer,
		       const uint8_t *pkt, size_t len)
{
	struct sockaddr_qrtr me;
	int sfd = qrtr_open_bound(&me);
	if (sfd < 0)
		return;

	size_t off = 2;
	if (off >= len) {
		close(sfd);
		return;
	}
	const char *filename = (const char *)(pkt + off);
	size_t fnlen = strnlen(filename, len - off);
	off += fnlen + 1;
	if (off >= len) {
		close(sfd);
		return;
	}
	const char *mode = (const char *)(pkt + off);
	off += strnlen(mode, len - off) + 1;

	size_t blksize = 512;
	size_t wsize = 1;
	size_t seek_off = 0;
	size_t rsize = 0;
	int has_rsize = 0;
	int has_tsize = 0;
	int has_opts = 0;

	uint8_t oack[512];
	size_t oack_len = 2;
	put_be16(oack, TFTP_OP_OACK);

	char path[512];
	if (resolve_ro_path(filename, path, sizeof(path)) < 0) {
		logmsg("RRQ %s -> NOT FOUND", filename);
		send_error(sfd, peer, TFTP_ERR_NOT_FOUND, "File not found");
		close(sfd);
		return;
	}

	int ffd = open(path, O_RDONLY);
	struct stat st;
	if (ffd < 0 || fstat(ffd, &st) < 0) {
		logmsg("RRQ %s -> open failed (%s)", path, strerror(errno));
		send_error(sfd, peer, TFTP_ERR_NOT_FOUND, "Open failed");
		if (ffd >= 0)
			close(ffd);
		close(sfd);
		return;
	}
	size_t fsize = (size_t)st.st_size;

	/* Parse options first pass for seek/rsize/blksize/wsize/tsize */
	size_t p = off;
	char timeout_val[32] = {0};
	char timeoutms_val[32] = {0};
	int has_blksize = 0, has_wsize = 0, has_seek = 0;

	while (p < len) {
		const char *k = (const char *)(pkt + p);
		size_t kl = strnlen(k, len - p);
		p += kl + 1;
		if (p >= len)
			break;
		const char *v = (const char *)(pkt + p);
		size_t vl = strnlen(v, len - p);
		p += vl + 1;
		has_opts = 1;

		if (strcasecmp(k, "blksize") == 0) {
			unsigned long b = strtoul(v, NULL, 10);
			if (b < 8) b = 8;
			if (b > MAX_BLKSIZE) b = MAX_BLKSIZE;
			blksize = (size_t)b;
			has_blksize = 1;
		} else if (strcasecmp(k, "wsize") == 0) {
			unsigned long w = strtoul(v, NULL, 10);
			if (w < 1) w = 1;
			if (w > MAX_WSIZE) w = MAX_WSIZE;
			wsize = (size_t)w;
			has_wsize = 1;
		} else if (strcasecmp(k, "seek") == 0) {
			seek_off = (size_t)strtoull(v, NULL, 10);
			has_seek = 1;
		} else if (strcasecmp(k, "rsize") == 0) {
			rsize = (size_t)strtoull(v, NULL, 10);
			has_rsize = 1;
		} else if (strcasecmp(k, "tsize") == 0) {
			has_tsize = 1;
		} else if (strcasecmp(k, "timeout") == 0) {
			snprintf(timeout_val, sizeof(timeout_val), "%s", v);
		} else if (strcasecmp(k, "timeoutms") == 0) {
			snprintf(timeoutms_val, sizeof(timeoutms_val), "%s", v);
		}
	}

	if (seek_off > fsize)
		seek_off = fsize;
	size_t avail = fsize - seek_off;
	size_t total = (has_rsize && rsize < avail) ? rsize : avail;

	char num[32];
	if (has_blksize) {
		snprintf(num, sizeof(num), "%zu", blksize);
		append_opt(oack, &oack_len, sizeof(oack), "blksize", num);
	}
	if (has_wsize) {
		snprintf(num, sizeof(num), "%zu", wsize);
		append_opt(oack, &oack_len, sizeof(oack), "wsize", num);
	}
	if (has_seek) {
		snprintf(num, sizeof(num), "%zu", seek_off);
		append_opt(oack, &oack_len, sizeof(oack), "seek", num);
	}
	if (has_rsize) {
		snprintf(num, sizeof(num), "%zu", total);
		append_opt(oack, &oack_len, sizeof(oack), "rsize", num);
	}
	if (has_tsize) {
		snprintf(num, sizeof(num), "%zu", total);
		append_opt(oack, &oack_len, sizeof(oack), "tsize", num);
	}
	if (timeout_val[0])
		append_opt(oack, &oack_len, sizeof(oack), "timeout", timeout_val);
	if (timeoutms_val[0])
		append_opt(oack, &oack_len, sizeof(oack), "timeoutms", timeoutms_val);

	logmsg("RRQ %s -> %s (seek=%zu total=%zu blksize=%zu wsize=%zu)",
	       filename, path, seek_off, total, blksize, wsize);

	if (has_opts) {
		int ok = 0;
		for (int tries = 0; tries < 5 && !ok; tries++) {
			struct pollfd pfd = { .fd = sfd, .events = POLLIN };
			uint8_t ack[64];
			struct sockaddr_qrtr from;
			socklen_t flen = sizeof(from);

			sendto(sfd, oack, oack_len, 0,
			       (const struct sockaddr *)peer, sizeof(*peer));
			if (poll(&pfd, 1, 1000) <= 0)
				continue;
			ssize_t n = recvfrom(sfd, ack, sizeof(ack), 0,
					     (struct sockaddr *)&from, &flen);
			if (n >= 4 && get_be16(ack) == TFTP_OP_ACK &&
			    get_be16(ack + 2) == 0) {
				ok = 1;
			} else if (n >= 2 && get_be16(ack) == TFTP_OP_ERROR) {
				close(ffd);
				close(sfd);
				return;
			}
		}
		if (!ok) {
			logmsg("RRQ %s OACK timeout", filename);
			close(ffd);
			close(sfd);
			return;
		}
	}

	uint8_t *dbuf = malloc(4 + blksize);
	if (!dbuf) {
		close(ffd);
		close(sfd);
		return;
	}

	size_t sent = 0;
	uint16_t block = 1;
	int done = 0;

	while (!done) {
		size_t win_start_sent = sent;
		uint16_t win_start_blk = block;
		size_t win_count = 0;
		int win_done = 0;

		for (int tries = 0; tries < 5; tries++) {
			sent = win_start_sent;
			block = win_start_blk;
			win_count = 0;
			win_done = 0;

			while (win_count < wsize && !win_done) {
				size_t rem = total - sent;
				size_t chunk = rem < blksize ? rem : blksize;

				put_be16(dbuf, TFTP_OP_DATA);
				put_be16(dbuf + 2, block);
				if (chunk > 0) {
					ssize_t r = pread(ffd, dbuf + 4, chunk,
							  (off_t)(seek_off + sent));
					if (r < 0) {
						send_error(sfd, peer, 0, "Read error");
						goto out;
					}
					chunk = (size_t)r;
				}
				sendto(sfd, dbuf, 4 + chunk, 0,
				       (const struct sockaddr *)peer, sizeof(*peer));
				sent += chunk;
				win_count++;
				if (chunk < blksize) {
					win_done = 1;
					break;
				}
				block++;
			}

			uint16_t expect = (uint16_t)(win_start_blk + win_count - 1);
			struct pollfd pfd = { .fd = sfd, .events = POLLIN };
			if (poll(&pfd, 1, 1000) <= 0)
				continue;

			uint8_t ack[64];
			struct sockaddr_qrtr from;
			socklen_t flen = sizeof(from);
			ssize_t n = recvfrom(sfd, ack, sizeof(ack), 0,
					     (struct sockaddr *)&from, &flen);
			if (n >= 4 && get_be16(ack) == TFTP_OP_ACK) {
				uint16_t ack_blk = get_be16(ack + 2);
				if (ack_blk == expect) {
					block = (uint16_t)(expect + 1);
					done = win_done;
					break;
				}
			} else if (n >= 2 && get_be16(ack) == TFTP_OP_ERROR) {
				goto out;
			}
			if (tries == 4) {
				logmsg("RRQ %s ACK timeout at blk=%u", filename, expect);
				goto out;
			}
		}
	}

out:
	free(dbuf);
	close(ffd);
	close(sfd);
}

static void handle_wrq(const struct sockaddr_qrtr *peer,
		       const uint8_t *pkt, size_t len)
{
	struct sockaddr_qrtr me;
	int sfd = qrtr_open_bound(&me);
	if (sfd < 0)
		return;

	size_t off = 2;
	if (off >= len) {
		close(sfd);
		return;
	}
	const char *filename = (const char *)(pkt + off);
	size_t fnlen = strnlen(filename, len - off);
	off += fnlen + 1;
	if (off >= len) {
		close(sfd);
		return;
	}
	const char *mode = (const char *)(pkt + off);
	off += strnlen(mode, len - off) + 1;

	const char *base = strrchr(filename, '/');
	const char *name = base ? base + 1 : filename;
	if (!name[0] || strstr(filename, "..")) {
		send_error(sfd, peer, TFTP_ERR_ACCESS, "Invalid path");
		close(sfd);
		return;
	}

	mkdir("/tmp/tftp-rw", 0755);
	char path[512];
	snprintf(path, sizeof(path), "/tmp/tftp-rw/%s", name);

	size_t blksize = 512;
	size_t wsize = 1;
	size_t seek_off = 0;
	int has_seek = 0;
	int has_unlink = 0;
	int has_opts = 0;
	uint8_t oack[512];
	size_t oack_len = 2;
	put_be16(oack, TFTP_OP_OACK);

	size_t p = off;
	while (p < len) {
		const char *k = (const char *)(pkt + p);
		size_t kl = strnlen(k, len - p);
		p += kl + 1;
		if (p >= len)
			break;
		const char *v = (const char *)(pkt + p);
		size_t vl = strnlen(v, len - p);
		p += vl + 1;
		has_opts = 1;

		if (strcasecmp(k, "blksize") == 0) {
			unsigned long b = strtoul(v, NULL, 10);
			if (b < 8) b = 8;
			if (b > MAX_BLKSIZE) b = MAX_BLKSIZE;
			blksize = (size_t)b;
			char num[32];
			snprintf(num, sizeof(num), "%zu", blksize);
			append_opt(oack, &oack_len, sizeof(oack), "blksize", num);
		} else if (strcasecmp(k, "wsize") == 0) {
			wsize = 1;
			append_opt(oack, &oack_len, sizeof(oack), "wsize", "1");
		} else if (strcasecmp(k, "seek") == 0) {
			seek_off = (size_t)strtoull(v, NULL, 10);
			has_seek = 1;
			append_opt(oack, &oack_len, sizeof(oack), "seek", v);
		} else if (strcasecmp(k, "unlink") == 0) {
			has_unlink = 1;
			append_opt(oack, &oack_len, sizeof(oack), "unlink", v);
		} else if (strcasecmp(k, "tsize") == 0 ||
			   strcasecmp(k, "timeout") == 0 ||
			   strcasecmp(k, "timeoutms") == 0) {
			append_opt(oack, &oack_len, sizeof(oack), k, v);
		}
	}

	if (has_unlink) {
		unlink(path);
		logmsg("UNLINK %s -> %s", filename, path);
		sendto(sfd, oack, oack_len, 0,
		       (const struct sockaddr *)peer, sizeof(*peer));
		close(sfd);
		return;
	}

	int ffd = open(path, O_WRONLY | O_CREAT | (has_seek ? 0 : O_TRUNC), 0644);
	if (ffd < 0) {
		logmsg("WRQ %s -> open failed (%s)", path, strerror(errno));
		send_error(sfd, peer, TFTP_ERR_ACCESS, "Open failed");
		close(sfd);
		return;
	}

	logmsg("WRQ %s -> %s (blksize=%zu wsize=%zu)", filename, path, blksize, wsize);

	if (has_opts) {
		sendto(sfd, oack, oack_len, 0,
		       (const struct sockaddr *)peer, sizeof(*peer));
	} else {
		uint8_t ack[4];
		put_be16(ack, TFTP_OP_ACK);
		put_be16(ack + 2, 0);
		sendto(sfd, ack, 4, 0,
		       (const struct sockaddr *)peer, sizeof(*peer));
	}

	uint8_t *dbuf = malloc(4 + blksize);
	if (!dbuf) {
		close(ffd);
		close(sfd);
		return;
	}

	uint16_t expect = 1;
	size_t written = 0;
	for (;;) {
		struct pollfd pfd = { .fd = sfd, .events = POLLIN };
		if (poll(&pfd, 1, 2000) <= 0)
			break;
		struct sockaddr_qrtr from;
		socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(sfd, dbuf, 4 + blksize, 0,
				     (struct sockaddr *)&from, &flen);
		if (n < 4)
			continue;
		uint16_t op = get_be16(dbuf);
		if (op == TFTP_OP_ERROR)
			break;
		if (op != TFTP_OP_DATA)
			continue;
		uint16_t blk = get_be16(dbuf + 2);
		size_t dlen = (size_t)(n - 4);
		if (blk == expect) {
			if (dlen > 0) {
				if (pwrite(ffd, dbuf + 4, dlen, (off_t)(seek_off + written)) < 0)
					break;
				written += dlen;
			}
			uint8_t ack[4];
			put_be16(ack, TFTP_OP_ACK);
			put_be16(ack + 2, blk);
			sendto(sfd, ack, 4, 0,
			       (const struct sockaddr *)peer, sizeof(*peer));
			expect++;
			if (dlen < blksize)
				break;
		}
	}
	free(dbuf);
	close(ffd);
	close(sfd);
}

int main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--ls") == 0)
		return qrtr_list_services();
	if (argc > 1)
		g_fw_dir = argv[1];

	g_log = fopen("/dev/kmsg", "w");
	signal(SIGCHLD, SIG_IGN);

	struct sockaddr_qrtr me[2];
	int fds[2];
	for (int i = 0; i < 2; i++) {
		fds[i] = qrtr_open_bound(&me[i]);
		if (fds[i] < 0) {
			logmsg("qrtr_open_bound(%d) failed: %s", i, strerror(errno));
			return 1;
		}
		if (qrtr_publish(fds[i], &me[i], TFTP_QRTR_SERVICE, (uint32_t)i) < 0) {
			logmsg("qrtr_publish(4096, %d) failed: %s", i, strerror(errno));
			return 1;
		}
		logmsg("published QRTR service %u instance %d on %u:%u (dir=%s)",
		       TFTP_QRTR_SERVICE, i, me[i].sq_node, me[i].sq_port, g_fw_dir);
	}

	uint8_t buf[2048];
	for (;;) {
		struct pollfd pfds[2] = {
			{ .fd = fds[0], .events = POLLIN },
			{ .fd = fds[1], .events = POLLIN },
		};
		if (poll(pfds, 2, -1) < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		for (int i = 0; i < 2; i++) {
			if (!(pfds[i].revents & POLLIN))
				continue;
			struct sockaddr_qrtr peer;
			socklen_t plen = sizeof(peer);
			ssize_t n = recvfrom(fds[i], buf, sizeof(buf), 0,
					     (struct sockaddr *)&peer, &plen);
			if (n < 2)
				continue;
			if (peer.sq_port == QRTR_PORT_CTRL)
				continue;
			uint16_t op = get_be16(buf);
			pid_t pid = fork();
			if (pid == 0) {
				close(fds[0]);
				close(fds[1]);
				if (op == TFTP_OP_RRQ)
					handle_rrq(&peer, buf, (size_t)n);
				else if (op == TFTP_OP_WRQ)
					handle_wrq(&peer, buf, (size_t)n);
				_exit(0);
			}
		}
	}
	return 0;
}

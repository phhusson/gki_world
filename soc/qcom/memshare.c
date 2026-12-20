// SPDX-License-Identifier: BSD-3-Clause
/*
 * Minimal Qualcomm DHMS / Memshare QMI-over-QRTR server (service 0x34,
 * instance 1) for serving contiguous reserved-memory buffers (such as
 * memshare_GPS, client_id=0, proc_id=0) to MPSS.
 *
 * Reads the physical address and size from the optional command-line
 * arguments <phys> <size>, or auto-discovers
 * /proc/device-tree/reserved-memory/memshare_gps@*\/reg.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/qrtr.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#define MEMSHARE_QRTR_SERVICE	0x34
#define MEMSHARE_QRTR_INSTANCE	1	/* version 1, instance 0 */

#define QMI_REQUEST		0
#define QMI_RESPONSE		2

#define QMI_MEM_ALLOC_GENERIC	0x0022
#define QMI_MEM_FREE_GENERIC	0x0023
#define QMI_MEM_QUERY_SIZE	0x0024

#define CLIENT_ID_GPS		0
#define PROC_ID_MPSS		0

static FILE *g_log;

static void logmsg(const char *fmt, ...)
{
	va_list ap;
	FILE *out = g_log ? g_log : stderr;

	fprintf(out, "memshare: ");
	va_start(ap, fmt);
	vfprintf(out, fmt, ap);
	va_end(ap);
	fputc('\n', out);
	fflush(out);
}

static uint16_t get_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get_be64(const uint8_t *p)
{
	uint64_t v = 0;

	for (int i = 0; i < 8; i++)
		v = (v << 8) | p[i];
	return v;
}

static void put_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xff);
	p[1] = (uint8_t)((v >> 8) & 0xff);
	p[2] = (uint8_t)((v >> 16) & 0xff);
	p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void put_le64(uint8_t *p, uint64_t v)
{
	put_le32(p, (uint32_t)(v & 0xffffffffu));
	put_le32(p + 4, (uint32_t)(v >> 32));
}

static int tlv_add(uint8_t *buf, int off, uint8_t type,
		   const void *data, uint16_t len)
{
	buf[off] = type;
	put_le16(buf + off + 1, len);
	memcpy(buf + off + 3, data, len);
	return off + 3 + len;
}

static int discover_dt_region(uint64_t *phys_out, uint32_t *size_out)
{
	glob_t g;

	if (glob("/proc/device-tree/reserved-memory/memshare_gps@*/reg",
		 0, NULL, &g) != 0)
		return -1;
	if (g.gl_pathc == 0) {
		globfree(&g);
		return -1;
	}

	int fd = open(g.gl_pathv[0], O_RDONLY);
	globfree(&g);
	if (fd < 0)
		return -1;

	uint8_t reg[16];
	ssize_t n = read(fd, reg, sizeof(reg));
	close(fd);
	if (n != (ssize_t)sizeof(reg))
		return -1;

	*phys_out = get_be64(reg);
	*size_out = (uint32_t)get_be64(reg + 8);
	return (*size_out > 0) ? 0 : -1;
}

int main(int argc, char **argv)
{
	uint64_t gps_phys = 0;
	uint32_t gps_size = 0;

	g_log = fopen("/dev/kmsg", "w");

	if (argc >= 3) {
		gps_phys = strtoull(argv[1], NULL, 0);
		gps_size = (uint32_t)strtoul(argv[2], NULL, 0);
	} else if (discover_dt_region(&gps_phys, &gps_size) < 0) {
		logmsg("no memshare_gps reserved-memory region found");
		return 1;
	}

	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		logmsg("socket(AF_QIPCRTR) failed: %s", strerror(errno));
		return 1;
	}

	struct sockaddr_qrtr me = { 0 };
	socklen_t len = sizeof(me);
	if (getsockname(fd, (struct sockaddr *)&me, &len) < 0) {
		logmsg("getsockname failed: %s", strerror(errno));
		return 1;
	}

	struct qrtr_ctrl_pkt pkt = { 0 };
	pkt.cmd = QRTR_TYPE_NEW_SERVER;
	pkt.server.service = MEMSHARE_QRTR_SERVICE;
	pkt.server.instance = MEMSHARE_QRTR_INSTANCE;
	pkt.server.node = me.sq_node;
	pkt.server.port = me.sq_port;

	struct sockaddr_qrtr ctrl = {
		.sq_family = AF_QIPCRTR,
		.sq_node = me.sq_node,
		.sq_port = QRTR_PORT_CTRL,
	};
	if (sendto(fd, &pkt, sizeof(pkt), 0,
		   (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
		logmsg("publish memshare failed: %s", strerror(errno));
		return 1;
	}

	logmsg("published QRTR service 0x%x instance %u (gps=0x%llx+0x%x)",
	       MEMSHARE_QRTR_SERVICE, MEMSHARE_QRTR_INSTANCE,
	       (unsigned long long)gps_phys, gps_size);

	uint8_t buf[1024], rsp[256];
	for (;;) {
		struct sockaddr_qrtr from = { 0 };
		len = sizeof(from);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0,
				     (struct sockaddr *)&from, &len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			logmsg("recvfrom failed: %s", strerror(errno));
			break;
		}
		if (from.sq_port == QRTR_PORT_CTRL || n < 7)
			continue;
		if (buf[0] != QMI_REQUEST)
			continue;

		uint16_t txn = get_le16(buf + 1);
		uint16_t msg = get_le16(buf + 3);
		uint16_t tlen = get_le16(buf + 5);
		if (7 + tlen > n)
			continue;

		int off = 7;
		const uint8_t ok[4] = { 0, 0, 0, 0 };

		if (msg == QMI_MEM_QUERY_SIZE) {
			uint32_t client_id = 0, proc_id = 0;
			for (int p = 7; p + 3 <= 7 + tlen; ) {
				uint8_t t = buf[p];
				uint16_t l = get_le16(buf + p + 1);
				p += 3;
				if (p + l > 7 + tlen)
					break;
				if (t == 0x01 && l == 4)
					client_id = get_le32(buf + p);
				else if (t == 0x10 && l == 4)
					proc_id = get_le32(buf + p);
				p += l;
			}
			uint32_t sz = (client_id == CLIENT_ID_GPS &&
				       proc_id == PROC_ID_MPSS) ? gps_size : 0;
			uint8_t tmp[4];
			put_le32(tmp, sz);
			off = tlv_add(rsp, off, 0x02, ok, 4);
			off = tlv_add(rsp, off, 0x10, tmp, 4);
			logmsg("query client=%u proc=%u -> size=0x%x",
			       client_id, proc_id, sz);
		} else if (msg == QMI_MEM_ALLOC_GENERIC) {
			uint32_t num_bytes = 0, client_id = 0;
			uint32_t proc_id = 0, seq_id = 0;
			for (int p = 7; p + 3 <= 7 + tlen; ) {
				uint8_t t = buf[p];
				uint16_t l = get_le16(buf + p + 1);
				p += 3;
				if (p + l > 7 + tlen)
					break;
				if (t == 0x01 && l == 4)
					num_bytes = get_le32(buf + p);
				else if (t == 0x02 && l == 4)
					client_id = get_le32(buf + p);
				else if (t == 0x03 && l == 4)
					proc_id = get_le32(buf + p);
				else if (t == 0x04 && l == 4)
					seq_id = get_le32(buf + p);
				p += l;
			}
			if (client_id == CLIENT_ID_GPS &&
			    proc_id == PROC_ID_MPSS &&
			    num_bytes <= gps_size) {
				uint8_t tmp[16];
				off = tlv_add(rsp, off, 0x02, ok, 4);
				put_le32(tmp, seq_id);
				off = tlv_add(rsp, off, 0x10, tmp, 4);
				/* dhms_mem_alloc_addr_info (TLV 0x11) */
				tmp[0] = 1;
				put_le64(tmp + 1, gps_phys);
				put_le32(tmp + 9, num_bytes);
				off = tlv_add(rsp, off, 0x11, tmp, 13);
				logmsg("alloc client=%u proc=%u seq=%u bytes=0x%x -> 0x%llx",
				       client_id, proc_id, seq_id, num_bytes,
				       (unsigned long long)gps_phys);
			} else {
				const uint8_t err[4] = { 1, 0, 1, 0 };
				off = tlv_add(rsp, off, 0x02, err, 4);
				logmsg("reject alloc client=%u proc=%u bytes=0x%x",
				       client_id, proc_id, num_bytes);
			}
		} else if (msg == QMI_MEM_FREE_GENERIC) {
			off = tlv_add(rsp, off, 0x02, ok, 4);
		} else {
			off = tlv_add(rsp, off, 0x02, ok, 4);
		}

		rsp[0] = QMI_RESPONSE;
		put_le16(rsp + 1, txn);
		put_le16(rsp + 3, msg);
		put_le16(rsp + 5, (uint16_t)(off - 7));
		sendto(fd, rsp, (size_t)off, 0,
		       (struct sockaddr *)&from, sizeof(from));
	}

	close(fd);
	if (g_log)
		fclose(g_log);
	return 0;
}

// SPDX-License-Identifier: BSD-3-Clause
/*
 * Minimal Qualcomm RMTFS (Remote Filesystem) QMI-over-QRTR server for serving
 * modem EFS partitions (modemst1, modemst2, fsc, fsg) out of RAM shadow
 * buffers via /dev/qcom_rmtfs_mem1 (read-only on flash).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <linux/qrtr.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif

#define RMTFS_QRTR_SERVICE	14
#define RMTFS_QRTR_INSTANCE	1	/* version 1, instance 0 */

#define QMI_REQUEST		0
#define QMI_RESPONSE		2

#define QMI_RMTFS_OPEN		1
#define QMI_RMTFS_CLOSE		2
#define QMI_RMTFS_RW_IOVEC	3
#define QMI_RMTFS_ALLOC_BUFF	4
#define QMI_RMTFS_GET_DEV_ERROR	5

#define SECTOR_SIZE		512
#define MAX_CALLERS		16

struct caller {
	int used;
	uint32_t node;
	uint8_t *buf;
	size_t len;
	char path[64];
};

static struct caller g_callers[MAX_CALLERS];
static uint8_t *g_rmem;
static uint64_t g_rmem_phys;
static size_t g_rmem_size;
static const char *g_dir;
static FILE *g_log;

static void logmsg(const char *fmt, ...)
{
	va_list ap;
	FILE *out = g_log ? g_log : stderr;

	fprintf(out, "rmtfs: ");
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

static int read_sys_hex(const char *path, uint64_t *val)
{
	char buf[64];
	int fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	*val = strtoull(buf, NULL, 0);
	return 0;
}

static int init_rmtfs_mem(void)
{
	uint64_t phys = 0, size = 0;

	if (read_sys_hex("/sys/class/rmtfs/qcom_rmtfs_mem1/phys_addr", &phys) < 0 ||
	    read_sys_hex("/sys/class/rmtfs/qcom_rmtfs_mem1/size", &size) < 0) {
		logmsg("failed to read /sys/class/rmtfs/qcom_rmtfs_mem1");
		return -1;
	}

	int fd = open("/dev/qcom_rmtfs_mem1", O_RDWR);
	if (fd < 0) {
		logmsg("open /dev/qcom_rmtfs_mem1 failed: %s", strerror(errno));
		return -1;
	}

	void *p = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED) {
		logmsg("mmap qcom_rmtfs_mem1 failed: %s", strerror(errno));
		return -1;
	}

	g_rmem = p;
	g_rmem_phys = phys;
	g_rmem_size = (size_t)size;
	logmsg("mapped rmtfs_mem phys=0x%llx size=0x%zx",
	       (unsigned long long)g_rmem_phys, g_rmem_size);
	return 0;
}

static int find_part_by_label(const char *label, char *devout, size_t devsz)
{
	glob_t gl;
	int found = -1;

	int r = glob("/sys/block/sd*/sd*/uevent", 0, NULL, &gl);
	glob("/sys/block/mmcblk*/mmcblk*p*/uevent", r == 0 ? GLOB_APPEND : 0, NULL, &gl);
	if (gl.gl_pathc == 0)
		return -1;

	for (size_t i = 0; i < gl.gl_pathc && found < 0; i++) {
		FILE *f = fopen(gl.gl_pathv[i], "r");
		char line[256], devname[64] = {0}, partname[64] = {0};

		if (!f)
			continue;
		while (fgets(line, sizeof(line), f)) {
			char *nl = strchr(line, '\n');
			if (nl) *nl = '\0';
			if (strncmp(line, "DEVNAME=", 8) == 0)
				snprintf(devname, sizeof(devname), "%s", line + 8);
			else if (strncmp(line, "PARTNAME=", 9) == 0)
				snprintf(partname, sizeof(partname), "%s", line + 9);
		}
		fclose(f);
		if (devname[0] && strcmp(partname, label) == 0) {
			snprintf(devout, devsz, "/dev/%s", devname);
			found = 0;
		}
	}
	globfree(&gl);
	return found;
}

static int load_partition_shadow(const char *qmi_path, uint8_t **out_buf, size_t *out_len)
{
	static const struct {
		const char *qmi;
		const char *file;
		const char *partlabel;
	} map[] = {
		{ "/boot/modem_fs1", "modem_fs1", "modemst1" },
		{ "/boot/modem_fs2", "modem_fs2", "modemst2" },
		{ "/boot/modem_fsc", "modem_fsc", "fsc" },
		{ "/boot/modem_fsg", "modem_fsg", "fsg" },
	};

	const char *fname = NULL;
	const char *label = NULL;
	for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		if (strcmp(qmi_path, map[i].qmi) == 0) {
			fname = map[i].file;
			label = map[i].partlabel;
			break;
		}
	}
	if (!fname)
		return -1;

	char src[256];
	if (g_dir) {
		snprintf(src, sizeof(src), "%s/%s", g_dir, fname);
	} else if (find_part_by_label(label, src, sizeof(src)) < 0) {
		logmsg("partition %s not found", label);
		return -1;
	}

	int fd = open(src, O_RDONLY);
	if (fd < 0) {
		logmsg("open %s failed: %s", src, strerror(errno));
		return -1;
	}

	off_t sz = lseek(fd, 0, SEEK_END);
	if (sz <= 0 || sz > 16 * 1024 * 1024) {
		close(fd);
		return -1;
	}
	lseek(fd, 0, SEEK_SET);

	uint8_t *buf = malloc((size_t)sz);
	if (!buf) {
		close(fd);
		return -1;
	}
	size_t got = 0;
	while (got < (size_t)sz) {
		ssize_t r = read(fd, buf + got, (size_t)sz - got);
		if (r <= 0)
			break;
		got += (size_t)r;
	}
	close(fd);

	*out_buf = buf;
	*out_len = got;
	logmsg("loaded %s from %s (%zu bytes, RAM shadow)", qmi_path, src, got);
	return 0;
}

static void send_qmi_resp(int fd, const struct sockaddr_qrtr *peer,
			  uint16_t msg_id, uint16_t txn,
			  const uint8_t *tlvs, size_t tlv_len)
{
	uint8_t buf[256];
	if (7 + tlv_len > sizeof(buf))
		return;
	buf[0] = QMI_RESPONSE;
	put_le16(buf + 1, txn);
	put_le16(buf + 3, msg_id);
	put_le16(buf + 5, (uint16_t)tlv_len);
	memcpy(buf + 7, tlvs, tlv_len);
	sendto(fd, buf, 7 + tlv_len, 0,
	       (const struct sockaddr *)peer, sizeof(*peer));
}

static size_t append_result(uint8_t *out, uint16_t res, uint16_t err)
{
	out[0] = 0x02;
	put_le16(out + 1, 4);
	put_le16(out + 3, res);
	put_le16(out + 5, err);
	return 7;
}

static const uint8_t *find_tlv(const uint8_t *p, size_t len, uint8_t tag, uint16_t *tlen)
{
	size_t off = 0;
	while (off + 3 <= len) {
		uint8_t t = p[off];
		uint16_t l = get_le16(p + off + 1);
		if (off + 3 + l > len)
			break;
		if (t == tag) {
			*tlen = l;
			return p + off + 3;
		}
		off += 3 + l;
	}
	return NULL;
}

static void handle_qmi(int fd, const struct sockaddr_qrtr *peer,
		       const uint8_t *pkt, size_t len)
{
	if (len < 7 || pkt[0] != QMI_REQUEST)
		return;

	uint16_t txn = get_le16(pkt + 1);
	uint16_t msg_id = get_le16(pkt + 3);
	uint16_t pay_len = get_le16(pkt + 5);
	if (7 + pay_len > len)
		return;
	const uint8_t *pay = pkt + 7;

	uint8_t resp[128];
	size_t rlen = 0;
	uint16_t tl = 0;

	switch (msg_id) {
	case QMI_RMTFS_OPEN: {
		const uint8_t *v = find_tlv(pay, pay_len, 0x01, &tl);
		char path[128] = {0};
		if (!v || tl == 0 || tl >= sizeof(path)) {
			rlen = append_result(resp, 1, 2);
			break;
		}
		memcpy(path, v, tl);

		int slot = -1;
		for (int i = 0; i < MAX_CALLERS; i++) {
			if (g_callers[i].used && g_callers[i].node == peer->sq_node &&
			    strcmp(g_callers[i].path, path) == 0) {
				slot = i;
				break;
			}
		}
		if (slot < 0) {
			for (int i = 0; i < MAX_CALLERS; i++) {
				if (!g_callers[i].used) {
					slot = i;
					break;
				}
			}
		}
		if (slot < 0) {
			rlen = append_result(resp, 1, 1);
			break;
		}
		if (!g_callers[slot].used) {
			if (load_partition_shadow(path, &g_callers[slot].buf,
						  &g_callers[slot].len) < 0) {
				rlen = append_result(resp, 1, 1);
				break;
			}
			g_callers[slot].used = 1;
			g_callers[slot].node = peer->sq_node;
			snprintf(g_callers[slot].path, sizeof(g_callers[slot].path), "%s", path);
		}
		rlen = append_result(resp, 0, 0);
		resp[rlen++] = 0x10;
		put_le16(resp + rlen, 4); rlen += 2;
		put_le32(resp + rlen, (uint32_t)slot); rlen += 4;
		break;
	}
	case QMI_RMTFS_CLOSE: {
		const uint8_t *v = find_tlv(pay, pay_len, 0x01, &tl);
		if (!v || tl < 4) {
			rlen = append_result(resp, 1, 2);
			break;
		}
		uint32_t cid = get_le32(v);
		if (cid < MAX_CALLERS && g_callers[cid].used) {
			free(g_callers[cid].buf);
			memset(&g_callers[cid], 0, sizeof(g_callers[cid]));
			rlen = append_result(resp, 0, 0);
		} else {
			rlen = append_result(resp, 1, 1);
		}
		break;
	}
	case QMI_RMTFS_ALLOC_BUFF: {
		rlen = append_result(resp, 0, 0);
		resp[rlen++] = 0x10;
		put_le16(resp + rlen, 8); rlen += 2;
		put_le64(resp + rlen, g_rmem_phys); rlen += 8;
		break;
	}
	case QMI_RMTFS_GET_DEV_ERROR: {
		rlen = append_result(resp, 0, 0);
		resp[rlen++] = 0x10;
		put_le16(resp + rlen, 1); rlen += 2;
		resp[rlen++] = 0;
		break;
	}
	case QMI_RMTFS_RW_IOVEC: {
		const uint8_t *vc = find_tlv(pay, pay_len, 0x01, &tl);
		if (!vc || tl < 4) { rlen = append_result(resp, 1, 2); break; }
		uint32_t cid = get_le32(vc);

		const uint8_t *vd = find_tlv(pay, pay_len, 0x02, &tl);
		if (!vd || tl < 1) { rlen = append_result(resp, 1, 2); break; }
		uint8_t is_write = vd[0];

		const uint8_t *vi = find_tlv(pay, pay_len, 0x03, &tl);
		if (!vi || tl < 1) { rlen = append_result(resp, 1, 2); break; }
		uint8_t cnt = vi[0];
		if ((size_t)tl < 1 + (size_t)cnt * 12 ||
		    cid >= MAX_CALLERS || !g_callers[cid].used) {
			rlen = append_result(resp, 1, 1);
			break;
		}

		struct caller *c = &g_callers[cid];
		int err = 0;
		for (uint8_t i = 0; i < cnt; i++) {
			const uint8_t *e = vi + 1 + (size_t)i * 12;
			uint32_t sec = get_le32(e);
			uint32_t phys = get_le32(e + 4);
			uint32_t nsec = get_le32(e + 8);
			size_t bytes = (size_t)nsec * SECTOR_SIZE;
			size_t soff = (size_t)sec * SECTOR_SIZE;

			if ((uint64_t)phys < g_rmem_phys ||
			    ((uint64_t)phys - g_rmem_phys) + bytes > g_rmem_size ||
			    soff + bytes > c->len) {
				err = 1;
				break;
			}
			size_t moff = (size_t)((uint64_t)phys - g_rmem_phys);
			if (is_write)
				memcpy(c->buf + soff, g_rmem + moff, bytes);
			else
				memcpy(g_rmem + moff, c->buf + soff, bytes);
		}
		rlen = append_result(resp, err ? 1 : 0, err ? 1 : 0);
		break;
	}
	default:
		rlen = append_result(resp, 1, 2);
		break;
	}

	send_qmi_resp(fd, peer, msg_id, txn, resp, rlen);
}

int main(int argc, char **argv)
{
	if (argc > 2 && strcmp(argv[1], "-o") == 0)
		g_dir = argv[2];

	g_log = fopen("/dev/kmsg", "w");
	if (init_rmtfs_mem() < 0)
		return 1;

	int fd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		logmsg("socket(AF_QIPCRTR) failed: %s", strerror(errno));
		return 1;
	}

	struct sockaddr_qrtr me = {0};
	socklen_t len = sizeof(me);
	getsockname(fd, (struct sockaddr *)&me, &len);

	struct sockaddr_qrtr ctrl = {
		.sq_family = AF_QIPCRTR,
		.sq_node = me.sq_node,
		.sq_port = QRTR_PORT_CTRL,
	};
	struct qrtr_ctrl_pkt pub = {0};
	pub.cmd = QRTR_TYPE_NEW_SERVER;
	pub.server.service = RMTFS_QRTR_SERVICE;
	pub.server.instance = RMTFS_QRTR_INSTANCE;
	pub.server.node = me.sq_node;
	pub.server.port = me.sq_port;
	if (sendto(fd, &pub, sizeof(pub), 0,
		   (struct sockaddr *)&ctrl, sizeof(ctrl)) < 0) {
		logmsg("publish rmtfs failed: %s", strerror(errno));
		return 1;
	}
	logmsg("published QRTR service %u instance %u", RMTFS_QRTR_SERVICE, RMTFS_QRTR_INSTANCE);

	uint8_t buf[4096];
	for (;;) {
		struct sockaddr_qrtr peer = {0};
		socklen_t plen = sizeof(peer);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0,
				     (struct sockaddr *)&peer, &plen);
		if (n <= 0)
			continue;
		if (peer.sq_port == QRTR_PORT_CTRL)
			continue;
		handle_qmi(fd, &peer, buf, (size_t)n);
	}
	return 0;
}

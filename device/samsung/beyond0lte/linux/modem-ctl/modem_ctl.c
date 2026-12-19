// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exynos9820 Shannon 5000 (s5000ap) userspace modem booter + SIPC5 FMT client
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

struct s5000ap_sec_req {
	uint32_t mode;
	uint32_t param2;
	uint32_t param3;
};

struct s5000ap_load_req {
	uint32_t cp_offset;
	uint32_t size;
	uint64_t user_ptr;
};

#define S5000AP_IOC_MAGIC	'M'
#define S5000AP_IOC_LOAD	_IOW(S5000AP_IOC_MAGIC, 1, struct s5000ap_load_req)
#define S5000AP_IOC_SEC_REQ	_IOW(S5000AP_IOC_MAGIC, 2, struct s5000ap_sec_req)
#define S5000AP_IOC_BOOT_ON	_IO(S5000AP_IOC_MAGIC, 3)
#define S5000AP_IOC_WAIT_ONLINE	_IOW(S5000AP_IOC_MAGIC, 4, uint32_t)
#define S5000AP_IOC_POWER_OFF	_IO(S5000AP_IOC_MAGIC, 5)
#define S5000AP_IOC_GET_STATE	_IOR(S5000AP_IOC_MAGIC, 6, uint32_t)

struct toc_entry {
	char name[12];
	uint32_t b_offset;
	uint32_t m_offset;
	uint32_t size;
	uint32_t crc;
	uint32_t toc_count;
} __attribute__((packed));

struct sipc_fmt_hdr {
	uint16_t len;
	uint8_t mseq;
	uint8_t aseq;
	uint8_t main_cmd;
	uint8_t sub_cmd;
	uint8_t type;
} __attribute__((packed));

#define IPC_TYPE_EXEC	0x01
#define IPC_TYPE_GET	0x02
#define IPC_TYPE_SET	0x03
#define IPC_TYPE_INDI	0x01
#define IPC_TYPE_RESP	0x02
#define IPC_TYPE_NOTI	0x03

static int load_region(int boot_fd, uint32_t cp_offset, const void *buf, uint32_t size)
{
	struct s5000ap_load_req req = {
		.cp_offset = cp_offset,
		.size = size,
		.user_ptr = (uint64_t)(uintptr_t)buf,
	};
	if (ioctl(boot_fd, S5000AP_IOC_LOAD, &req) < 0) {
		fprintf(stderr, "IOC_LOAD(off=0x%x, sz=0x%x) failed: %s\n",
			cp_offset, size, strerror(errno));
		return -1;
	}
	return 0;
}

static int load_from_fd(int boot_fd, int src_fd, uint32_t src_off,
			uint32_t cp_off, uint32_t size)
{
	uint8_t *buf = malloc(size);
	if (!buf)
		return -1;
	if (pread(src_fd, buf, size, src_off) != (ssize_t)size) {
		fprintf(stderr, "pread(off=0x%x, sz=0x%x) failed: %s\n",
			src_off, size, strerror(errno));
		free(buf);
		return -1;
	}
	int r = load_region(boot_fd, cp_off, buf, size);
	free(buf);
	return r;
}

static int boot_modem(const char *radio_dev, const char *nv_path)
{
	int boot_fd = open("/dev/umts_boot0", O_RDWR);
	if (boot_fd < 0) {
		perror("open(/dev/umts_boot0)");
		return -1;
	}

	uint32_t state = 0;
	ioctl(boot_fd, S5000AP_IOC_GET_STATE, &state);
	if (state == 2) {
		printf("Modem already ONLINE!\n");
		close(boot_fd);
		return 0;
	}

	int rfd = open(radio_dev, O_RDONLY);
	if (rfd < 0) {
		perror("open(radio)");
		close(boot_fd);
		return -1;
	}

	struct toc_entry toc[16];
	if (pread(rfd, toc, sizeof(toc), 0) != (ssize_t)sizeof(toc)) {
		perror("pread(TOC)");
		close(rfd);
		close(boot_fd);
		return -1;
	}

	uint32_t boot_sz = 0, main_sz = 0, nv_off = 0, nv_max = 0;
	for (int i = 0; i < 16 && toc[i].name[0]; i++) {
		uint32_t cp_off = (toc[i].m_offset >= 0x40000000U) ?
				  (toc[i].m_offset - 0x40000000U) : toc[i].m_offset;
		printf("TOC[%d] %-8s b_off=0x%08x m_off=0x%08x (cp+0x%08x) sz=0x%08x\n",
		       i, toc[i].name, toc[i].b_offset, toc[i].m_offset, cp_off, toc[i].size);

		if (strcmp(toc[i].name, "TOC") == 0 ||
		    strcmp(toc[i].name, "BOOT") == 0 ||
		    strcmp(toc[i].name, "MAIN") == 0 ||
		    strcmp(toc[i].name, "VSS") == 0) {
			if (load_from_fd(boot_fd, rfd, toc[i].b_offset, cp_off, toc[i].size) < 0) {
				close(rfd);
				close(boot_fd);
				return -1;
			}
			if (strcmp(toc[i].name, "BOOT") == 0)
				boot_sz = toc[i].size;
			if (strcmp(toc[i].name, "MAIN") == 0)
				main_sz = toc[i].size;
		} else if (strcmp(toc[i].name, "NV") == 0) {
			nv_off = cp_off;
			nv_max = toc[i].size;
		}
	}
	close(rfd);

	if (nv_off && nv_path) {
		int nfd = open(nv_path, O_RDONLY);
		if (nfd >= 0) {
			struct stat st;
			if (fstat(nfd, &st) == 0 && st.st_size > 0) {
				uint32_t nsz = (uint32_t)st.st_size;
				if (nsz > nv_max)
					nsz = nv_max;
				printf("Loading NV %s (%u bytes) -> cp+0x%08x\n",
				       nv_path, nsz, nv_off);
				load_from_fd(boot_fd, nfd, 0, nv_off, nsz);
			}
			close(nfd);
		} else {
			printf("Warning: NV file %s not found (%s), continuing\n",
			       nv_path, strerror(errno));
		}
	}

	struct s5000ap_sec_req sec = {
		.mode = 0,
		.param2 = boot_sz,
		.param3 = main_sz,
	};
	printf("Calling EL3 SMC CP security_req (boot=0x%x, main=0x%x)...\n",
	       boot_sz, main_sz);
	if (ioctl(boot_fd, S5000AP_IOC_SEC_REQ, &sec) < 0) {
		perror("IOC_SEC_REQ");
		close(boot_fd);
		return -1;
	}
	printf("EL3 SMC CP authentication PASSED!\n");

	if (ioctl(boot_fd, S5000AP_IOC_BOOT_ON) < 0) {
		perror("IOC_BOOT_ON");
		close(boot_fd);
		return -1;
	}
	printf("CP released, waiting for ONLINE...\n");

	uint32_t timeout_ms = 15000;
	if (ioctl(boot_fd, S5000AP_IOC_WAIT_ONLINE, &timeout_ms) < 0) {
		perror("IOC_WAIT_ONLINE");
		close(boot_fd);
		return -1;
	}
	printf("CP IS ONLINE!\n");
	close(boot_fd);
	return 0;
}

static uint8_t g_seq = 1;

static int send_fmt(int fd, uint8_t main_cmd, uint8_t sub_cmd, uint8_t type,
		    const void *data, size_t data_len)
{
	uint8_t buf[512];
	struct sipc_fmt_hdr *h = (struct sipc_fmt_hdr *)buf;
	size_t total = sizeof(*h) + data_len;
	if (total > sizeof(buf))
		return -1;
	h->len = (uint16_t)total;
	h->mseq = g_seq++;
	h->aseq = 0x00;
	h->main_cmd = main_cmd;
	h->sub_cmd = sub_cmd;
	h->type = type;
	if (data && data_len)
		memcpy(buf + sizeof(*h), data, data_len);
	ssize_t w = write(fd, buf, total);
	printf("TX FMT seq=%u cmd=0x%02x/0x%02x type=%u len=%zu -> %zd\n",
	       h->mseq, main_cmd, sub_cmd, type, total, w);
	return (w == (ssize_t)total) ? 0 : -1;
}

static void dump_fmt(const uint8_t *buf, ssize_t n)
{
	if (n < (ssize_t)sizeof(struct sipc_fmt_hdr)) {
		printf("RX FMT short (%zd bytes)\n", n);
		return;
	}
	const struct sipc_fmt_hdr *h = (const struct sipc_fmt_hdr *)buf;
	printf("RX FMT len=%u mseq=%u aseq=%u cmd=0x%02x/0x%02x type=%u:",
	       h->len, h->mseq, h->aseq, h->main_cmd, h->sub_cmd, h->type);
	size_t pay = (size_t)n - sizeof(*h);
	for (size_t i = 0; i < pay && i < 48; i++)
		printf(" %02x", buf[sizeof(*h) + i]);
	if (pay > 48)
		printf(" ...(%zu bytes)", pay);
	printf("\n");
}

static int probe_fmt(int wait_sec)
{
	int fmt_fd = open("/dev/umts_ipc0", O_RDWR);
	int rfs_fd = open("/dev/umts_rfs0", O_RDWR);
	if (fmt_fd < 0) {
		perror("open(/dev/umts_ipc0)");
		return -1;
	}

	/* 1. Power up phone (IPC_PWR_PHONE_PWR_UP = 0x01/0x01, EXEC) */
	send_fmt(fmt_fd, 0x01, 0x01, IPC_TYPE_EXEC, NULL, 0);

	/* 2. Set phone state NORMAL (IPC_PWR_PHONE_STATE = 0x01/0x04, EXEC, 0x0202) */
	uint8_t pwr_norm[2] = { 0x02, 0x02 };
	send_fmt(fmt_fd, 0x01, 0x04, IPC_TYPE_EXEC, pwr_norm, 2);

	/* 3. Query baseband version (IPC_MISC_ME_VERSION = 0x0A/0x01, GET) */
	uint8_t ver_req = 0xff;
	send_fmt(fmt_fd, 0x0A, 0x01, IPC_TYPE_GET, &ver_req, 1);

	/* 4. Query SIM PIN status (IPC_SEC_PIN_STATUS = 0x05/0x01, GET) */
	send_fmt(fmt_fd, 0x05, 0x01, IPC_TYPE_GET, NULL, 0);

	/* 5. Query IMSI (IPC_MISC_ME_IMSI = 0x0A/0x02, GET) */
	send_fmt(fmt_fd, 0x0A, 0x02, IPC_TYPE_GET, NULL, 0);

	/* 6. Query Network Registration (IPC_NET_REGIST = 0x08/0x05, GET, {0xff, 0x03}) */
	uint8_t reg_req[2] = { 0xff, 0x03 };
	send_fmt(fmt_fd, 0x08, 0x05, IPC_TYPE_GET, reg_req, 2);

	struct pollfd pfds[2] = {
		{ .fd = fmt_fd, .events = POLLIN },
		{ .fd = rfs_fd, .events = POLLIN },
	};
	uint8_t buf[2048];
	for (int t = 0; t < wait_sec * 10; t++) {
		int r = poll(pfds, rfs_fd >= 0 ? 2 : 1, 100);
		if (r <= 0)
			continue;
		if (pfds[0].revents & POLLIN) {
			ssize_t n = read(fmt_fd, buf, sizeof(buf));
			if (n > 0)
				dump_fmt(buf, n);
		}
		if (rfs_fd >= 0 && (pfds[1].revents & POLLIN)) {
			ssize_t n = read(rfs_fd, buf, sizeof(buf));
			if (n > 0) {
				printf("RX RFS %zd bytes:", n);
				for (ssize_t i = 0; i < n && i < 24; i++)
					printf(" %02x", buf[i]);
				printf("\n");
			}
		}
	}

	if (rfs_fd >= 0)
		close(rfs_fd);
	close(fmt_fd);
	return 0;
}

static void send_lte_roaming(int fmt_fd, uint8_t enable)
{
	/* IpcProtocol41Net::IpcTxSetLteRoamingEnabled (0x08/0x21, SET, 1B) */
	send_fmt(fmt_fd, 0x08, 0x21, IPC_TYPE_SET, &enable, 1);
}

static void send_lte_attach_profile(int fmt_fd, uint8_t cid, const char *apn, uint8_t proto)
{
	/* IpcProtocol41Data::IpcTxSetLteAttachProfile (0x0D/0x14, SET, 330B payload = 337B total) */
	uint8_t p[330];
	memset(p, 0, sizeof(p));
	p[0] = 1;     /* enable */
	p[1] = cid;   /* cid (1) */
	p[2] = proto; /* home protocol: 0x02=IPv4, 0x05=IPv6, 0x06=IPv4v6 */
	if (apn && apn[0])
		strncpy((char *)&p[3], apn, 100);
	p[327] = 0;     /* auth: 0=none */
	p[328] = proto; /* roaming protocol */
	printf(">>> SetLteAttachProfile cid=%u proto=0x%02x apn='%s'\n",
	       cid, proto, apn ? apn : "");
	send_fmt(fmt_fd, 0x0D, 0x14, IPC_TYPE_SET, p, sizeof(p));
}

static int handle_ip_config(const uint8_t *p, size_t plen)
{
	/* IpcProtocol41Data::IpcRxIpConfiguration / HandleIpAddr (0x0D/0x09)
	 * p[0]=cid, p[1..2]=flags (le16: bit0=ipv4, bit3=gw, bit4=mask, bit6=ipv6, bit13=mtu),
	 * p[3..6]=ipv4, p[7..10]=dns1, p[11..14]=dns2, p[15..18]=gw, p[19..22]=netmask
	 */
	if (plen < 15)
		return 0;
	uint16_t flags = (uint16_t)p[1] | ((uint16_t)p[2] << 8);
	printf(">>> IP CONFIG cid=%u flags=0x%04x ip=%u.%u.%u.%u dns1=%u.%u.%u.%u dns2=%u.%u.%u.%u\n",
	       p[0], flags,
	       p[3], p[4], p[5], p[6],
	       p[7], p[8], p[9], p[10],
	       p[11], p[12], p[13], p[14]);
	if ((flags & 0x0001) && (p[3] || p[4] || p[5] || p[6])) {
		char sh[384];
		snprintf(sh, sizeof(sh),
			 "ip addr flush dev rmnet0 2>/dev/null; "
			 "ip addr add %u.%u.%u.%u/32 dev rmnet0 && "
			 "ip link set rmnet0 up && "
			 "ip route replace default dev rmnet0",
			 p[3], p[4], p[5], p[6]);
		printf(">>> Running: %s\n", sh);
		if (system(sh) == 0) {
			if (p[7] || p[8] || p[9] || p[10]) {
				FILE *f = fopen("/etc/resolv.conf", "w");
				if (f) {
					fprintf(f, "nameserver %u.%u.%u.%u\n",
						p[7], p[8], p[9], p[10]);
					if (p[11] || p[12] || p[13] || p[14])
						fprintf(f, "nameserver %u.%u.%u.%u\n",
							p[11], p[12], p[13], p[14]);
					fclose(f);
				}
			}
			return 1;
		}
	}
	return 0;
}

static int connect_pdp(const char *apn, int wait_sec)
{
	int fmt_fd = open("/dev/umts_ipc0", O_RDWR);
	int rfs_fd = open("/dev/umts_rfs0", O_RDWR);
	if (fmt_fd < 0) {
		perror("open(/dev/umts_ipc0)");
		return -1;
	}

	/* 0. Enable LTE roaming + LTE attach profile + PS attach */
	send_lte_roaming(fmt_fd, 1);
	send_lte_attach_profile(fmt_fd, 1, apn, 0x02);
	uint8_t ps_att[3] = { 1, 0, 0 };
	send_fmt(fmt_fd, 0x0D, 0x03, IPC_TYPE_SET, ps_att, 3);
	usleep(500000);

	/* 1. Define PDP context CID 1 (IPC_GPRS_DEFINE_PDP_CONTEXT 0x0D/0x01 SET) */
	uint8_t def_pdp[127];
	memset(def_pdp, 0, sizeof(def_pdp));
	def_pdp[0] = 1;    /* enable */
	def_pdp[1] = 1;    /* cid = 1 -> rmnet0 (ch 10) */
	def_pdp[2] = 0x02; /* IPv4 */
	if (apn && apn[0])
		strncpy((char *)&def_pdp[3], apn, 123);
	send_fmt(fmt_fd, 0x0D, 0x01, IPC_TYPE_SET, def_pdp, sizeof(def_pdp));

	usleep(300000);

	/* 2. Activate PDP context CID 1 (IPC_GPRS_PDP_CONTEXT 0x0D/0x04 SET, 241B payload) */
	uint8_t act_pdp[241];
	memset(act_pdp, 0, sizeof(act_pdp));
	act_pdp[0] = 1; /* activate */
	act_pdp[1] = 1; /* cid = 1 */
	send_fmt(fmt_fd, 0x0D, 0x04, IPC_TYPE_SET, act_pdp, sizeof(act_pdp));

	/* 3. Also query IP config (0x0D/0x09 GET) after short delay */
	struct pollfd pfds[2] = {
		{ .fd = fmt_fd, .events = POLLIN },
		{ .fd = rfs_fd, .events = POLLIN },
	};
	uint8_t buf[2048];
	int got_ip = 0;

	for (int t = 0; t < wait_sec * 10; t++) {
		if (t == 20 && !got_ip) {
			uint8_t cid = 1;
			send_fmt(fmt_fd, 0x0D, 0x09, IPC_TYPE_GET, &cid, 1);
		}
		int r = poll(pfds, rfs_fd >= 0 ? 2 : 1, 100);
		if (r <= 0)
			continue;
		if (pfds[0].revents & POLLIN) {
			ssize_t n = read(fmt_fd, buf, sizeof(buf));
			if (n > 0) {
				dump_fmt(buf, n);
				if (n >= (ssize_t)sizeof(struct sipc_fmt_hdr)) {
					const struct sipc_fmt_hdr *h = (const struct sipc_fmt_hdr *)buf;
					const uint8_t *p = buf + sizeof(*h);
					size_t plen = (size_t)n - sizeof(*h);
					if (h->main_cmd == 0x0D && h->sub_cmd == 0x09) {
						if (handle_ip_config(p, plen))
							got_ip = 1;
					}
				}
			}
		}
		if (rfs_fd >= 0 && (pfds[1].revents & POLLIN)) {
			/* drain RFS */
			ssize_t nr = read(rfs_fd, buf, sizeof(buf));
			(void)nr;
		}
		if (got_ip && t > 25)
			break;
	}

	if (rfs_fd >= 0)
		close(rfs_fd);
	close(fmt_fd);
	return got_ip ? 0 : 1;
}

static int wait_registered_and_connect(const char *apn, int max_sec)
{
	int fmt_fd = open("/dev/umts_ipc0", O_RDWR);
	int rfs_fd = open("/dev/umts_rfs0", O_RDWR);
	if (fmt_fd < 0) {
		perror("open(/dev/umts_ipc0)");
		return -1;
	}

	/* 1. Power up & configure LTE roaming + initial attach APN BEFORE going NORMAL */
	send_fmt(fmt_fd, 0x01, 0x01, IPC_TYPE_EXEC, NULL, 0);
	send_lte_roaming(fmt_fd, 1);
	send_lte_attach_profile(fmt_fd, 1, apn, 0x02);
	usleep(200000);

	/* 2. Set phone state NORMAL + PS attach */
	uint8_t pwr_norm[2] = { 0x02, 0x02 };
	send_fmt(fmt_fd, 0x01, 0x04, IPC_TYPE_EXEC, pwr_norm, 2);
	uint8_t ps_att[3] = { 1, 0, 0 };
	send_fmt(fmt_fd, 0x0D, 0x03, IPC_TYPE_SET, ps_att, 3);

	/* Query baseband version */
	uint8_t ver_req = 0xff;
	send_fmt(fmt_fd, 0x0A, 0x01, IPC_TYPE_GET, &ver_req, 1);

	struct pollfd pfds[2] = {
		{ .fd = fmt_fd, .events = POLLIN },
		{ .fd = rfs_fd, .events = POLLIN },
	};
	uint8_t buf[2048];
	int registered = 0, sent_pdp = 0, got_ip = 0;
	int ticks_after_reg = 0;

	for (int t = 0; t < max_sec * 10; t++) {
		if (registered && !sent_pdp && ++ticks_after_reg >= 15) {
			/* Query IMSI now that SIM+net are ready */
			send_fmt(fmt_fd, 0x0A, 0x02, IPC_TYPE_GET, NULL, 0);

			/* Define PDP context CID 1 */
			uint8_t def_pdp[127];
			memset(def_pdp, 0, sizeof(def_pdp));
			def_pdp[0] = 1;    /* enable */
			def_pdp[1] = 1;    /* cid = 1 */
			def_pdp[2] = 0x02; /* IPv4 */
			if (apn && apn[0])
				strncpy((char *)&def_pdp[3], apn, 123);
			printf(">>> Defining PDP CID 1 APN='%s'...\n", apn ? apn : "");
			send_fmt(fmt_fd, 0x0D, 0x01, IPC_TYPE_SET, def_pdp, sizeof(def_pdp));

			usleep(300000);

			/* Activate PDP context CID 1 (241B payload = 248B total) */
			uint8_t act_pdp[241];
			memset(act_pdp, 0, sizeof(act_pdp));
			act_pdp[0] = 1; /* activate */
			act_pdp[1] = 1; /* cid = 1 */
			printf(">>> Activating PDP CID 1...\n");
			send_fmt(fmt_fd, 0x0D, 0x04, IPC_TYPE_SET, act_pdp, sizeof(act_pdp));
			sent_pdp = 1;
		}
		if (sent_pdp && !got_ip && (ticks_after_reg == 35 || ticks_after_reg == 70)) {
			uint8_t cid = 1;
			send_fmt(fmt_fd, 0x0D, 0x09, IPC_TYPE_GET, &cid, 1);
		}
		if (sent_pdp)
			ticks_after_reg++;

		int r = poll(pfds, rfs_fd >= 0 ? 2 : 1, 100);
		if (r <= 0)
			continue;
		if (pfds[0].revents & POLLIN) {
			ssize_t n = read(fmt_fd, buf, sizeof(buf));
			if (n > 0) {
				dump_fmt(buf, n);
				if (n >= (ssize_t)sizeof(struct sipc_fmt_hdr)) {
					const struct sipc_fmt_hdr *h = (const struct sipc_fmt_hdr *)buf;
					const uint8_t *p = buf + sizeof(*h);
					size_t plen = (size_t)n - sizeof(*h);

					if (h->main_cmd == 0x08 && h->sub_cmd == 0x03 && plen >= 9) {
						printf(">>> SERVING NETWORK: plmn=%.6s act=0x%02x\n",
						       (const char *)&p[3], p[2]);
						registered = 1;
					}
					if (h->main_cmd == 0x0D && h->sub_cmd == 0x09) {
						if (handle_ip_config(p, plen))
							got_ip = 1;
					}
				}
			}
		}
		if (rfs_fd >= 0 && (pfds[1].revents & POLLIN)) {
			ssize_t nr = read(rfs_fd, buf, sizeof(buf));
			(void)nr;
		}
		if (got_ip)
			break;
	}

	if (rfs_fd >= 0)
		close(rfs_fd);
	close(fmt_fd);
	return got_ip ? 0 : 1;
}

int main(int argc, char **argv)
{
	const char *cmd = (argc > 1) ? argv[1] : "boot";
	if (strcmp(cmd, "boot") == 0) {
		const char *nv = (argc > 2) ? argv[2] : "/tmp/efs/nv_data.bin";
		return boot_modem("/dev/sda16", nv);
	} else if (strcmp(cmd, "probe") == 0) {
		int sec = (argc > 2) ? atoi(argv[2]) : 8;
		return probe_fmt(sec);
	} else if (strcmp(cmd, "connect") == 0) {
		const char *apn = (argc > 2) ? argv[2] : "internet";
		int sec = (argc > 3) ? atoi(argv[3]) : 12;
		return connect_pdp(apn, sec);
	} else if (strcmp(cmd, "auto") == 0) {
		const char *apn = (argc > 2) ? argv[2] : "internet";
		if (boot_modem("/dev/sda16", "/tmp/efs/nv_data.bin") < 0)
			return 1;
		return wait_registered_and_connect(apn, 20);
	} else if (strcmp(cmd, "up") == 0) {
		const char *nv = (argc > 2) ? argv[2] : "/tmp/efs/nv_data.bin";
		if (boot_modem("/dev/sda16", nv) < 0)
			return 1;
		return probe_fmt(10);
	}
	fprintf(stderr, "Usage: %s [boot|probe|connect|auto|up] [arg]\n", argv[0]);
	return 1;
}

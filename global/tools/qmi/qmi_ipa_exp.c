#define _GNU_SOURCE
#include <linux/qrtr.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef AF_QIPCRTR
#define AF_QIPCRTR 42
#endif
#define EP_EMBEDDED 4
static uint16_t le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static void ple16(uint8_t *p, uint16_t v) { p[0] = v & 0xff; p[1] = v >> 8; }
static void ple32(uint8_t *p, uint32_t v) { p[0] = v & 0xff; p[1] = (v >> 8) & 0xff; p[2] = (v >> 16) & 0xff; p[3] = (v >> 24) & 0xff; }
static int lookup(int fd, uint32_t svc, struct sockaddr_qrtr *out) {
	struct sockaddr_qrtr me = {0}, ctrl = {0}, from = {0};
	struct qrtr_ctrl_pkt pkt = {0};
	socklen_t len = sizeof(me);
	getsockname(fd, (struct sockaddr *)&me, &len);
	ctrl.sq_family = AF_QIPCRTR; ctrl.sq_node = me.sq_node; ctrl.sq_port = QRTR_PORT_CTRL;
	pkt.cmd = QRTR_TYPE_NEW_LOOKUP; pkt.server.service = svc;
	sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl));
	for (;;) {
		struct pollfd pfd = {.fd = fd, .events = POLLIN};
		if (poll(&pfd, 1, 1500) <= 0) return -1;
		socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&from, &flen);
		if (n < (ssize_t)sizeof(pkt) || pkt.cmd != QRTR_TYPE_NEW_SERVER) continue;
		if (pkt.server.service == svc) {
			out->sq_family = AF_QIPCRTR; out->sq_node = pkt.server.node; out->sq_port = pkt.server.port;
			return 0;
		}
		if (!pkt.server.service && !pkt.server.node && !pkt.server.port) return -1;
	}
}
static int call(int fd, struct sockaddr_qrtr *dst, uint16_t txn, uint16_t mid,
		const uint8_t *tlv, uint16_t tl, int ms, const char *lbl, uint32_t *out_handle) {
	uint8_t req[256]; req[0] = 0; ple16(req + 1, txn); ple16(req + 3, mid); ple16(req + 5, tl);
	if (tl) memcpy(req + 7, tlv, tl);
	sendto(fd, req, 7 + tl, 0, (struct sockaddr *)dst, sizeof(*dst));
	uint8_t buf[2048]; struct pollfd pfd = {.fd = fd, .events = POLLIN};
	int is_wds = (strncmp(lbl, "WDS", 3) == 0);
	int is_wda = (strncmp(lbl, "WDA", 3) == 0);
	for (int i = 0; i < 12; i++) {
		if (poll(&pfd, 1, ms) <= 0) break;
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		if (n < 7) continue;
		if (buf[0] == 0x04 && le16(buf + 3) == 0) continue;
		if (buf[0] != 0x02 || le16(buf + 3) != mid) continue;
		uint16_t pl = le16(buf + 5); if (7 + pl > n) pl = (uint16_t)(n - 7);
		const uint8_t *pay = buf + 7; int o = 0; uint16_t res = 0xffff;
		printf("[%s] ", lbl);
		while (o + 3 <= pl) {
			uint8_t t = pay[o]; uint16_t l = le16(pay + o + 1); if (o + 3 + l > pl) break;
			const uint8_t *v = pay + o + 3;
			if (t == 0x02 && l >= 4) { res = le16(v); printf("res=%u err=%u ", res, le16(v + 2)); }
			else if (is_wda && t == 0x11 && l == 4) printf("link=%u ", le32(v));
			else if (is_wda && t == 0x12 && l == 4) printf("ul_agg=%u ", le32(v));
			else if (is_wda && t == 0x13 && l == 4) printf("dl_agg=%u ", le32(v));
			else if (is_wda && t == 0x15 && l == 4) printf("dl_dgram=%u ", le32(v));
			else if (is_wda && t == 0x16 && l == 4) printf("dl_size=%u ", le32(v));
			else if (is_wda && t == 0x17 && l == 4) printf("ul_dgram=%u ", le32(v));
			else if (is_wda && t == 0x18 && l == 4) printf("ul_size=%u ", le32(v));
			else if (is_wda && t == 0x1a && l == 4) printf("dl_pad=%u ", le32(v));
			else if (is_wda && t == 0x1b && l == 1) printf("fc=%u ", v[0]);
			else if (is_wds && mid == 0x0020 && t == 0x01 && l == 4) {
				if (out_handle) *out_handle = le32(v);
				printf("handle=0x%08x ", le32(v));
			} else if (is_wds && mid == 0x002d && t == 0x1e && l == 4) printf("ip=%u.%u.%u.%u ", v[3], v[2], v[1], v[0]);
			else if (is_wds && mid == 0x002d && t == 0x20 && l == 4) printf("gw=%u.%u.%u.%u ", v[3], v[2], v[1], v[0]);
			else if (is_wds && mid == 0x002d && t == 0x21 && l == 4) printf("mask=%u.%u.%u.%u ", v[3], v[2], v[1], v[0]);
			else if (is_wds && mid == 0x002d && t == 0x15 && l == 4) printf("dns1=%u.%u.%u.%u ", v[3], v[2], v[1], v[0]);
			else if (is_wds && mid == 0x002d && t == 0x16 && l == 4) printf("dns2=%u.%u.%u.%u ", v[3], v[2], v[1], v[0]);
			else if (is_wds && mid == 0x002d && t == 0x29 && l == 4) printf("mtu=%u ", le32(v));
			else if (is_wds && mid == 0x0020 && t == 0x10 && l >= 2) printf("end_reason=%u ", le16(v));
			else if (is_wds && mid == 0x0020 && t == 0x11 && l >= 4) printf("vt=%u vr=%u ", le16(v), le16(v + 2));
			else if (is_wds && mid == 0x0024 && t == 0x10 && l == 4) printf("tx_ok=%u ", le32(v));
			else if (is_wds && mid == 0x0024 && t == 0x11 && l == 4) printf("rx_ok=%u ", le32(v));
			else if (is_wds && mid == 0x0024 && t == 0x12 && l == 4) printf("tx_err=%u ", le32(v));
			else if (is_wds && mid == 0x0024 && t == 0x13 && l == 4) printf("rx_err=%u ", le32(v));
			else if (is_wds && mid == 0x0024 && t == 0x14 && l == 4) printf("tx_of=%u ", le32(v));
			else if (is_wds && mid == 0x0024 && t == 0x15 && l == 4) printf("rx_of=%u ", le32(v));
			else if (is_wds && mid == 0x0024 && t == 0x19 && l == 8) printf("tx_bytes=%u ", le32(v));
			else if (is_wds && mid == 0x0024 && t == 0x1a && l == 8) printf("rx_bytes=%u ", le32(v));
			else { printf("t=0x%02x(%u):", t, l); for (int k = 0; k < l && k < 8; k++) printf("%02x", v[k]); printf(" "); }
			o += 3 + l;
		}
		printf("\n");
		return res == 0 ? 0 : -1;
	}
	printf("[%s] timeout\n", lbl);
	return -1;
}
int main(int argc, char **argv) {
	const char *apn = argc > 1 ? argv[1] : "plus";
	uint32_t rx = argc > 2 ? (uint32_t)atoi(argv[2]) : 3;
	uint32_t tx = argc > 3 ? (uint32_t)atoi(argv[3]) : 16;
	uint32_t ul_agg = argc > 4 ? (uint32_t)atoi(argv[4]) : 5;
	uint32_t dl_agg = argc > 5 ? (uint32_t)atoi(argv[5]) : 5;
	int hold_s = argc > 6 ? atoi(argv[6]) : 0;
	uint8_t flow_ctrl = argc > 7 ? (uint8_t)atoi(argv[7]) : 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("=== apn=%s ep=%u iface=1 rx=%u tx=%u ul=%u dl=%u fc=%u ===\n",
	       apn, EP_EMBEDDED, rx, tx, ul_agg, dl_agg, flow_ctrl);

	/* Open DPM port (no unconditional DPM_CLOSE beforehand to avoid ds_rmnet_meta_sm assert) */
	int dfd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr ddst = {0};
	if (lookup(dfd, 0x2f, &ddst) == 0) {
		uint8_t tlv[32]; int o = 0;
		tlv[o++] = 0x11; ple16(tlv + o, 1 + 16); o += 2; tlv[o++] = 1;
		ple32(tlv + o, EP_EMBEDDED); o += 4; ple32(tlv + o, 1); o += 4;
		ple32(tlv + o, rx); o += 4; ple32(tlv + o, tx); o += 4;
		call(dfd, &ddst, 1, 0x0020, tlv, o, 2000, "DPM_OPEN", NULL);
	}
	close(dfd);

	int afd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr adst = {0};
	if (lookup(afd, 0x1a, &adst) == 0) {
		uint8_t ep_tlv[11];
		ep_tlv[0] = 0x10; ple16(ep_tlv + 1, 8);
		ple32(ep_tlv + 3, EP_EMBEDDED); ple32(ep_tlv + 7, 1);
		call(afd, &adst, 1, 0x0021, ep_tlv, sizeof(ep_tlv), 2000, "WDA_GET", NULL);

		uint8_t tlv[128]; int o = 0;
		tlv[o++] = 0x10; ple16(tlv + o, 1); o += 2; tlv[o++] = 0; /* qos_format = no */
		tlv[o++] = 0x11; ple16(tlv + o, 4); o += 2; ple32(tlv + o, 2); o += 4; /* raw-ip */
		tlv[o++] = 0x12; ple16(tlv + o, 4); o += 2; ple32(tlv + o, ul_agg); o += 4;
		tlv[o++] = 0x13; ple16(tlv + o, 4); o += 2; ple32(tlv + o, dl_agg); o += 4;
		if (dl_agg) {
			tlv[o++] = 0x15; ple16(tlv + o, 4); o += 2; ple32(tlv + o, 32); o += 4; /* dl_max_dgrams */
			tlv[o++] = 0x16; ple16(tlv + o, 4); o += 2; ple32(tlv + o, 8192); o += 4; /* dl_max_size */
		}
		tlv[o++] = 0x17; ple16(tlv + o, 8); o += 2;
		ple32(tlv + o, EP_EMBEDDED); o += 4; ple32(tlv + o, 1); o += 4;
		tlv[o++] = 0x19; ple16(tlv + o, 4); o += 2; ple32(tlv + o, 0); o += 4; /* dl_minimum_padding = 0 */
		tlv[o++] = 0x1a; ple16(tlv + o, 1); o += 2; tlv[o++] = flow_ctrl; /* flow_control */
		if (ul_agg) {
			tlv[o++] = 0x1b; ple16(tlv + o, 4); o += 2; ple32(tlv + o, 32); o += 4; /* ul_max_dgrams */
			tlv[o++] = 0x1c; ple16(tlv + o, 4); o += 2; ple32(tlv + o, 8192); o += 4; /* ul_max_size */
		}
		call(afd, &adst, 2, 0x0020, tlv, o, 2000, "WDA_SET", NULL);
	}
	close(afd);

	int wfd = socket(AF_QIPCRTR, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr wdst = {0};
	int rc = 1;
	uint32_t handle = 0;
	if (lookup(wfd, 0x01, &wdst) == 0) {
		uint8_t b[15]; int o = 0;
		b[o++] = 0x10; ple16(b + o, 8); o += 2;
		ple32(b + o, EP_EMBEDDED); o += 4; ple32(b + o, 1); o += 4;
		b[o++] = 0x11; ple16(b + o, 1); o += 2; b[o++] = 1;
		call(wfd, &wdst, 1, 0x00a2, b, o, 2000, "WDS_BIND", NULL);
		uint8_t f[4] = {0x01, 0x01, 0x00, 4};
		call(wfd, &wdst, 2, 0x004d, f, 4, 2000, "WDS_FAM_V4", NULL);
		size_t al = strlen(apn); uint8_t st[128]; o = 0;
		st[o++] = 0x14; ple16(st + o, (uint16_t)al); o += 2; memcpy(st + o, apn, al); o += al;
		st[o++] = 0x19; ple16(st + o, 1); o += 2; st[o++] = 4;
		if (call(wfd, &wdst, 3, 0x0020, st, o, 30000, "WDS_START", &handle) == 0) {
			uint8_t r[7] = {0x10, 0x04, 0x00, 0x10, 0x23, 0x00, 0x00};
			call(wfd, &wdst, 4, 0x002d, r, 7, 3000, "WDS_SETTINGS", NULL);
			rc = 0;
			if (hold_s > 0) {
				uint8_t sm[7] = {0x01, 0x04, 0x00, 0xff, 0x03, 0x00, 0x00};
				printf("=== HOLDING %ds (polling WDS stats every 5s) ===\n", hold_s);
				for (int el = 0; el < hold_s; el += 5) {
					call(wfd, &wdst, (uint16_t)(10 + el), 0x0024, sm, 7, 2000, "WDS_STATS", NULL);
					sleep(5);
				}
				call(wfd, &wdst, 998, 0x0024, sm, 7, 2000, "WDS_STATS_FINAL", NULL);
				call(wfd, &wdst, 999, 0x0022, NULL, 0, 2000, "WDS_PKT_STATUS", NULL);
			}
			if (handle) {
				uint8_t sp[7]; sp[0] = 0x01; ple16(sp + 1, 4); ple32(sp + 3, handle);
				call(wfd, &wdst, 1000, 0x0021, sp, 7, 2000, "WDS_STOP", NULL);
			}
		}
	}
	close(wfd);
	return rc;
}

#define _GNU_SOURCE
#include <errno.h>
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
static uint16_t get_le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t get_le32(const uint8_t *p) { return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
static void put_le16(uint8_t *p, uint16_t v) { p[0]=v&0xff; p[1]=v>>8; }
static void put_le32(uint8_t *p, uint32_t v) { p[0]=v&0xff; p[1]=(v>>8)&0xff; p[2]=(v>>16)&0xff; p[3]=(v>>24)&0xff; }
static int lookup(int fd, uint32_t svc, struct sockaddr_qrtr *out) {
	struct sockaddr_qrtr me={0}, ctrl={0}, from={0}; struct qrtr_ctrl_pkt pkt={0}; socklen_t len=sizeof(me);
	getsockname(fd, (struct sockaddr *)&me, &len);
	ctrl.sq_family=AF_QIPCRTR; ctrl.sq_node=me.sq_node; ctrl.sq_port=QRTR_PORT_CTRL;
	pkt.cmd=QRTR_TYPE_NEW_LOOKUP; pkt.server.service=svc;
	sendto(fd, &pkt, sizeof(pkt), 0, (struct sockaddr *)&ctrl, sizeof(ctrl));
	for (;;) {
		struct pollfd pfd={.fd=fd,.events=POLLIN}; if (poll(&pfd,1,1500)<=0) return -1;
		socklen_t flen=sizeof(from); ssize_t n=recvfrom(fd,&pkt,sizeof(pkt),0,(struct sockaddr *)&from,&flen);
		if (n<(ssize_t)sizeof(pkt)||pkt.cmd!=QRTR_TYPE_NEW_SERVER) continue;
		if (pkt.server.service==svc) { out->sq_family=AF_QIPCRTR; out->sq_node=pkt.server.node; out->sq_port=pkt.server.port; return 0; }
		if (!pkt.server.service&&!pkt.server.node&&!pkt.server.port) return -1;
	}
}
static int call(int fd, struct sockaddr_qrtr *dst, uint16_t txn, uint16_t mid, const uint8_t *tlv, uint16_t tl, int ms, const char *lbl) {
	uint8_t req[256]; req[0]=0; put_le16(req+1,txn); put_le16(req+3,mid); put_le16(req+5,tl);
	if (tl) memcpy(req+7,tlv,tl);
	sendto(fd, req, 7+tl, 0, (struct sockaddr *)dst, sizeof(*dst));
	uint8_t buf[2048]; struct pollfd pfd={.fd=fd,.events=POLLIN};
	for (int i=0;i<10;i++) {
		if (poll(&pfd,1,ms)<=0) break;
		struct sockaddr_qrtr from={0}; socklen_t flen=sizeof(from);
		ssize_t n=recvfrom(fd,buf,sizeof(buf),0,(struct sockaddr *)&from,&flen);
		if (n<7) continue;
		if (buf[0]!=0x02||get_le16(buf+3)!=mid) {
			if (buf[0]==0x04 && get_le16(buf+3)==0) continue;
			printf("  [ind type=0x%02x mid=0x%04x len=%u]\n", buf[0], get_le16(buf+3), get_le16(buf+5));
			continue;
		}
		uint16_t pl=get_le16(buf+5); if (7+pl>n) pl=(uint16_t)(n-7);
		const uint8_t *pay=buf+7; size_t off=0; uint16_t res=0xffff;
		printf("[%s] ", lbl);
		while (off+3<=pl) {
			uint8_t t=pay[off]; uint16_t l=get_le16(pay+off+1); if (off+3+l>pl) break;
			const uint8_t *v=pay+off+3;
			if (t==0x02&&l>=4) { res=get_le16(v); printf("res=%u err=%u ", res, get_le16(v+2)); }
			else if (mid==0x002d&&t==0x1e&&l==4) printf("ip=%u.%u.%u.%u ", v[3],v[2],v[1],v[0]);
			else if (mid==0x002d&&t==0x20&&l==4) printf("gw=%u.%u.%u.%u ", v[3],v[2],v[1],v[0]);
			else if (mid==0x002d&&t==0x21&&l==4) printf("mask=%u.%u.%u.%u ", v[3],v[2],v[1],v[0]);
			else if (mid==0x002d&&t==0x15&&l==4) printf("dns1=%u.%u.%u.%u ", v[3],v[2],v[1],v[0]);
			else if (mid==0x002d&&t==0x16&&l==4) printf("dns2=%u.%u.%u.%u ", v[3],v[2],v[1],v[0]);
			else if (mid==0x002d&&t==0x29&&l==4) printf("mtu=%u ", get_le32(v));
			else { printf("t=0x%02x(%u):",t,l); for (int k=0;k<l&&k<16;k++) printf("%02x",v[k]); printf(" "); }
			off+=3+l;
		}
		printf("\n"); return res==0?0:-1;
	}
	printf("[%s] timeout\n", lbl); return -1;
}
int main(int argc, char **argv) {
	const char *apn = argc>1 ? argv[1] : "plus";
	setvbuf(stdout, NULL, _IONBF, 0);
	int fd = socket(AF_QIPCRTR, SOCK_DGRAM|SOCK_CLOEXEC, 0);
	struct sockaddr_qrtr dst={0};
	if (lookup(fd, 0x01, &dst)<0) { printf("no WDS\n"); return 1; }
	uint16_t txn=1;
	/* Bind ep=5 iface=1 mux=1 */
	uint8_t b[16]={0x10,0x08,0x00, 5,0,0,0, 1,0,0,0, 0x11,0x01,0x00, 1};
	call(fd, &dst, txn++, 0x00a2, b, 15, 2000, "BIND");
	/* Modify 3GPP profile 1 APN */
	uint8_t m[64]; int o=0;
	m[o++]=0x01; put_le16(m+o,2); o+=2; m[o++]=0; m[o++]=1;
	size_t al=strlen(apn);
	m[o++]=0x14; put_le16(m+o,(uint16_t)al); o+=2; memcpy(m+o,apn,al); o+=al;
	m[o++]=0x11; put_le16(m+o,1); o+=2; m[o++]=0; /* PDP_TYPE = IPv4 */
	call(fd, &dst, txn++, 0x0028, m, o, 3000, "MOD_PROF_1");
	/* Check profile 1 */
	uint8_t p1[5]={0x01,0x02,0x00,0x00,0x01};
	call(fd, &dst, txn++, 0x002b, p1, 5, 2000, "GET_PROF_1");
	/* Start with profile 1 (NO TLV 0x19) */
	uint8_t st[4]={0x31,0x01,0x00,0x01};
	if (call(fd, &dst, txn++, 0x0020, st, 4, 25000, "WDS_START_P1")==0) {
		uint8_t r[7]={0x10,0x04,0x00,0x10,0x23,0x00,0x00};
		call(fd, &dst, txn++, 0x002d, r, 7, 3000, "WDS_SETTINGS");
	}
	/* Also check status */
	call(fd, &dst, txn++, 0x0022, NULL, 0, 2000, "WDS_PKT_STATUS");
	close(fd); return 0;
}

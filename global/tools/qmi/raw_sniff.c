#define _GNU_SOURCE
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *ifname = argc > 1 ? argv[1] : "rmnet_ipa0";
	int max_pkts = argc > 2 ? atoi(argv[2]) : 10;
	int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (fd < 0) { perror("socket"); return 1; }
	struct sockaddr_ll sll = {0};
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_ALL);
	sll.sll_ifindex = if_nametoindex(ifname);
	if (!sll.sll_ifindex) { fprintf(stderr, "no if %s\n", ifname); return 1; }
	if (bind(fd, (struct sockaddr *)&sll, sizeof(sll)) < 0) { perror("bind"); return 1; }
	setvbuf(stdout, NULL, _IONBF, 0);
	printf("sniffing %s (idx=%d) for %d pkts...\n", ifname, sll.sll_ifindex, max_pkts);
	uint8_t buf[2048];
	for (int i = 0; i < max_pkts; i++) {
		struct sockaddr_ll from = {0};
		socklen_t flen = sizeof(from);
		ssize_t n = recvfrom(fd, buf, sizeof(buf), 0, (struct sockaddr *)&from, &flen);
		if (n <= 0) break;
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		printf("[%ld.%03ld] [pkt %d] dir=%s proto=0x%04x len=%zd: ",
		       ts.tv_sec, ts.tv_nsec / 1000000, i,
		       from.sll_pkttype == PACKET_OUTGOING ? "TX" : "RX",
		       ntohs(from.sll_protocol), n);
		for (ssize_t k = 0; k < n && k < 64; k++) printf("%02x", buf[k]);
		printf("\n");
	}
	return 0;
}

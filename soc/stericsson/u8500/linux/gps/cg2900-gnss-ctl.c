/* Standalone ST-Ericsson CG2900 GNSS raw correlator control & readout tool.
 *
 * Talks to /dev/cg2900_gnss (H:4 channel 0x09 exposed by btcg2900.ko),
 * uploads the ROM 748 (G6_20_C1) patch, decodes live GloNav STE-U 6-bit
 * frames ({R} DBTT, {H} RHHC correlators, {M} RMCH measurements, {F} SFCH
 * subframes, {T} trailer, #INFO telemetry), and supports steering PRN enable
 * masks via {E...} (SIND) as well as raw #COMD / {D...} commands.
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define BTPROTO_HCI 1
#define HCIDEVUP    _IOW('H', 201, int)

static uint64_t now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static int hci_up(void)
{
	int s = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
	if (s < 0) return -1;
	int rc = ioctl(s, HCIDEVUP, 0);
	close(s);
	return (rc == 0 || errno == EALREADY) ? 0 : -1;
}

static int send_gnss(int fd, uint8_t opcode, const uint8_t *data, size_t len)
{
	uint8_t pkt[1030];
	if (len > 1024) return -1;
	pkt[0] = opcode;
	pkt[1] = (uint8_t)(len & 0xff);
	pkt[2] = (uint8_t)((len >> 8) & 0xff);
	if (len) memcpy(pkt + 3, data, len);
	return (int)write(fd, pkt, 3 + len);
}

static int wait_ack(int fd, int timeout_ms)
{
	uint64_t end = now_ms() + (uint64_t)timeout_ms;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	uint8_t buf[2048];
	while (now_ms() < end) {
		int w = (int)(end - now_ms());
		if (w <= 0 || poll(&pfd, 1, w) <= 0) break;
		int n = (int)read(fd, buf, sizeof(buf));
		if (n <= 0) break;
		if (n >= 3 && buf[0] == 0x03)
			return n > 3 ? buf[3] : 0;
	}
	return -1;
}

static int dec6(const char *s, size_t slen, uint8_t *out, size_t max_out)
{
	uint32_t bits = 0;
	int nbits = 0, nout = 0;
	for (size_t i = 0; i < slen; i++) {
		uint32_t v = (uint32_t)(s[i] - 0x30) & 0x3fu;
		bits = (bits << 6) | v;
		nbits += 6;
		while (nbits >= 8 && (size_t)nout < max_out) {
			nbits -= 8;
			out[nout++] = (uint8_t)((bits >> nbits) & 0xffu);
		}
	}
	return nout;
}

static int enc6(const uint8_t *in, size_t len, char *out)
{
	/* Pad input to multiple of 3 bytes for clean 6-bit framing */
	uint8_t tmp[256];
	size_t plen = len;
	memcpy(tmp, in, len);
	while (plen % 3 != 0) tmp[plen++] = 0;

	int o = 0;
	for (size_t i = 0; i < plen; i += 3) {
		uint32_t v = ((uint32_t)tmp[i] << 16) |
			     ((uint32_t)tmp[i + 1] << 8) |
			     (uint32_t)tmp[i + 2];
		out[o++] = (char)(0x30 + ((v >> 18) & 0x3f));
		out[o++] = (char)(0x30 + ((v >> 12) & 0x3f));
		out[o++] = (char)(0x30 + ((v >> 6) & 0x3f));
		out[o++] = (char)(0x30 + (v & 0x3f));
	}
	out[o] = '\0';
	return o;
}

static uint8_t sum8(const char *s, size_t len)
{
	uint8_t sum = 0;
	for (size_t i = 0; i < len; i++)
		sum += (uint8_t)s[i];
	return sum;
}

static int send_dbaa_a(int fd, uint32_t ttick, uint8_t num_gps)
{
	/* {A...} (GPS_ME_enc_DBAA_U header): 30 bytes (multiple of 3) */
	uint8_t raw[30];
	memset(raw, 0, sizeof(raw));
	raw[0] = (uint8_t)(ttick >> 24);
	raw[1] = (uint8_t)(ttick >> 16);
	raw[2] = (uint8_t)(ttick >> 8);
	raw[3] = (uint8_t)ttick;
	raw[20] = num_gps; /* num GPS AA entries */
	raw[22] = num_gps; /* total num visible entries (GPS + SBAS) */
	char b6[64], body[72], msg[80];
	enc6(raw, sizeof(raw), b6);
	int blen = snprintf(body, sizeof(body), "A%s", b6);
	int mlen = snprintf(msg, sizeof(msg), "{%s}%02X\r\n", body, sum8(body, (size_t)blen));
	printf("TX DBAA {A} ttick=%u ngps=%u\n", ttick, num_gps);
	send_gnss(fd, 0x01, (const uint8_t *)msg, (size_t)mlen);
	return wait_ack(fd, 500);
}

static int send_aasv_v(int fd, uint8_t prn, int32_t doppler, uint16_t code_chips,
		       uint16_t dopp_unc, uint16_t code_win)
{
	/* {V...} (GPS_ME_enc_DBAA_U per-SV): 24 bytes (multiple of 3) */
	uint8_t raw[24];
	memset(raw, 0, sizeof(raw));
	raw[0] = prn;
	raw[1] = 0x10; /* assisted/valid */
	raw[4] = (uint8_t)((doppler >> 16) & 0xff);
	raw[5] = (uint8_t)((doppler >> 8) & 0xff);
	raw[6] = (uint8_t)(doppler & 0xff);
	raw[9] = (uint8_t)(code_chips >> 8);
	raw[10] = (uint8_t)(code_chips & 0xff);
	raw[12] = (uint8_t)(dopp_unc >> 8);
	raw[13] = (uint8_t)(dopp_unc & 0xff);
	raw[14] = (uint8_t)(code_win >> 8);
	raw[15] = (uint8_t)(code_win & 0xff);
	char b6[64], body[72], msg[80];
	enc6(raw, sizeof(raw), b6);
	int blen = snprintf(body, sizeof(body), "V%s", b6);
	int mlen = snprintf(msg, sizeof(msg), "{%s}%02X\r\n", body, sum8(body, (size_t)blen));
	printf("TX AASV {V} prn=%u dopp=%d chips=%u dunc=%u cwin=%u\n",
	       prn, doppler, code_chips, dopp_unc, code_win);
	send_gnss(fd, 0x01, (const uint8_t *)msg, (size_t)mlen);
	return wait_ack(fd, 500);
}

static int send_next(int fd, uint32_t ttick, uint32_t next_ttick)
{
	/* {N...} (GPS_ME_enc_NEXT): u32 BE ttick, u32 BE next_ttick, padded to 9 B */
	uint8_t raw[9] = {
		(uint8_t)(ttick >> 24), (uint8_t)(ttick >> 16),
		(uint8_t)(ttick >> 8),  (uint8_t)ttick,
		(uint8_t)(next_ttick >> 24), (uint8_t)(next_ttick >> 16),
		(uint8_t)(next_ttick >> 8),  (uint8_t)next_ttick,
		0
	};
	char b6[32], body[40], msg[48];
	enc6(raw, sizeof(raw), b6);
	int blen = snprintf(body, sizeof(body), "N%s", b6);
	int mlen = snprintf(msg, sizeof(msg), "{%s}%02X\r\n", body, sum8(body, (size_t)blen));
	return send_gnss(fd, 0x01, (const uint8_t *)msg, (size_t)mlen);
}

static int send_sind_mask(int fd, uint32_t prn_mask)
{
	/* {E...} (GPS_ME_enc_SIND_U): 3 bytes per enabled PRN: [0xff, prn, 0x80] */
	uint8_t raw[128];
	size_t rlen = 0;
	for (int prn = 1; prn <= 32; prn++) {
		if (prn_mask & (1u << (prn - 1))) {
			raw[rlen++] = 0xff;
			raw[rlen++] = (uint8_t)prn;
			raw[rlen++] = 0x80;
		}
	}
	char b6[256];
	enc6(raw, rlen, b6);
	char msg[300];
	char body[280];
	int blen = snprintf(body, sizeof(body), "E%s", b6);
	int mlen = snprintf(msg, sizeof(msg), "{%s}%02X\r\n", body, sum8(body, (size_t)blen));
	printf("TX SIND (mask=0x%08x, %zu PRNs): %.*s\n", prn_mask, rlen / 3, mlen - 2, msg);
	send_gnss(fd, 0x01, (const uint8_t *)msg, (size_t)mlen);
	int ack = wait_ack(fd, 500);
	printf("  ACK=%d\n", ack);
	return ack;
}

static int send_comd(int fd, const char *body)
{
	char tmp[240], line[256];
	int tlen = snprintf(tmp, sizeof(tmp), "%s ", body);
	int n = snprintf(line, sizeof(line), "#%s&%02X\r\n", tmp, sum8(tmp, (size_t)tlen));
	printf("TX COMD: %.*s\n", n - 2, line);
	send_gnss(fd, 0x01, (const uint8_t *)line, (size_t)n);
	return wait_ack(fd, 500);
}

static int decode_line(const char *line, int len, int show_idle, uint32_t *out_ttick)
{
	if (out_ttick) *out_ttick = 0;
	if (len >= 5 && strncmp(line, "#INFO", 5) == 0) {
		printf("INFO: %.*s\n", len, line);
		return 0;
	}
	if (len >= 5 && strncmp(line, "#TRES", 5) == 0) {
		printf("TRES: %.*s\n", len, line);
		return 0;
	}
	const char *start = memchr(line, '{', (size_t)len);
	if (!start) return 0;
	len -= (int)(start - line);
	line = start;
	if (len < 5) return 0;
	const char *end = memchr(line, '}', (size_t)len);
	if (!end || (end - line) + 3 > len) return 0;
	char tag = line[1];
	const char *pay = line + 2;
	size_t plen = (size_t)(end - pay);
	uint8_t want = (uint8_t)strtoul(end + 1, NULL, 16);
	uint8_t got = sum8(line + 1, (size_t)(end - (line + 1)));
	if (got != want) {
		printf("CSERR %c got=%02X want=%02X\n", tag, got, want);
		return 0;
	}
	uint8_t raw[64];
	int rlen = dec6(pay, plen, raw, sizeof(raw));

	if (tag == 'R' && rlen >= 20) {
		uint32_t tt = ((uint32_t)raw[1] << 24) | ((uint32_t)raw[2] << 16) |
			      ((uint32_t)raw[3] << 8) | raw[4];
		printf("EPOCH {R} st=0x%02x ttick=%u raw=%02x%02x%02x%02x...\n",
		       raw[0], tt, raw[5], raw[6], raw[7], raw[8]);
	} else if (tag == 'T' && rlen >= 18) {
		uint32_t tt = ((uint32_t)raw[0] << 24) | ((uint32_t)raw[1] << 16) |
			      ((uint32_t)raw[2] << 8) | raw[3];
		uint16_t rom = (uint16_t)(((uint16_t)raw[14] << 8) | raw[15]);
		printf("TRAIL {T} ttick=%u rom=%u (0x%04x)\n", tt, rom, rom);
		if (out_ttick) *out_ttick = tt;
		return 1;
	} else if (tag == 'H' && rlen >= 12) {
		uint8_t chan = raw[0], sv = raw[1], snr = raw[2], jnr = raw[3];
		uint8_t bsync = raw[4], fl2 = raw[5];
		uint16_t info = (uint16_t)((raw[6] << 8) | raw[7]);
		uint16_t chi = (uint16_t)((raw[8] << 8) | raw[9]);
		uint16_t chips = (uint16_t)((raw[10] << 8) | raw[11]);
		if (sv != 0 || show_idle)
			printf("  RHHC ch=%2u sv=%2u snr=%2u jnr=%2u bs=%02x f2=%02x info=%04x chi=%04x chips=%4u\n",
			       chan, sv, snr, jnr, bsync, fl2, info, chi, chips);
	} else if (tag == 'M' && rlen >= 28) {
		uint8_t chan = raw[0], sv = raw[1], snr = raw[2], jnr = raw[3];
		int32_t dopp = ((int32_t)raw[8] << 16) | ((int32_t)raw[9] << 8) | raw[10];
		if (dopp & 0x800000) dopp |= ~0xffffff;
		uint16_t cms = (uint16_t)((raw[22] << 8) | raw[23]);
		uint16_t chips = (uint16_t)((raw[24] << 8) | raw[25]);
		uint16_t cfrac = (uint16_t)((raw[26] << 8) | raw[27]);
		printf("  RMCH ch=%2u sv=%2u snr=%2u jnr=%2u dopp=%d ms=%u chips=%u frac=%u\n",
		       chan, sv, snr, jnr, dopp, cms, chips, cfrac);
	} else if (tag == 'F' && rlen >= 4) {
		printf("  SFCH ch=%2u valid=%u b2=%02x b3=%02x raw=", raw[0], raw[1], raw[2], raw[3]);
		for (int i = 4; i < rlen; i++) printf("%02x", raw[i]);
		putchar('\n');
	}
	return 0;
}

static void stream_read(int fd, int duration_ms, int show_idle, int send_next_en)
{
	uint64_t end = now_ms() + (uint64_t)duration_ms;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	uint8_t buf[2048];
	char line[1024];
	int llen = 0;

	while (now_ms() < end) {
		int w = (int)(end - now_ms());
		if (w <= 0 || poll(&pfd, 1, w) <= 0) break;
		int n = (int)read(fd, buf, sizeof(buf));
		if (n <= 3 || buf[0] != 0x02) continue;
		for (int i = 3; i < n; i++) {
			char c = (char)buf[i];
			if (c == '\r' || c == '\n') {
				if (llen > 0) {
					uint32_t tt = 0;
					line[llen] = '\0';
					if (decode_line(line, llen, show_idle, &tt) && send_next_en && tt > 0)
						send_next(fd, tt, 1000u);
					llen = 0;
				}
			} else if (llen < (int)sizeof(line) - 1) {
				line[llen++] = c;
			}
		}
	}
}

int main(int argc, char **argv)
{
	const char *patch = argc > 1 ? argv[1] : "/tmp/rom748_cg2900.patch";
	int listen_ms = argc > 2 ? atoi(argv[2]) : 6000;
	uint32_t mask = argc > 3 ? (uint32_t)strtoul(argv[3], NULL, 0) : 0;
	int show_idle = argc > 4 ? atoi(argv[4]) : 0;
	int auto_next = argc > 5 ? atoi(argv[5]) : 0;
	const char *assist_arg = argc > 6 ? argv[6] : NULL;
	const char *lna_cmd = argc > 7 ? argv[7] : "COMD 41 1 13";
	setvbuf(stdout, NULL, _IONBF, 0);

	if (hci_up() < 0) { perror("hci_up"); return 1; }
	int fd = open("/dev/cg2900_gnss", O_RDWR);
	if (fd < 0) { perror("open /dev/cg2900_gnss"); return 1; }

	uint8_t en = 0x00;
	send_gnss(fd, 0xfe, &en, 1);
	stream_read(fd, 1000, 0, 0);

	FILE *pf = fopen(patch, "rb");
	if (!pf) { perror(patch); close(fd); return 1; }
	char buf[512];
	int sent = 0, acks = 0;
	while (fgets(buf, sizeof(buf), pf)) {
		if (strncmp(buf, "HEAD ", 5) == 0) continue;
		send_gnss(fd, 0x01, (const uint8_t *)buf, strlen(buf));
		sent++;
		if (wait_ack(fd, 500) == 1) acks++;
	}
	fclose(pf);
	printf("Patch uploaded: %d/%d ACKs OK\n", acks, sent);

	if (mask != 0)
		send_sind_mask(fd, mask);

	/* Send CG2900 #COMD init commands (from lbsd 0x04a6b6..0x04a796).
	 * Note: COMD 30 and COMD 41 use lbsd 0x04a844 (0x55f10 = hex args!),
	 * so ext_lna_mode=2 (19) is sent as "13" and mode=1 (17) as "11".
	 * Multiple commands may be separated by ';'.
	 */
	if (lna_cmd && lna_cmd[0]) {
		char cmds[512];
		strncpy(cmds, lna_cmd, sizeof(cmds) - 1);
		cmds[sizeof(cmds) - 1] = '\0';
		for (char *tok = strtok(cmds, ";"); tok; tok = strtok(NULL, ";")) {
			while (*tok == ' ') tok++;
			if (!*tok) continue;
			int ack = send_comd(fd, tok);
			printf("  %s ACK=%d\n", tok, ack);
		}
	}

	if (assist_arg) {
		unsigned prn = 0, chips = 0, dunc = 500, cwin = 16;
		int dopp = 0;
		if (sscanf(assist_arg, "%u:%d:%u:%u:%u", &prn, &dopp, &chips, &dunc, &cwin) >= 1 &&
		    prn >= 1 && prn <= 32) {
			send_dbaa_a(fd, 0, 1);
			send_aasv_v(fd, (uint8_t)prn, dopp, (uint16_t)chips,
				    (uint16_t)dunc, (uint16_t)cwin);
		}
	}

	printf("Listening %d ms (show_idle=%d, auto_next=%d)...\n",
	       listen_ms, show_idle, auto_next);
	stream_read(fd, listen_ms, show_idle, auto_next);

	uint8_t dis = 0x01;
	send_gnss(fd, 0xfe, &dis, 1);
	wait_ack(fd, 500);
	close(fd);
	return 0;
}

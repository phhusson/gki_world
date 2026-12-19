// SPDX-License-Identifier: GPL-2.0-only
/*
 * HTC Touch Pro2 (Rhodium / MSM7200A) SIM/USIM ISO 7816-4 APDU & VoWiFi
 * EAP-SIM / EAP-AKA authentication helper over AMSS SMD DS (/dev/ttyRPMSG0).
 *
 * Verified live on Rhodium AMSS 61.27t.25.23U:
 *   - Uses AT+CSIM with MANAGE CHANNEL OPEN (00 70 00 00 01) so USIM
 *     AUTHENTICATE (0x88) runs cleanly on a dedicated logical channel
 *     without disturbing channel 0.
 *   - AMSS UIM quirk: GET RESPONSE after 61 XX on a logical channel must
 *     use CLA=0x00 (00 C0 00 00 XX); CLA=<ch> returns 6F00.
 *
 * Usage:
 *   gkiw-rhodium-sim-auth info
 *   gkiw-rhodium-sim-auth eap-sim <RAND1_32hex> [RAND2_32hex] [RAND3_32hex]
 *   gkiw-rhodium-sim-auth eap-aka <RAND_32hex> <AUTN_32hex>
 *   gkiw-rhodium-sim-auth apdu <HEX_APDU>
 */

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define DEFAULT_AT_DEV "/dev/ttyRPMSG0"

static int hex_val(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static int hex_to_bytes(const char *hex, uint8_t *out, size_t max_out)
{
	size_t len = strlen(hex);
	if (len % 2 != 0 || len / 2 > max_out)
		return -1;
	for (size_t i = 0; i < len / 2; i++) {
		int hi = hex_val(hex[i * 2]);
		int lo = hex_val(hex[i * 2 + 1]);
		if (hi < 0 || lo < 0)
			return -1;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	return (int)(len / 2);
}

static void bytes_to_hex(const uint8_t *in, size_t len, char *out)
{
	static const char lut[] = "0123456789ABCDEF";
	for (size_t i = 0; i < len; i++) {
		out[i * 2]     = lut[in[i] >> 4];
		out[i * 2 + 1] = lut[in[i] & 0xf];
	}
	out[len * 2] = '\0';
}

static int at_send(int fd, const char *cmd, char *resp, size_t rsz, int timeout_ms)
{
	char tx[600];
	size_t total = 0;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };

	while (poll(&pfd, 1, 15) > 0) {
		char junk[256];
		if (read(fd, junk, sizeof(junk)) <= 0)
			break;
	}

	snprintf(tx, sizeof(tx), "%s\r", cmd);
	if (write(fd, tx, strlen(tx)) < 0)
		return -1;

	resp[0] = '\0';
	while (total + 1 < rsz) {
		int pr = poll(&pfd, 1, timeout_ms);
		if (pr <= 0)
			break;
		ssize_t n = read(fd, resp + total, rsz - 1 - total);
		if (n <= 0)
			break;
		total += (size_t)n;
		resp[total] = '\0';
		if (strstr(resp, "\r\nOK\r\n") || strstr(resp, "\r\nERROR\r\n") ||
		    strstr(resp, "+CME ERROR:"))
			break;
		timeout_ms = 250;
	}
	return (int)total;
}

static int csim_raw(int fd, const char *apdu_hex, uint8_t *out, size_t max_out,
		    uint16_t *sw_out)
{
	char cmd[600], resp[2048];
	char *p, *q1, *q2;
	uint8_t raw[300];
	int rlen;

	snprintf(cmd, sizeof(cmd), "AT+CSIM=%zu,\"%s\"", strlen(apdu_hex), apdu_hex);
	if (at_send(fd, cmd, resp, sizeof(resp), 2500) <= 0)
		return -EIO;

	p = strstr(resp, "+CSIM:");
	if (!p)
		return -EIO;
	q1 = strchr(p, '"');
	if (!q1)
		return -EIO;
	q2 = strchr(q1 + 1, '"');
	if (!q2)
		return -EIO;
	*q2 = '\0';

	rlen = hex_to_bytes(q1 + 1, raw, sizeof(raw));
	if (rlen < 2)
		return -EPROTO;

	*sw_out = ((uint16_t)raw[rlen - 2] << 8) | raw[rlen - 1];
	rlen -= 2;
	if ((size_t)rlen > max_out)
		rlen = (int)max_out;
	if (rlen > 0 && out)
		memcpy(out, raw, (size_t)rlen);
	return rlen;
}

/* Send APDU and automatically issue CLA=0x00 GET RESPONSE on SW1=0x61 */
static int csim_xchg(int fd, const char *apdu_hex, uint8_t *out, size_t max_out,
		     uint16_t *sw_out)
{
	int n = csim_raw(fd, apdu_hex, out, max_out, sw_out);
	if (n < 0)
		return n;
	if ((*sw_out & 0xff00U) == 0x6100U) {
		char get_resp[16];
		uint8_t le = (uint8_t)(*sw_out & 0xffU);
		snprintf(get_resp, sizeof(get_resp), "00C00000%02X", le);
		return csim_raw(fd, get_resp, out, max_out, sw_out);
	}
	return n;
}

static int find_usim_aid(int fd, uint8_t *aid, size_t *aid_len, char *label, size_t lsz)
{
	uint8_t buf[256];
	uint16_t sw = 0;

	if (csim_raw(fd, "00A40004023F00", NULL, 0, &sw) < 0)
		return -EIO;
	if (csim_raw(fd, "00A40004022F00", NULL, 0, &sw) < 0)
		return -EIO;

	for (int rec = 1; rec <= 8; rec++) {
		char apdu[16];
		snprintf(apdu, sizeof(apdu), "00B2%02X0426", rec);
		int n = csim_raw(fd, apdu, buf, sizeof(buf), &sw);
		if (n < 0 || sw != 0x9000)
			break;
		if (n < 4 || buf[0] != 0x61)
			continue;
		size_t pos = 2, end = (size_t)buf[1] + 2;
		if (end > (size_t)n)
			end = (size_t)n;
		bool got_usim = false;
		label[0] = '\0';
		while (pos + 2 <= end) {
			uint8_t tag = buf[pos++];
			uint8_t len = buf[pos++];
			if (pos + len > end)
				break;
			if (tag == 0x4f && len >= 7 &&
			    buf[pos] == 0xa0 && buf[pos + 1] == 0x00 &&
			    buf[pos + 2] == 0x00 && buf[pos + 3] == 0x00 &&
			    buf[pos + 4] == 0x87 && buf[pos + 5] == 0x10 &&
			    buf[pos + 6] == 0x02) {
				memcpy(aid, buf + pos, len);
				*aid_len = len;
				got_usim = true;
			} else if (tag == 0x50) {
				size_t cl = len < lsz - 1 ? len : lsz - 1;
				memcpy(label, buf + pos, cl);
				label[cl] = '\0';
			}
			pos += len;
		}
		if (got_usim)
			return 0;
	}
	return -ENOENT;
}

static int open_usim_channel(int fd, const uint8_t *aid, size_t aid_len)
{
	uint8_t buf[64];
	uint16_t sw = 0;
	char apdu[128], aid_hex[64];
	int n, ch;

	n = csim_raw(fd, "0070000001", buf, sizeof(buf), &sw);
	if (n < 1 || sw != 0x9000) {
		fprintf(stderr, "MANAGE CHANNEL OPEN failed (sw=%04X)\n", sw);
		return -EIO;
	}
	ch = buf[0] & 0x03;

	bytes_to_hex(aid, aid_len, aid_hex);
	snprintf(apdu, sizeof(apdu), "%02XA40404%02X%s", ch, (unsigned)aid_len, aid_hex);
	n = csim_xchg(fd, apdu, buf, sizeof(buf), &sw);
	if (n < 0 || sw != 0x9000) {
		fprintf(stderr, "SELECT USIM AID on ch %d failed (sw=%04X)\n", ch, sw);
		snprintf(apdu, sizeof(apdu), "007080%02X00", ch);
		csim_raw(fd, apdu, NULL, 0, &sw);
		return -EIO;
	}
	return ch;
}

static void close_channel(int fd, int ch)
{
	char apdu[16];
	uint16_t sw = 0;
	snprintf(apdu, sizeof(apdu), "007080%02X00", ch);
	csim_raw(fd, apdu, NULL, 0, &sw);
}

static void decode_imsi(const uint8_t *b, int n, char *out, size_t osz)
{
	size_t idx = 0;
	if (n < 2) {
		out[0] = '\0';
		return;
	}
	int len = b[0];
	if (len + 1 > n)
		len = n - 1;
	/* First digit is upper nibble of b[1] */
	if (idx + 1 < osz)
		out[idx++] = '0' + ((b[1] >> 4) & 0xf);
	for (int i = 2; i <= len && idx + 2 < osz; i++) {
		uint8_t lo = b[i] & 0xf;
		uint8_t hi = (b[i] >> 4) & 0xf;
		if (lo <= 9) out[idx++] = '0' + lo;
		if (hi <= 9) out[idx++] = '0' + hi;
	}
	out[idx] = '\0';
}

static void decode_iccid(const uint8_t *b, int n, char *out, size_t osz)
{
	size_t idx = 0;
	for (int i = 0; i < n && idx + 2 < osz; i++) {
		uint8_t lo = b[i] & 0xf;
		uint8_t hi = (b[i] >> 4) & 0xf;
		if (lo <= 9) out[idx++] = '0' + lo;
		if (hi <= 9) out[idx++] = '0' + hi;
	}
	out[idx] = '\0';
}

static int cmd_info(int fd)
{
	char resp[512], label[32], aid_hex[64], iccid[32], imsi[32];
	uint8_t aid[32], buf[64];
	size_t aid_len = 0;
	uint16_t sw = 0;
	int n, ch;

	at_send(fd, "AT+SIMVOLT?", resp, sizeof(resp), 1000);
	char *p = strstr(resp, "+SIMVOLTAGE:");
	if (p) {
		char *e = strpbrk(p, "\r\n");
		if (e) *e = '\0';
		printf("voltage: %s\n", p + 12);
	}
	at_send(fd, "AT+CPIN?", resp, sizeof(resp), 1000);
	p = strstr(resp, "+CPIN:");
	if (p) {
		char *e = strpbrk(p, "\r\n");
		if (e) *e = '\0';
		printf("cpin:    %s\n", p + 6);
	}

	if (csim_raw(fd, "00A40004023F00", NULL, 0, &sw) >= 0 &&
	    csim_raw(fd, "00A40004022FE2", NULL, 0, &sw) >= 0 &&
	    (n = csim_raw(fd, "00B000000A", buf, sizeof(buf), &sw)) > 0 && sw == 0x9000) {
		decode_iccid(buf, n, iccid, sizeof(iccid));
		printf("iccid:   %s\n", iccid);
	}

	if (find_usim_aid(fd, aid, &aid_len, label, sizeof(label)) != 0) {
		fprintf(stderr, "No USIM AID found in EF_DIR\n");
		return 1;
	}
	bytes_to_hex(aid, aid_len, aid_hex);
	printf("usim:    label=\"%s\" aid=%s\n", label, aid_hex);

	ch = open_usim_channel(fd, aid, aid_len);
	if (ch < 0)
		return 1;

	char apdu[32];
	snprintf(apdu, sizeof(apdu), "%02XA40004026F07", ch);
	if (csim_xchg(fd, apdu, buf, sizeof(buf), &sw) >= 0 && sw == 0x9000) {
		snprintf(apdu, sizeof(apdu), "%02XB0000009", ch);
		n = csim_raw(fd, apdu, buf, sizeof(buf), &sw);
		if (n > 0 && sw == 0x9000) {
			decode_imsi(buf, n, imsi, sizeof(imsi));
			printf("imsi:    %s\n", imsi);
		}
	}

	snprintf(apdu, sizeof(apdu), "%02XA40004026F38", ch);
	if (csim_xchg(fd, apdu, buf, sizeof(buf), &sw) >= 0 && sw == 0x9000) {
		snprintf(apdu, sizeof(apdu), "%02XB0000008", ch);
		n = csim_raw(fd, apdu, buf, sizeof(buf), &sw);
		if (n >= 5 && sw == 0x9000) {
			char ust_hex[32];
			bytes_to_hex(buf, (size_t)n, ust_hex);
			bool gsm_acc = (buf[3] & (1 << 2)) != 0; /* Service 27 */
			bool gsm_sec = (buf[4] & (1 << 5)) != 0; /* Service 38 */
			printf("ef_ust:  %s (GSM_Access=%d, GSM_SecCtx=%d, 3G_AKA=1)\n",
			       ust_hex, gsm_acc, gsm_sec);
		}
	}

	close_channel(fd, ch);
	return 0;
}

static int cmd_eap_sim(int fd, int nrands, char **rands)
{
	uint8_t aid[32], buf[64], rand_b[16];
	size_t aid_len = 0;
	char label[32];
	int ch;

	if (find_usim_aid(fd, aid, &aid_len, label, sizeof(label)) != 0)
		return 1;
	ch = open_usim_channel(fd, aid, aid_len);
	if (ch < 0)
		return 1;

	for (int i = 0; i < nrands; i++) {
		char rand_hex[33], apdu[64], sres_hex[16], kc_hex[32];
		uint16_t sw = 0;
		if (hex_to_bytes(rands[i], rand_b, 16) != 16) {
			fprintf(stderr, "RAND[%d] must be 32 hex chars (16 bytes)\n", i);
			close_channel(fd, ch);
			return 1;
		}
		bytes_to_hex(rand_b, 16, rand_hex);
		snprintf(apdu, sizeof(apdu), "%02X8800801110%s", ch, rand_hex);
		int n = csim_xchg(fd, apdu, buf, sizeof(buf), &sw);
		if (n < 14 || sw != 0x9000 || buf[0] != 0x04 || buf[5] != 0x08) {
			fprintf(stderr, "EAP-SIM[%d] failed: n=%d sw=%04X\n", i, n, sw);
			close_channel(fd, ch);
			return 1;
		}
		bytes_to_hex(buf + 1, 4, sres_hex);
		bytes_to_hex(buf + 6, 8, kc_hex);
		printf("EAP-SIM[%d] RAND=%s -> SRES=%s Kc=%s (SW=%04X)\n",
		       i, rand_hex, sres_hex, kc_hex, sw);
	}

	close_channel(fd, ch);
	return 0;
}

static int cmd_eap_aka(int fd, const char *rand_arg, const char *autn_arg)
{
	uint8_t aid[32], buf[128], rand_b[16], autn_b[16];
	size_t aid_len = 0;
	char label[32], rand_hex[33], autn_hex[33], apdu[128];
	uint16_t sw = 0;
	int ch, n;

	if (hex_to_bytes(rand_arg, rand_b, 16) != 16 ||
	    hex_to_bytes(autn_arg, autn_b, 16) != 16) {
		fprintf(stderr, "RAND and AUTN must each be 32 hex chars (16 bytes)\n");
		return 1;
	}
	if (find_usim_aid(fd, aid, &aid_len, label, sizeof(label)) != 0)
		return 1;
	ch = open_usim_channel(fd, aid, aid_len);
	if (ch < 0)
		return 1;

	bytes_to_hex(rand_b, 16, rand_hex);
	bytes_to_hex(autn_b, 16, autn_hex);
	snprintf(apdu, sizeof(apdu), "%02X8800812210%s10%s", ch, rand_hex, autn_hex);
	n = csim_xchg(fd, apdu, buf, sizeof(buf), &sw);
	close_channel(fd, ch);

	if (n < 0) {
		fprintf(stderr, "EAP-AKA I/O error: %d\n", n);
		return 1;
	}
	if (sw == 0x9862) {
		printf("EAP-AKA STATUS=MAC_FAILURE SW=9862 (USIM ran Milenage f1 and rejected AUTN MAC)\n");
		return 0;
	}
	if (sw == 0x9000 && n >= 2 && buf[0] == 0xdc) {
		char auts_hex[64];
		uint8_t alen = buf[1];
		if ((int)(2 + alen) <= n) {
			bytes_to_hex(buf + 2, alen, auts_hex);
			printf("EAP-AKA STATUS=SYNC_FAILURE SW=9000 AUTS=%s\n", auts_hex);
			return 0;
		}
	}
	if (sw == 0x9000 && n >= 4 && buf[0] == 0xdb) {
		size_t pos = 1;
		char h[64];
		printf("EAP-AKA STATUS=OK SW=9000");
		const char *names[] = { "RES", "CK", "IK", "Kc" };
		for (int f = 0; f < 4 && pos < (size_t)n; f++) {
			uint8_t flen = buf[pos++];
			if (pos + flen > (size_t)n)
				break;
			bytes_to_hex(buf + pos, flen, h);
			printf(" %s=%s", names[f], h);
			pos += flen;
		}
		printf("\n");
		return 0;
	}

	char raw_hex[256];
	bytes_to_hex(buf, (size_t)n, raw_hex);
	printf("EAP-AKA STATUS=OTHER SW=%04X DATA=%s\n", sw, raw_hex);
	return 0;
}

int main(int argc, char **argv)
{
	const char *dev = getenv("SIM_AT_DEV");
	struct termios tio;
	char resp[256];
	int fd, rc = 1;

	if (!dev)
		dev = DEFAULT_AT_DEV;
	if (argc < 2) {
		fprintf(stderr,
			"Usage: %s info | eap-sim <RAND...> | eap-aka <RAND> <AUTN> | apdu <HEX>\n",
			argv[0]);
		return 1;
	}

	fd = open(dev, O_RDWR | O_NOCTTY);
	if (fd < 0) {
		perror(dev);
		return 1;
	}
	if (tcgetattr(fd, &tio) == 0) {
		cfmakeraw(&tio);
		tcsetattr(fd, TCSANOW, &tio);
	}

	at_send(fd, "ATE0", resp, sizeof(resp), 1000);
	at_send(fd, "ATV1", resp, sizeof(resp), 1000);
	at_send(fd, "AT+CMEE=2", resp, sizeof(resp), 1000);

	if (strcmp(argv[1], "info") == 0) {
		rc = cmd_info(fd);
	} else if (strcmp(argv[1], "eap-sim") == 0 && argc >= 3) {
		rc = cmd_eap_sim(fd, argc - 2, argv + 2);
	} else if (strcmp(argv[1], "eap-aka") == 0 && argc == 4) {
		rc = cmd_eap_aka(fd, argv[2], argv[3]);
	} else if (strcmp(argv[1], "apdu") == 0 && argc == 3) {
		uint8_t buf[256];
		uint16_t sw = 0;
		int n = csim_xchg(fd, argv[2], buf, sizeof(buf), &sw);
		if (n >= 0) {
			char out_hex[513];
			bytes_to_hex(buf, (size_t)n, out_hex);
			printf("DATA=%s SW=%04X\n", out_hex, sw);
			rc = 0;
		}
	} else {
		fprintf(stderr, "Invalid arguments\n");
	}

	close(fd);
	return rc;
}

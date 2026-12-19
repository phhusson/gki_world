// SPDX-License-Identifier: GPL-2.0-only
/*
 * Extract the 61,440-byte MT6739 CONSYS GPS DSP firmware blob from vendor
 * libmnl.so (C equivalent of extract-dsp-fw.py, with no Python dependency).
 *
 * Usage: extract-dsp-fw <path/to/libmnl.so> <out/mt6739_gps_dsp.bin>
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SEG1_LEN 60520
#define SEG2_LEN 920
#define SEG2_FALLBACK_OFF 0x281a4f

static const uint8_t magic_seg1[] = {
	0xfb, 0x41, 0x7b, 0xf3, 0xfb, 0x41, 0xcc, 0x82,
	0xfb, 0x41, 0x49, 0x81, 0xfb, 0x41, 0x29, 0x81,
	0xfb, 0x41, 0xb1, 0x82, 0xfb, 0x41, 0xbe, 0x82,
	0xfb, 0x41, 0xd6, 0xdd, 0xfb, 0x41, 0xd6, 0xdd,
};

static const uint8_t magic_seg2[] = {
	0x9b, 0x00, 0xae, 0x00, 0x9b, 0x00, 0xad, 0x00,
	0xab, 0x00, 0xac, 0x00, 0xb2, 0x00, 0x7b, 0x00,
};

static ssize_t find_bytes(const uint8_t *hay, size_t hay_len, size_t start,
			  const uint8_t *needle, size_t needle_len)
{
	size_t i;

	if (start + needle_len > hay_len)
		return -1;
	for (i = start; i <= hay_len - needle_len; i++) {
		if (hay[i] == needle[0] &&
		    memcmp(hay + i, needle, needle_len) == 0)
			return (ssize_t)i;
	}
	return -1;
}

int main(int argc, char **argv)
{
	FILE *in, *out;
	long fsize;
	size_t len;
	uint8_t *buf;
	ssize_t off1, off2;

	if (argc != 3) {
		fprintf(stderr, "Usage: %s <path/to/libmnl.so> <out/mt6739_gps_dsp.bin>\n",
			argv[0]);
		return 1;
	}

	in = fopen(argv[1], "rb");
	if (!in) {
		fprintf(stderr, "ERROR: open %s: %s\n", argv[1], strerror(errno));
		return 1;
	}
	if (fseek(in, 0, SEEK_END) != 0 || (fsize = ftell(in)) <= 0 ||
	    fseek(in, 0, SEEK_SET) != 0) {
		fprintf(stderr, "ERROR: cannot determine size of %s\n", argv[1]);
		fclose(in);
		return 1;
	}
	len = (size_t)fsize;
	buf = malloc(len);
	if (!buf) {
		fprintf(stderr, "ERROR: out of memory (%zu bytes)\n", len);
		fclose(in);
		return 1;
	}
	if (fread(buf, 1, len, in) != len) {
		fprintf(stderr, "ERROR: read %s failed\n", argv[1]);
		free(buf);
		fclose(in);
		return 1;
	}
	fclose(in);

	off1 = find_bytes(buf, len, 0, magic_seg1, sizeof(magic_seg1));
	if (off1 < 0 || (size_t)off1 + SEG1_LEN > len) {
		fprintf(stderr, "ERROR: DSP firmware segment 1 signature not found in %s\n",
			argv[1]);
		free(buf);
		return 1;
	}

	off2 = find_bytes(buf, len, (size_t)off1 + SEG1_LEN,
			  magic_seg2, sizeof(magic_seg2));
	if (off2 < 0) {
		if ((size_t)SEG2_FALLBACK_OFF + SEG2_LEN > len) {
			fprintf(stderr, "ERROR: DSP firmware segment 2 not found in %s\n",
				argv[1]);
			free(buf);
			return 1;
		}
		off2 = SEG2_FALLBACK_OFF;
	}

	out = fopen(argv[2], "wb");
	if (!out) {
		fprintf(stderr, "ERROR: open %s: %s\n", argv[2], strerror(errno));
		free(buf);
		return 1;
	}
	if (fwrite(buf + off1, 1, SEG1_LEN, out) != SEG1_LEN ||
	    fwrite(buf + off2, 1, SEG2_LEN, out) != SEG2_LEN) {
		fprintf(stderr, "ERROR: write %s failed\n", argv[2]);
		fclose(out);
		free(buf);
		return 1;
	}
	fclose(out);
	free(buf);

	printf("Wrote %s (%d bytes)\n", argv[2], SEG1_LEN + SEG2_LEN);
	return 0;
}

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Extract the 45,056-byte MT8163 / MT6735M CONSYS GPS DSP firmware blob
 * (MT6582_DSP_0050_0010, selected for chip_id 0x8163 -> 0xfffe6735) from
 * vendor libmnl.so with no Python dependency.
 *
 * Usage: extract-dsp-fw <path/to/libmnl.so> <out/mt8163_gps_dsp.bin>
 */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MT8163_FW_LEN 45056 /* 0x5800 * 2 */

static const uint8_t hdr_magic[] = {
	0x00, 0x58, 0x00, 0x80, 0x04, 0x80, 0x7b, 0x00,
};

static const char tag_magic[] = "MT6582_DSP_0050_0010";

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
	size_t len, start;
	size_t tag_len = sizeof(tag_magic); /* includes NUL terminator */
	uint8_t *buf;
	ssize_t hdr_off;

	if (argc != 3) {
		fprintf(stderr, "Usage: %s <libmnl.so> <out/mt8163_gps_dsp.bin>\n",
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
		fprintf(stderr, "ERROR: cannot stat %s\n", argv[1]);
		fclose(in);
		return 1;
	}
	len = (size_t)fsize;
	buf = malloc(len);
	if (!buf) {
		fprintf(stderr, "ERROR: out of memory\n");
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

	hdr_off = find_bytes(buf, len, 0, hdr_magic, sizeof(hdr_magic));
	while (hdr_off >= 0) {
		start = (size_t)hdr_off + sizeof(hdr_magic);
		if (start + MT8163_FW_LEN <= len &&
		    memcmp(buf + start + MT8163_FW_LEN - tag_len,
			   tag_magic, tag_len) == 0) {
			out = fopen(argv[2], "wb");
			if (!out) {
				fprintf(stderr, "ERROR: open %s: %s\n",
					argv[2], strerror(errno));
				free(buf);
				return 1;
			}
			if (fwrite(buf + start, 1, MT8163_FW_LEN, out) != MT8163_FW_LEN) {
				fprintf(stderr, "ERROR: write %s failed\n", argv[2]);
				fclose(out);
				free(buf);
				return 1;
			}
			fclose(out);
			free(buf);
			fprintf(stderr, "Wrote %s (%d bytes)\n",
				argv[2], MT8163_FW_LEN);
			return 0;
		}
		hdr_off = find_bytes(buf, len, (size_t)hdr_off + 1,
				     hdr_magic, sizeof(hdr_magic));
	}

	fprintf(stderr, "ERROR: %s blob not found in %s\n", tag_magic, argv[1]);
	free(buf);
	return 1;
}

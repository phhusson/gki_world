// SPDX-License-Identifier: GPL-2.0-only
/*
 * extract-cg2900-gnss-patch - Carve the ST-Ericsson CG2900 G6_20_C1 ROM 748
 * GNSS patch string from stock Android /system/bin/lbsd.
 *
 * Usage:
 *   extract-cg2900-gnss-patch <input-lbsd> <output-patch>
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char MAGIC[] = "HEAD Rom748 patch:";

int main(int argc, char **argv)
{
	FILE *in, *out;
	unsigned char *buf;
	long fsz;
	size_t nread, i, end;
	size_t magic_len = sizeof(MAGIC) - 1;

	if (argc != 3) {
		fprintf(stderr, "Usage: %s <lbsd> <output-patch>\n", argv[0]);
		return 2;
	}

	in = fopen(argv[1], "rb");
	if (!in) {
		fprintf(stderr, "cannot open %s: %s\n", argv[1], strerror(errno));
		return 1;
	}
	if (fseek(in, 0, SEEK_END) != 0 || (fsz = ftell(in)) <= 0 || fseek(in, 0, SEEK_SET) != 0) {
		fprintf(stderr, "cannot size %s\n", argv[1]);
		fclose(in);
		return 1;
	}

	buf = malloc((size_t)fsz);
	if (!buf) {
		fprintf(stderr, "out of memory\n");
		fclose(in);
		return 1;
	}
	nread = fread(buf, 1, (size_t)fsz, in);
	fclose(in);
	if (nread != (size_t)fsz) {
		fprintf(stderr, "short read on %s\n", argv[1]);
		free(buf);
		return 1;
	}

	for (i = 0; i + magic_len <= nread; i++) {
		if (buf[i] == (unsigned char)MAGIC[0] &&
		    memcmp(buf + i, MAGIC, magic_len) == 0)
			break;
	}
	if (i + magic_len > nread) {
		fprintf(stderr, "Rom748 GNSS patch signature not found in %s\n", argv[1]);
		free(buf);
		return 1;
	}

	end = i + magic_len;
	while (end < nread && buf[end] != '\0')
		end++;

	out = fopen(argv[2], "wb");
	if (!out) {
		fprintf(stderr, "cannot create %s: %s\n", argv[2], strerror(errno));
		free(buf);
		return 1;
	}
	if (fwrite(buf + i, 1, end - i, out) != end - i || fclose(out) != 0) {
		fprintf(stderr, "write failed for %s: %s\n", argv[2], strerror(errno));
		free(buf);
		return 1;
	}

	free(buf);
	return 0;
}

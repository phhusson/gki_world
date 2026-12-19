// SPDX-License-Identifier: GPL-2.0-only
/*
 * Extract TEEgris startup.tzar (and optional startup_old.tzar) containers
 * from a stock Android boot/recovery image or raw partition.
 *
 * Usage: extract-tzar <input-image-or-partition> [output-dir]
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint8_t tzar_magic[8] = {
	0x7f, 0xa5, 0x54, 0x41, 0x00, 0x00, 0x00, 0x01
};

#define CHUNK_SIZE	(1024 * 1024)
#define MIN_TZAR_SIZE	(64 * 1024)
#define MAX_TZAR_SIZE	(16 * 1024 * 1024)

static uint32_t get_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int dump_range(int fd, off_t off, uint32_t size, const char *path)
{
	uint8_t *buf;
	int out, ret = -1;
	uint32_t left = size;

	if (lseek(fd, off, SEEK_SET) < 0) {
		perror("lseek");
		return -1;
	}

	out = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) {
		perror(path);
		return -1;
	}

	buf = malloc(CHUNK_SIZE);
	if (!buf) {
		close(out);
		return -1;
	}

	while (left > 0) {
		size_t want = left > CHUNK_SIZE ? CHUNK_SIZE : left;
		ssize_t n = read(fd, buf, want);
		if (n <= 0) {
			fprintf(stderr, "short read at offset %lld\n", (long long)off);
			goto err;
		}
		if (write(out, buf, (size_t)n) != n) {
			perror("write");
			goto err;
		}
		left -= (uint32_t)n;
	}

	ret = 0;
err:
	free(buf);
	close(out);
	return ret;
}

int main(int argc, char **argv)
{
	const char *in_path;
	const char *out_dir = ".";
	uint8_t *buf;
	int fd, found = 0;
	off_t pos = 0;

	if (argc < 2 || argc > 3) {
		fprintf(stderr, "usage: %s <input> [output-dir]\n", argv[0]);
		return 2;
	}
	in_path = argv[1];
	if (argc == 3)
		out_dir = argv[2];

	fd = open(in_path, O_RDONLY);
	if (fd < 0) {
		perror(in_path);
		return 1;
	}

	buf = malloc(CHUNK_SIZE + 64);
	if (!buf) {
		close(fd);
		return 1;
	}

	for (;;) {
		ssize_t n = read(fd, buf, CHUNK_SIZE);
		if (n < 0) {
			perror("read");
			break;
		}
		if (n < 40)
			break;

		for (ssize_t i = 0; i <= n - 40; i++) {
			uint32_t size, entries;
			char out_path[512];
			const char *name;
			off_t saved;

			if (memcmp(buf + i, tzar_magic, sizeof(tzar_magic)) != 0)
				continue;

			size = get_le32(buf + i + 8);
			entries = get_le32(buf + i + 12);
			if (size < MIN_TZAR_SIZE || size > MAX_TZAR_SIZE ||
			    entries == 0 || entries > 256)
				continue;

			/* Confirm first entry starts with bin/libtzld.so */
			if (memcmp(buf + i + 24, "bin/libtzld.so", 14) != 0)
				continue;

			name = (found == 0) ? "startup.tzar" :
			       (found == 1) ? "startup_old.tzar" : NULL;
			if (!name)
				continue;

			snprintf(out_path, sizeof(out_path), "%s/%s", out_dir, name);
			saved = lseek(fd, 0, SEEK_CUR);
			if (dump_range(fd, pos + i, size, out_path) == 0) {
				printf("extracted %s: offset=0x%llx size=%u entries=%u\n",
				       out_path, (long long)(pos + i), size, entries);
				found++;
			}
			lseek(fd, saved, SEEK_SET);
			i += (ssize_t)sizeof(tzar_magic);
		}

		if (n < CHUNK_SIZE)
			break;

		/* Overlap 64 bytes so a header straddling a chunk isn't missed */
		pos += n - 64;
		if (lseek(fd, pos, SEEK_SET) < 0)
			break;
	}

	free(buf);
	close(fd);
	return found > 0 ? 0 : 1;
}

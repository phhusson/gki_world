// SPDX-License-Identifier: GPL-2.0-only
/*
 * qsee-pack: pack a split Qualcomm TrustZone application (.mdt + .b00..bNN)
 * into the contiguous format expected by QSEECOM APP_START (matching stock
 * libQSEEComAPI.so's QSEECom_start_app).
 *
 * Usage:
 *   qsee-pack <prefix> -o <output.qsee>
 *   qsee-pack <prefix> --load [/dev/qseecom]
 */

#include <errno.h>
#include <fcntl.h>
#include <linux/types.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define QSEECOM_MAX_SEGMENTS	64
#define QSEECOM_MAX_IMG_SIZE	(8 * 1024 * 1024)

struct qseecom_ioc_app_load {
	__u32 mdt_len;
	__u32 img_len;
	__u64 img_ptr;
	__u32 app_id;
	__u32 _pad;
	__u64 result;
	__u64 resp_type;
	__u64 resp_data;
};

#define QSEECOM_IOC_APP_LOAD	_IOWR('Q', 3, struct qseecom_ioc_app_load)

static uint8_t *read_file(const char *path, size_t *out_len)
{
	struct stat st;
	uint8_t *buf;
	ssize_t n, got = 0;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return NULL;

	if (fstat(fd, &st) < 0 || st.st_size <= 0) {
		close(fd);
		return NULL;
	}

	buf = malloc((size_t)st.st_size);
	if (!buf) {
		close(fd);
		return NULL;
	}

	while (got < st.st_size) {
		n = read(fd, buf + got, (size_t)(st.st_size - got));
		if (n <= 0) {
			free(buf);
			close(fd);
			return NULL;
		}
		got += n;
	}

	close(fd);
	*out_len = (size_t)st.st_size;
	return buf;
}

static int pack_ta(const char *prefix, uint8_t **out_buf, size_t *out_mdt_len,
		   size_t *out_total_len)
{
	char path[512];
	size_t mdt_len = 0, total = 0;
	uint8_t *mdt, *img;
	int i;

	snprintf(path, sizeof(path), "%s.mdt", prefix);
	mdt = read_file(path, &mdt_len);
	if (!mdt) {
		fprintf(stderr, "qsee-pack: cannot read %s: %s\n",
			path, strerror(errno));
		return -1;
	}

	img = malloc(QSEECOM_MAX_IMG_SIZE);
	if (!img) {
		free(mdt);
		return -1;
	}

	if (mdt_len > QSEECOM_MAX_IMG_SIZE) {
		fprintf(stderr, "qsee-pack: %s too large (%zu bytes)\n",
			path, mdt_len);
		free(img);
		free(mdt);
		return -1;
	}

	/* Stock libQSEEComAPI.so format: .mdt followed by .b00, .b01, ... contiguously */
	memcpy(img, mdt, mdt_len);
	total = mdt_len;
	free(mdt);

	for (i = 0; i < QSEECOM_MAX_SEGMENTS; i++) {
		size_t slen = 0;
		uint8_t *seg;

		snprintf(path, sizeof(path), "%s.b%02d", prefix, i);
		seg = read_file(path, &slen);
		if (!seg)
			break;

		if (total + slen > QSEECOM_MAX_IMG_SIZE) {
			fprintf(stderr, "qsee-pack: combined image exceeds %d bytes\n",
				QSEECOM_MAX_IMG_SIZE);
			free(seg);
			free(img);
			return -1;
		}

		memcpy(img + total, seg, slen);
		total += slen;
		free(seg);
	}

	fprintf(stderr, "qsee-pack: %s -> %d segment(s), mdt_len=%zu, total_len=%zu\n",
		prefix, i, mdt_len, total);

	*out_buf = img;
	*out_mdt_len = mdt_len;
	*out_total_len = total;
	return 0;
}

static int write_all(const char *path, const uint8_t *buf, size_t len)
{
	ssize_t n, put = 0;
	int fd;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) {
		fprintf(stderr, "qsee-pack: cannot write %s: %s\n",
			path, strerror(errno));
		return -1;
	}

	while ((size_t)put < len) {
		n = write(fd, buf + put, len - (size_t)put);
		if (n <= 0) {
			close(fd);
			return -1;
		}
		put += n;
	}

	close(fd);
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s <prefix> -o <output>\n"
		"  %s <prefix> --load [/dev/qseecom]\n",
		prog, prog);
}

int main(int argc, char **argv)
{
	const char *prefix;
	uint8_t *img = NULL;
	size_t mdt_len = 0, total_len = 0;
	int ret = 1;

	if (argc < 3) {
		usage(argv[0]);
		return 1;
	}

	prefix = argv[1];
	if (pack_ta(prefix, &img, &mdt_len, &total_len) < 0)
		return 1;

	if (strcmp(argv[2], "-o") == 0) {
		if (argc < 4) {
			usage(argv[0]);
			goto out;
		}
		if (write_all(argv[3], img, total_len) == 0)
			ret = 0;
	} else if (strcmp(argv[2], "--load") == 0) {
		const char *dev = argc >= 4 ? argv[3] : "/dev/qseecom";
		struct qseecom_ioc_app_load req = {
			.mdt_len = (__u32)mdt_len,
			.img_len = (__u32)total_len,
			.img_ptr = (__u64)(uintptr_t)img,
		};
		int fd = open(dev, O_RDWR);

		if (fd < 0) {
			fprintf(stderr, "qsee-pack: open %s: %s\n",
				dev, strerror(errno));
			goto out;
		}
		if (ioctl(fd, QSEECOM_IOC_APP_LOAD, &req) < 0) {
			fprintf(stderr,
				"qsee-pack: APP_LOAD failed: %s (res=0x%llx type=0x%llx data=0x%llx)\n",
				strerror(errno),
				(unsigned long long)req.result,
				(unsigned long long)req.resp_type,
				(unsigned long long)req.resp_data);
			close(fd);
			goto out;
		}
		printf("loaded %s: app_id=%u (res=0x%llx type=0x%llx)\n",
		       prefix, req.app_id,
		       (unsigned long long)req.result,
		       (unsigned long long)req.resp_type);
		close(fd);
		ret = 0;
	} else {
		usage(argv[0]);
	}

out:
	free(img);
	return ret;
}

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Extract Broadcom BCM4325D1 Wi-Fi, NVRAM (with factory MAC from NAND
 * calibration block +0x100000), and Bluetooth firmware blobs directly from
 * the HTC Touch Pro2 (Rhodium / MSM7200A) stock Windows Mobile read-only
 * internal NAND (/dev/mtd1, "nand-apps-ro").
 *
 * Note: /dev/mtd0 ("nand-mpu-protected", 0x00000000..0x02400000) is locked by
 * the ARM9 MPU and returns -EACCES to Apps reads; both the factory Wi-Fi
 * calibration NVRAM (offset 0x00100000, verified from WinCE bcmsddhd.dll
 * dev_GetEEPROMpoint 0x50100000) and the WinCE IMGFS filesystem reside on
 * /dev/mtd1 ("nand-apps-ro").
 *
 * Usage:
 *   extract-rhodium-fw [<mtd-or-image>] [<output-dir>]
 *       Extract all Rhodium Wi-Fi + Bluetooth firmware blobs into <output-dir>
 *       (defaults: /dev/mtd1 -> /lib/firmware/brcm), patching macaddr= in
 *       brcmfmac4325-sdio.txt from the factory calibration block at +0x100000.
 *
 *   extract-rhodium-fw --get <imgfs-name> <out-file> [--strip-cr] [--patch-mac] [<mtd-or-image>]
 *       Extract a single named IMGFS regular file (case-insensitive; supports
 *       '*' wildcards) to <out-file>.
 *
 *   extract-rhodium-fw --list [<mtd-or-image>]
 *       List all regular files in the IMGFS partition.
 *
 *   extract-rhodium-fw --bt-mac [<mtd-or-image>]
 *       Print the unit's factory Bluetooth BD_ADDR from /dev/mtd1+0x103000.
 *
 * Build (native or pure ARMv6 ARM1136EJ-S static):
 *   gcc -O2 -Wall -Wextra -o extract-rhodium-fw extract-rhodium-fw.c
 *   zig cc -target arm-linux-musleabi -mcpu=arm1136j_s -O2 -static \
 *       -Wall -Wextra -o extract-rhodium-fw extract-rhodium-fw.c
 */

#define _POSIX_C_SOURCE 200809L

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define DEFAULT_MTD_PATH	"/dev/mtd1"
#define DEFAULT_OUT_DIR		"/lib/firmware/brcm"

#define WIFI_CALIB_OFFSET	0x00100000ULL /* FlashDrv 0x50100000 in bcmsddhd.dll */
#define WIFI_CALIB_SIZE		512U
#define BT_BDADDR_OFFSET	0x00103000ULL /* FlashDrv 0x50103000 in SPL 0x52da8 */
#define BT_BDADDR_SIZE		6U

#define IMGFS_HDR_BLK_SIG	0x2f5314ceU
#define IMGFS_FILE_HDR_SIG	0xfffff6feU
#define IMGFS_NAME_HDR_SIG	0xfffffefbU
#define IMGFS_HDR_ENTRY_SIZE	0x34U
#define IMGFS_SECTOR_SIZE	2048U
#define IMGFS_ERASE_STRIDE	0x20000ULL
#define IMGFS_SCAN_LIMIT	0x08000000ULL /* 128 MiB */
#define IMGFS_MAX_BLOCKS	65536

static const uint8_t imgfs_guid[16] = {
	0xf8, 0xac, 0x2c, 0x9d, 0xe3, 0xd4, 0x2b, 0x4d,
	0xbd, 0x30, 0x91, 0x6e, 0xd8, 0x4f, 0x31, 0xdc,
};

struct fw_target {
	const char *pattern;	/* IMGFS filename / glob (case-insensitive) */
	const char *out_name;	/* output filename under output-dir */
	bool strip_cr;		/* strip '\r' (for brcmfmac nvram.txt) */
	bool patch_mac;		/* patch macaddr= from NAND +0x100000 */
	bool extracted;
};

struct imgfs_ctx {
	int fd;
	uint64_t base;
	uint32_t first_hdr_blk;
	uint32_t data_blk_size;
	char comp[5];
};

static uint16_t rd16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int pread_full(int fd, void *buf, size_t n, uint64_t off)
{
	uint8_t *p = buf;

	while (n > 0) {
		ssize_t r = pread(fd, p, n, (off_t)off);
		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		if (r == 0)
			return -EIO;
		p += r;
		off += (uint64_t)r;
		n -= (size_t)r;
	}
	return 0;
}

static int mkdir_p(const char *path)
{
	char tmp[512];
	char *p;

	if (strlen(path) >= sizeof(tmp))
		return -ENAMETOOLONG;
	strcpy(tmp, path);

	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
				return -errno;
			*p = '/';
		}
	}
	if (mkdir(tmp, 0755) < 0 && errno != EEXIST)
		return -errno;
	return 0;
}

/*
 * WinCE IMGFS XPR (LZ77) block decompressor.
 * Uncompressed chunks (srclen == dstlen) are copied verbatim.
 */
static int xpr_decompress(const uint8_t *src, size_t srclen,
			  uint8_t *dst, size_t dstlen)
{
	size_t si = 0, di = 0;
	uint32_t mask = 0;
	int bits = 0;
	int nibble_idx = -1;

	if (srclen == dstlen) {
		memcpy(dst, src, dstlen);
		return 0;
	}

	while (di < dstlen && si < srclen) {
		if (bits == 0) {
			if (si + 4 > srclen)
				break;
			mask = rd32(src + si);
			si += 4;
			bits = 32;
		}
		if ((mask & 0x80000000U) == 0) {
			dst[di++] = src[si++];
		} else {
			uint16_t tok;
			size_t dist, len;

			if (si + 2 > srclen)
				break;
			tok = rd16(src + si);
			si += 2;
			dist = (size_t)(tok >> 3) + 1;
			len = tok & 7;
			if (len == 7) {
				uint8_t nib;

				if (nibble_idx < 0) {
					if (si >= srclen)
						break;
					nibble_idx = (int)si++;
					nib = src[nibble_idx] & 0x0f;
				} else {
					nib = (src[nibble_idx] >> 4) & 0x0f;
					nibble_idx = -1;
				}
				len += nib;
				if (nib == 15) {
					uint8_t b;

					if (si >= srclen)
						break;
					b = src[si++];
					if (b == 255) {
						if (si + 2 > srclen)
							break;
						len = rd16(src + si);
						si += 2;
						if (len < 7)
							break;
					} else {
						len = (size_t)b + 15 + 7;
					}
				}
			}
			len += 3;
			if (dist > di)
				return -EILSEQ;
			while (len-- && di < dstlen) {
				dst[di] = dst[di - dist];
				di++;
			}
		}
		mask <<= 1;
		bits--;
	}

	return (di == dstlen) ? 0 : -EILSEQ;
}

static int imgfs_find_superblock(int fd, const char *path, struct imgfs_ctx *ctx)
{
	uint8_t sec[IMGFS_SECTOR_SIZE];
	uint64_t off;
	int rc;

	/* Fast scan on 128 KiB NAND eraseblock boundaries */
	for (off = 0; off < IMGFS_SCAN_LIMIT; off += IMGFS_ERASE_STRIDE) {
		rc = pread_full(fd, sec, sizeof(sec), off);
		if (rc == -EACCES) {
			fprintf(stderr,
				"error: %s returned EACCES (on HTC Rhodium, /dev/mtd0 is ARM9 MPU-protected; use /dev/mtd1)\n",
				path);
			return rc;
		}
		if (rc < 0)
			break;
		if (memcmp(sec, imgfs_guid, sizeof(imgfs_guid)) == 0)
			goto found;
	}

	/* Fallback scan on 2 KiB sector boundaries for trimmed raw images */
	for (off = 0; off < 0x02000000ULL; off += IMGFS_SECTOR_SIZE) {
		rc = pread_full(fd, sec, sizeof(sec), off);
		if (rc < 0)
			break;
		if (memcmp(sec, imgfs_guid, sizeof(imgfs_guid)) == 0)
			goto found;
	}

	fprintf(stderr, "error: WinCE IMGFS superblock GUID not found in %s\n", path);
	return -ENOENT;

found:
	ctx->fd = fd;
	ctx->base = off;
	ctx->first_hdr_blk = rd32(sec + 0x24);
	ctx->data_blk_size = rd32(sec + 0x28);
	memcpy(ctx->comp, sec + 0x2c, 4);
	ctx->comp[4] = '\0';

	if (!ctx->first_hdr_blk || !ctx->data_blk_size || ctx->data_blk_size > 65536) {
		fprintf(stderr, "error: invalid IMGFS header at 0x%llx\n",
			(unsigned long long)off);
		return -EINVAL;
	}
	if (strcmp(ctx->comp, "XPR") != 0) {
		fprintf(stderr, "error: unsupported IMGFS compression '%s' (expected XPR)\n",
			ctx->comp);
		return -ENOTSUP;
	}
	return 0;
}

static int imgfs_read_name(const struct imgfs_ctx *ctx, const uint8_t *hdr,
			   char *out, size_t out_sz)
{
	uint16_t nlen = rd16(hdr + 12);
	uint16_t flags = rd16(hdr + 14);
	uint32_t noff = rd32(hdr + 20);
	uint8_t nbuf[520];
	size_t start, k, limit;

	if (nlen == 0 || nlen >= out_sz || nlen > 250)
		return -EINVAL;

	if (flags == 1) {
		/* Inline <= 4 UTF-16LE chars in hdr+16..hdr+23 */
		if (nlen > 4)
			return -EINVAL;
		for (k = 0; k < nlen; k++)
			out[k] = (char)hdr[16 + k * 2];
		out[nlen] = '\0';
		return 0;
	}

	if (!noff)
		return -EINVAL;

	if (flags == 2) {
		/* Header-block name entry: 4-byte 0xfffffefb signature + UTF-16LE */
		if (pread_full(ctx->fd, nbuf, 4 + (size_t)nlen * 2,
			       ctx->base + noff) < 0)
			return -EIO;
		if (rd32(nbuf) != IMGFS_NAME_HDR_SIG)
			return -EINVAL;
		start = 4;
	} else if (flags == 0) {
		/* Long name (>24 chars) stored directly in a data sector */
		if (pread_full(ctx->fd, nbuf, (size_t)nlen * 2,
			       ctx->base + noff) < 0)
			return -EIO;
		start = 0;
	} else {
		return -EINVAL;
	}

	limit = nlen < out_sz - 1 ? nlen : out_sz - 1;
	for (k = 0; k < limit; k++)
		out[k] = (char)nbuf[start + k * 2];
	out[limit] = '\0';
	return 0;
}

static bool is_valid_mac_str(const char *s)
{
	for (int i = 0; i < 17; i++) {
		if (i == 2 || i == 5 || i == 8 || i == 11 || i == 14) {
			if (s[i] != ':')
				return false;
		} else {
			if (!isxdigit((unsigned char)s[i]))
				return false;
		}
	}
	/* Reject known placeholder MACs (bcmsddhd.dll 0x14dc4..0x14e84) */
	if (strncasecmp(s, "00:11:22:33:44:55", 17) == 0 ||
	    strncasecmp(s, "00:11:22:33:44:88", 17) == 0 ||
	    strncasecmp(s, "00:00:00:00:00:00", 17) == 0 ||
	    strncasecmp(s, "ff:ff:ff:ff:ff:ff", 17) == 0)
		return false;
	return true;
}

/*
 * Read the unit's factory Wi-Fi MAC address from HTC Rhodium NAND calibration
 * block at /dev/mtd1 + 0x100000 (WinCE bcmsddhd.dll dev_GetEEPROMpoint reads
 * 467 bytes at FlashDrv address 0x50100000 and verifies leading "manfid=").
 */
static int read_factory_wifi_mac(int fd, char mac_out[18])
{
	char buf[WIFI_CALIB_SIZE + 1];
	char *p;

	if (pread_full(fd, buf, WIFI_CALIB_SIZE, WIFI_CALIB_OFFSET) < 0)
		return -EIO;
	buf[WIFI_CALIB_SIZE] = '\0';

	if (strncmp(buf, "manfid=", 7) != 0)
		return -ENOENT;

	p = strstr(buf, "macaddr=");
	if (!p)
		return -ENOENT;
	p += 8;
	if ((size_t)(p - buf) + 17 > WIFI_CALIB_SIZE)
		return -ENOENT;
	if (!is_valid_mac_str(p))
		return -EINVAL;

	memcpy(mac_out, p, 17);
	mac_out[17] = '\0';
	return 0;
}

static int read_factory_bt_mac(int fd, char mac_out[18])
{
	uint8_t raw[BT_BDADDR_SIZE];
	bool all_zero = true, all_ff = true;

	if (pread_full(fd, raw, sizeof(raw), BT_BDADDR_OFFSET) < 0)
		return -EIO;
	for (size_t i = 0; i < sizeof(raw); i++) {
		if (raw[i] != 0x00)
			all_zero = false;
		if (raw[i] != 0xff)
			all_ff = false;
	}
	if (all_zero || all_ff)
		return -ENOENT;

	/* Stored in HCI little-endian wire order (raw[5] = MSB .. raw[0] = LSB) */
	snprintf(mac_out, 18, "%02X:%02X:%02X:%02X:%02X:%02X",
		 raw[5], raw[4], raw[3], raw[2], raw[1], raw[0]);
	return 0;
}

static int imgfs_extract_file(const struct imgfs_ctx *ctx, const uint8_t *hdr,
			      const char *name, const char *out_path,
			      bool strip_cr, const char *override_mac)
{
	uint32_t file_size = rd32(hdr + 24);
	uint32_t dt_off = rd32(hdr + 44);
	uint32_t dt_sz = rd32(hdr + 48);
	uint8_t *dt = NULL, *cbuf = NULL, *ubuf = NULL;
	char *text_buf = NULL;
	FILE *out = NULL;
	uint32_t written = 0, raw_total = 0;
	size_t max_blk;
	bool patched_mac = false;
	int rc = 0;

	if (!dt_off || !dt_sz || dt_sz > 1024 * 1024) {
		fprintf(stderr, "error: invalid data table for %s (off=0x%x sz=0x%x)\n",
			name, dt_off, dt_sz);
		return -EINVAL;
	}

	dt = malloc(dt_sz);
	max_blk = ctx->data_blk_size > 8192 ? ctx->data_blk_size : 8192;
	cbuf = malloc(max_blk);
	ubuf = malloc(max_blk);
	if (override_mac && file_size <= 65536)
		text_buf = malloc(file_size + 1);
	if (!dt || !cbuf || !ubuf || (override_mac && file_size <= 65536 && !text_buf)) {
		rc = -ENOMEM;
		goto out_free;
	}

	rc = pread_full(ctx->fd, dt, dt_sz, ctx->base + dt_off);
	if (rc < 0) {
		fprintf(stderr, "error: failed to read data table for %s\n", name);
		goto out_free;
	}

	out = fopen(out_path, "wb");
	if (!out) {
		rc = -errno;
		perror(out_path);
		goto out_free;
	}

	for (uint32_t i = 0; i + 8 <= dt_sz; i += 8) {
		uint16_t csz = rd16(dt + i);
		uint16_t usz = rd16(dt + i + 2);
		uint32_t doff = rd32(dt + i + 4);
		uint32_t emit;

		if (!usz || !doff)
			break;
		if (csz > max_blk || usz > max_blk) {
			fprintf(stderr, "error: chunk %u too large for %s (csz=%u usz=%u)\n",
				i / 8, name, csz, usz);
			rc = -EINVAL;
			goto out_free;
		}

		rc = pread_full(ctx->fd, cbuf, csz, ctx->base + doff);
		if (rc < 0) {
			fprintf(stderr, "error: short read on %s chunk %u\n", name, i / 8);
			goto out_free;
		}
		rc = xpr_decompress(cbuf, csz, ubuf, usz);
		if (rc < 0) {
			fprintf(stderr, "error: XPR decompress failed on %s chunk %u\n",
				name, i / 8);
			goto out_free;
		}

		emit = usz;
		if (raw_total + emit > file_size)
			emit = file_size - raw_total;
		raw_total += emit;

		if (text_buf) {
			for (uint32_t j = 0; j < emit; j++) {
				if (strip_cr && ubuf[j] == '\r')
					continue;
				text_buf[written++] = (char)ubuf[j];
			}
		} else if (strip_cr) {
			for (uint32_t j = 0; j < emit; j++) {
				if (ubuf[j] == '\r')
					continue;
				if (fputc(ubuf[j], out) == EOF) {
					rc = -errno;
					goto out_free;
				}
				written++;
			}
		} else {
			if (fwrite(ubuf, 1, emit, out) != emit) {
				rc = -errno;
				goto out_free;
			}
			written += emit;
		}

		if (raw_total >= file_size)
			break;
	}

	if (raw_total != file_size) {
		fprintf(stderr, "error: truncated %s (got %u bytes, expected %u)\n",
			name, raw_total, file_size);
		rc = -EIO;
		goto out_free;
	}

	if (text_buf) {
		char *p;

		text_buf[written] = '\0';
		p = strstr(text_buf, "macaddr=");
		if (p && (size_t)((p + 8) - text_buf) + 17 <= written) {
			memcpy(p + 8, override_mac, 17);
			patched_mac = true;
		}
		if (fwrite(text_buf, 1, written, out) != written) {
			rc = -errno;
			goto out_free;
		}
	}

	if (fclose(out) != 0) {
		out = NULL;
		rc = -errno;
		goto out_free;
	}
	out = NULL;

	printf("extracted %s -> %s (%u bytes%s%s%s)\n",
	       name, out_path, written,
	       strip_cr ? ", CR stripped" : "",
	       patched_mac ? ", factory macaddr=" : "",
	       patched_mac ? override_mac : "");

out_free:
	if (out)
		fclose(out);
	free(text_buf);
	free(ubuf);
	free(cbuf);
	free(dt);
	return rc;
}

static bool name_matches(const char *pat, const char *str)
{
	const char *star = NULL, *ss = NULL;

	while (*str) {
		if (*pat == '*') {
			star = pat++;
			ss = str;
		} else if (*pat == '?' ||
			   tolower((unsigned char)*pat) ==
			   tolower((unsigned char)*str)) {
			pat++;
			str++;
		} else if (star) {
			pat = star + 1;
			str = ++ss;
		} else {
			return false;
		}
	}
	while (*pat == '*')
		pat++;
	return *pat == '\0';
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage:\n"
		"  %s [<mtd-or-image>] [<output-dir>]\n"
		"  %s --get <imgfs-name> <out-file> [--strip-cr] [--patch-mac] [<mtd-or-image>]\n"
		"  %s --list [<mtd-or-image>]\n"
		"  %s --bt-mac [<mtd-or-image>]\n",
		prog, prog, prog, prog);
}

int main(int argc, char **argv)
{
	bool list_mode = false;
	bool get_mode = false;
	bool bt_mac_mode = false;
	bool strip_cr = false;
	bool patch_mac = false;
	const char *in_path = DEFAULT_MTD_PATH;
	const char *out_dir = DEFAULT_OUT_DIR;
	const char *get_pat = NULL;
	const char *get_out = NULL;
	char factory_mac[18] = {0};
	bool has_factory_mac = false;

	struct fw_target defaults[] = {
		{ "rtecdc.bin",      "brcmfmac4325-sdio.bin",       false, false, false },
		{ "nvram.txt",       "brcmfmac4325-sdio.txt",       true,  true,  false },
		{ "BCM4325D1_*.hcd", "BCM4325D1.htc,rhodium.hcd",   false, false, false },
	};
	size_t n_defaults = sizeof(defaults) / sizeof(defaults[0]);

	if (argc >= 2 && (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0)) {
		usage(argv[0]);
		return 0;
	}

	if (argc >= 2 && strcmp(argv[1], "--list") == 0) {
		list_mode = true;
		if (argc >= 3)
			in_path = argv[2];
	} else if (argc >= 2 && strcmp(argv[1], "--bt-mac") == 0) {
		bt_mac_mode = true;
		if (argc >= 3)
			in_path = argv[2];
	} else if (argc >= 2 && strcmp(argv[1], "--get") == 0) {
		int i;

		if (argc < 4) {
			usage(argv[0]);
			return 2;
		}
		get_mode = true;
		get_pat = argv[2];
		get_out = argv[3];
		for (i = 4; i < argc; i++) {
			if (strcmp(argv[i], "--strip-cr") == 0)
				strip_cr = true;
			else if (strcmp(argv[i], "--patch-mac") == 0)
				patch_mac = true;
			else
				in_path = argv[i];
		}
	} else {
		if (argc >= 2)
			in_path = argv[1];
		if (argc >= 3)
			out_dir = argv[2];
		if (argc > 3) {
			usage(argv[0]);
			return 2;
		}
	}

	int fd = open(in_path, O_RDONLY);
	if (fd < 0) {
		perror(in_path);
		return 1;
	}

	if (bt_mac_mode) {
		char bt_mac[18];

		if (read_factory_bt_mac(fd, bt_mac) < 0) {
			fprintf(stderr,
				"error: factory Bluetooth BD_ADDR not found at +0x%llx\n",
				(unsigned long long)BT_BDADDR_OFFSET);
			close(fd);
			return 1;
		}
		printf("%s\n", bt_mac);
		close(fd);
		return 0;
	}

	struct imgfs_ctx ctx;
	memset(&ctx, 0, sizeof(ctx));
	if (imgfs_find_superblock(fd, in_path, &ctx) < 0) {
		close(fd);
		return 1;
	}

	if (!list_mode && (!get_mode || patch_mac)) {
		if (read_factory_wifi_mac(fd, factory_mac) == 0)
			has_factory_mac = true;
		else
			fprintf(stderr,
				"warning: factory Wi-Fi MAC not found at +0x%llx; keeping stock nvram.txt macaddr\n",
				(unsigned long long)WIFI_CALIB_OFFSET);
	}

	if (!list_mode && !get_mode) {
		if (mkdir_p(out_dir) < 0) {
			perror(out_dir);
			close(fd);
			return 1;
		}
	}

	uint8_t blk[IMGFS_SECTOR_SIZE];
	uint32_t blk_off = ctx.first_hdr_blk;
	int nblk = 0;
	bool get_found = false;
	int err = 0;

	while (blk_off && nblk < IMGFS_MAX_BLOCKS) {
		if (pread_full(fd, blk, sizeof(blk), ctx.base + blk_off) < 0) {
			fprintf(stderr, "error: failed to read IMGFS block 0x%x\n", blk_off);
			err = 1;
			break;
		}
		if (rd32(blk) != IMGFS_HDR_BLK_SIG)
			break;

		uint32_t next_blk = rd32(blk + 4);
		for (uint32_t cur = 8; cur + IMGFS_HDR_ENTRY_SIZE <= sizeof(blk);
		     cur += IMGFS_HDR_ENTRY_SIZE) {
			const uint8_t *hdr = blk + cur;
			char name[256];

			if (rd32(hdr) != IMGFS_FILE_HDR_SIG)
				continue;
			if (imgfs_read_name(&ctx, hdr, name, sizeof(name)) < 0)
				continue;

			if (list_mode) {
				printf("%10u  %s\n", rd32(hdr + 24), name);
				continue;
			}

			if (get_mode) {
				if (!get_found && name_matches(get_pat, name)) {
					const char *mac = (patch_mac && has_factory_mac) ?
							  factory_mac : NULL;
					if (imgfs_extract_file(&ctx, hdr, name,
							       get_out, strip_cr,
							       mac) < 0)
						err = 1;
					get_found = true;
				}
				continue;
			}

			for (size_t t = 0; t < n_defaults; t++) {
				char dst[512];
				const char *mac;

				if (defaults[t].extracted)
					continue;
				if (!name_matches(defaults[t].pattern, name))
					continue;
				snprintf(dst, sizeof(dst), "%s/%s",
					 out_dir, defaults[t].out_name);
				mac = (defaults[t].patch_mac && has_factory_mac) ?
				      factory_mac : NULL;
				if (imgfs_extract_file(&ctx, hdr, name,
						       dst, defaults[t].strip_cr,
						       mac) < 0)
					err = 1;
				else
					defaults[t].extracted = true;
			}
		}

		blk_off = next_blk;
		nblk++;
	}

	close(fd);

	if (list_mode)
		return err;

	if (get_mode) {
		if (!get_found) {
			fprintf(stderr, "error: '%s' not found in IMGFS\n", get_pat);
			return 1;
		}
		return err;
	}

	for (size_t t = 0; t < n_defaults; t++) {
		if (!defaults[t].extracted) {
			fprintf(stderr, "error: missing expected IMGFS blob '%s'\n",
				defaults[t].pattern);
			err = 1;
		}
	}

	return err;
}

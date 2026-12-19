/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Single-NCP-graph runner for global_isp.onnx on Samsung Exynos9820 (Makalu) NPU
 * via /dev/accel/accel0 (ONE MODEL_LOAD, ONE SUBMIT, ONE SYNCOBJ_WAIT).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include "../npu-bench/exynos_npu_lib.h"

struct address_vector { uint32_t index, m_addr, s_addr, size; };

struct bundle_hdr {
	uint32_t magic;
	uint32_t hdr_sz, body_off, body_sz, ncp_sz, weights_sz, io_sz;
	uint32_t av_off, n_ncp_relocs, n_param_relocs;
	uint32_t scene_in_sz, noise_in_sz;
	float s8_scale, n6_scale;
};

struct reloc_entry { uint32_t off, kind, addend; };

static int64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void patch_thumb_movw_movt(uint8_t *p, uint32_t val)
{
	uint16_t lo16 = (uint16_t)(val & 0xffffu);
	uint16_t hi16 = (uint16_t)((val >> 16) & 0xffffu);
	/* Read rd from existing movw lo halfword bits [11:8] */
	uint16_t old_lo;
	memcpy(&old_lo, p + 2, 2);
	uint16_t rd = (old_lo >> 8) & 0xfu;

	uint16_t hw[4];
	hw[0] = (uint16_t)(0xf240u | (((lo16 >> 11) & 1u) << 10) | ((lo16 >> 12) & 0xfu));
	hw[1] = (uint16_t)((((lo16 >> 8) & 7u) << 12) | (rd << 8) | (lo16 & 0xffu));
	hw[2] = (uint16_t)(0xf2c0u | (((hi16 >> 11) & 1u) << 10) | ((hi16 >> 12) & 0xfu));
	hw[3] = (uint16_t)((((hi16 >> 8) & 7u) << 12) | (rd << 8) | (hi16 & 0xffu));
	memcpy(p, hw, 8);
}

static void unpack_4bank_4x4(const int8_t *src, int8_t *dst_chw, int C, int H, int W)
{
	int cpb = C / 4;
	int hc = (H + 3) / 4;
	int wc = (W + 3) / 4;
	int ch_str = hc * wc * 16;
	int bank_str = ((cpb * ch_str) + 255) & ~255;

	for (int b = 0; b < 4; b++) {
		for (int lc = 0; lc < cpb; lc++) {
			int c = b * cpb + lc;
			const int8_t *ch = src + b * bank_str + lc * ch_str;
			for (int y = 0; y < H; y++) {
				int yc = y >> 2, ly = y & 3;
				for (int x = 0; x < W; x++) {
					int xc = x >> 2, lx = x & 3;
					dst_chw[(c * H + y) * W + x] =
						ch[((yc * wc + xc) << 4) + (ly << 2) + lx];
				}
			}
		}
	}
}

static void compare_tensor(const char *name, const int8_t *got, const int8_t *ref, int n)
{
	int exact = 0, max_diff = 0;
	double dot = 0, ng = 0, nr = 0, sum_abs = 0;
	for (int i = 0; i < n; i++) {
		int d = abs((int)got[i] - (int)ref[i]);
		if (d == 0) exact++;
		if (d > max_diff) max_diff = d;
		sum_abs += d;
		dot += (double)got[i] * (double)ref[i];
		ng += (double)got[i] * (double)got[i];
		nr += (double)ref[i] * (double)ref[i];
	}
	double cos = (ng > 0 && nr > 0) ? (dot / (sqrt(ng) * sqrt(nr))) : 0.0;
	printf("  %s (%d elems): exact=%d/%d (%.1f%%) max_diff=%d mae=%.3f cos=%.5f\n",
	       name, n, exact, n, 100.0 * exact / n, max_diff, sum_abs / n, cos);
	printf("    first 8 got: ");
	for (int i = 0; i < 8; i++) printf("%4d ", got[i]);
	printf("\n    first 8 ref: ");
	for (int i = 0; i < 8; i++) printf("%4d ", ref[i]);
	printf("\n");
}

static void set_npu_performance_mode(void)
{
	const char *govs[] = {
		"/sys/class/devfreq/19200000.npu/governor",
		"/sys/class/devfreq/bus-mif/governor",
	};
	for (size_t i = 0; i < sizeof(govs) / sizeof(govs[0]); i++) {
		FILE *f = fopen(govs[i], "w");
		if (f) {
			fputs("performance\n", f);
			fclose(f);
		}
	}
	FILE *f = fopen("/sys/class/devfreq/19200000.npu/cur_freq", "r");
	if (f) {
		unsigned long hz = 0;
		if (fscanf(f, "%lu", &hz) == 1)
			printf("NPU devfreq: %.0f MHz\n", hz / 1e6);
		fclose(f);
	}
}

int main(int argc, char **argv)
{
	const char *bundle_path = (argc > 1) ? argv[1] : "/tmp/global_isp_bundle.bin";
	const char *out_dump    = (argc > 2) ? argv[2] : "/tmp/npu_out.bin";
	int n_iters             = (argc > 3) ? atoi(argv[3]) : 3;

	set_npu_performance_mode();

	FILE *f = fopen(bundle_path, "rb");
	if (!f) { perror("fopen bundle"); return 1; }
	struct bundle_hdr bh;
	if (fread(&bh, sizeof(bh), 1, f) != 1 || bh.magic != 0x47495350u) {
		fprintf(stderr, "Invalid bundle header\n");
		return 1;
	}
	printf("Loaded bundle: ncp=%u B (hdr=%u body=%u), weights=%u KiB, io=%u KiB\n",
	       bh.ncp_sz, bh.hdr_sz, bh.body_sz, bh.weights_sz / 1024, bh.io_sz / 1024);

	struct reloc_entry *ncp_rel = malloc(bh.n_ncp_relocs * sizeof(*ncp_rel));
	struct reloc_entry *par_rel = malloc(bh.n_param_relocs * sizeof(*par_rel));
	fread(ncp_rel, sizeof(*ncp_rel), bh.n_ncp_relocs, f);
	fread(par_rel, sizeof(*par_rel), bh.n_param_relocs, f);

	int fd = open("/dev/accel/accel0", O_RDWR);
	if (fd < 0) { perror("open /dev/accel/accel0"); return 1; }

	struct drm_exynos_npu_bo_create r_w = { .size = bh.weights_sz };
	struct drm_exynos_npu_bo_create r_io = { .size = bh.io_sz };
	struct drm_exynos_npu_bo_create r_ncp = { .size = bh.ncp_sz };
	struct drm_exynos_npu_bo_create r_fav = { .size = 4096 };
	if (ioctl(fd, DRM_IOCTL_EXYNOS_NPU_BO_CREATE, &r_w) < 0 ||
	    ioctl(fd, DRM_IOCTL_EXYNOS_NPU_BO_CREATE, &r_io) < 0 ||
	    ioctl(fd, DRM_IOCTL_EXYNOS_NPU_BO_CREATE, &r_ncp) < 0 ||
	    ioctl(fd, DRM_IOCTL_EXYNOS_NPU_BO_CREATE, &r_fav) < 0) {
		perror("BO_CREATE");
		return 1;
	}
	uint8_t *wp  = mmap(NULL, r_w.size,   PROT_READ|PROT_WRITE, MAP_SHARED, fd, r_w.mmap_offset);
	uint8_t *iop = mmap(NULL, r_io.size,  PROT_READ|PROT_WRITE, MAP_SHARED, fd, r_io.mmap_offset);
	uint8_t *np  = mmap(NULL, r_ncp.size, PROT_READ|PROT_WRITE, MAP_SHARED, fd, r_ncp.mmap_offset);
	uint8_t *fp  = mmap(NULL, r_fav.size, PROT_READ|PROT_WRITE, MAP_SHARED, fd, r_fav.mmap_offset);
	memset(iop, 0, r_io.size);

	if (fread(np, 1, bh.ncp_sz, f) != bh.ncp_sz ||
	    fread(wp, 1, bh.weights_sz, f) != bh.weights_sz ||
	    fread(iop + 0x000000, 1, bh.scene_in_sz, f) != bh.scene_in_sz ||
	    fread(iop + 0x300000, 1, bh.noise_in_sz, f) != bh.noise_in_sz) {
		fprintf(stderr, "Short read on bundle\n");
		return 1;
	}

	int8_t *sim_s8 = malloc(192 * 8 * 8);
	int8_t *sim_n6 = malloc(64 * 8 * 8);
	if (fread(sim_s8, 1, 192 * 8 * 8, f) != 192 * 8 * 8 ||
	    fread(sim_n6, 1, 64 * 8 * 8, f) != 64 * 8 * 8) {
		fprintf(stderr, "Short read on reference tensors\n");
		return 1;
	}
	fclose(f);

	/* Patch address_vector with live IOVAs */
	uint32_t bases[2] = { (uint32_t)r_w.dma_addr, (uint32_t)r_io.dma_addr };
	struct address_vector *av = (struct address_vector *)(np + bh.av_off);
	av[0].m_addr = (uint32_t)r_w.dma_addr;
	av[1].m_addr = (uint32_t)r_io.dma_addr;
	av[2].m_addr = (uint32_t)r_ncp.dma_addr + bh.body_off;
	memcpy(fp, av, 3 * sizeof(struct address_vector));

	/* Patch relocations in weights_bo (PostProcParams) and ncp_bo (Thumb-2 movw/movt) */
	for (uint32_t i = 0; i < bh.n_param_relocs; i++) {
		uint32_t val = bases[par_rel[i].kind] + par_rel[i].addend;
		memcpy(wp + par_rel[i].off, &val, 4);
	}
	for (uint32_t i = 0; i < bh.n_ncp_relocs; i++) {
		uint32_t val = bases[ncp_rel[i].kind] + ncp_rel[i].addend;
		patch_thumb_movw_movt(np + ncp_rel[i].off, val);
	}
	__sync_synchronize();

	/* ONE MODEL_LOAD */
	struct drm_exynos_npu_model_load ml = {
		.ncp_bo_handle = r_ncp.handle,
		.ncp_offset = 0,
		.ncp_hdr_size = bh.hdr_sz,
	};
	if (ioctl(fd, DRM_IOCTL_EXYNOS_NPU_MODEL_LOAD, &ml) < 0) {
		fprintf(stderr, "MODEL_LOAD failed: %s (fw_err=%#x)\n", strerror(errno), ml.fw_error);
		return 1;
	}
	printf("MODEL_LOAD OK (model_id=%u, w_iova=%#llx, io_iova=%#llx, ncp_iova=%#llx)\n",
	       ml.model_id, (unsigned long long)r_w.dma_addr,
	       (unsigned long long)r_io.dma_addr, (unsigned long long)r_ncp.dma_addr);

	struct drm_syncobj_create sc = {};
	ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc);
	struct drm_exynos_npu_bo_ref refs[2] = {
		{ .handle = r_w.handle,  .flags = DRM_EXYNOS_NPU_BO_REF_READ },
		{ .handle = r_io.handle, .flags = DRM_EXYNOS_NPU_BO_REF_WRITE },
	};

	double best_ms = 1e9;
	for (int it = 0; it < n_iters; it++) {
		struct drm_exynos_npu_submit sreq = {
			.model_id = ml.model_id,
			.frame_av_bo = r_fav.handle,
			.frame_av_cnt = 3,
			.bo_count = 2,
			.bos = (uintptr_t)refs,
			.out_sync = sc.handle,
		};
		int64_t t0 = now_ns();
		if (ioctl(fd, DRM_IOCTL_EXYNOS_NPU_SUBMIT, &sreq) < 0) {
			perror("SUBMIT");
			return 1;
		}
		struct drm_syncobj_wait sw = {
			.handles = (uintptr_t)&sc.handle,
			.count_handles = 1,
			.timeout_nsec = now_ns() + 10000000000LL,
			.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
		};
		if (ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) < 0) {
			perror("SYNCOBJ_WAIT");
			return 1;
		}
		int64_t t1 = now_ns();
		double ms = (double)(t1 - t0) / 1e6;
		if (ms < best_ms) best_ms = ms;
		printf("  run %d/%d: %.2f ms (%.1f FPS)\n", it + 1, n_iters, ms, 1000.0 / ms);
	}

	int8_t *got_s8 = malloc(192 * 8 * 8);
	int8_t *got_n6 = malloc(64 * 8 * 8);
	unpack_4bank_4x4((const int8_t *)(iop + 0x340000), got_s8, 192, 8, 8);
	unpack_4bank_4x4((const int8_t *)(iop + 0x350000), got_n6, 64, 8, 8);

	printf("\nHardware vs int8 simulator verification (best %.2f ms / %.1f FPS):\n", best_ms, 1000.0 / best_ms);
	compare_tensor("scene_enc L8 (silu_8)", got_s8, sim_s8, 192 * 8 * 8);
	compare_tensor("noise_enc N6 (silu_16)", got_n6, sim_n6, 64 * 8 * 8);

	FILE *of = fopen(out_dump, "wb");
	if (of) {
		fwrite(got_s8, 1, 192 * 8 * 8, of);
		fwrite(got_n6, 1, 64 * 8 * 8, of);
		fclose(of);
	}

	struct drm_exynos_npu_model_unload mu = { .model_id = ml.model_id };
	ioctl(fd, DRM_IOCTL_EXYNOS_NPU_MODEL_UNLOAD, &mu);
	return 0;
}

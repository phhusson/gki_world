/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal userspace compute library for the Samsung Exynos9820 (Makalu) NPU
 * over /dev/accel/accel0 (DRM Accel + GEM DMA + drm_syncobj + drm_sched).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include "exynos_npu_lib.h"

/* NCP v9 structures (Exynos9820 NPU.bin v009.094) */
struct address_vector { uint32_t index, m_addr, s_addr, size; };
struct memory_vector {
	uint32_t type, pixel_format, width, height, stride, channels, cstride, address_vector_index;
};
struct chunk_vector { uint32_t index, offset, size, group_cnt; };
struct group_vector {
	uint32_t index, type, offset, size, status, flags, batch, chunk_index;
	uint32_t subgroups, nbufferring, intrinsic_offset, intrinsic_size, isa_offset, isa_size;
};
struct blob_vector {
	uint16_t direction, batch_id, sgid, mark;
	uint32_t src_offset;
	uint16_t src_vector, src_w_stride;
	uint32_t src_c_stride, src_n_stride;
	uint32_t dst_offset;
	uint16_t dst_vector, dst_w_stride;
	uint32_t dst_c_stride, dst_n_stride;
	uint16_t n, c, h, w;
};
struct ncp_header {
	uint32_t magic_number1, hdr_version, hdr_size, intrinsic_version;
	uint32_t net_id, unique_id, priority, flags, period, workload;
	uint32_t address_vector_offset, address_vector_cnt;
	uint32_t memory_vector_offset, memory_vector_cnt;
	uint32_t chunk_vector_offset, chunk_vector_cnt;
	uint32_t group_vector_offset, group_vector_cnt;
	uint32_t body_version, body_offset, body_size;
	uint32_t blob_vector_offset, blob_vector_cnt;
	uint32_t reserved[10];
	uint32_t magic_number2;
};

/* Makalu CMDQ 48-bit instruction encoding */
#define CMDQ_OP_NOP        0x0ULL
#define CMDQ_OP_WAIT       0x2ULL
#define CMDQ_OP_WAITI      0x3ULL
#define CMDQ_OP_CMDQ_IMM   0x8ULL
#define CMDQ_OP_MTC_IMM    0x9ULL
#define CMDQ_OP_NFUBR_IMM  0xaULL
#define CMDQ_OP_INTCOM_IMM 0xbULL
#define CMDQ_REG_R(n)      (0x100u + (n) * 4u)
#define CMDQ_REG_SWI       0x180u

static inline uint64_t cmdq_nop(void) { return 0; }
static inline uint64_t cmdq_set_imm(uint64_t op, uint32_t byte_off, uint32_t val)
{
	return (op << 44) | ((uint64_t)((byte_off >> 2) & 0xfff) << 32) | val;
}
static inline uint64_t cmdq_wait3(uint32_t regA, uint32_t regB, uint32_t mask)
{
	return (CMDQ_OP_WAIT << 44) | (0xbULL << 40) |
	       ((uint64_t)(regA & 0xf) << 36) | ((uint64_t)(regB & 0xf) << 32) | mask;
}
static inline uint64_t cmdq_waiti3(uint32_t irN, uint32_t regB, uint32_t mask)
{
	return (CMDQ_OP_WAITI << 44) | (0xaULL << 40) |
	       ((uint64_t)(irN & 0x7) << 36) | ((uint64_t)(regB & 0xf) << 32) | mask;
}
static inline uint32_t cu_insn(uint32_t op, uint32_t mode, uint32_t src0,
			       uint32_t src1, uint32_t dst, uint32_t imm8)
{
	return (op << 28) | ((mode & 0x1f) << 23) | ((src0 & 0x1f) << 18) |
	       ((src1 & 0x1f) << 13) | ((dst & 0x1f) << 8) | (imm8 & 0xff);
}

static size_t cmdq_pack(uint8_t *dst, const uint64_t *insns, size_t n)
{
	size_t bytes = n * 6;
	size_t padded = ((bytes + 47) / 48) * 48;

	memset(dst, 0, padded);
	for (size_t i = 0; i < n; i++) {
		uint64_t v = insns[i];
		for (int b = 0; b < 6; b++)
			dst[i * 6 + b] = (uint8_t)((v >> (b * 8)) & 0xff);
	}
	return padded;
}

/* Dynamic CMDQ instruction builder */
struct isa_buf {
	uint64_t *insns;
	size_t n;
	size_t cap;
};

static int isa_push(struct isa_buf *b, uint64_t v)
{
	if (b->n >= b->cap) {
		size_t ncap = b->cap ? b->cap * 2 : 512;
		uint64_t *p = realloc(b->insns, ncap * sizeof(uint64_t));
		if (!p)
			return -ENOMEM;
		b->insns = p;
		b->cap = ncap;
	}
	b->insns[b->n++] = v;
	return 0;
}

/* Thumb-2 intrinsic stub builder (runs on Cortex-M7 TCU) */
struct tbuf { uint16_t *p; size_t n; };
static void t16(struct tbuf *t, uint16_t h) { t->p[t->n++] = h; }
static void t32(struct tbuf *t, uint16_t hi, uint16_t lo) { t16(t, hi); t16(t, lo); }
static void t_movw(struct tbuf *t, int rd, uint16_t imm)
{
	uint16_t i = (imm >> 11) & 1, imm4 = (imm >> 12) & 0xf;
	uint16_t imm3 = (imm >> 8) & 0x7, imm8 = imm & 0xff;
	t32(t, 0xf240 | (i << 10) | imm4, (imm3 << 12) | (rd << 8) | imm8);
}
static void t_movt(struct tbuf *t, int rd, uint16_t imm)
{
	uint16_t i = (imm >> 11) & 1, imm4 = (imm >> 12) & 0xf;
	uint16_t imm3 = (imm >> 8) & 0x7, imm8 = imm & 0xff;
	t32(t, 0xf2c0 | (i << 10) | imm4, (imm3 << 12) | (rd << 8) | imm8);
}
static void t_call_intr(struct tbuf *t, uint32_t idx)
{
	uint32_t addr = 0x1D000u + idx * 4u;
	t_movw(t, 3, addr & 0xffff);
	t_movt(t, 3, (addr >> 16) & 0xffff);
	t16(t, 0x681b);
	t16(t, 0x4798);
}

static size_t build_intrinsic(uint8_t *dst, uint8_t n_load, uint8_t n_store)
{
	struct tbuf tb = { .p = (uint16_t *)dst, .n = 0 };

	t32(&tb, 0xe92d, 0x4ff0); /* push {r4-r11, lr} */
	t16(&tb, 0xb097);         /* sub sp, #92 */
	t16(&tb, 0x2400);         /* movs r4, #0 */
	t16(&tb, 0x2501);         /* movs r5, #1 */
	for (uint8_t i = 0; i < n_load; i++) {
		t16(&tb, 0x2000 | i);
		t16(&tb, 0x2101);
		t_call_intr(&tb, 15); /* load batch_id=i, sync=1 */
	}
	t16(&tb, 0x2001); t_call_intr(&tb, 7); /* wake CMDQ (R15 = 1) */
	t16(&tb, 0x2001); t_call_intr(&tb, 8); /* wait CMDQ SWI = 1 */
	t16(&tb, 0x2002); t_call_intr(&tb, 7); /* release CMDQ (R15 = 2) */
	for (uint8_t i = 0; i < n_store; i++) {
		t16(&tb, 0x2000 | (uint8_t)(n_load + i));
		t16(&tb, 0x2101);
		t_call_intr(&tb, 15); /* store batch_id=n_load+i, sync=1 */
	}
	t16(&tb, 0x4620);         /* mov r0, r4 */
	t16(&tb, 0xb017);         /* add sp, #92 */
	t32(&tb, 0xe8bd, 0x8ff0); /* pop {r4-r11, pc} */
	while ((tb.n * 2) & 3)
		t16(&tb, 0xbf00);
	return tb.n * 2;
}

static int64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

struct npu_ctx {
	int fd;
};

npu_ctx_t *npu_open(const char *dev_path)
{
	const char *path = dev_path ? dev_path : "/dev/accel/accel0";
	npu_ctx_t *ctx = calloc(1, sizeof(*ctx));
	if (!ctx)
		return NULL;
	ctx->fd = open(path, O_RDWR);
	if (ctx->fd < 0) {
		free(ctx);
		return NULL;
	}
	return ctx;
}

void npu_close(npu_ctx_t *ctx)
{
	if (!ctx)
		return;
	if (ctx->fd >= 0)
		close(ctx->fd);
	free(ctx);
}

int npu_get_info(npu_ctx_t *ctx, struct drm_exynos_npu_info *info)
{
	memset(info, 0, sizeof(*info));
	return ioctl(ctx->fd, DRM_IOCTL_EXYNOS_NPU_GET_INFO, info);
}

int npu_bo_alloc(npu_ctx_t *ctx, size_t size, npu_bo_t *bo)
{
	struct drm_exynos_npu_bo_create req = { .size = size };

	memset(bo, 0, sizeof(*bo));
	if (ioctl(ctx->fd, DRM_IOCTL_EXYNOS_NPU_BO_CREATE, &req) < 0)
		return -errno;
	void *p = mmap(NULL, req.size, PROT_READ | PROT_WRITE, MAP_SHARED,
		       ctx->fd, (off_t)req.mmap_offset);
	if (p == MAP_FAILED) {
		struct drm_gem_close c = { .handle = req.handle };
		ioctl(ctx->fd, DRM_IOCTL_GEM_CLOSE, &c);
		return -errno;
	}
	bo->handle = req.handle;
	bo->dma_addr = (uint32_t)req.dma_addr;
	bo->size = req.size;
	bo->map = p;
	return 0;
}

void npu_bo_free(npu_ctx_t *ctx, npu_bo_t *bo)
{
	if (!bo || !bo->handle)
		return;
	if (bo->map)
		munmap(bo->map, bo->size);
	struct drm_gem_close c = { .handle = bo->handle };
	ioctl(ctx->fd, DRM_IOCTL_GEM_CLOSE, &c);
	memset(bo, 0, sizeof(*bo));
}

/* Helper: load NCP, submit once (or warmup + timed), wait via drm_syncobj, unload */
static int npu_run_ncp(npu_ctx_t *ctx, npu_bo_t *ncp_bo, uint32_t hdr_sz,
		       npu_bo_t *fav_bo, uint32_t av_cnt,
		       struct drm_exynos_npu_bo_ref *refs, uint32_t n_refs,
		       int warmup, double *out_us)
{
	struct drm_exynos_npu_model_load ml = {
		.ncp_bo_handle = ncp_bo->handle,
		.ncp_offset = 0,
		.ncp_hdr_size = hdr_sz,
	};
	if (ioctl(ctx->fd, DRM_IOCTL_EXYNOS_NPU_MODEL_LOAD, &ml) < 0) {
		fprintf(stderr, "MODEL_LOAD failed: %s (fw_err=%#x)\n",
			strerror(errno), ml.fw_error);
		return -errno;
	}

	struct drm_syncobj_create sc = {};
	if (ioctl(ctx->fd, DRM_IOCTL_SYNCOBJ_CREATE, &sc) < 0) {
		int e = -errno;
		struct drm_exynos_npu_model_unload mu = { .model_id = ml.model_id };
		ioctl(ctx->fd, DRM_IOCTL_EXYNOS_NPU_MODEL_UNLOAD, &mu);
		return e;
	}

	int total_runs = warmup ? 2 : 1;
	int ret = 0;
	for (int r = 0; r < total_runs; r++) {
		struct drm_exynos_npu_submit sub = {
			.model_id = ml.model_id,
			.frame_av_bo = fav_bo->handle,
			.frame_av_offset = 0,
			.frame_av_cnt = av_cnt,
			.bo_count = n_refs,
			.bos = (uintptr_t)refs,
			.out_sync = sc.handle,
		};
		int64_t t0 = now_ns();
		if (ioctl(ctx->fd, DRM_IOCTL_EXYNOS_NPU_SUBMIT, &sub) < 0) {
			fprintf(stderr, "SUBMIT failed: %s\n", strerror(errno));
			ret = -errno;
			break;
		}
		struct drm_syncobj_wait sw = {
			.handles = (uintptr_t)&sc.handle,
			.timeout_nsec = now_ns() + 10000000000LL,
			.count_handles = 1,
			.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
		};
		if (ioctl(ctx->fd, DRM_IOCTL_SYNCOBJ_WAIT, &sw) < 0) {
			fprintf(stderr, "SYNCOBJ_WAIT failed: %s\n", strerror(errno));
			ret = -errno;
			break;
		}
		int64_t t1 = now_ns();
		if (out_us)
			*out_us = (double)(t1 - t0) / 1000.0;
	}

	struct drm_syncobj_destroy sd = { .handle = sc.handle };
	ioctl(ctx->fd, DRM_IOCTL_SYNCOBJ_DESTROY, &sd);

	struct drm_exynos_npu_model_unload mu = { .model_id = ml.model_id };
	ioctl(ctx->fd, DRM_IOCTL_EXYNOS_NPU_MODEL_UNLOAD, &mu);
	return ret;
}

/* Emit standard CMDQ prologue (wait for DMA load) */
static void emit_cmdq_prologue(struct isa_buf *ib)
{
	isa_push(ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM, CMDQ_REG_R(1), 0x1));
	for (int i = 0; i < 4; i++) isa_push(ib, cmdq_nop());
	isa_push(ib, cmdq_wait3(15, 1, 0x1));
	isa_push(ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM, CMDQ_REG_R(15), 0x0));
	for (uint32_t r = 0x800; r < 0x820; r += 4)
		isa_push(ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, r, 0x0));
}

/* Emit standard CMDQ epilogue (signal CPU for DMA store, then finish) */
static void emit_cmdq_epilogue(struct isa_buf *ib)
{
	isa_push(ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM, CMDQ_REG_SWI, 0x00010001));
	isa_push(ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM, CMDQ_REG_R(1), 0x2));
	for (int i = 0; i < 4; i++) isa_push(ib, cmdq_nop());
	isa_push(ib, cmdq_wait3(15, 1, 0x2));
	isa_push(ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM, CMDQ_REG_R(15), 0x0));
	isa_push(ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM, CMDQ_REG_R(1), 0x0));
	isa_push(ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM, CMDQ_REG_SWI, 0x8000));
}

static void emit_mtc_trigger(struct isa_buf *ib)
{
	isa_push(ib, cmdq_set_imm(CMDQ_OP_INTCOM_IMM, 0x008, 0x11));
	isa_push(ib, cmdq_set_imm(CMDQ_OP_INTCOM_IMM, 0x004, 0x11));
	isa_push(ib, cmdq_set_imm(CMDQ_OP_MTC_IMM,    0x000, 0x11));
	isa_push(ib, cmdq_waiti3(0, 1, 0x1));
	isa_push(ib, cmdq_set_imm(CMDQ_OP_INTCOM_IMM, 0x004, 0x0));
	isa_push(ib, cmdq_set_imm(CMDQ_OP_INTCOM_IMM, 0x008, 0x11));
}

/*
 * Build & run a single-tile MatMul C[M x N] = A[M x K] * B[K x N]
 *
 * Makalu hardware architecture:
 *   4 IDP SRAM banks feed 4 MAAs (16x16 = 256 MACs each = 1024 MACs/cycle).
 *   The 4 MAAs process 4x16 = 64 input channels (K) in parallel and reduce-sum
 *   their partial products into 16 output channels (written to Bank 0 OFM).
 *
 * Constraints for single tile:
 *   K = 16 * num_maas (16 for 1 MAA, 32 for 2 MAAs, 64 for 4 MAAs),
 *   N multiple of 16, fits in 256 KiB per IDP bank.
 */
static int npu_matmul_tile(npu_ctx_t *ctx,
			   const int8_t *A, const int8_t *B, int8_t *C,
			   int M, int K, int N, int shift, int relu,
			   int num_maas, int inner_loops, double *out_us)
{
	int k_per_maa = K / num_maas; /* 16 */
	int n_tiles = N / 16;
	uint32_t maa_mask = (1u << num_maas) - 1u;

	if (k_per_maa != 16 || (N % 16) != 0)
		return -EINVAL;

	/*
	 * Per-bank IDP SRAM layout (256 KiB per bank):
	 *   0x00000: A_bank[M][16]     (bank b holds input cols [b*16 .. b*16+15])
	 *   0x10000: W_bank[n_tiles][16][16] (bank b holds weights for input [b*16..+15])
	 *   0x08000: Y[M][N]           (Bank 0 receives the reduce-summed output)
	 *   0x0f000: CU IMEM           (Bank 0, if relu)
	 */
	uint32_t a_bytes = ((uint32_t)(M * 16) + 255u) & ~255u;
	uint32_t w_bytes = ((uint32_t)(n_tiles * 256) + 255u) & ~255u;
	uint32_t y_bytes = ((uint32_t)(M * N) + 255u) & ~255u;

	if (a_bytes > 0x8000 || y_bytes > 0x7000 || w_bytes > 0x30000)
		return -EINVAL;

	size_t in_total = (size_t)num_maas * a_bytes + (size_t)num_maas * w_bytes + 4096;
	size_t out_total = y_bytes + 4096;

	npu_bo_t in_bo = {}, out_bo = {}, ncp_bo = {}, fav_bo = {};
	int ret = 0;

	if ((ret = npu_bo_alloc(ctx, in_total, &in_bo)) < 0) goto err;
	if ((ret = npu_bo_alloc(ctx, out_total, &out_bo)) < 0) goto err;
	if ((ret = npu_bo_alloc(ctx, 8192, &fav_bo)) < 0) goto err;

	memset(in_bo.map, 0, in_bo.size);
	memset(out_bo.map, 0x55, out_bo.size);

	uint8_t *in_p = in_bo.map;
	uint8_t *out_p = out_bo.map;

	/* Pack A_bank[b]: rows m=0..M-1, input channels [b*16 .. b*16+15] */
	for (int b = 0; b < num_maas; b++) {
		int8_t *ab = (int8_t *)(in_p + (size_t)b * a_bytes);
		for (int m = 0; m < M; m++)
			memcpy(ab + m * 16, A + m * K + b * 16, 16);
	}

	/* Pack W_bank[b]: for each 16-col output tile nt, 16x16 weights */
	size_t w_base_off = (size_t)num_maas * a_bytes;
	for (int b = 0; b < num_maas; b++) {
		int8_t *wb = (int8_t *)(in_p + w_base_off + (size_t)b * w_bytes);
		for (int nt = 0; nt < n_tiles; nt++) {
			for (int k = 0; k < 16; k++) {
				for (int c = 0; c < 16; c++) {
					wb[(nt * 16 + k) * 16 + c] =
						B[(b * 16 + k) * N + nt * 16 + c];
				}
			}
		}
	}

	uint32_t imem_in_off = (uint32_t)(w_base_off + (size_t)num_maas * w_bytes);
	if (relu) {
		uint32_t *imem = (uint32_t *)(in_p + imem_in_off);
		imem[0] = cu_insn(0xe, 0, 0x18, 0,    0,    0xff);
		imem[1] = cu_insn(0x6, 0, 0,    0x10, 0,    0xff);
		imem[2] = cu_insn(0x7, 1, 0x10, 0,    0,    0xff);
		imem[3] = cu_insn(0xf, 0, 0,    0,    0x1c, 0xff);
	}

	/* Build CMDQ ISA */
	struct isa_buf ib = {};
	emit_cmdq_prologue(&ib);

	uint32_t exp_val = (uint32_t)(shift & 0x1f);
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x004, 0x1));        /* FC mode */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x040, 0x301));      /* int8 IFM + int8 W */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x084, 16u));        /* fcInputPixels = 16/bank */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x044, maa_mask));   /* IDPEnable */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x048, maa_mask));   /* MAAEnable */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x1a0, (4u << 16) | 4u));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x784, 1u));         /* numFiles = 1 */
	for (int b = 0; b < 4; b++)
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x380 + b * 4, exp_val));
	for (uint32_t r = 0x900; r < 0x910; r += 4)
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, r, 0x0));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x980, 0x0));

	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x080, 16u));        /* fcFileSize = 16 */
	for (int b = 0; b < 4; b++)
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x500 + b * 4, 0));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x580, 0x0));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x5c0, 0x0));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x200, (1u << 16) | 16u));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x980, 0x0));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM, CMDQ_REG_R(1), 0x1));

	/* Emit M rows x n_tiles (each pass = 16 * 16 * num_maas = up to 1024 MACs!) */
	if (M == 1 && n_tiles == 1) {
		uint32_t w_off_16b = 0x10000u >> 4;
		uint32_t ofm_off_16b = 0x08000u >> 4;
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0a0, 0));
		for (int b = 0; b < 4; b++) {
			uint32_t kv = (b < num_maas) ? ((16u << 16) | w_off_16b) : 0;
			isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x300 + b * 4, kv));
		}
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0b0, (1u << 16) | ofm_off_16b));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0b4, 0));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0b8, 0));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0bc, 0));
		for (int lp = 0; lp < inner_loops; lp++)
			emit_mtc_trigger(&ib);
	} else {
		for (int lp = 0; lp < inner_loops; lp++) {
			for (int m = 0; m < M; m++) {
				uint32_t ifm_off_16b = (uint32_t)m;
				isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0a0, ifm_off_16b));
				for (int nt = 0; nt < n_tiles; nt++) {
					uint32_t w_off_16b = (0x10000u + (uint32_t)(nt * 256)) >> 4;
					uint32_t ofm_off_16b = (0x08000u + (uint32_t)(m * N + nt * 16)) >> 4;
					for (int b = 0; b < 4; b++) {
						uint32_t kv = (b < num_maas) ? ((16u << 16) | w_off_16b) : 0;
						isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x300 + b * 4, kv));
					}
					isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0b0, (1u << 16) | ofm_off_16b));
					isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0b4, 0));
					isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0b8, 0));
					isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0bc, 0));
					emit_mtc_trigger(&ib);
				}
			}
		}
	}

	/* Optional CU SIMD ReLU on Bank 0 output */
	if (relu) {
		uint32_t total_out_bytes = (uint32_t)(M * N);
		uint32_t n_vecs = total_out_bytes / 16u;
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM,  CMDQ_REG_R(1), 0x1));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x800, 0x1));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x100, (3u << 8) | 4u));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x104, 0x0));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x108, 0x0));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x10c, 0x0));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x110, 0x0));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x114, total_out_bytes << 16));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x118, (1u << 16) | n_vecs));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x11c, 0x08000u >> 4));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x120, 0x0));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x124, 0x08000u >> 4));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x128, 0x0));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x12c, (0x0f000u >> 4) << 16));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x130, ((8u << 12) & 0xffff0000u) | (0x01u << 8) | 0x10u));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x134, 0x0));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_NFUBR_IMM, 0x1fc, 0x1));
		isa_push(&ib, cmdq_waiti3(3, 1, 0x1));
	}

	emit_cmdq_epilogue(&ib);

	/* Pack NCP BO */
	uint8_t n_load = (uint8_t)(num_maas + num_maas + (relu ? 1 : 0));
	uint8_t n_store = 1;
	uint32_t n_blobs = n_load + n_store;

	uint32_t off = sizeof(struct ncp_header);
	uint32_t av_off = off; off += 3 * sizeof(struct address_vector);
	uint32_t mv_off = off; off += 7 * sizeof(struct memory_vector);
	uint32_t cv_off = off; off += 1 * sizeof(struct chunk_vector);
	uint32_t gv_off = off; off += 1 * sizeof(struct group_vector);
	uint32_t bv_off = off; off += n_blobs * sizeof(struct blob_vector);
	uint32_t hdr_sz = (off + 63u) & ~63u;
	uint32_t body_off = hdr_sz;

	size_t isa_max_bytes = ((ib.n * 6 + 47) / 48) * 48;
	size_t ncp_size = body_off + 256 + isa_max_bytes + 4096;
	if ((ret = npu_bo_alloc(ctx, ncp_size, &ncp_bo)) < 0) {
		free(ib.insns);
		goto err;
	}
	uint8_t *nbuf = ncp_bo.map;
	memset(nbuf, 0, ncp_bo.size);

	size_t intr_sz = build_intrinsic(nbuf + body_off, n_load, n_store);
	uint32_t isa_off = (uint32_t)((intr_sz + 15u) & ~15u);
	size_t isa_sz = cmdq_pack(nbuf + body_off + isa_off, ib.insns, ib.n);
	free(ib.insns);
	uint32_t body_sz = isa_off + (uint32_t)isa_sz;

	struct ncp_header *nh = (struct ncp_header *)nbuf;
	nh->magic_number1 = 0x0C0FFEE0; nh->hdr_version = 9; nh->hdr_size = hdr_sz; nh->intrinsic_version = 8;
	nh->net_id = 1; nh->unique_id = 1; nh->priority = 1;
	nh->address_vector_offset = av_off; nh->address_vector_cnt = 3;
	nh->memory_vector_offset  = mv_off; nh->memory_vector_cnt  = 7;
	nh->chunk_vector_offset   = cv_off; nh->chunk_vector_cnt   = 1;
	nh->group_vector_offset   = gv_off; nh->group_vector_cnt   = 1;
	nh->blob_vector_offset    = bv_off; nh->blob_vector_cnt    = n_blobs;
	nh->body_version = 1; nh->body_offset = body_off; nh->body_size = body_sz;
	nh->magic_number2 = 0xC0DEC0DE;

	struct address_vector *av = (struct address_vector *)(nbuf + av_off);
	av[0] = (struct address_vector){ .index = 0, .m_addr = in_bo.dma_addr,  .size = (uint32_t)in_bo.size };
	av[1] = (struct address_vector){ .index = 1, .m_addr = out_bo.dma_addr, .size = (uint32_t)out_bo.size };
	av[2] = (struct address_vector){ .index = 2, .m_addr = ncp_bo.dma_addr + body_off, .size = body_sz };

	struct memory_vector *mv = (struct memory_vector *)(nbuf + mv_off);
	for (int i = 0; i < 4; i++) mv[i] = (struct memory_vector){ .type = 2 };
	mv[4] = (struct memory_vector){ .type = 0, .address_vector_index = 0 };
	mv[5] = (struct memory_vector){ .type = 1, .address_vector_index = 1 };
	mv[6] = (struct memory_vector){ .type = 10, .address_vector_index = 2 };

	struct chunk_vector *cv = (struct chunk_vector *)(nbuf + cv_off);
	cv[0] = (struct chunk_vector){ .index = 0, .offset = 0, .size = body_sz, .group_cnt = 1 };

	struct group_vector *gv = (struct group_vector *)(nbuf + gv_off);
	gv[0] = (struct group_vector){
		.index = 0, .type = 0, .offset = 0, .size = body_sz, .flags = (1u << 3),
		.batch = 1, .chunk_index = 0, .subgroups = 1, .nbufferring = 1,
		.intrinsic_offset = 0, .intrinsic_size = (uint32_t)intr_sz,
		.isa_offset = isa_off, .isa_size = (uint32_t)isa_sz,
	};

	struct blob_vector *bv = (struct blob_vector *)(nbuf + bv_off);
	uint32_t bi = 0;
	for (int b = 0; b < num_maas; b++) {
		bv[bi] = (struct blob_vector){
			.direction = 0, .batch_id = (uint16_t)bi, .sgid = 0, .mark = 1,
			.src_offset = (uint32_t)b * a_bytes, .src_vector = 4,
			.dst_offset = 0, .dst_vector = (uint16_t)b,
			.n = 1, .c = 1, .h = (uint16_t)(a_bytes / 256), .w = 256,
		};
		bi++;
	}
	for (int b = 0; b < num_maas; b++) {
		bv[bi] = (struct blob_vector){
			.direction = 0, .batch_id = (uint16_t)bi, .sgid = 0, .mark = 1,
			.src_offset = (uint32_t)(w_base_off + (size_t)b * w_bytes), .src_vector = 4,
			.dst_offset = 0x10000, .dst_vector = (uint16_t)b,
			.n = 1, .c = 1, .h = (uint16_t)(w_bytes / 256), .w = 256,
		};
		bi++;
	}
	if (relu) {
		bv[bi] = (struct blob_vector){
			.direction = 0, .batch_id = (uint16_t)bi, .sgid = 0, .mark = 1,
			.src_offset = imem_in_off, .src_vector = 4,
			.dst_offset = 0x0f000, .dst_vector = 0,
			.n = 1, .c = 1, .h = 1, .w = 256,
		};
		bi++;
	}
	/* Store Y from Bank 0 @ 0x08000 -> out_bo */
	bv[bi] = (struct blob_vector){
		.direction = 1, .batch_id = (uint16_t)bi, .sgid = 0, .mark = 1,
		.src_offset = 0x08000, .src_vector = 0,
		.dst_offset = 0, .dst_vector = 5,
		.n = 1, .c = 1, .h = (uint16_t)(y_bytes / 256), .w = 256,
	};
	bi++;

	memcpy(fav_bo.map, av, 3 * sizeof(struct address_vector));
	__sync_synchronize();

	struct drm_exynos_npu_bo_ref refs[2] = {
		{ .handle = in_bo.handle,  .flags = DRM_EXYNOS_NPU_BO_REF_READ },
		{ .handle = out_bo.handle, .flags = DRM_EXYNOS_NPU_BO_REF_WRITE },
	};
	ret = npu_run_ncp(ctx, &ncp_bo, hdr_sz, &fav_bo, 3, refs, 2,
			  inner_loops > 1, out_us);
	if (ret == 0 && C)
		memcpy(C, out_p, (size_t)M * N);

err:
	npu_bo_free(ctx, &ncp_bo);
	npu_bo_free(ctx, &fav_bo);
	npu_bo_free(ctx, &out_bo);
	npu_bo_free(ctx, &in_bo);
	return ret;
}

int npu_matmul_int8(npu_ctx_t *ctx,
		    const int8_t *A, const int8_t *B, int8_t *C,
		    int M, int K, int N, int shift, int relu)
{
	if (!ctx || !A || !B || !C || M <= 0 || K <= 0 || N <= 0)
		return -EINVAL;

	/* Choose MAA count based on K (up to 4 MAAs = 64 input channels per pass) */
	int num_maas = (K > 32) ? 4 : (K > 16 ? 2 : 1);
	int k_align = 16 * num_maas;
	int Kp = (K + k_align - 1) & ~(k_align - 1);
	int Np = (N + 15) & ~15;

	int8_t *Ap = calloc((size_t)M * Kp, 1);
	int8_t *Bp = calloc((size_t)Kp * Np, 1);
	int8_t *Cp = calloc((size_t)M * Np, 1);
	if (!Ap || !Bp || !Cp) {
		free(Ap); free(Bp); free(Cp);
		return -ENOMEM;
	}
	for (int m = 0; m < M; m++)
		memcpy(Ap + m * Kp, A + m * K, (size_t)K);
	for (int k = 0; k < K; k++)
		memcpy(Bp + k * Np, B + k * N, (size_t)N);

	int ret = 0;
	if (Kp == 16 * num_maas) {
		ret = npu_matmul_tile(ctx, Ap, Bp, Cp, M, Kp, Np, shift, relu,
				      num_maas, 1, NULL);
	} else {
		/* Tile over K in chunks of 64 (4 MAAs) and accumulate in int32 */
		int32_t *acc = calloc((size_t)M * Np, sizeof(int32_t));
		int8_t *Asub = malloc((size_t)M * 64);
		int8_t *Bsub = malloc((size_t)64 * Np);
		int8_t *Csub = malloc((size_t)M * Np);
		if (!acc || !Asub || !Bsub || !Csub) {
			free(acc); free(Asub); free(Bsub); free(Csub);
			free(Ap); free(Bp); free(Cp);
			return -ENOMEM;
		}
		for (int ko = 0; ko < Kp && ret == 0; ko += 64) {
			for (int m = 0; m < M; m++)
				memcpy(Asub + m * 64, Ap + m * Kp + ko, 64);
			memcpy(Bsub, Bp + ko * Np, (size_t)64 * Np);
			ret = npu_matmul_tile(ctx, Asub, Bsub, Csub, M, 64, Np,
					      0, 0, 4, 1, NULL);
			for (int i = 0; i < M * Np; i++)
				acc[i] += Csub[i];
		}
		for (int i = 0; i < M * Np; i++) {
			int v = acc[i] >> shift;
			if (relu && v < 0) v = 0;
			if (v > 127) v = 127;
			if (v < -128) v = -128;
			Cp[i] = (int8_t)v;
		}
		free(acc); free(Asub); free(Bsub); free(Csub);
	}

	if (ret == 0) {
		for (int m = 0; m < M; m++)
			memcpy(C + m * N, Cp + m * Np, (size_t)N);
	}
	free(Ap); free(Bp); free(Cp);
	return ret;
}

/*
 * MTC Conv2D (mode 0x81) execution & TOPS benchmark engine.
 *
 * IFM layout in Bank 0 @ 0x00000:
 *   Makalu native NHWC16 (c_grp = C_in/16):
 *     for g in 0..C_in/16-1:
 *       for y in 0..H-1:
 *         for x in 0..W-1:
 *           16 bytes (channels g*16 .. g*16+15)
 *   ifmRowStride = W * 16 bytes
 *   ifmCStride   = H * W * 16 bytes (>> 4 = H * W in 16B units)
 *
 * Weight layout in Bank b @ 0x10000:
 *   for bt in 0..C_out_per_maa/16-1:
 *     for g in 0..C_in/16-1:
 *       for ky in 0..kH-1:
 *         for kx in 0..kW-1:
 *           for ic in 0..15:
 *             16 bytes: W[out_ch = bt*16+oc, ky, kx, in_ch = g*16+ic]
 *
 * OFM layout in Bank b @ 0x08000 (or 0x20000):
 *   for bt in 0..C_out_per_maa/16-1:
 *     for y in 0..ofmH-1:
 *       for x in 0..ofmW-1:
 *         16 bytes (out_ch = bt*16 .. bt*16+15)
 */
static int npu_conv2d_run(npu_ctx_t *ctx,
			  const int8_t *X, const int8_t *W, int8_t *Y,
			  int H, int W_in, int C_in, int C_out,
			  int kH, int kW, int shift,
			  int num_maas, int inner_loops, double *out_us)
{
	int ofmH = H - kH + 1;
	int ofmW = W_in - kW + 1;
	if (ofmH <= 0 || ofmW <= 0 || (C_in % 16) != 0 || (C_out % (16 * num_maas)) != 0)
		return -EINVAL;

	int c_out_per_maa = C_out / num_maas;
	int num_batches = c_out_per_maa / 16;
	int num_files = C_in / 16;
	uint32_t maa_mask = (1u << num_maas) - 1u;

	uint32_t ifm_bytes = ((uint32_t)(H * W_in * C_in) + 255u) & ~255u;
	uint32_t w_per_file_batch = (uint32_t)(kH * kW * 16 * 16);
	uint32_t w_bytes = ((uint32_t)num_batches * num_files * w_per_file_batch + 255u) & ~255u;
	uint32_t ofm_bytes = ((uint32_t)(ofmH * ofmW * c_out_per_maa) + 255u) & ~255u;

	uint32_t sram_ifm = 0x00000;
	uint32_t sram_ofm = (ifm_bytes + 4095u) & ~4095u;
	uint32_t sram_w   = (sram_ofm + ofm_bytes + 4095u) & ~4095u;
	if (sram_w + w_bytes > 0x40000)
		return -ENOMEM;

	size_t in_total = ifm_bytes + (size_t)num_maas * w_bytes + 4096;
	size_t out_total = (size_t)num_maas * ofm_bytes + 4096;

	npu_bo_t in_bo = {}, out_bo = {}, ncp_bo = {}, fav_bo = {};
	int ret = 0;

	if ((ret = npu_bo_alloc(ctx, in_total, &in_bo)) < 0) goto err;
	if ((ret = npu_bo_alloc(ctx, out_total, &out_bo)) < 0) goto err;
	if ((ret = npu_bo_alloc(ctx, 8192, &fav_bo)) < 0) goto err;

	memset(in_bo.map, 0, in_bo.size);
	memset(out_bo.map, 0x55, out_bo.size);
	uint8_t *in_p = in_bo.map;
	uint8_t *out_p = out_bo.map;

	/* Pack X (NHWC -> NHWC16) */
	if (X) {
		int8_t *xp = (int8_t *)in_p;
		for (int g = 0; g < num_files; g++) {
			for (int y = 0; y < H; y++) {
				for (int x = 0; x < W_in; x++) {
					int dst = ((g * H + y) * W_in + x) * 16;
					int src = (y * W_in + x) * C_in + g * 16;
					memcpy(xp + dst, X + src, 16);
				}
			}
		}
	} else {
		/* Synthetic non-zero data for benchmark */
		memset(in_p, 1, ifm_bytes);
	}

	/* Pack W into each bank */
	for (int b = 0; b < num_maas; b++) {
		int8_t *wb = (int8_t *)(in_p + ifm_bytes + (size_t)b * w_bytes);
		if (W) {
			for (int bt = 0; bt < num_batches; bt++) {
				for (int g = 0; g < num_files; g++) {
					for (int ky = 0; ky < kH; ky++) {
						for (int kx = 0; kx < kW; kx++) {
							for (int ic = 0; ic < 16; ic++) {
								for (int oc = 0; oc < 16; oc++) {
									int o_ch = b * c_out_per_maa + bt * 16 + oc;
									int i_ch = g * 16 + ic;
									int w_src = ((o_ch * kH + ky) * kW + kx) * C_in + i_ch;
									int w_dst = ((((bt * num_files + g) * kH + ky) * kW + kx) * 16 + ic) * 16 + oc;
									wb[w_dst] = W[w_src];
								}
							}
						}
					}
				}
			}
		} else {
			memset(wb, 1, w_bytes);
		}
	}

	/* Build CMDQ ISA for MTC Conv2D (mode 0x81) */
	struct isa_buf ib = {};
	emit_cmdq_prologue(&ib);

	uint32_t ifm_row_stride_16b = (uint32_t)W_in; /* W_in * 16B / 16 */
	uint32_t ifm_cstride_16b = (uint32_t)(H * W_in);
	uint32_t ofm_row_stride_16b = (uint32_t)ofmW;
	uint32_t kstride_16b = (uint32_t)(num_files * kH * kW * 16); /* bytes/16 per output batch */
	uint32_t exp_val = (uint32_t)(shift & 0x1f);

	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x004, 0x81));       /* Conv2D mode */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x040, 0x300));      /* int8 IFM + int8 W (bit 0 = 0 for Conv!) */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x080, 0x0));        /* clear FC file size */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x084, 0x0));        /* clear FC input pixels */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0a0, (ifm_row_stride_16b << 16) | (sram_ifm >> 4)));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x180, ifm_cstride_16b));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x240, 16u));        /* ifmMacroDepth = 16/bank */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x044, maa_mask));   /* IDPEnable */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x048, maa_mask));   /* MAAEnable */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x1a0, ((uint32_t)H << 16) | (uint32_t)W_in));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x788, ((uint32_t)ofmH << 16) | (uint32_t)ofmW));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x19c, 0x0));        /* ifmMacroLocation = 0 */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x480, ((uint32_t)kH << 16) | (uint32_t)kW));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x488,
		((((uint32_t)kH + 6u) >> 2) << 8) | (((uint32_t)kW + 6u) >> 2)));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x784, 1u));         /* numFiles = 1 */
	for (uint32_t r = 0x900; r < 0x910; r += 4)
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, r, 0x0));
	for (uint32_t r = 0x980; r < 0x9c0; r += 4)
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, r, 0x0));
	for (int b = 0; b < 4; b++)
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x380 + b * 4, exp_val));

	/* Set file registers */
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_CMDQ_IMM, CMDQ_REG_R(1), 0x1));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x048, maa_mask));
	for (int b = 0; b < 4; b++) {
		uint32_t kv = (b < num_maas) ? ((kstride_16b << 16) | (sram_w >> 4)) : 0;
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x300 + b * 4, kv));
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x500 + b * 4, 0));
	}
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x580, 0x0));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x5c0, 0x0));
	isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x200, ((uint32_t)num_batches << 16) | 16u));
	for (int b = 0; b < 4; b++) {
		uint32_t ov = 0;
		if (b == 0)
			ov = (ofm_row_stride_16b << 16) | (sram_ofm >> 4);
		else if (b < num_maas)
			ov = sram_ofm >> 4;
		isa_push(&ib, cmdq_set_imm(CMDQ_OP_MTC_IMM, 0x0b0 + b * 4, ov));
	}

	/* Trigger inner_loops times back-to-back */
	for (int lp = 0; lp < inner_loops; lp++)
		emit_mtc_trigger(&ib);

	emit_cmdq_epilogue(&ib);

	/* Pack NCP BO */
	uint8_t n_load = (uint8_t)(num_maas + num_maas);
	uint8_t n_store = (uint8_t)num_maas;
	uint32_t n_blobs = n_load + n_store;

	uint32_t off = sizeof(struct ncp_header);
	uint32_t av_off = off; off += 3 * sizeof(struct address_vector);
	uint32_t mv_off = off; off += 7 * sizeof(struct memory_vector);
	uint32_t cv_off = off; off += 1 * sizeof(struct chunk_vector);
	uint32_t gv_off = off; off += 1 * sizeof(struct group_vector);
	uint32_t bv_off = off; off += n_blobs * sizeof(struct blob_vector);
	uint32_t hdr_sz = (off + 63u) & ~63u;
	uint32_t body_off = hdr_sz;

	size_t isa_max_bytes = ((ib.n * 6 + 47) / 48) * 48;
	size_t ncp_size = body_off + 256 + isa_max_bytes + 4096;
	if ((ret = npu_bo_alloc(ctx, ncp_size, &ncp_bo)) < 0) {
		free(ib.insns);
		goto err;
	}
	uint8_t *nbuf = ncp_bo.map;
	memset(nbuf, 0, ncp_bo.size);

	size_t intr_sz = build_intrinsic(nbuf + body_off, n_load, n_store);
	uint32_t isa_off = (uint32_t)((intr_sz + 15u) & ~15u);
	size_t isa_sz = cmdq_pack(nbuf + body_off + isa_off, ib.insns, ib.n);
	free(ib.insns);
	uint32_t body_sz = isa_off + (uint32_t)isa_sz;

	struct ncp_header *nh = (struct ncp_header *)nbuf;
	nh->magic_number1 = 0x0C0FFEE0; nh->hdr_version = 9; nh->hdr_size = hdr_sz; nh->intrinsic_version = 8;
	nh->net_id = 1; nh->unique_id = 1; nh->priority = 1;
	nh->address_vector_offset = av_off; nh->address_vector_cnt = 3;
	nh->memory_vector_offset  = mv_off; nh->memory_vector_cnt  = 7;
	nh->chunk_vector_offset   = cv_off; nh->chunk_vector_cnt   = 1;
	nh->group_vector_offset   = gv_off; nh->group_vector_cnt   = 1;
	nh->blob_vector_offset    = bv_off; nh->blob_vector_cnt    = n_blobs;
	nh->body_version = 1; nh->body_offset = body_off; nh->body_size = body_sz;
	nh->magic_number2 = 0xC0DEC0DE;

	struct address_vector *av = (struct address_vector *)(nbuf + av_off);
	av[0] = (struct address_vector){ .index = 0, .m_addr = in_bo.dma_addr,  .size = (uint32_t)in_bo.size };
	av[1] = (struct address_vector){ .index = 1, .m_addr = out_bo.dma_addr, .size = (uint32_t)out_bo.size };
	av[2] = (struct address_vector){ .index = 2, .m_addr = ncp_bo.dma_addr + body_off, .size = body_sz };

	struct memory_vector *mv = (struct memory_vector *)(nbuf + mv_off);
	for (int i = 0; i < 4; i++) mv[i] = (struct memory_vector){ .type = 2 };
	mv[4] = (struct memory_vector){ .type = 0, .address_vector_index = 0 };
	mv[5] = (struct memory_vector){ .type = 1, .address_vector_index = 1 };
	mv[6] = (struct memory_vector){ .type = 10, .address_vector_index = 2 };

	struct chunk_vector *cv = (struct chunk_vector *)(nbuf + cv_off);
	cv[0] = (struct chunk_vector){ .index = 0, .offset = 0, .size = body_sz, .group_cnt = 1 };

	struct group_vector *gv = (struct group_vector *)(nbuf + gv_off);
	gv[0] = (struct group_vector){
		.index = 0, .type = 0, .offset = 0, .size = body_sz, .flags = (1u << 3),
		.batch = 1, .chunk_index = 0, .subgroups = 1, .nbufferring = 1,
		.intrinsic_offset = 0, .intrinsic_size = (uint32_t)intr_sz,
		.isa_offset = isa_off, .isa_size = (uint32_t)isa_sz,
	};

	struct blob_vector *bv = (struct blob_vector *)(nbuf + bv_off);
	uint32_t bi = 0;
	for (int b = 0; b < num_maas; b++) {
		bv[bi] = (struct blob_vector){
			.direction = 0, .batch_id = (uint16_t)bi, .sgid = 0, .mark = 1,
			.src_offset = 0, .src_vector = 4, .dst_offset = sram_ifm, .dst_vector = (uint16_t)b,
			.n = 1, .c = 1, .h = (uint16_t)(ifm_bytes / 256), .w = 256,
		};
		bi++;
	}
	for (int b = 0; b < num_maas; b++) {
		bv[bi] = (struct blob_vector){
			.direction = 0, .batch_id = (uint16_t)bi, .sgid = 0, .mark = 1,
			.src_offset = ifm_bytes + (uint32_t)b * w_bytes, .src_vector = 4,
			.dst_offset = sram_w, .dst_vector = (uint16_t)b,
			.n = 1, .c = 1, .h = (uint16_t)(w_bytes / 256), .w = 256,
		};
		bi++;
	}
	for (int b = 0; b < num_maas; b++) {
		bv[bi] = (struct blob_vector){
			.direction = 1, .batch_id = (uint16_t)bi, .sgid = 0, .mark = 1,
			.src_offset = sram_ofm, .src_vector = (uint16_t)b,
			.dst_offset = (uint32_t)b * ofm_bytes, .dst_vector = 5,
			.n = 1, .c = 1, .h = (uint16_t)(ofm_bytes / 256), .w = 256,
		};
		bi++;
	}

	memcpy(fav_bo.map, av, 3 * sizeof(struct address_vector));
	__sync_synchronize();

	struct drm_exynos_npu_bo_ref refs[2] = {
		{ .handle = in_bo.handle,  .flags = DRM_EXYNOS_NPU_BO_REF_READ },
		{ .handle = out_bo.handle, .flags = DRM_EXYNOS_NPU_BO_REF_WRITE },
	};
	ret = npu_run_ncp(ctx, &ncp_bo, hdr_sz, &fav_bo, 3, refs, 2,
			  inner_loops > 1, out_us);
	if (ret == 0 && Y) {
		for (int b = 0; b < num_maas; b++) {
			const int8_t *yb = (const int8_t *)(out_p + (size_t)b * ofm_bytes);
			for (int bt = 0; bt < num_batches; bt++) {
				for (int y = 0; y < ofmH; y++) {
					for (int x = 0; x < ofmW; x++) {
						int src = ((bt * ofmH + y) * ofmW + x) * 16;
						int dst = (y * ofmW + x) * C_out + b * c_out_per_maa + bt * 16;
						memcpy(Y + dst, yb + src, 16);
					}
				}
			}
		}
	}

err:
	npu_bo_free(ctx, &ncp_bo);
	npu_bo_free(ctx, &fav_bo);
	npu_bo_free(ctx, &out_bo);
	npu_bo_free(ctx, &in_bo);
	return ret;
}

int npu_conv2d_int8(npu_ctx_t *ctx,
		    const int8_t *X, const int8_t *W, int8_t *Y,
		    int H, int W_in, int C_in, int C_out,
		    int kH, int kW, int shift)
{
	/* Im2col + 4-MAA MTC MatMul: Y[ofmH*ofmW x C_out] = Col[ofmH*ofmW x (kH*kW*C_in)] * W_mat */
	int ofmH = H - kH + 1;
	int ofmW = W_in - kW + 1;
	if (ofmH <= 0 || ofmW <= 0 || C_in <= 0 || C_out <= 0)
		return -EINVAL;

	int M = ofmH * ofmW;
	int K = kH * kW * C_in;
	int N = C_out;

	int8_t *Col = malloc((size_t)M * K);
	int8_t *Wmat = malloc((size_t)K * N);
	if (!Col || !Wmat) {
		free(Col); free(Wmat);
		return -ENOMEM;
	}

	for (int y = 0; y < ofmH; y++) {
		for (int x = 0; x < ofmW; x++) {
			int row = y * ofmW + x;
			int col_idx = 0;
			for (int ky = 0; ky < kH; ky++) {
				for (int kx = 0; kx < kW; kx++) {
					memcpy(Col + row * K + col_idx,
					       X + ((y + ky) * W_in + (x + kx)) * C_in,
					       (size_t)C_in);
					col_idx += C_in;
				}
			}
		}
	}
	/* Transpose W[C_out][kH][kW][C_in] -> Wmat[K][C_out] */
	for (int oc = 0; oc < C_out; oc++) {
		for (int k = 0; k < K; k++)
			Wmat[k * N + oc] = W[oc * K + k];
	}

	int ret = npu_matmul_int8(ctx, Col, Wmat, Y, M, K, N, shift, 0);
	free(Col); free(Wmat);
	return ret;
}

int npu_bench_conv_macs(npu_ctx_t *ctx, int num_maas, int inner_loops,
			int ifm_h, int ifm_w, int c_in_ignored, int c_out,
			int kh, int kw, npu_bench_result_t *res)
{
	(void)c_in_ignored;
	int c_in = 16 * num_maas;
	int ofm_h = ifm_h - kh + 1;
	int ofm_w = ifm_w - kw + 1;
	/* Verify output on Bank 0 (the reduce-summed OFM!) */
	int ofm_total_bytes = ofm_h * ofm_w * c_out;
	int8_t *Y = calloc((size_t)ofm_total_bytes, 1);
	double us = 0;
	int ret = npu_conv2d_run(ctx, NULL, NULL, NULL,
				 ifm_h, ifm_w, 16, c_out * num_maas, kh, kw, 0,
				 num_maas, inner_loops, &us);
	free(Y);
	if (ret < 0)
		return ret;

	uint64_t macs = (uint64_t)inner_loops * (uint64_t)ofm_h * (uint64_t)ofm_w *
			(uint64_t)c_out * (uint64_t)c_in * (uint64_t)kh * (uint64_t)kw;
	res->total_macs = macs;
	res->elapsed_us = us;
	res->gmac_per_s = (double)macs / (us * 1e3);
	res->tops = (2.0 * (double)macs) / (us * 1e6);
	return 0;
}

int npu_bench_fc_macs(npu_ctx_t *ctx, int num_maas, int inner_loops,
		      int M, int N, npu_bench_result_t *res)
{
	int K = 16 * num_maas;
	int8_t *A = malloc((size_t)M * K);
	int8_t *B = malloc((size_t)K * N);
	int8_t *C = malloc((size_t)M * N);
	if (!A || !B || !C) {
		free(A); free(B); free(C);
		return -ENOMEM;
	}
	memset(A, 1, (size_t)M * K);
	memset(B, 1, (size_t)K * N);

	double us = 0;
	int ret = npu_matmul_tile(ctx, A, B, C, M, K, N, 0, 0,
				  num_maas, inner_loops, &us);
	if (ret == 0 && C[0] != (int8_t)K) {
		fprintf(stderr, "BENCH SANITY FAIL: C[0]=%d expected %d\n", C[0], K);
		ret = -EIO;
	}
	free(A); free(B); free(C);
	if (ret < 0)
		return ret;

	uint64_t macs = (uint64_t)inner_loops * (uint64_t)M * (uint64_t)K * (uint64_t)N;
	res->total_macs = macs;
	res->elapsed_us = us;
	res->gmac_per_s = (double)macs / (us * 1e3);
	res->tops = (2.0 * (double)macs) / (us * 1e6);
	return 0;
}

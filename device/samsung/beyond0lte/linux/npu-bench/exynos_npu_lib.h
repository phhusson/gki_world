/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal userspace compute library for the Samsung Exynos9820 (Makalu) NPU
 * over the Linux DRM Compute Accelerator interface (/dev/accel/accel0).
 */
#ifndef _EXYNOS_NPU_LIB_H_
#define _EXYNOS_NPU_LIB_H_

#include <stddef.h>
#include <stdint.h>
#include <drm/drm.h>
#include <drm/exynos_npu_accel.h>

typedef struct npu_ctx npu_ctx_t;

typedef struct npu_bo {
	uint32_t handle;
	uint32_t dma_addr;
	size_t size;
	void *map;
} npu_bo_t;

typedef struct npu_bench_result {
	uint64_t total_macs;
	double elapsed_us;
	double gmac_per_s;
	double tops;
} npu_bench_result_t;

npu_ctx_t *npu_open(const char *dev_path);
void npu_close(npu_ctx_t *ctx);
int npu_get_info(npu_ctx_t *ctx, struct drm_exynos_npu_info *info);

int npu_bo_alloc(npu_ctx_t *ctx, size_t size, npu_bo_t *bo);
void npu_bo_free(npu_ctx_t *ctx, npu_bo_t *bo);

/*
 * INT8 Matrix Multiplication: C[M x N] = (A[M x K] * B[K x N]) >> shift
 *   A: row-major [M][K] int8
 *   B: row-major [K][N] int8
 *   C: row-major [M][N] int8
 *   shift: right shift (0..15) applied by MTC post-processing
 *   relu:  if non-zero, fuse CU SIMD ReLU (max(y, 0)) on-chip
 *
 * Supports arbitrary M, K, N (tiles internally into 16-aligned MTC blocks
 * across up to 4 MAAs in parallel).
 */
int npu_matmul_int8(npu_ctx_t *ctx,
		    const int8_t *A, const int8_t *B, int8_t *C,
		    int M, int K, int N, int shift, int relu);

/*
 * INT8 2D Convolution (valid, stride=1):
 *   X: NHWC [H][W_in][C_in] int8  (C_in multiple of 16)
 *   W: [C_out][kH][kW][C_in] int8 (C_out multiple of 16)
 *   Y: NHWC [H - kH + 1][W_in - kW + 1][C_out] int8
 */
int npu_conv2d_int8(npu_ctx_t *ctx,
		    const int8_t *X, const int8_t *W, int8_t *Y,
		    int H, int W_in, int C_in, int C_out,
		    int kH, int kW, int shift);

/*
 * Pure silicon MAC throughput benchmark: executes `inner_loops` back-to-back
 * MTC Conv2D operations inside a single CMDQ ISA program across `num_maas`
 * (1..4) parallel MAC arrays, amortizing mailbox + DMA overhead.
 */
int npu_bench_conv_macs(npu_ctx_t *ctx, int num_maas, int inner_loops,
			int ifm_h, int ifm_w, int c_in, int c_out_per_maa,
			int kh, int kw, npu_bench_result_t *res);

/*
 * End-to-end MatMul benchmark (including GEM DMA load/store + drm_sched).
 */
int npu_bench_fc_macs(npu_ctx_t *ctx, int num_maas, int inner_loops,
		      int K, int N_per_maa, npu_bench_result_t *res);

#endif /* _EXYNOS_NPU_LIB_H_ */

/* SPDX-License-Identifier: GPL-2.0-only */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "exynos_npu_lib.h"

static uint32_t g_rng = 0x12345678u;
static int8_t rand_small(int range)
{
	g_rng = g_rng * 1664525u + 1013904223u;
	return (int8_t)(((int)((g_rng >> 24) % (uint32_t)(2 * range + 1))) - range);
}

static int8_t clamp_i8(int v)
{
	if (v > 127) return 127;
	if (v < -128) return -128;
	return (int8_t)v;
}

static int test_matmul(npu_ctx_t *ctx, int M, int K, int N, int relu)
{
	int8_t *A = malloc((size_t)M * K);
	int8_t *B = malloc((size_t)K * N);
	int8_t *C = malloc((size_t)M * N);
	int8_t *R = malloc((size_t)M * N);
	int range = (K <= 16) ? 3 : 1;

	for (int i = 0; i < M * K; i++) A[i] = rand_small(range);
	for (int i = 0; i < K * N; i++) B[i] = rand_small(range);
	memset(C, 0x55, (size_t)M * N);

	for (int m = 0; m < M; m++) {
		for (int n = 0; n < N; n++) {
			int acc = 0;
			for (int k = 0; k < K; k++)
				acc += (int)A[m * K + k] * (int)B[k * N + n];
			if (relu && acc < 0) acc = 0;
			R[m * N + n] = clamp_i8(acc);
		}
	}

	int ret = npu_matmul_int8(ctx, A, B, C, M, K, N, 0, relu);
	int ok = 0, bad = 0;
	if (ret == 0) {
		for (int i = 0; i < M * N; i++) {
			if (C[i] == R[i]) ok++;
			else {
				if (bad < 6)
					printf("    mismatch[%d]: hw=%d ref=%d\n", i, C[i], R[i]);
				bad++;
			}
		}
	}
	printf("  MATMUL %dx%dx%d (relu=%d): ret=%d match=%d/%d %s\n",
	       M, K, N, relu, ret, ok, M * N, (ret == 0 && bad == 0) ? "PASS" : "FAIL");
	free(A); free(B); free(C); free(R);
	return (ret == 0 && bad == 0) ? 0 : -1;
}

static int test_conv2d(npu_ctx_t *ctx, int H, int W_in, int C_in, int C_out, int kH, int kW)
{
	int ofmH = H - kH + 1, ofmW = W_in - kW + 1;
	int8_t *X = malloc((size_t)H * W_in * C_in);
	int8_t *W = malloc((size_t)C_out * kH * kW * C_in);
	int8_t *Y = malloc((size_t)ofmH * ofmW * C_out);
	int8_t *R = malloc((size_t)ofmH * ofmW * C_out);
	int range = (kH * kW * C_in <= 32) ? 2 : 1;

	for (int i = 0; i < H * W_in * C_in; i++) X[i] = rand_small(range);
	for (int i = 0; i < C_out * kH * kW * C_in; i++) W[i] = rand_small(range);
	memset(Y, 0x55, (size_t)ofmH * ofmW * C_out);

	for (int y = 0; y < ofmH; y++) {
		for (int x = 0; x < ofmW; x++) {
			for (int oc = 0; oc < C_out; oc++) {
				int acc = 0;
				for (int ky = 0; ky < kH; ky++) {
					for (int kx = 0; kx < kW; kx++) {
						for (int ic = 0; ic < C_in; ic++) {
							int xv = X[((y + ky) * W_in + (x + kx)) * C_in + ic];
							int wv = W[((oc * kH + ky) * kW + kx) * C_in + ic];
							acc += xv * wv;
						}
					}
				}
				R[(y * ofmW + x) * C_out + oc] = clamp_i8(acc);
			}
		}
	}

	int ret = npu_conv2d_int8(ctx, X, W, Y, H, W_in, C_in, C_out, kH, kW, 0);
	int ok = 0, bad = 0;
	if (ret == 0) {
		for (int i = 0; i < ofmH * ofmW * C_out; i++) {
			if (Y[i] == R[i]) ok++;
			else {
				if (bad < 8)
					printf("    mismatch[%d]: hw=%d ref=%d\n", i, Y[i], R[i]);
				bad++;
			}
		}
	}
	printf("  CONV2D %dx%dx%d k=%dx%d -> %dx%dx%d: ret=%d match=%d/%d %s\n",
	       H, W_in, C_in, kH, kW, ofmH, ofmW, C_out,
	       ret, ok, ofmH * ofmW * C_out, (ret == 0 && bad == 0) ? "PASS" : "FAIL");
	free(X); free(W); free(Y); free(R);
	return (ret == 0 && bad == 0) ? 0 : -1;
}

static void run_conv_bench(npu_ctx_t *ctx, const char *label,
			   int num_maas, int loops, int H, int W,
			   int c_in, int c_out_per_maa, int kh, int kw)
{
	npu_bench_result_t r = {};
	int ret = npu_bench_conv_macs(ctx, num_maas, loops, H, W, c_in,
				      c_out_per_maa, kh, kw, &r);
	if (ret < 0) {
		printf("  %-34s FAILED (%d)\n", label, ret);
		return;
	}
	printf("  %-34s %8.1f us | %8.2f MMAC | %7.2f GMAC/s | %.3f TOPS\n",
	       label, r.elapsed_us, (double)r.total_macs / 1e6,
	       r.gmac_per_s, r.tops);
}

int main(int argc, char **argv)
{
	int do_bench = (argc > 1 && strcmp(argv[1], "bench") == 0);
	int do_all = (argc <= 1);

	npu_ctx_t *ctx = npu_open("/dev/accel/accel0");
	if (!ctx) {
		perror("npu_open");
		return 1;
	}

	struct drm_exynos_npu_info info;
	if (npu_get_info(ctx, &info) == 0) {
		printf("Exynos9820 NPU: powered=%u freq=%llu MHz tcu=%u KiB idp=%u KiB\n",
		       info.powered, (unsigned long long)(info.freq_hz / 1000000),
		       info.tcu_sram_size / 1024, info.idp_sram_size / 1024);
	}

	if (do_all || !do_bench) {
		printf("\n=== CORRECTNESS TESTS ===\n");
		test_matmul(ctx, 1, 16, 16, 0);
		test_matmul(ctx, 1, 16, 16, 1);
		test_matmul(ctx, 4, 16, 32, 0);
		test_matmul(ctx, 1, 64, 16, 0);
		test_matmul(ctx, 1, 16, 64, 0);
		test_matmul(ctx, 4, 64, 64, 0);
		test_conv2d(ctx, 4, 4, 16, 16, 1, 1);
		test_conv2d(ctx, 6, 6, 16, 16, 3, 3);
		test_conv2d(ctx, 4, 4, 16, 64, 1, 1);
	}

	if (do_all || do_bench) {
		printf("\n=== PEAK MAC / TOPS BENCHMARK ===\n");
		const struct { const char *name; int maas; int loops; int M; int N; } fc_cases[] = {
			{ "1MAA FC  1x16x16   (x300)", 1, 300, 1, 16 },
			{ "2MAA FC  1x32x16   (x300)", 2, 300, 1, 16 },
			{ "4MAA FC  1x64x16   (x300)", 4, 300, 1, 16 },
			{ "4MAA GEMM 16x64x64 (x3)",   4,   3, 16, 64 },
		};
		for (size_t i = 0; i < sizeof(fc_cases) / sizeof(fc_cases[0]); i++) {
			npu_bench_result_t fr = {};
			int r = npu_bench_fc_macs(ctx, fc_cases[i].maas, fc_cases[i].loops,
						  fc_cases[i].M, fc_cases[i].N, &fr);
			if (r == 0) {
				printf("  %-34s %8.1f us | %8.2f MMAC | %7.2f GMAC/s | %.4f TOPS\n",
				       fc_cases[i].name, fr.elapsed_us,
				       (double)fr.total_macs / 1e6, fr.gmac_per_s, fr.tops);
			} else {
				printf("  %-34s FAILED (%d)\n", fc_cases[i].name, r);
			}
		}

		/* Native MTC Conv1x1 (GEMM: 16x16 spatial x C_in x C_out) scaling across 1/2/4 MAAs */
		run_conv_bench(ctx, "1MAA Conv1x1 16x16x16->64  (x200)", 1, 200, 16, 16, 16,  64, 1, 1);
		run_conv_bench(ctx, "2MAA Conv1x1 16x16x32->64  (x200)", 2, 200, 16, 16, 32,  64, 1, 1);
		run_conv_bench(ctx, "4MAA Conv1x1 16x16x64->64  (x200)", 4, 200, 16, 16, 64,  64, 1, 1);
		run_conv_bench(ctx, "4MAA Conv1x1 16x16x64->128 (x200)", 4, 200, 16, 16, 64, 128, 1, 1);
		run_conv_bench(ctx, "4MAA Conv1x1 16x16x64->128 (x400)", 4, 400, 16, 16, 64, 128, 1, 1);
	}

	npu_close(ctx);
	return 0;
}

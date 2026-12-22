#ifndef ANYISP_FAST_AWB_H
#define ANYISP_FAST_AWB_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    float  g_r;
    float  g_g;
    float  g_b;
    double cct_k;
    double duv;
} anyisp_awb_result_t;

typedef struct {
    float smooth_g_r;
    float smooth_g_b;
    bool  initialized;
} anyisp_fast_awb_t;

void anyisp_fast_awb_init(anyisp_fast_awb_t *ctx);

/* Estimate AWB gains + (CCT, Duv) from a raw uint16 Bayer buffer (strided ~48x36 grid, <0.5 ms). */
anyisp_awb_result_t anyisp_fast_awb_update(
    anyisp_fast_awb_t *ctx,
    const uint16_t    *raw16,
    int                width,
    int                height,
    int                stride_pixels,
    int                cfa_offset_x,
    int                cfa_offset_y,
    const float        black_level_rggb[4],
    float              white_level,
    float              ema_alpha);

void anyisp_estimate_cct_duv(double g_r, double g_b, double *out_cct_k, double *out_duv);

#endif /* ANYISP_FAST_AWB_H */

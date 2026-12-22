#include "fast_awb.h"

#include <math.h>
#include <stddef.h>

static float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static double clampd(double v, double lo, double hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

void anyisp_fast_awb_init(anyisp_fast_awb_t *ctx) {
    ctx->smooth_g_r = 1.65f;
    ctx->smooth_g_b = 1.65f;
    ctx->initialized = false;
}

void anyisp_estimate_cct_duv(double g_r, double g_b, double *out_cct_k, double *out_duv) {
    double ratio = log((g_b > 0.2 ? g_b : 0.2) / (g_r > 0.2 ? g_r : 0.2));
    double t = clampd((ratio + 0.65) / 1.65, 0.0, 1.0);
    double mired = (1e6 / 8500.0) + t * ((1e6 / 2500.0) - (1e6 / 8500.0));
    double cct = 1e6 / mired;
    double geom = sqrt(g_r * g_b > 0.1 ? g_r * g_b : 0.1);
    double duv = clampd(log(geom / 1.75) / 14.0, -0.015, 0.020);
    if (out_cct_k) *out_cct_k = cct;
    if (out_duv) *out_duv = duv;
}

anyisp_awb_result_t anyisp_fast_awb_update(
    anyisp_fast_awb_t *ctx,
    const uint16_t    *raw16,
    int                width,
    int                height,
    int                stride_pixels,
    int                cfa_offset_x,
    int                cfa_offset_y,
    const float        bl[4],
    float              white_level,
    float              ema_alpha)
{
    int step_y = ((height / 36) / 2) * 2;
    int step_x = ((width / 48) / 2) * 2;
    if (step_y < 2) step_y = 2;
    if (step_x < 2) step_x = 2;

    float inv_r  = 1.0f / (white_level - bl[0] > 1.0f ? white_level - bl[0] : 1.0f);
    float inv_gr = 1.0f / (white_level - bl[1] > 1.0f ? white_level - bl[1] : 1.0f);
    float inv_gb = 1.0f / (white_level - bl[2] > 1.0f ? white_level - bl[2] : 1.0f);
    float inv_b  = 1.0f / (white_level - bl[3] > 1.0f ? white_level - bl[3] : 1.0f);

    int start_y = (cfa_offset_y & 1) ? 1 : 0;
    int start_x = (cfa_offset_x & 1) ? 1 : 0;

    double gw_r = 0.0, gw_g = 0.0, gw_b = 0.0;
    double p4_r = 0.0, p4_g = 0.0, p4_b = 0.0;
    int count = 0;

    for (int y = start_y; y + 1 < height; y += step_y) {
        const uint16_t *row0 = raw16 + (size_t)y * (size_t)stride_pixels;
        const uint16_t *row1 = raw16 + (size_t)(y + 1) * (size_t)stride_pixels;
        for (int x = start_x; x + 1 < width; x += step_x) {
            float r  = ((float)row0[x]     - bl[0]) * inv_r;
            float gr = ((float)row0[x + 1] - bl[1]) * inv_gr;
            float gb = ((float)row1[x]     - bl[2]) * inv_gb;
            float b  = ((float)row1[x + 1] - bl[3]) * inv_b;
            if (r < 0.0f) r = 0.0f;
            if (gr < 0.0f) gr = 0.0f;
            if (gb < 0.0f) gb = 0.0f;
            if (b < 0.0f) b = 0.0f;
            float g = 0.5f * (gr + gb);

            float mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
            float mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
            if (mx >= 0.025f && mx <= 0.88f && mn > 0.005f) {
                double rd = r, gd = g, bd = b;
                gw_r += rd; gw_g += gd; gw_b += bd;
                double r2 = rd * rd, g2 = gd * gd, b2 = bd * bd;
                p4_r += r2 * r2; p4_g += g2 * g2; p4_b += b2 * b2;
                count++;
            }
        }
    }

    float target_gr = ctx->smooth_g_r;
    float target_gb = ctx->smooth_g_b;
    if (count >= 12 && gw_r > 1e-4 && gw_g > 1e-4 && gw_b > 1e-4) {
        double gr_gw = gw_g / gw_r;
        double gb_gw = gw_g / gw_b;
        double gr_p4 = pow(p4_g / (p4_r > 1e-12 ? p4_r : 1e-12), 0.25);
        double gb_p4 = pow(p4_g / (p4_b > 1e-12 ? p4_b : 1e-12), 0.25);
        target_gr = clampf((float)(0.5 * gr_gw + 0.5 * gr_p4), 0.95f, 3.6f);
        target_gb = clampf((float)(0.5 * gb_gw + 0.5 * gb_p4), 0.95f, 4.4f);
    }

    if (!ctx->initialized) {
        ctx->smooth_g_r = target_gr;
        ctx->smooth_g_b = target_gb;
        ctx->initialized = true;
    } else {
        ctx->smooth_g_r += ema_alpha * (target_gr - ctx->smooth_g_r);
        ctx->smooth_g_b += ema_alpha * (target_gb - ctx->smooth_g_b);
    }

    anyisp_awb_result_t out;
    out.g_r = ctx->smooth_g_r;
    out.g_g = 1.0f;
    out.g_b = ctx->smooth_g_b;
    anyisp_estimate_cct_duv(out.g_r, out.g_b, &out.cct_k, &out.duv);
    return out;
}

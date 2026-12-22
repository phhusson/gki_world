#include "anyisp_profile.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const float CANONICAL_MOBILE_CCM[9] = {
    1.62f, -0.52f, -0.10f,
   -0.22f,  1.44f, -0.22f,
    0.04f, -0.42f,  1.38f,
};

void anyisp_cfa_to_offset(anyisp_cfa_t cfa, int *off_x, int *off_y) {
    switch (cfa) {
        case ANYISP_CFA_GRBG: *off_x = 1; *off_y = 0; break;
        case ANYISP_CFA_GBRG: *off_x = 0; *off_y = 1; break;
        case ANYISP_CFA_BGGR: *off_x = 1; *off_y = 1; break;
        case ANYISP_CFA_RGGB:
        default:              *off_x = 0; *off_y = 0; break;
    }
}

void anyisp_profile_init_default(anyisp_profile_t *prof, anyisp_cfa_t cfa, float white_level,
                                 const float black_level_rggb[4]) {
    memset(prof, 0, sizeof(*prof));
    prof->cfa = cfa;
    anyisp_cfa_to_offset(cfa, &prof->cfa_offset_x, &prof->cfa_offset_y);
    prof->white_level = white_level > 1.0f ? white_level : 1023.0f;
    if (black_level_rggb) {
        memcpy(prof->black_level_rggb, black_level_rggb, sizeof(prof->black_level_rggb));
    }
    prof->lsc_rows = 1;
    prof->lsc_cols = 1;
    prof->lsc_rgba8 = (uint8_t *)malloc(4);
    if (prof->lsc_rgba8) {
        uint8_t one = (uint8_t)lroundf((1.0f / ANYISP_LSC_MAX_GAIN) * 255.0f);
        prof->lsc_rgba8[0] = one;
        prof->lsc_rgba8[1] = one;
        prof->lsc_rgba8[2] = one;
        prof->lsc_rgba8[3] = one;
    }
}

void anyisp_profile_free(anyisp_profile_t *prof) {
    if (!prof) return;
    free(prof->lsc_rgba8);
    prof->lsc_rgba8 = NULL;
    prof->lsc_rows = 0;
    prof->lsc_cols = 0;
    prof->num_ccms = 0;
}

static void normalize_ccm_rows(float m[9]) {
    for (int r = 0; r < 3; r++) {
        float s = m[r * 3] + m[r * 3 + 1] + m[r * 3 + 2];
        float inv = fabsf(s) < 1e-5f ? 1.0f : (1.0f / s);
        m[r * 3 + 0] *= inv;
        m[r * 3 + 1] *= inv;
        m[r * 3 + 2] *= inv;
    }
}

void anyisp_profile_interpolate_ccm(const anyisp_profile_t *prof, double cct_k, double duv,
                                    float out_m[9]) {
    if (!prof || prof->num_ccms <= 0) {
        memcpy(out_m, CANONICAL_MOBILE_CCM, sizeof(CANONICAL_MOBILE_CCM));
        return;
    }
    if (prof->num_ccms == 1) {
        memcpy(out_m, prof->ccms[0].m, 9 * sizeof(float));
        normalize_ccm_rows(out_m);
        return;
    }

    double target_m = 1e6 / (cct_k > 1000.0 ? cct_k : 1000.0);

    if (prof->num_ccms == 2) {
        int ia = 0, ib = 1;
        double ma = 1e6 / (prof->ccms[0].cct_k > 1000.0 ? prof->ccms[0].cct_k : 1000.0);
        double mb = 1e6 / (prof->ccms[1].cct_k > 1000.0 ? prof->ccms[1].cct_k : 1000.0);
        if (ma > mb) {
            int tmp = ia; ia = ib; ib = tmp;
            double td = ma; ma = mb; mb = td;
        }
        double t = fabs(mb - ma) < 1e-3 ? 0.5 : (target_m - ma) / (mb - ma);
        if (t < 0.0) t = 0.0;
        if (t > 1.0) t = 1.0;
        for (int k = 0; k < 9; k++) {
            out_m[k] = (float)((1.0 - t) * prof->ccms[ia].m[k] + t * prof->ccms[ib].m[k]);
        }
        normalize_ccm_rows(out_m);
        return;
    }

    double w[ANYISP_MAX_CCM_ANCHORS];
    double wsum = 0.0;
    for (int i = 0; i < prof->num_ccms; i++) {
        double m = 1e6 / (prof->ccms[i].cct_k > 1000.0 ? prof->ccms[i].cct_k : 1000.0);
        double dm = (target_m - m) / 100.0;
        double dd = (duv - prof->ccms[i].duv) / 0.01;
        double d2 = dm * dm + dd * dd;
        if (d2 < 1e-8) {
            memcpy(out_m, prof->ccms[i].m, 9 * sizeof(float));
            normalize_ccm_rows(out_m);
            return;
        }
        w[i] = 1.0 / d2;
        wsum += w[i];
    }
    for (int k = 0; k < 9; k++) {
        double acc = 0.0;
        for (int i = 0; i < prof->num_ccms; i++) {
            acc += (w[i] / wsum) * prof->ccms[i].m[k];
        }
        out_m[k] = (float)acc;
    }
    normalize_ccm_rows(out_m);
}

/* ---- Minimal zero-dependency JSON helpers for device_profile.json ---- */

static char *read_entire_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[n] = '\0';
    if (out_len) *out_len = n;
    return buf;
}

static const char *find_key(const char *start, const char *key) {
    char pat[128];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(start, pat);
    if (!p) return NULL;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':')) p++;
    return p;
}

static bool parse_next_double(const char **cursor, double *out) {
    const char *p = *cursor;
    while (*p && !(*p == '-' || *p == '+' || *p == '.' || isdigit((unsigned char)*p))) {
        if (*p == ']' || *p == '}') return false;
        p++;
    }
    if (!*p) return false;
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p) return false;
    *cursor = end;
    *out = v;
    return true;
}

/* Parse a 3D JSON array [4][rows][cols] into compact RGBA8 LSC bytes. */
static int parse_lsc_grid(const char *p, anyisp_profile_t *prof) {
    if (!p || *p != '[') return -1;
    /* Probe rows & cols from channel 0 */
    const char *scan = p + 1;
    while (*scan && *scan != '[') scan++;
    if (*scan != '[') return -1;
    scan++; /* inside channel 0 */

    int rows = 0, cols = 0;
    const char *rscan = scan;
    while (*rscan && *rscan != ']') {
        if (*rscan == '[') {
            rows++;
            int c = 0;
            const char *cscan = rscan + 1;
            double dummy;
            while (parse_next_double(&cscan, &dummy)) c++;
            if (rows == 1) cols = c;
            while (*rscan && *rscan != ']') rscan++;
        }
        if (*rscan) rscan++;
    }
    if (rows <= 0 || cols <= 0 || rows > 128 || cols > 128) return -1;

    uint8_t *rgba = (uint8_t *)malloc((size_t)(rows * cols * 4));
    if (!rgba) return -1;

    const char *cur = p;
    for (int ch = 0; ch < 4; ch++) {
        for (int r = 0; r < rows; r++) {
            for (int c = 0; c < cols; c++) {
                double val = 1.0;
                /* Advance past brackets/commas */
                while (*cur && !(*cur == '-' || *cur == '+' || *cur == '.' || isdigit((unsigned char)*cur))) {
                    cur++;
                }
                char *end = NULL;
                val = strtod(cur, &end);
                if (end == cur) {
                    free(rgba);
                    return -1;
                }
                cur = end;
                double scaled = (val / (double)ANYISP_LSC_MAX_GAIN) * 255.0;
                if (scaled < 0.0) scaled = 0.0;
                if (scaled > 255.0) scaled = 255.0;
                rgba[(r * cols + c) * 4 + ch] = (uint8_t)lround(scaled);
            }
        }
    }

    free(prof->lsc_rgba8);
    prof->lsc_rgba8 = rgba;
    prof->lsc_rows = rows;
    prof->lsc_cols = cols;
    return 0;
}

int anyisp_profile_load_json(const char *path, anyisp_profile_t *prof) {
    float zero_bl[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    anyisp_profile_init_default(prof, ANYISP_CFA_RGGB, 1023.0f, zero_bl);

    char *text = read_entire_file(path, NULL);
    if (!text) return -1;

    const char *p = NULL;
    if ((p = find_key(text, "cfa_pattern")) != NULL && *p == '"') {
        if (strncmp(p + 1, "GRBG", 4) == 0) prof->cfa = ANYISP_CFA_GRBG;
        else if (strncmp(p + 1, "GBRG", 4) == 0) prof->cfa = ANYISP_CFA_GBRG;
        else if (strncmp(p + 1, "BGGR", 4) == 0) prof->cfa = ANYISP_CFA_BGGR;
        else prof->cfa = ANYISP_CFA_RGGB;
        anyisp_cfa_to_offset(prof->cfa, &prof->cfa_offset_x, &prof->cfa_offset_y);
    }

    if ((p = find_key(text, "white_level")) != NULL) {
        double wl = 1023.0;
        if (parse_next_double(&p, &wl) && wl > 1.0) prof->white_level = (float)wl;
    }

    if ((p = find_key(text, "black_level_rggb")) != NULL && *p == '[') {
        const char *cur = p + 1;
        for (int i = 0; i < 4; i++) {
            double v = 0.0;
            if (parse_next_double(&cur, &v)) prof->black_level_rggb[i] = (float)v;
        }
    }

    if ((p = find_key(text, "lsc_grid_rggb")) != NULL && *p == '[') {
        parse_lsc_grid(p, prof);
    }

    if ((p = find_key(text, "ccms")) != NULL && *p == '[') {
        const char *cur = p + 1;
        while (prof->num_ccms < ANYISP_MAX_CCM_ANCHORS) {
            const char *obj = strchr(cur, '{');
            const char *arr_end = strchr(cur, ']');
            if (!obj || (arr_end && arr_end < obj)) break;

            anyisp_ccm_anchor_t anc;
            memset(&anc, 0, sizeof(anc));
            anc.cct_k = 5500.0;
            anc.duv = 0.0;

            const char *kp = find_key(obj, "cct_k");
            if (kp) parse_next_double(&kp, &anc.cct_k);
            const char *dp = find_key(obj, "duv");
            if (dp) parse_next_double(&dp, &anc.duv);

            const char *mp = find_key(obj, "matrix_cam_to_srgb");
            if (!mp) break;
            bool ok = true;
            for (int k = 0; k < 9; k++) {
                while (*mp && !(*mp == '-' || *mp == '+' || *mp == '.' || isdigit((unsigned char)*mp))) mp++;
                char *end = NULL;
                double v = strtod(mp, &end);
                if (end == mp) { ok = false; break; }
                anc.m[k] = (float)v;
                mp = end;
            }
            if (ok) {
                prof->ccms[prof->num_ccms++] = anc;
            }
            const char *obj_end = strchr(mp, '}');
            if (!obj_end) break;
            cur = obj_end + 1;
        }
    }

    free(text);
    return 0;
}

int anyisp_load_lut17_rgba8(const char *path, uint8_t **out_rgba8, size_t *out_bytes) {
    const int d = ANYISP_LUT_DIM;
    const size_t nvox = (size_t)(d * d * d);
    uint8_t *rgba = (uint8_t *)malloc(nvox * 4);
    if (!rgba) return -1;

    bool loaded = false;
    if (path) {
        FILE *f = fopen(path, "rb");
        if (f) {
            uint8_t *rgb = (uint8_t *)malloc(nvox * 3);
            if (rgb && fread(rgb, 1, nvox * 3, f) == nvox * 3) {
                for (size_t i = 0; i < nvox; i++) {
                    rgba[i * 4 + 0] = rgb[i * 3 + 0];
                    rgba[i * 4 + 1] = rgb[i * 3 + 1];
                    rgba[i * 4 + 2] = rgb[i * 3 + 2];
                    rgba[i * 4 + 3] = 255;
                }
                loaded = true;
            }
            free(rgb);
            fclose(f);
        }
    }

    if (!loaded) {
        /* Fallback: exact identity 17^3 3D LUT */
        size_t idx = 0;
        for (int b = 0; b < d; b++) {
            for (int g = 0; g < d; g++) {
                for (int r = 0; r < d; r++) {
                    rgba[idx * 4 + 0] = (uint8_t)lround((double)r * 255.0 / (d - 1));
                    rgba[idx * 4 + 1] = (uint8_t)lround((double)g * 255.0 / (d - 1));
                    rgba[idx * 4 + 2] = (uint8_t)lround((double)b * 255.0 / (d - 1));
                    rgba[idx * 4 + 3] = 255;
                    idx++;
                }
            }
        }
    }

    *out_rgba8 = rgba;
    if (out_bytes) *out_bytes = nvox * 4;
    return loaded ? 0 : 1;
}

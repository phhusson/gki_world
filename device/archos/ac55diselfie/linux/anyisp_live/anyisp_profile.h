#ifndef ANYISP_PROFILE_H
#define ANYISP_PROFILE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define ANYISP_MAX_CCM_ANCHORS 8
#define ANYISP_LUT_DIM         17
#define ANYISP_LSC_MAX_GAIN    4.0f

typedef enum {
    ANYISP_CFA_RGGB = 0,
    ANYISP_CFA_GRBG = 1,
    ANYISP_CFA_GBRG = 2,
    ANYISP_CFA_BGGR = 3,
} anyisp_cfa_t;

typedef struct {
    double cct_k;
    double duv;
    float  m[9]; /* row-major 3x3 Camera_RGB_WB -> Linear sRGB */
} anyisp_ccm_anchor_t;

typedef struct {
    anyisp_cfa_t cfa;
    int          cfa_offset_x;
    int          cfa_offset_y;
    float        white_level;
    float        black_level_rggb[4]; /* canonical [R, Gr, Gb, B] */

    int          lsc_rows;
    int          lsc_cols;
    uint8_t     *lsc_rgba8; /* lsc_rows * lsc_cols * 4, encoded as round((gain / 4.0) * 255) */

    int                 num_ccms;
    anyisp_ccm_anchor_t ccms[ANYISP_MAX_CCM_ANCHORS];
} anyisp_profile_t;

/* Initialize profile with Tier 0 defaults (canonical mobile CCM, identity LSC). */
void anyisp_profile_init_default(anyisp_profile_t *prof, anyisp_cfa_t cfa, float white_level,
                                 const float black_level_rggb[4]);

/* Load a compact or full AnyISP device_profile.json (zero external JSON dependencies). */
int anyisp_profile_load_json(const char *path, anyisp_profile_t *prof);

void anyisp_profile_free(anyisp_profile_t *prof);

/* Interpolate a white-point-preserving 3x3 row-major CCM for (cct_k, duv). */
void anyisp_profile_interpolate_ccm(const anyisp_profile_t *prof, double cct_k, double duv,
                                    float out_m_row_major[9]);

/* Load 17^3 RGB8 binary .lut17 and expand to 17^3 RGBA8 (allocates 17*17*17*4 bytes).
 * If path is NULL or load fails, generates an identity 3D LUT. */
int anyisp_load_lut17_rgba8(const char *path, uint8_t **out_rgba8, size_t *out_bytes);

void anyisp_cfa_to_offset(anyisp_cfa_t cfa, int *off_x, int *off_y);

#endif /* ANYISP_PROFILE_H */

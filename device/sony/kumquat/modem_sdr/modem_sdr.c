/*
 * modem_sdr.c - RX-only cellular baseband SDR & live LTE / 5G NR / 3G UMTS
 *               beacon scanner for Sony Xperia U (ST25i / NovaThor U8500).
 *
 * Talks to the U8500 cellular modem over shrm0 (AF_PHONET, dev=0x64,
 * res=0xEC PN_DSP_COMMON_TEST) in MCE_LOCAL mode (strictly RX-only).
 *
 * Hardware IQ parameters (verified via live LTE OFDM CP autocorrelation):
 *   - System:      WCDMA RX test path (sys=2, rx_path=1)
 *   - Sample rate: 9.600 MS/s exact (12-bit signed left-aligned I/Q)
 *   - Passband:    ~4.2 MHz (-3 dB), ~25 dB stopband rejection outside +-2.4 MHz
 *   - Snapshot:    1024 complex samples = 106.67 us (3 ISI chunks: 441+441+142)
 *   - Bands:       Band 1 / n1 (2110-2170 MHz), Band 8 / n8 (925-960 MHz),
 *                  Band 2 / n2 (1930-1990 MHz), Band 5 / n5 (869-894 MHz)
 *
 * Physical-layer decoders (3GPP):
 *   - 4G LTE FDD (TS 36.211):
 *       PSS (62-SC Zadoff-Chu, N_ID_2=0..2) + fine CFO + 45-sample CP check +
 *       coherent partial-SSS decoder (N_ID_1=0..167, sf=0/5 -> full PCI 0..503) +
 *       CRS v_shift (PCI mod 6) verification.
 *   - 5G NR FR1 FDD 15 kHz SCS (TS 38.211, n1/n8):
 *       NR PSS (127-SC M-sequence, N_ID_2=0..2) on 3GPP GSCN raster +
 *       differential frequency-domain NR SSS decoder (full NR PCI 0..1007).
 *       Note: NSA (EN-DC) vs SA cannot be distinguished from 106.7 us SSB
 *       snapshots alone (that requires MIB/SIB1 over >=20 ms); any live NR
 *       SSB on n1/n8 is reported as "5G NR (NSA/SA)".
 *   - 3G UMTS / WCDMA (TS 25.213):
 *       256-chip P-SCH Golay sequence matched filter (640 samples @ 9.6 MS/s).
 *
 * Build (ARMv7 target):
 *   arm-linux-gnueabihf-gcc -O3 -Wall -Wextra -o modem_sdr modem_sdr.c -lm
 * Build (host offline analyzer):
 *   gcc -O3 -Wall -Wextra -DMODEM_SDR_HOST_ONLY -o modem_sdr_host modem_sdr.c -lm
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>
#include <time.h>

#ifndef MODEM_SDR_HOST_ONLY
#include <poll.h>
#include <sys/socket.h>
#include <linux/phonet.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FS_HZ        9600000.0
#define SNAP_LEN     1024
#define NFFT_SYM     640       /* 15 kHz OFDM symbol = 66.667 us exact @ 9.6 MS/s */
#define CP_NORM      45        /* 144/2048 * 640 = 45.0 exact */
#define VALID_LEN    (SNAP_LEN - NFFT_SYM + 1) /* 385 */
#define FFT_CORR     2048
#define FFT_DEC      512       /* 4x decimated (2.4 MS/s) fast search */
#define DEC_FACTOR   (FFT_CORR / FFT_DEC) /* 4 */

/* =========================================================================
 * Minimal radix-2 (128/512/2048) & exact 640-pt (5 x 128) complex float FFT
 * ========================================================================= */

static void fft_radix2(float *re, float *im, int n, int inv)
{
	/* Bit-reversal permutation */
	for (int i = 1, j = 0; i < n; i++) {
		int bit = n >> 1;
		for (; j & bit; bit >>= 1)
			j ^= bit;
		j ^= bit;
		if (i < j) {
			float tr = re[i]; re[i] = re[j]; re[j] = tr;
			float ti = im[i]; im[i] = im[j]; im[j] = ti;
		}
	}
	float sign = inv ? 1.0f : -1.0f;
	for (int len = 2; len <= n; len <<= 1) {
		double ang = sign * 2.0 * M_PI / (double)len;
		float wlr = (float)cos(ang);
		float wli = (float)sin(ang);
		int half = len >> 1;
		for (int i = 0; i < n; i += len) {
			float wr = 1.0f, wi = 0.0f;
			for (int j = 0; j < half; j++) {
				int u = i + j, v = u + half;
				float vr = re[v] * wr - im[v] * wi;
				float vi = re[v] * wi + im[v] * wr;
				re[v] = re[u] - vr;
				im[v] = im[u] - vi;
				re[u] += vr;
				im[u] += vi;
				float nwr = wr * wlr - wi * wli;
				wi = wr * wli + wi * wlr;
				wr = nwr;
			}
		}
	}
	if (inv) {
		float sc = 1.0f / (float)n;
		for (int i = 0; i < n; i++) {
			re[i] *= sc;
			im[i] *= sc;
		}
	}
}

/* Precomputed twiddles for exact 640-pt (5 x 128) FFT */
static float g_tw640_fwd_r[5][128], g_tw640_fwd_i[5][128];
static float g_tw640_inv_r[5][128], g_tw640_inv_i[5][128];
static float g_w5_fwd_r[5][5], g_w5_fwd_i[5][5];
static float g_w5_inv_r[5][5], g_w5_inv_i[5][5];

static void init_fft640_tables(void)
{
	for (int m = 0; m < 5; m++) {
		for (int k = 0; k < 128; k++) {
			double a = -2.0 * M_PI * (double)(m * k) / 640.0;
			g_tw640_fwd_r[m][k] = (float)cos(a);
			g_tw640_fwd_i[m][k] = (float)sin(a);
			g_tw640_inv_r[m][k] = (float)cos(-a);
			g_tw640_inv_i[m][k] = (float)sin(-a);
		}
		for (int q = 0; q < 5; q++) {
			double a = -2.0 * M_PI * (double)(m * q) / 5.0;
			g_w5_fwd_r[q][m] = (float)cos(a);
			g_w5_fwd_i[q][m] = (float)sin(a);
			g_w5_inv_r[q][m] = (float)cos(-a);
			g_w5_inv_i[q][m] = (float)sin(-a);
		}
	}
}

static void fft640(const float *in_r, const float *in_i,
		   float *out_r, float *out_i, int inv)
{
	float sub_r[5][128], sub_i[5][128];
	for (int m = 0; m < 5; m++) {
		for (int n = 0; n < 128; n++) {
			sub_r[m][n] = in_r[5 * n + m];
			sub_i[m][n] = in_i[5 * n + m];
		}
		fft_radix2(sub_r[m], sub_i[m], 128, inv);
		if (inv) {
			/* undo 1/128 scaling, apply 1/640 at the end */
			for (int n = 0; n < 128; n++) {
				sub_r[m][n] *= 128.0f;
				sub_i[m][n] *= 128.0f;
			}
		}
	}
	float (*tw_r)[128] = inv ? g_tw640_inv_r : g_tw640_fwd_r;
	float (*tw_i)[128] = inv ? g_tw640_inv_i : g_tw640_fwd_i;
	float (*w5_r)[5]   = inv ? g_w5_inv_r    : g_w5_fwd_r;
	float (*w5_i)[5]   = inv ? g_w5_inv_i    : g_w5_fwd_i;
	float sc = inv ? (1.0f / 640.0f) : 1.0f;

	for (int k = 0; k < 128; k++) {
		float tr[5], ti[5];
		for (int m = 0; m < 5; m++) {
			tr[m] = sub_r[m][k] * tw_r[m][k] - sub_i[m][k] * tw_i[m][k];
			ti[m] = sub_r[m][k] * tw_i[m][k] + sub_i[m][k] * tw_r[m][k];
		}
		for (int q = 0; q < 5; q++) {
			float sr = 0.0f, si = 0.0f;
			for (int m = 0; m < 5; m++) {
				sr += tr[m] * w5_r[q][m] - ti[m] * w5_i[q][m];
				si += tr[m] * w5_i[q][m] + ti[m] * w5_r[q][m];
			}
			out_r[k + q * 128] = sr * sc;
			out_i[k + q * 128] = si * sc;
		}
	}
}

/* =========================================================================
 * 3GPP Templates: LTE PSS/SSS, 5G NR PSS/SSS, 3G UMTS P-SCH
 * ========================================================================= */

static float g_lte_pss_f_r[3][62], g_lte_pss_f_i[3][62];
static float g_lte_pss_fft_r[3][FFT_CORR], g_lte_pss_fft_i[3][FFT_CORR]; /* conj FFT */
static int8_t g_lte_sss[3][2][168][62]; /* [nid2][sf_idx 0=sf0,1=sf5][nid1][62] */

static float g_nr_pss_fft_r[3][FFT_CORR], g_nr_pss_fft_i[3][FFT_CORR];   /* conj FFT */
static int8_t g_nr_sss_diff[1008][126]; /* differential NR SSS: s[k]*s[k+1] */

static float g_umts_psch_fft_r[FFT_CORR], g_umts_psch_fft_i[FFT_CORR];   /* conj FFT */

static void init_3gpp_templates(void)
{
	init_fft640_tables();

	/* 1. LTE PSS (3GPP TS 36.211 6.11.1.1) */
	const int u_tab[3] = { 25, 29, 34 };
	for (int n2 = 0; n2 < 3; n2++) {
		int u = u_tab[n2];
		float spec_r[NFFT_SYM] = {0}, spec_i[NFFT_SYM] = {0};
		for (int n = 0; n < 62; n++) {
			double ph = (n < 31)
				? (-M_PI * u * n * (n + 1) / 63.0)
				: (-M_PI * u * (n + 1) * (n + 2) / 63.0);
			float cr = (float)cos(ph), ci = (float)sin(ph);
			g_lte_pss_f_r[n2][n] = cr;
			g_lte_pss_f_i[n2][n] = ci;
			int k = (n < 31) ? (NFFT_SYM - 31 + n) : (n - 30);
			spec_r[k] = cr;
			spec_i[k] = ci;
		}
		float tr[NFFT_SYM], ti[NFFT_SYM];
		fft640(spec_r, spec_i, tr, ti, 1);
		double en = 0.0;
		for (int i = 0; i < NFFT_SYM; i++) en += tr[i]*tr[i] + ti[i]*ti[i];
		float invn = (float)(1.0 / sqrt(en));
		float fr[FFT_CORR] = {0}, fi[FFT_CORR] = {0};
		for (int i = 0; i < NFFT_SYM; i++) {
			fr[i] = tr[i] * invn;
			fi[i] = ti[i] * invn;
		}
		fft_radix2(fr, fi, FFT_CORR, 0);
		for (int i = 0; i < FFT_CORR; i++) {
			g_lte_pss_fft_r[n2][i] = fr[i];
			g_lte_pss_fft_i[n2][i] = -fi[i]; /* conjugate */
		}
	}

	/* 2. LTE SSS (3GPP TS 36.211 6.11.2.1) */
	int xs[31] = {0,0,0,0,1}, xc[31] = {0,0,0,0,1}, xz[31] = {0,0,0,0,1};
	for (int i = 0; i < 26; i++) {
		xs[i+5] = (xs[i+2] + xs[i]) & 1;
		xc[i+5] = (xc[i+3] + xc[i]) & 1;
		xz[i+5] = (xz[i+4] + xz[i+2] + xz[i+1] + xz[i]) & 1;
	}
	int8_t st[31], ct[31], zt[31];
	for (int i = 0; i < 31; i++) {
		st[i] = (int8_t)(1 - 2 * xs[i]);
		ct[i] = (int8_t)(1 - 2 * xc[i]);
		zt[i] = (int8_t)(1 - 2 * xz[i]);
	}
	for (int n2 = 0; n2 < 3; n2++) {
		for (int n1 = 0; n1 < 168; n1++) {
			int qp = n1 / 30;
			int q  = (n1 + qp * (qp + 1) / 2) / 30;
			int mp = n1 + q * (q + 1) / 2;
			int m0 = mp % 31;
			int m1 = (m0 + (mp / 31) + 1) % 31;
			for (int i = 0; i < 31; i++) {
				int8_t s0 = st[(i + m0) % 31];
				int8_t s1 = st[(i + m1) % 31];
				int8_t c0 = ct[(i + n2) % 31];
				int8_t c1 = ct[(i + n2 + 3) % 31];
				int8_t z0 = zt[(i + (m0 & 7)) % 31];
				int8_t z1 = zt[(i + (m1 & 7)) % 31];
				/* sf0 */
				g_lte_sss[n2][0][n1][2*i]     = (int8_t)(s0 * c0);
				g_lte_sss[n2][0][n1][2*i + 1] = (int8_t)(s1 * c1 * z0);
				/* sf5 */
				g_lte_sss[n2][1][n1][2*i]     = (int8_t)(s1 * c0);
				g_lte_sss[n2][1][n1][2*i + 1] = (int8_t)(s0 * c1 * z1);
			}
		}
	}

	/* 3. 5G NR PSS (3GPP TS 38.211 7.4.2.2.1) */
	int xp[127] = {0,1,1,0,1,1,1};
	for (int i = 0; i < 120; i++) xp[i+7] = (xp[i+4] + xp[i]) & 1;
	for (int n2 = 0; n2 < 3; n2++) {
		float spec_r[NFFT_SYM] = {0}, spec_i[NFFT_SYM] = {0};
		for (int n = 0; n < 127; n++) {
			float v = (float)(1 - 2 * xp[(n + 43 * n2) % 127]);
			/* SSB center k=120; PSS at k=56..182 -> relative -64..+62 */
			int rel = n - 64;
			int idx = (rel < 0) ? (NFFT_SYM + rel) : rel;
			spec_r[idx] = v;
		}
		float tr[NFFT_SYM], ti[NFFT_SYM];
		fft640(spec_r, spec_i, tr, ti, 1);
		double en = 0.0;
		for (int i = 0; i < NFFT_SYM; i++) en += tr[i]*tr[i] + ti[i]*ti[i];
		float invn = (float)(1.0 / sqrt(en));
		float fr[FFT_CORR] = {0}, fi[FFT_CORR] = {0};
		for (int i = 0; i < NFFT_SYM; i++) {
			fr[i] = tr[i] * invn;
			fi[i] = ti[i] * invn;
		}
		fft_radix2(fr, fi, FFT_CORR, 0);
		for (int i = 0; i < FFT_CORR; i++) {
			g_nr_pss_fft_r[n2][i] = fr[i];
			g_nr_pss_fft_i[n2][i] = -fi[i];
		}
	}

	/* 4. 5G NR SSS differential table (3GPP TS 38.211 7.4.2.3.1) */
	int x0[127] = {1,0,0,0,0,0,0}, x1[127] = {1,0,0,0,0,0,0};
	for (int i = 0; i < 120; i++) {
		x0[i+7] = (x0[i+4] + x0[i]) & 1;
		x1[i+7] = (x1[i+1] + x1[i]) & 1;
	}
	int8_t b0[127], b1[127];
	for (int i = 0; i < 127; i++) {
		b0[i] = (int8_t)(1 - 2 * x0[i]);
		b1[i] = (int8_t)(1 - 2 * x1[i]);
	}
	for (int n1 = 0; n1 < 336; n1++) {
		for (int n2 = 0; n2 < 3; n2++) {
			int pci = 3 * n1 + n2;
			int m0 = 15 * (n1 / 112) + 5 * n2;
			int m1 = n1 % 112;
			int8_t seq[127];
			for (int i = 0; i < 127; i++)
				seq[i] = (int8_t)(b0[(i + m0) % 127] * b1[(i + m1) % 127]);
			for (int i = 0; i < 126; i++)
				g_nr_sss_diff[pci][i] = (int8_t)(seq[i] * seq[i+1]);
		}
	}

	/* 5. 3G UMTS P-SCH 256-chip Golay sequence (3GPP TS 25.213 5.2.3.1) */
	const int8_t a16[16] = {1,1,1,1,1,1,-1,-1,1,-1,1,-1,1,-1,-1,1};
	const int8_t s16[16] = {1,1,1,-1,-1,1,-1,-1,1,1,1,-1,1,-1,1,1};
	float chips[256];
	for (int b = 0; b < 16; b++)
		for (int c = 0; c < 16; c++)
			chips[b*16 + c] = (float)(s16[b] * a16[c]);
	/* Resample 256 chips -> 640 samples (2.5 samples/chip) with boxcar + (1+j) */
	float ur[FFT_CORR] = {0}, ui[FFT_CORR] = {0};
	double uen = 0.0;
	for (int i = 0; i < NFFT_SYM; i++) {
		int c = (i * 256) / NFFT_SYM;
		float v = chips[c];
		ur[i] = v;
		ui[i] = v;
		uen += 2.0 * v * v;
	}
	float uinv = (float)(1.0 / sqrt(uen));
	for (int i = 0; i < NFFT_SYM; i++) { ur[i] *= uinv; ui[i] *= uinv; }
	fft_radix2(ur, ui, FFT_CORR, 0);
	for (int i = 0; i < FFT_CORR; i++) {
		g_umts_psch_fft_r[i] = ur[i];
		g_umts_psch_fft_i[i] = -ui[i];
	}
}

/* =========================================================================
 * Signal Analysis Helpers
 * ========================================================================= */

typedef struct {
	float re[SNAP_LEN];
	float im[SNAP_LEN];
	float csum[SNAP_LEN + 1]; /* cumulative power */
} snap_t;

static void prep_snap(const int16_t *iq_raw, snap_t *s)
{
	double mr = 0.0, mi = 0.0;
	for (int i = 0; i < SNAP_LEN; i++) {
		mr += iq_raw[2*i];
		mi += iq_raw[2*i + 1];
	}
	mr /= SNAP_LEN;
	mi /= SNAP_LEN;
	s->csum[0] = 0.0f;
	for (int i = 0; i < SNAP_LEN; i++) {
		float r = (float)((iq_raw[2*i] - mr) / 32768.0);
		float im = (float)((iq_raw[2*i + 1] - mi) / 32768.0);
		s->re[i] = r;
		s->im[i] = im;
		s->csum[i + 1] = s->csum[i] + r*r + im*im;
	}
}

/* Exact 9.6 MS/s 2048-pt correlation of rotated snap against template conj FFT */
static float corr_exact_1d(const snap_t *s, double df_khz,
			   const float *tpl_r, const float *tpl_i, int *out_pos)
{
	float xr[FFT_CORR] = {0}, xi[FFT_CORR] = {0};
	double w = -2.0 * M_PI * (df_khz * 1e3 / FS_HZ);
	double cw = cos(w), sw = sin(w);
	double cr = 1.0, ci = 0.0;
	for (int i = 0; i < SNAP_LEN; i++) {
		xr[i] = (float)(s->re[i] * cr - s->im[i] * ci);
		xi[i] = (float)(s->re[i] * ci + s->im[i] * cr);
		double ncr = cr * cw - ci * sw;
		ci = cr * sw + ci * cw;
		cr = ncr;
	}
	fft_radix2(xr, xi, FFT_CORR, 0);
	for (int i = 0; i < FFT_CORR; i++) {
		float a = xr[i], b = xi[i];
		xr[i] = a * tpl_r[i] - b * tpl_i[i];
		xi[i] = a * tpl_i[i] + b * tpl_r[i];
	}
	fft_radix2(xr, xi, FFT_CORR, 1);

	float best = 0.0f;
	int bpos = 0;
	for (int p = 0; p < VALID_LEN; p++) {
		float en = s->csum[p + NFFT_SYM] - s->csum[p];
		float mag = sqrtf((xr[p]*xr[p] + xi[p]*xi[p]) / (en + 1e-12f));
		if (mag > best) {
			best = mag;
			bpos = p;
		}
	}
	if (out_pos) *out_pos = bpos;
	return best;
}

/* Measure 45-sample CP correlation at exact symbol start `pos` */
static float measure_cp_at(const snap_t *s, double df_khz, int pos)
{
	if (pos < CP_NORM || pos + NFFT_SYM > SNAP_LEN) return 0.0f;
	double w = -2.0 * M_PI * (df_khz * 1e3 / FS_HZ);
	double pr = 0.0, pi = 0.0, e1 = 0.0, e2 = 0.0;
	for (int k = 0; k < CP_NORM; k++) {
		int i1 = pos - CP_NORM + k;
		int i2 = pos + NFFT_SYM - CP_NORM + k;
		double a1 = w * i1, a2 = w * i2;
		double r1 = s->re[i1]*cos(a1) - s->im[i1]*sin(a1);
		double m1 = s->re[i1]*sin(a1) + s->im[i1]*cos(a1);
		double r2 = s->re[i2]*cos(a2) - s->im[i2]*sin(a2);
		double m2 = s->re[i2]*sin(a2) + s->im[i2]*cos(a2);
		pr += r1*r2 + m1*m2;
		pi += m1*r2 - r1*m2;
		e1 += r1*r1 + m1*m1;
		e2 += r2*r2 + m2*m2;
	}
	return (float)(sqrt(pr*pr + pi*pi) / (sqrt(e1 * e2) + 1e-12));
}

/* Coherent partial-SSS decoder on LTE FDD snap where pos >= 120 */
typedef struct {
	int valid;
	int pci;
	int nid1;
	int sf;
	int n_samples;
	float score;
	float second;
	float zscore;
} sss_res_t;

static sss_res_t decode_lte_partial_sss(const snap_t *s, double df_khz,
					int nid2, int pos)
{
	sss_res_t res = {0};
	int avail = pos - CP_NORM;
	if (avail < 80 || pos + NFFT_SYM > SNAP_LEN) return res;

	/* Rotate entire snap by df_khz */
	float rr[SNAP_LEN], ri[SNAP_LEN];
	double w = -2.0 * M_PI * (df_khz * 1e3 / FS_HZ);
	double cw = cos(w), sw = sin(w), cr = 1.0, ci = 0.0;
	for (int i = 0; i < SNAP_LEN; i++) {
		rr[i] = (float)(s->re[i] * cr - s->im[i] * ci);
		ri[i] = (float)(s->re[i] * ci + s->im[i] * cr);
		double ncr = cr * cw - ci * sw;
		ci = cr * sw + ci * cw;
		cr = ncr;
	}

	/* Channel estimate H(k) from PSS symbol [pos .. pos+639] */
	float yr[NFFT_SYM], yi[NFFT_SYM];
	fft640(rr + pos, ri + pos, yr, yi, 0);
	float hr[62], hi[62];
	for (int n = 0; n < 62; n++) {
		int k = (n < 31) ? (NFFT_SYM - 31 + n) : (n - 30);
		float pr = g_lte_pss_f_r[nid2][n], pi = g_lte_pss_f_i[nid2][n];
		hr[n] = yr[k] * pr + yi[k] * pi;
		hi[n] = yi[k] * pr - yr[k] * pi;
	}
	/* 3-tap smoothing of H(k) */
	float hsr[62], hsi[62];
	for (int n = 0; n < 62; n++) {
		int l = (n > 0) ? n - 1 : 0;
		int r = (n < 61) ? n + 1 : 61;
		hsr[n] = 0.25f * hr[l] + 0.50f * hr[n] + 0.25f * hr[r];
		hsi[n] = 0.25f * hi[l] + 0.50f * hi[n] + 0.25f * hi[r];
	}

	/* Normalize observed SSS tail rr[0..avail-1] */
	double ynorm = 0.0;
	for (int i = 0; i < avail; i++) ynorm += rr[i]*rr[i] + ri[i]*ri[i];
	float yinv = (float)(1.0 / (sqrt(ynorm) + 1e-12));
	float ytr[SNAP_LEN], yti[SNAP_LEN];
	for (int i = 0; i < avail; i++) {
		ytr[i] = rr[i] * yinv;
		yti[i] = ri[i] * yinv;
	}

	/*
	 * Fast adjoint trick! Instead of 336 separate 640-pt IFFTs:
	 *   inner_prod = sum_{t=N-avail}^{N-1} conj(IFFT(H*S)[t]) * y_tail[t]
	 *              = (1/N) * sum_{k} conj(H[k]*S[k]) * FFT(y_zero_padded_tail)[k]
	 * Wait: we also need ||t_tail|| per hypothesis! Since |S[k]|=1 and H is smooth,
	 * ||t_tail|| is nearly constant across all 336 hypotheses (~sqrt(avail/N)*||H||),
	 * OR we can compute the exact IFFT only for the top 8 candidates!
	 * Let's use the adjoint FFT to rank all 336 in 50 us, then exact-normalize top 16!
	 */
	float pad_r[NFFT_SYM] = {0}, pad_i[NFFT_SYM] = {0};
	for (int i = 0; i < avail; i++) {
		pad_r[NFFT_SYM - avail + i] = ytr[i];
		pad_i[NFFT_SYM - avail + i] = yti[i];
	}
	float Ytr[NFFT_SYM], Yti[NFFT_SYM];
	fft640(pad_r, pad_i, Ytr, Yti, 0);

	/* Precompute weighted metric w[n] = Re(conj(H_sm[n]) * Y_tail[k(n)]) */
	float w62[62];
	double h_en = 0.0;
	for (int n = 0; n < 62; n++) {
		int k = (n < 31) ? (NFFT_SYM - 31 + n) : (n - 30);
		w62[n] = hsr[n] * Ytr[k] + hsi[n] * Yti[k];
		h_en += hsr[n]*hsr[n] + hsi[n]*hsi[n];
	}
	float approx_norm = (float)(sqrt(h_en * (double)avail / (double)NFFT_SYM) + 1e-12);

	float all_scores[336];
	int best_idx = 0, sec_idx = 1;
	float best_v = -1e9f, sec_v = -1e9f;
	double sum = 0.0, sum2 = 0.0;

	for (int sf_i = 0; sf_i < 2; sf_i++) {
		for (int n1 = 0; n1 < 168; n1++) {
			int id = sf_i * 168 + n1;
			const int8_t *seq = g_lte_sss[nid2][sf_i][n1];
			float acc = 0.0f;
			for (int n = 0; n < 62; n++)
				acc += seq[n] * w62[n];
			float sc = acc / approx_norm;
			all_scores[id] = sc;
			sum += sc;
			sum2 += (double)sc * (double)sc;
			if (sc > best_v) {
				sec_v = best_v; sec_idx = best_idx;
				best_v = sc; best_idx = id;
			} else if (sc > sec_v) {
				sec_v = sc; sec_idx = id;
			}
		}
	}
	double mean = sum / 336.0;
	double var = sum2 / 336.0 - mean * mean;
	float sd = (float)sqrt(var > 1e-12 ? var : 1e-12);

	/* Exact normalization of top winner via one 640-pt IFFT */
	int w_sf = best_idx / 168;
	int w_n1 = best_idx % 168;
	float sp_r[NFFT_SYM] = {0}, sp_i[NFFT_SYM] = {0}, tt_r[NFFT_SYM], tt_i[NFFT_SYM];
	for (int n = 0; n < 62; n++) {
		int k = (n < 31) ? (NFFT_SYM - 31 + n) : (n - 30);
		float sgn = (float)g_lte_sss[nid2][w_sf][w_n1][n];
		sp_r[k] = hsr[n] * sgn;
		sp_i[k] = hsi[n] * sgn;
	}
	fft640(sp_r, sp_i, tt_r, tt_i, 1);
	double ten = 0.0, tip = 0.0;
	for (int i = 0; i < avail; i++) {
		float tr = tt_r[NFFT_SYM - avail + i];
		float ti = tt_i[NFFT_SYM - avail + i];
		ten += tr*tr + ti*ti;
		tip += tr * ytr[i] + ti * yti[i];
	}
	float exact_sc = (float)(tip / (sqrt(ten) + 1e-12));

	(void)all_scores;
	(void)sec_idx;
	res.valid = 1;
	res.nid1 = w_n1;
	res.pci = 3 * w_n1 + nid2;
	res.sf = w_sf ? 5 : 0;
	res.n_samples = avail;
	res.score = exact_sc;
	res.second = sec_v;
	res.zscore = (best_v - (float)mean) / sd;
	return res;
}

/* =========================================================================
 * Discovered Cell Accumulator
 * ========================================================================= */

#define MAX_CELLS 64

typedef enum {
	RAT_LTE = 0,
	RAT_NR  = 1,
	RAT_UMTS = 2
} rat_t;

typedef struct {
	rat_t rat;
	int band;         /* 1 or 8 */
	int channel;      /* EARFCN (LTE), GSCN (NR), UARFCN (UMTS) */
	double freq_mhz;  /* nominal 3GPP center freq */
	double cfo_khz;   /* measured CFO from nominal */
	float rssi_dbm;
	int pci;          /* 0..503 (LTE), 0..1007 (NR), -1 if unknown */
	int nid2;
	int hits;         /* total PSS/P-SCH hits */
	int pci_votes;    /* SSS confirmations for winning PCI */
	float best_rho;
	float best_cp;
	float best_z;
	int sf_mask;      /* bit 0 = sf0 seen, bit 1 = sf5 seen */
	int crs_mod3_ok;  /* 1 if CRS comb matches PCI mod 3 */
} cell_t;

static cell_t g_cells[MAX_CELLS];
static int g_ncells = 0;
static double g_learned_ppm = 3.0; /* updated from high-SNR LTE locks */
static int g_have_ppm = 0;

static int freq_to_earfcn(int band, double freq_mhz)
{
	if (band == 1) return (int)llround((freq_mhz - 2110.0) * 10.0);
	if (band == 8) return 3450 + (int)llround((freq_mhz - 925.0) * 10.0);
	return -1;
}

static cell_t *find_or_add_cell(rat_t rat, int band, int channel,
				double freq_mhz, int nid2, int pci)
{
	int max_dch = (rat == RAT_NR) ? 0 : 1;
	for (int i = 0; i < g_ncells; i++) {
		cell_t *c = &g_cells[i];
		if (c->rat == rat && c->band == band && abs(c->channel - channel) <= max_dch &&
		    (c->nid2 == nid2 || nid2 < 0)) {
			if (pci >= 0 && c->pci >= 0 && c->pci != pci)
				continue;
			return c;
		}
	}
	if (g_ncells >= MAX_CELLS) return NULL;
	cell_t *c = &g_cells[g_ncells++];
	memset(c, 0, sizeof(*c));
	c->rat = rat;
	c->band = band;
	c->channel = channel;
	c->freq_mhz = freq_mhz;
	c->nid2 = nid2;
	c->pci = pci;
	c->rssi_dbm = -999.0f;
	return c;
}

/* Analyze a batch of N snapshots captured at LO = f_lo_mhz */
static void analyze_window(const int16_t *raw_iq, int nsnaps,
			   int band, double f_lo_mhz, float rssi_dbm, int verbose)
{
	snap_t *snaps = calloc((size_t)nsnaps, sizeof(snap_t));
	if (!snaps) return;

	double mean_cp = 0.0;
	int cp_high_cnt = 0;
	float *snap_best_cp = calloc((size_t)nsnaps, sizeof(float));
	int *snap_best_cp_pos = calloc((size_t)nsnaps, sizeof(int));

	/* Precompute snap structs + sliding 45-sample CP correlation */
	for (int s = 0; s < nsnaps; s++) {
		prep_snap(raw_iq + (size_t)s * SNAP_LEN * 2, &snaps[s]);
		/* Sliding CP correlation of length 45 across lag 640 */
		float pr[VALID_LEN], pi[VALID_LEN];
		for (int i = 0; i < SNAP_LEN - NFFT_SYM; i++) {
			float r1 = snaps[s].re[i], m1 = snaps[s].im[i];
			float r2 = snaps[s].re[i + NFFT_SYM], m2 = snaps[s].im[i + NFFT_SYM];
			pr[i] = r1*r2 + m1*m2;
			pi[i] = m1*r2 - r1*m2;
		}
		float sr = 0.0f, si = 0.0f, best_c = 0.0f;
		int bpos = CP_NORM;
		for (int i = 0; i < SNAP_LEN - NFFT_SYM; i++) {
			sr += pr[i]; si += pi[i];
			if (i >= CP_NORM) {
				sr -= pr[i - CP_NORM];
				si -= pi[i - CP_NORM];
			}
			if (i >= CP_NORM - 1) {
				int st = i - (CP_NORM - 1);
				float e1 = snaps[s].csum[st + CP_NORM] - snaps[s].csum[st];
				float e2 = snaps[s].csum[st + NFFT_SYM + CP_NORM] - snaps[s].csum[st + NFFT_SYM];
				float rho = sqrtf((sr*sr + si*si) / (e1 * e2 + 1e-12f));
				if (rho > best_c) {
					best_c = rho;
					bpos = st + CP_NORM;
				}
			}
		}
		snap_best_cp[s] = best_c;
		snap_best_cp_pos[s] = bpos;
		mean_cp += best_c;
		if (best_c > 0.70f) cp_high_cnt++;
	}
	mean_cp /= (nsnaps > 0 ? nsnaps : 1);

	/* Per-snap 512-pt decimated FFT search for LTE PSS (-1800..+1800 kHz, 100 kHz step)
	 * AND 5G NR PSS (all 3GPP GSCNs in [-1600..+1600 kHz])
	 * AND 3G UMTS P-SCH (at 0, +-200, +-400 kHz if non-OFDM!) */
	const double bin_khz = (FS_HZ / (double)FFT_CORR) / 1000.0; /* 4.6875 kHz */

	/* Enumerate 3GPP GSCNs in [f_lo - 1.6, f_lo + 1.6] MHz */
	int gscn_id[16];
	double gscn_mhz[16];
	int ngscn = 0;
	int n_lo = (int)floor((f_lo_mhz - 1.7) / 1.2) - 1;
	int n_hi = (int)ceil((f_lo_mhz + 1.7) / 1.2) + 1;
	for (int N_g = n_lo; N_g <= n_hi && ngscn < 16; N_g++) {
		const int ms[3] = {1, 3, 5};
		for (int mi = 0; mi < 3 && ngscn < 16; mi++) {
			double f = N_g * 1.2 + ms[mi] * 0.05;
			if (f >= f_lo_mhz - 1.65 && f <= f_lo_mhz + 1.65) {
				gscn_id[ngscn] = 3 * N_g + (ms[mi] - 3) / 2;
				gscn_mhz[ngscn] = f;
				ngscn++;
			}
		}
	}

	int umts_hits = 0;
	float umts_best = 0.0f;

	for (int s = 0; s < nsnaps; s++) {
		float Xr[FFT_CORR] = {0}, Xi[FFT_CORR] = {0};
		for (int i = 0; i < SNAP_LEN; i++) {
			Xr[i] = snaps[s].re[i];
			Xi[i] = snaps[s].im[i];
		}
		fft_radix2(Xr, Xi, FFT_CORR, 0);

		/* --- A. Fast LTE PSS search across 100 kHz EARFCN raster --- */
		float best_lte_r = 0.0f;
		int best_lte_n2 = 0, best_lte_fkhz = 0;
		for (int f_khz = -1800; f_khz <= 1800; f_khz += 100) {
			double f_adj = f_khz + (g_have_ppm ? (f_lo_mhz * g_learned_ppm * 1e-3) : 0.0);
			int k0 = (int)llround(f_adj / bin_khz);
			for (int n2 = 0; n2 < 3; n2++) {
				float dr[FFT_DEC], di[FFT_DEC];
				for (int m = 0; m < FFT_DEC; m++) {
					int sm = (m < FFT_DEC/2) ? m : (m - FFT_DEC);
					int ix = (k0 + sm) & (FFT_CORR - 1);
					int it = sm & (FFT_CORR - 1);
					float a = Xr[ix], b = Xi[ix];
					float tr = g_lte_pss_fft_r[n2][it];
					float ti = g_lte_pss_fft_i[n2][it];
					dr[m] = a * tr - b * ti;
					di[m] = a * ti + b * tr;
				}
				fft_radix2(dr, di, FFT_DEC, 1);
				/* Compensate 1/4 decimation scaling: IFFT(512) = 4 * IFFT(2048) */
				for (int q = 0; q <= (VALID_LEN - 1) / DEC_FACTOR; q++) {
					int p = q * DEC_FACTOR;
					float en = snaps[s].csum[p + NFFT_SYM] - snaps[s].csum[p];
					float mag = 0.25f * sqrtf((dr[q]*dr[q] + di[q]*di[q]) / (en + 1e-12f));
					if (mag > best_lte_r) {
						best_lte_r = mag;
						best_lte_n2 = n2;
						best_lte_fkhz = f_khz;
					}
				}
			}
		}

		if (best_lte_r > 0.30f) {
			/* Fine CFO refinement: +-120 kHz in 5 kHz steps, then +-6 kHz in 0.5 kHz steps */
			double best_df = best_lte_fkhz;
			float best_r = 0.0f;
			int best_pos = 0;
			for (double df = best_lte_fkhz - 120.0; df <= best_lte_fkhz + 120.1; df += 5.0) {
				int pos = 0;
				float r = corr_exact_1d(&snaps[s], df,
							g_lte_pss_fft_r[best_lte_n2],
							g_lte_pss_fft_i[best_lte_n2], &pos);
				if (r > best_r) { best_r = r; best_df = df; best_pos = pos; }
			}
			double df0 = best_df;
			for (double df = df0 - 6.0; df <= df0 + 6.05; df += 0.5) {
				int pos = 0;
				float r = corr_exact_1d(&snaps[s], df,
							g_lte_pss_fft_r[best_lte_n2],
							g_lte_pss_fft_i[best_lte_n2], &pos);
				if (r > best_r) { best_r = r; best_df = df; best_pos = pos; }
			}

			float cp = measure_cp_at(&snaps[s], best_df, best_pos);
			/* Validate real LTE PSS and reject Zadoff-Chu chirp-ridge ghosts */
			double fc_meas = f_lo_mhz + best_df / 1000.0;
			double fc_nom  = floor(fc_meas * 10.0 + 0.5) / 10.0; /* nearest 100 kHz EARFCN */
			double cfo_khz = (fc_meas - fc_nom) * 1000.0;
			int cfo_ok = fabs(cfo_khz) < 20.0;
			if (g_have_ppm && cp < 0.75f) {
				double exp_cfo = fc_nom * g_learned_ppm * 1e-3;
				if (fabs(cfo_khz - exp_cfo) > 3.5) cfo_ok = 0;
			}
			if (cfo_ok && ((best_r >= 0.38f && cp >= 0.75f) || (best_r >= 0.65f && best_pos < CP_NORM))) {
				if (best_r > 0.55f && cp > 0.85f) {
					g_learned_ppm = (cfo_khz / fc_nom) * 1000.0;
					g_have_ppm = 1;
				}
				sss_res_t sr = decode_lte_partial_sss(&snaps[s], best_df,
								      best_lte_n2, best_pos);
				int pci = (sr.valid && sr.zscore >= 3.8f) ? sr.pci : -1;
				int earfcn = freq_to_earfcn(band, fc_nom);
				cell_t *c = find_or_add_cell(RAT_LTE, band, earfcn,
							     fc_nom, best_lte_n2, pci);
				if (c) {
					c->hits++;
					if (best_r > c->best_rho) {
						c->best_rho = best_r;
						c->cfo_khz = cfo_khz;
						c->freq_mhz = fc_nom;
						c->channel = earfcn;
					}
					if (cp > c->best_cp) c->best_cp = cp;
					if (rssi_dbm > c->rssi_dbm) c->rssi_dbm = rssi_dbm;
					if (pci >= 0) {
						if (c->pci < 0 || sr.zscore > c->best_z) {
							c->pci = pci;
							c->best_z = sr.zscore;
						}
						if (c->pci == pci) {
							c->pci_votes++;
							c->sf_mask |= (sr.sf == 0 ? 1 : 2);
						}
					}
				}
					if (verbose) {
						printf("    [LTE] snap=%3d rho=%.3f CP=%.2f fc=%.4f MHz (EARFCN %d, cfo=%+.1f kHz) N2=%d pos=%d",
						       s, best_r, cp, fc_meas, earfcn, cfo_khz, best_lte_n2, best_pos);
						if (sr.valid)
							printf(" | SSS(%ds): PCI=%d sf=%d z=%.1fσ",
							       sr.n_samples, sr.pci, sr.sf, sr.zscore);
						printf("\n");
						fflush(stdout);
					}
			}
		}

		/* --- B. Fast 5G NR PSS search on 3GPP GSCN raster --- */
		float best_nr_r = 0.0f;
		int best_nr_n2 = 0, best_nr_g = 0;
		for (int g = 0; g < ngscn; g++) {
			double df_nom = (gscn_mhz[g] - f_lo_mhz) * 1000.0 +
					(g_have_ppm ? (gscn_mhz[g] * g_learned_ppm * 1e-3) : 0.0);
			int k0 = (int)llround(df_nom / bin_khz);
			for (int n2 = 0; n2 < 3; n2++) {
				float dr[FFT_DEC], di[FFT_DEC];
				for (int m = 0; m < FFT_DEC; m++) {
					int sm = (m < FFT_DEC/2) ? m : (m - FFT_DEC);
					int ix = (k0 + sm) & (FFT_CORR - 1);
					int it = sm & (FFT_CORR - 1);
					float a = Xr[ix], b = Xi[ix];
					float tr = g_nr_pss_fft_r[n2][it];
					float ti = g_nr_pss_fft_i[n2][it];
					dr[m] = a * tr - b * ti;
					di[m] = a * ti + b * tr;
				}
				fft_radix2(dr, di, FFT_DEC, 1);
				for (int q = 0; q <= (VALID_LEN - 1) / DEC_FACTOR; q++) {
					int p = q * DEC_FACTOR;
					float en = snaps[s].csum[p + NFFT_SYM] - snaps[s].csum[p];
					float mag = 0.25f * sqrtf((dr[q]*dr[q] + di[q]*di[q]) / (en + 1e-12f));
					if (mag > best_nr_r) {
						best_nr_r = mag;
						best_nr_n2 = n2;
						best_nr_g = g;
					}
				}
			}
		}
		if (best_nr_r > 0.32f) {
			double df_base = (gscn_mhz[best_nr_g] - f_lo_mhz) * 1000.0 +
					 (g_have_ppm ? (gscn_mhz[best_nr_g] * g_learned_ppm * 1e-3) : 0.0);
			double best_df = df_base;
			float best_r = 0.0f;
			int best_pos = 0;
			for (double df = df_base - 25.0; df <= df_base + 25.1; df += 2.0) {
				int pos = 0;
				float r = corr_exact_1d(&snaps[s], df,
							g_nr_pss_fft_r[best_nr_n2],
							g_nr_pss_fft_i[best_nr_n2], &pos);
				if (r > best_r) { best_r = r; best_df = df; best_pos = pos; }
			}
			float cp = measure_cp_at(&snaps[s], best_df, best_pos);
			if (best_r >= 0.42f && cp >= 0.70f) {
				double cfo = best_df - (gscn_mhz[best_nr_g] - f_lo_mhz) * 1000.0;
				cell_t *c = find_or_add_cell(RAT_NR, band, gscn_id[best_nr_g],
							     gscn_mhz[best_nr_g], best_nr_n2, -1);
				if (c) {
					c->hits++;
					if (best_r > c->best_rho) {
						c->best_rho = best_r;
						c->cfo_khz = cfo;
					}
					if (cp > c->best_cp) c->best_cp = cp;
					if (rssi_dbm > c->rssi_dbm) c->rssi_dbm = rssi_dbm;
				}
				if (verbose) {
					printf("    [5G NR PSS] snap=%3d rho=%.3f CP=%.2f GSCN=%d (%.2f MHz, cfo=%+.1f kHz) N2=%d pos=%d\n",
					       s, best_r, cp, gscn_id[best_nr_g], gscn_mhz[best_nr_g],
					       cfo, best_nr_n2, best_pos);
					fflush(stdout);
				}
			}
		}

		/* --- C. Standalone Differential 5G NR SSS check on high-CP snaps --- */
		if (snap_best_cp[s] > 0.85f && snap_best_cp_pos[s] + NFFT_SYM <= SNAP_LEN) {
			int pos = snap_best_cp_pos[s];
			for (int g = 0; g < ngscn; g++) {
				double df_khz = (gscn_mhz[g] - f_lo_mhz) * 1000.0 +
						(g_have_ppm ? (gscn_mhz[g] * g_learned_ppm * 1e-3) : 0.0);
				float sr[NFFT_SYM], si[NFFT_SYM], yr[NFFT_SYM], yi[NFFT_SYM];
				double w = -2.0 * M_PI * (df_khz * 1e3 / FS_HZ);
				double cw = cos(w), sw = sin(w);
				double cr = cos(w * pos), ci = sin(w * pos);
				for (int i = 0; i < NFFT_SYM; i++) {
					sr[i] = (float)(snaps[s].re[pos + i] * cr - snaps[s].im[pos + i] * ci);
					si[i] = (float)(snaps[s].re[pos + i] * ci + snaps[s].im[pos + i] * cr);
					double ncr = cr * cw - ci * sw;
					ci = cr * sw + ci * cw;
					cr = ncr;
				}
				fft640(sr, si, yr, yi, 0);
				/* Differential adjacent-SC products for k = -64..+62 (126 diffs) */
				float dr[126], di[126];
				double dnorm = 0.0;
				for (int n = 0; n < 126; n++) {
					int k1 = (n - 64 < 0) ? (NFFT_SYM + n - 64) : (n - 64);
					int k2 = (n - 63 < 0) ? (NFFT_SYM + n - 63) : (n - 63);
					dr[n] = yr[k1]*yr[k2] + yi[k1]*yi[k2];
					di[n] = yi[k1]*yr[k2] - yr[k1]*yi[k2];
					dnorm += sqrt((double)dr[n]*dr[n] + (double)di[n]*di[n]);
				}
				if (dnorm < 1e-12) continue;
				float best_sc = 0.0f;
				int best_pci = 0;
				double sum = 0.0, sum2 = 0.0;
				for (int pci = 0; pci < 1008; pci++) {
					float ar = 0.0f, ai = 0.0f;
					const int8_t *ds = g_nr_sss_diff[pci];
					for (int n = 0; n < 126; n++) {
						ar += dr[n] * ds[n];
						ai += di[n] * ds[n];
					}
					float sc = (float)(sqrt((double)ar*ar + (double)ai*ai) / dnorm);
					sum += sc;
					sum2 += (double)sc * sc;
					if (sc > best_sc) { best_sc = sc; best_pci = pci; }
				}
				double mean = sum / 1008.0;
				double sd = sqrt(fmax(sum2 / 1008.0 - mean*mean, 1e-12));
				float z = (float)((best_sc - mean) / sd);
				if (z >= 6.5f && best_sc >= 0.40f) {
					cell_t *c = find_or_add_cell(RAT_NR, band, gscn_id[g],
								     gscn_mhz[g], best_pci % 3, best_pci);
					if (c) {
						c->pci = best_pci;
						c->pci_votes++;
						if (z > c->best_z) c->best_z = z;
						if (snap_best_cp[s] > c->best_cp) c->best_cp = snap_best_cp[s];
						if (rssi_dbm > c->rssi_dbm) c->rssi_dbm = rssi_dbm;
					}
					if (verbose) {
						printf("    [5G NR SSS] snap=%3d GSCN=%d (%.2f MHz) NR_PCI=%d sc=%.3f z=%.1fσ\n",
						       s, gscn_id[g], gscn_mhz[g], best_pci, best_sc, z);
					}
				}
			}
		}

		/* --- D. 3G UMTS P-SCH check (only when channel is NOT strongly OFDM) --- */
		if (cp_high_cnt * 10 < nsnaps) {
			/* Check offsets -1000..+1000 kHz in 200 kHz steps (exact UARFCN raster) */
			for (int f_khz = -800; f_khz <= 800; f_khz += 200) {
				int k0 = (int)llround((double)f_khz / bin_khz);
				float dr[FFT_DEC], di[FFT_DEC];
				for (int m = 0; m < FFT_DEC; m++) {
					int sm = (m < FFT_DEC/2) ? m : (m - FFT_DEC);
					int ix = (k0 + sm) & (FFT_CORR - 1);
					int it = sm & (FFT_CORR - 1);
					float a = Xr[ix], b = Xi[ix];
					dr[m] = a * g_umts_psch_fft_r[it] - b * g_umts_psch_fft_i[it];
					di[m] = a * g_umts_psch_fft_i[it] + b * g_umts_psch_fft_r[it];
				}
				fft_radix2(dr, di, FFT_DEC, 1);
				for (int q = 0; q <= (VALID_LEN - 1) / DEC_FACTOR; q++) {
					int p = q * DEC_FACTOR;
					float en = snaps[s].csum[p + NFFT_SYM] - snaps[s].csum[p];
					float mag = 0.25f * sqrtf((dr[q]*dr[q] + di[q]*di[q]) / (en + 1e-12f));
					if (mag > 0.30f) {
						umts_hits++;
						if (mag > umts_best) umts_best = mag;
					}
				}
			}
		}
	}

	if (cp_high_cnt * 10 < nsnaps && rssi_dbm > -82.0f && umts_hits >= 3) {
		int uarfcn = (band == 1) ? (int)llround(f_lo_mhz * 5.0)
					 : (int)llround((f_lo_mhz - 340.0) * 5.0);
		cell_t *c = find_or_add_cell(RAT_UMTS, band, uarfcn, f_lo_mhz, -1, -1);
		if (c) {
			c->hits += umts_hits;
			if (umts_best > c->best_rho) c->best_rho = umts_best;
			if (rssi_dbm > c->rssi_dbm) c->rssi_dbm = rssi_dbm;
		}
	}

	if (verbose) {
		printf("  Window B%d LO=%.1f MHz (RSSI=%.1f dBm): OFDM_CP mean=%.3f high(>0.7)=%d/%d, UMTS_PSCH hits=%d(max=%.2f)\n",
		       band, f_lo_mhz, rssi_dbm, mean_cp, cp_high_cnt, nsnaps, umts_hits, umts_best);
	}

	free(snap_best_cp);
	free(snap_best_cp_pos);
	free(snaps);
}

static void print_summary_table(void)
{
	printf("\n========================================================================================================\n");
	printf("  LIVE NEIGHBOR CELLULAR ANTENNA SCAN SUMMARY (U8500 Modem RX-only @ 9.6 MS/s, Band 1/n1 & Band 8/n8)\n");
	printf("========================================================================================================\n");
	printf("%-14s | %-4s | %-10s | %-12s | %-8s | %-10s | %-9s | %-8s | %s\n",
	       "RAT", "Band", "Freq (MHz)", "Chan", "RSSI", "PCI", "CFO (kHz)", "Peak", "Evidence");
	printf("---------------+------+------------+--------------+----------+------------+-----------+----------+------------------------\n");
	int shown = 0;
	for (int i = 0; i < g_ncells; i++) {
		cell_t *c = &g_cells[i];
		/* Filter out single-hit weak noise */
		if (c->rat == RAT_LTE && c->hits < 1) continue;
		if (c->rat == RAT_LTE && c->hits == 1 && c->best_rho < 0.48f) continue;
		if (c->rat == RAT_NR && c->hits == 0 && c->pci_votes < 2) continue;

		const char *rat_s = (c->rat == RAT_LTE) ? "4G LTE"
				  : (c->rat == RAT_NR)  ? "5G NR (NSA/SA)"
							: "3G UMTS/WCDMA";
		char band_s[8], chan_s[20], pci_s[24], rssi_s[16], cfo_s[16], ev_s[80];
		snprintf(band_s, sizeof(band_s), "%s%d", (c->rat == RAT_NR) ? "n" : "B", c->band);
		if (c->rat == RAT_LTE)      snprintf(chan_s, sizeof(chan_s), "EARFCN %d", c->channel);
		else if (c->rat == RAT_NR)  snprintf(chan_s, sizeof(chan_s), "GSCN %d", c->channel);
		else                        snprintf(chan_s, sizeof(chan_s), "UARFCN %d", c->channel);

		if (c->pci >= 0) snprintf(pci_s, sizeof(pci_s), "%d (N2=%d)", c->pci, c->pci % 3);
		else if (c->nid2 >= 0) snprintf(pci_s, sizeof(pci_s), "? (N2=%d)", c->nid2);
		else snprintf(pci_s, sizeof(pci_s), "-");

		if (c->rssi_dbm > -200.0f) snprintf(rssi_s, sizeof(rssi_s), "%.1f dBm", c->rssi_dbm);
		else snprintf(rssi_s, sizeof(rssi_s), "n/a");

		if (c->rat != RAT_UMTS) snprintf(cfo_s, sizeof(cfo_s), "%+.1f", c->cfo_khz);
		else snprintf(cfo_s, sizeof(cfo_s), "-");

		if (c->rat == RAT_LTE) {
			snprintf(ev_s, sizeof(ev_s), "PSS:%d CP:%.2f SSS:%d(%.1fσ)%s",
				 c->hits, c->best_cp, c->pci_votes, c->best_z,
				 (c->sf_mask == 3) ? " sf0+5" : (c->sf_mask == 1 ? " sf0" : (c->sf_mask == 2 ? " sf5" : "")));
		} else if (c->rat == RAT_NR) {
			snprintf(ev_s, sizeof(ev_s), "NR-PSS:%d NR-SSS:%d(%.1fσ) CP:%.2f",
				 c->hits, c->pci_votes, c->best_z, c->best_cp);
		} else {
			snprintf(ev_s, sizeof(ev_s), "P-SCH:%d hits (non-OFDM)", c->hits);
		}

		printf("%-14s | %-4s | %10.2f | %-12s | %-8s | %-10s | %-9s | %8.3f | %s\n",
		       rat_s, band_s, c->freq_mhz, chan_s, rssi_s, pci_s, cfo_s,
		       (c->best_rho > 0.0f) ? c->best_rho : c->best_cp, ev_s);
		shown++;
	}
	if (shown == 0)
		printf("  (no cells decoded above threshold)\n");
	printf("========================================================================================================\n");
	if (g_have_ppm)
		printf("  Learned modem TCXO offset: %+.2f ppm | Note: 5G NSA vs SA requires MIB/SIB1 (>20 ms), beyond 106.7 us snap.\n",
		       g_learned_ppm);
}

/* =========================================================================
 * U8500 Modem PhoNet / ISI Control (Device-Only)
 * ========================================================================= */

#ifndef MODEM_SDR_HOST_ONLY

static uint8_t g_tid = 1;

static int pn_xfer(int fd, uint8_t dev, uint8_t res,
		   const uint8_t *tx, size_t txlen,
		   uint8_t *rx, size_t rxmax, int timeout_ms)
{
	struct sockaddr_pn dst = {
		.spn_family = AF_PHONET,
		.spn_dev = dev,
		.spn_obj = 0x00,
		.spn_resource = res,
	};
	if (sendto(fd, tx, txlen, 0, (struct sockaddr *)&dst, sizeof(dst)) < 0)
		return -1;
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	if (poll(&pfd, 1, timeout_ms) <= 0)
		return 0;
	struct sockaddr_pn src;
	socklen_t slen = sizeof(src);
	return (int)recvfrom(fd, rx, rxmax, 0, (struct sockaddr *)&src, &slen);
}

static int set_wcdma_band(int fd, uint32_t band_mask)
{
	uint8_t tx[12] = {
		g_tid++, 0x11, 0x00, 0x01,
		0x00, 0x1B, 0x00, 0x08,
		(band_mask >> 24) & 0xFF, (band_mask >> 16) & 0xFF,
		(band_mask >> 8) & 0xFF, band_mask & 0xFF
	};
	uint8_t rx[64];
	int n = pn_xfer(fd, 0x64, 0xEC, tx, sizeof(tx), rx, sizeof(rx), 500);
	return (n >= 4 && rx[1] == 0x12 && rx[3] == 0) ? 0 : -1;
}

static int tune_wcdma_rx(int fd, uint32_t band_mask, uint16_t uarfcn, int16_t rx_q88)
{
	uint8_t tx[24] = {
		g_tid++, 0x27, 0x00, 0x01,
		0x00, 0x73, 0x00, 0x14,
		(band_mask >> 24) & 0xFF, (band_mask >> 16) & 0xFF,
		(band_mask >> 8) & 0xFF, band_mask & 0xFF,
		(uarfcn >> 8) & 0xFF, uarfcn & 0xFF,
		0x00, 0x00,
		0x00, 0x00, 0x00, 0x00,
		0x00, 0x00,
		(rx_q88 >> 8) & 0xFF, rx_q88 & 0xFF,
	};
	uint8_t rx[64];
	int n = pn_xfer(fd, 0x64, 0xEC, tx, sizeof(tx), rx, sizeof(rx), 1000);
	return (n >= 4 && rx[1] == 0x28 && rx[3] == 0) ? 0 : -1;
}

static int stop_rx(int fd)
{
	uint8_t tx[4] = { g_tid++, 0x29, 0x00, 0x00 };
	uint8_t rx[64];
	return pn_xfer(fd, 0x64, 0xEC, tx, sizeof(tx), rx, sizeof(rx), 500);
}

static int read_rssi_raw(int fd, int16_t *out)
{
	uint8_t tx[4] = { g_tid++, 0x2B, 0x00, 0x00 };
	uint8_t rx[64];
	int n = pn_xfer(fd, 0x64, 0xEC, tx, sizeof(tx), rx, sizeof(rx), 500);
	if (n < 6 || rx[1] != 0x2C)
		return -1;
	*out = (int16_t)((rx[4] << 8) | rx[5]);
	return 0;
}

static float read_rssi_wait(int fd, int max_ms)
{
	for (int t = 0; t < max_ms; t += 10) {
		int16_t v = 0x0080;
		if (read_rssi_raw(fd, &v) == 0 && v != 0x0080)
			return (float)v / 256.0f;
		usleep(10000);
	}
	return -999.0f;
}

/* Capture one 1024-pair WCDMA snapshot (3 chunks: 441 + 441 + 142) */
static int capture_wcdma_snap(int fd, int16_t *out_iq, uint16_t *out_fs)
{
	int got_pairs = 0;
	for (int chunk = 0; chunk < 3 && got_pairs < SNAP_LEN; chunk++) {
		uint8_t tx[16] = {
			g_tid++, 0x1D, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
			0x00, 0xB8, 0x00, 0x08,
			0x00, 0x02,
			(chunk == 0) ? 0x01 : 0x00,
			0x01,
		};
		uint8_t rx[2048];
		int n = pn_xfer(fd, 0x64, 0xEC, tx, sizeof(tx), rx, sizeof(rx), 1000);
		if (n < 28 || rx[1] != 0x1E || rx[8] != 0x00 || rx[9] != 0xB9)
			return -1;
		uint16_t status = (uint16_t)((rx[12] << 8) | rx[13]);
		if (status != 0)
			return -2;
		if (out_fs)
			*out_fs = (uint16_t)((rx[18] << 8) | rx[19]);
		uint16_t npairs = (uint16_t)((rx[26] << 8) | rx[27]);
		if (28 + npairs * 4 > n)
			return -3;
		for (int i = 0; i < npairs && got_pairs < SNAP_LEN; i++) {
			int off = 28 + i * 4;
			out_iq[got_pairs * 2 + 0] = (int16_t)((rx[off] << 8) | rx[off + 1]);
			out_iq[got_pairs * 2 + 1] = (int16_t)((rx[off + 2] << 8) | rx[off + 3]);
			got_pairs++;
		}
	}
	return got_pairs;
}

static int capture_window(int fd, uint32_t band_mask, uint16_t uarfcn,
			  int dbm, int nsnaps, int pace_us,
			  int16_t *buf, float *out_rssi)
{
	if (tune_wcdma_rx(fd, band_mask, uarfcn, (int16_t)(dbm * 256)) != 0)
		return -1;
	float rssi = read_rssi_wait(fd, 200);
	if (out_rssi) *out_rssi = rssi;
	/* Re-set RX gain if signal is much stronger/weaker than initial guess */
	if (rssi > -110.0f && fabsf(rssi - (float)dbm) > 12.0f) {
		int adj = (int)llround(rssi);
		if (adj > -35) adj = -35;
		if (adj < -95) adj = -95;
		stop_rx(fd);
		if (tune_wcdma_rx(fd, band_mask, uarfcn, (int16_t)(adj * 256)) != 0)
			return -1;
		rssi = read_rssi_wait(fd, 150);
		if (out_rssi) *out_rssi = rssi;
	}
	int ok = 0;
	for (int s = 0; s < nsnaps; s++) {
		uint16_t fs = 0;
		int np = capture_wcdma_snap(fd, buf + (size_t)ok * SNAP_LEN * 2, &fs);
		if (np == SNAP_LEN) ok++;
		else if (np < 0) break;
		if (pace_us > 0) {
			/* Pseudo-random jitter (1..5 ms) prevents beat-aliasing with 5ms/20ms sync */
			uint32_t h = (uint32_t)(s + 1) * 2654435761u;
			useconds_t j = (useconds_t)(1000 + ((h >> 16) % (uint32_t)(pace_us * 2)));
			usleep(j);
		}
	}
	stop_rx(fd);
	return ok;
}

static int open_phonet(void)
{
	int fd = socket(AF_PHONET, SOCK_DGRAM, 0);
	if (fd < 0) { perror("socket(AF_PHONET)"); return -1; }
	struct sockaddr_pn local = { .spn_family = AF_PHONET, .spn_dev = 0x00 };
	if (bind(fd, (struct sockaddr *)&local, sizeof(local)) < 0) {
		perror("bind(AF_PHONET)");
		close(fd);
		return -1;
	}
	return fd;
}

static int cmd_sweep(int fd)
{
	printf("=== WCDMA/LTE/NR Band 1 Sweep (2112.4 - 2167.4 MHz) ===\n");
	if (set_wcdma_band(fd, 0x00000001) == 0) {
		for (uint16_t u = 10562; u <= 10838; u += 5) {
			if (tune_wcdma_rx(fd, 0x00000001, u, (int16_t)(-75 * 256)) == 0) {
				float rssi = read_rssi_wait(fd, 200);
				printf("B1 uarfcn=%5u freq=%6.1f MHz  rssi=%6.2f dBm\n", u, u * 0.2, rssi);
				fflush(stdout);
				stop_rx(fd);
			}
		}
	}
	printf("=== WCDMA/LTE/NR Band 8 Sweep (927.4 - 957.4 MHz) ===\n");
	if (set_wcdma_band(fd, 0x00000080) == 0) {
		for (uint16_t u = 2937; u <= 3088; u += 5) {
			if (tune_wcdma_rx(fd, 0x00000080, u, (int16_t)(-75 * 256)) == 0) {
				float rssi = read_rssi_wait(fd, 200);
				printf("B8 uarfcn=%5u freq=%6.1f MHz  rssi=%6.2f dBm\n", u, 340.0 + u * 0.2, rssi);
				fflush(stdout);
				stop_rx(fd);
			}
		}
	}
	return 0;
}

static int cmd_scan(int fd, int do_b1, int do_b8, int nsnaps, int verbose)
{
	int16_t *buf = malloc((size_t)nsnaps * SNAP_LEN * 2 * sizeof(int16_t));
	if (!buf) { perror("malloc"); return 1; }

	/*
	 * Each 9.6 MS/s capture covers +-1.8 MHz (3.6 MHz usable LTE/NR window).
	 * Sweep active blocks first at 3.2 MHz spacing to cover 100% of each band
	 * without hammering the modem unnecessarily.
	 */
	if (do_b1) {
		printf("\n>>> Scanning Band 1 / n1 (2110 - 2170 MHz), %d snaps/window...\n", nsnaps);
		fflush(stdout);
		if (set_wcdma_band(fd, 0x00000001) != 0) {
			fprintf(stderr, "set_wcdma_band(B1) failed\n");
		} else {
			/* 18 windows x 3.2 MHz = 2112.4 .. 2166.8 MHz (full 60 MHz Band 1!) */
			for (uint16_t u = 10564; u <= 10836; u += 16) {
				double flo = u * 0.2;
				/* Quick RSSI pre-check before capturing I/Q */
				if (tune_wcdma_rx(fd, 0x00000001, u, (int16_t)(-75 * 256)) != 0) {
					fprintf(stderr, "tune B1 u=%u failed (modem reset?)\n", u);
					break;
				}
				float rssi = read_rssi_wait(fd, 150);
				stop_rx(fd);
				if (rssi < -96.0f) {
					printf("  B1 LO=%.1f MHz RSSI=%.1f dBm (quiet, skipped)\n", flo, rssi);
					fflush(stdout);
					continue;
				}
				printf("TUNE B1 %.1f %.1f\n", flo, rssi);
				fflush(stdout);
				int got = capture_window(fd, 0x00000001, u, (int)llround(rssi),
							 nsnaps, 2500, buf, &rssi);
				if (got <= 0) {
					fprintf(stderr, "capture B1 u=%u failed (got=%d)\n", u, got);
					break;
				}
				analyze_window(buf, got, 1, flo, rssi, verbose);
				fflush(stdout);
			}
		}
	}

	if (do_b8) {
		printf("\n>>> Scanning Band 8 / n8 (925 - 960 MHz), %d snaps/window...\n", nsnaps);
		fflush(stdout);
		if (set_wcdma_band(fd, 0x00000080) != 0) {
			fprintf(stderr, "set_wcdma_band(B8) failed\n");
		} else {
			/* 10 windows x 3.2 MHz = 927.6 .. 956.4 MHz (full 35 MHz Band 8!) */
			for (uint16_t u = 2938; u <= 3086; u += 16) {
				double flo = 340.0 + u * 0.2;
				if (tune_wcdma_rx(fd, 0x00000080, u, (int16_t)(-70 * 256)) != 0) {
					fprintf(stderr, "tune B8 u=%u failed (modem reset?)\n", u);
					break;
				}
				float rssi = read_rssi_wait(fd, 150);
				stop_rx(fd);
				if (rssi < -96.0f) {
					printf("  B8 LO=%.1f MHz RSSI=%.1f dBm (quiet, skipped)\n", flo, rssi);
					fflush(stdout);
					continue;
				}
				printf("TUNE B8 %.1f %.1f\n", flo, rssi);
				fflush(stdout);
				int got = capture_window(fd, 0x00000080, u, (int)llround(rssi),
							 nsnaps, 2500, buf, &rssi);
				if (got <= 0) {
					fprintf(stderr, "capture B8 u=%u failed (got=%d)\n", u, got);
					break;
				}
				analyze_window(buf, got, 8, flo, rssi, verbose);
				fflush(stdout);
			}
		}
	}

	print_summary_table();
	free(buf);
	return 0;
}

#endif /* !MODEM_SDR_HOST_ONLY */

static int cmd_offline(const char *path, int band, double f_lo_mhz)
{
	FILE *fp = fopen(path, "rb");
	if (!fp) { perror("fopen"); return 1; }
	fseek(fp, 0, SEEK_END);
	long sz = ftell(fp);
	fseek(fp, 0, SEEK_SET);
	int nsnaps = (int)(sz / (SNAP_LEN * 2 * (long)sizeof(int16_t)));
	if (nsnaps <= 0) { fclose(fp); fprintf(stderr, "Empty IQ file\n"); return 1; }
	int16_t *buf = malloc((size_t)nsnaps * SNAP_LEN * 2 * sizeof(int16_t));
	if (!buf) { fclose(fp); perror("malloc"); return 1; }
	if (fread(buf, sizeof(int16_t), (size_t)nsnaps * SNAP_LEN * 2, fp) !=
	    (size_t)nsnaps * SNAP_LEN * 2) {
		perror("fread");
		free(buf);
		fclose(fp);
		return 1;
	}
	fclose(fp);
	analyze_window(buf, nsnaps, band, f_lo_mhz, -70.0f, 1);
	print_summary_table();
	free(buf);
	return 0;
}

int main(int argc, char **argv)
{
	init_3gpp_templates();

	if (argc >= 4 && !strcmp(argv[1], "offline")) {
		int band = (argc >= 5) ? atoi(argv[4]) : 1;
		return cmd_offline(argv[2], band, atof(argv[3]));
	}

#ifndef MODEM_SDR_HOST_ONLY
	if (argc >= 2 && !strcmp(argv[1], "sweep")) {
		int fd = open_phonet();
		if (fd < 0) return 1;
		int rc = cmd_sweep(fd);
		close(fd);
		return rc;
	}

	if (argc >= 2 && !strcmp(argv[1], "scan")) {
		int do_b1 = 0, do_b8 = 0, nsnaps = 200, verbose = 1;
		for (int i = 2; i < argc; i++) {
			if (!strcmp(argv[i], "--b1")) do_b1 = 1;
			else if (!strcmp(argv[i], "--b8")) do_b8 = 1;
			else if (!strcmp(argv[i], "--quiet")) verbose = 0;
			else if (!strcmp(argv[i], "--snaps") && i + 1 < argc)
				nsnaps = atoi(argv[++i]);
		}
		if (!do_b1 && !do_b8) { do_b1 = 1; do_b8 = 1; }
		int fd = open_phonet();
		if (fd < 0) return 1;
		int rc = cmd_scan(fd, do_b1, do_b8, nsnaps, verbose);
		close(fd);
		return rc;
	}

	if (argc >= 4 && !strcmp(argv[1], "focus")) {
		int band = atoi(argv[2]);
		double freq = atof(argv[3]);
		int nsnaps = (argc >= 5) ? atoi(argv[4]) : 300;
		uint32_t bmask = (band == 1) ? 0x00000001 : 0x00000080;
		uint16_t uarfcn = (band == 1) ? (uint16_t)llround(freq * 5.0)
					      : (uint16_t)llround((freq - 340.0) * 5.0);
		double flo = (band == 1) ? (uarfcn * 0.2) : (340.0 + uarfcn * 0.2);
		int fd = open_phonet();
		if (fd < 0) return 1;
		if (set_wcdma_band(fd, bmask) != 0) {
			fprintf(stderr, "set_wcdma_band failed\n"); close(fd); return 1;
		}
		int16_t *buf = malloc((size_t)nsnaps * SNAP_LEN * 2 * sizeof(int16_t));
		float rssi = -999.0f;
		int ok = capture_window(fd, bmask, uarfcn, -70, nsnaps, 2500, buf, &rssi);
		if (ok > 0) {
			analyze_window(buf, ok, band, flo, rssi, 1);
			print_summary_table();
		} else {
			fprintf(stderr, "capture failed\n");
		}
		free(buf);
		close(fd);
		return (ok > 0) ? 0 : 1;
	}

	if (argc >= 6 && !strcmp(argv[1], "capture")) {
		uint32_t band_mask = (uint32_t)strtoul(argv[2], NULL, 0);
		uint16_t uarfcn = (uint16_t)strtoul(argv[3], NULL, 0);
		int dbm = atoi(argv[4]);
		int nsnaps = atoi(argv[5]);
		const char *outpath = (argc >= 7) ? argv[6] : "/tmp/iq_cap.bin";
		int fd = open_phonet();
		if (fd < 0) return 1;
		if (set_wcdma_band(fd, band_mask) != 0) {
			fprintf(stderr, "set_wcdma_band failed\n"); close(fd); return 1;
		}
		int16_t *buf = malloc((size_t)nsnaps * SNAP_LEN * 2 * sizeof(int16_t));
		float rssi = -999.0f;
		int ok = capture_window(fd, band_mask, uarfcn, dbm, nsnaps, 2500, buf, &rssi);
		if (ok > 0) {
			FILE *fp = fopen(outpath, "wb");
			if (fp) {
				fwrite(buf, sizeof(int16_t), (size_t)ok * SNAP_LEN * 2, fp);
				fclose(fp);
			}
		}
		printf("Captured %d/%d snaps (1024 pairs each, fs=9600 kHz, rssi=%.2f dBm) -> %s\n",
		       ok, nsnaps, rssi, outpath);
		free(buf);
		close(fd);
		return (ok > 0) ? 0 : 1;
	}
#endif

	fprintf(stderr,
		"Usage:\n"
		"  %s sweep\n"
		"  %s scan [--b1] [--b8] [--snaps N] [--quiet]\n"
		"  %s capture <band_mask> <uarfcn> <dbm> <nsnaps> <outfile>\n"
		"  %s offline <iq.bin> <f_lo_mhz> [band]\n",
		argv[0], argv[0], argv[0], argv[0]);
	return 1;
}

/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Shared zero-dependency GNSS orbit, RINEX, PVT/velocity WLS solver,
 * atmospheric models, and NMEA-0183 formatter for gki_world userspace
 * GNSS engines (mtk-gnss, cg2900-gnss, etc.).
 */
#ifndef _GKIW_GNSS_PVT_H
#define _GKIW_GNSS_PVT_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* Physical / WGS-84 / GPS constants (ICD-GPS-200) */
#define GPS_PI         3.1415926535898
#define GPS_MU         3.986005e14        /* Earth gravitational constant (m^3/s^2) */
#define GPS_OMEGA_E    7.2921151467e-5    /* Earth rotation rate (rad/s) */
#define GPS_C          299792458.0        /* Speed of light (m/s) */
#define GPS_L1_FREQ    1575.42e6          /* GPS L1 carrier (Hz) */
#define GPS_F_REL      (-4.442807633e-10) /* Relativistic clock correction constant */
#define GPS_EPOCH_UNIX 315964800LL        /* 1980-01-06 00:00:00 UTC */
#define GPS_LEAP_SECS  18LL               /* Current GPS-UTC leap seconds */
#define SECS_PER_WEEK  604800.0

#define WGS84_A        6378137.0
#define WGS84_F        (1.0 / 298.257223563)
#define WGS84_E2       (WGS84_F * (2.0 - WGS84_F))

/* GLONASS PZ-90 constants */
#define PZ90_MU        3.9860044e14
#define PZ90_AE        6378136.0
#define PZ90_J20       1.0826257e-3
#define PZ90_OMEGA_E   7.292115e-5

#define MAX_GPS_SV     32
#define MAX_GLO_SV     24
#define MAX_GAL_SV     36
#define MAX_BDS_SV     63

enum {
	PVT_SYS_GPS = 0,
	PVT_SYS_GLO = 1,
	PVT_SYS_GAL = 2,
	PVT_SYS_BDS = 3,
};

typedef struct {
	double a[4];
	double b[4];
	bool broadcast;
	int64_t leap_sec;
} gkiw_iono_t;

typedef struct {
	bool valid;
	uint8_t svid;
	uint32_t gps_hour;
	double toc, af0, af1, af2;
	double toe, sqrt_a, e, m0, i0, omega0, w;
	double delta_n, omegadot, idot;
	double crc, crs, cuc, cus, cic, cis;
} gps_ephem_t;

typedef struct {
	double x, y, z;
	double vx, vy, vz;
	double clk_bias;   /* seconds */
	double el_deg;
	double az_deg;
	double doppler_hz;
	bool valid;
} sv_pos_t;

typedef struct {
	bool valid;
	uint8_t slot;      /* 1..24 */
	uint8_t fdma_svid; /* FDMA freq_num + 8 (matching DSP 0xfe29 svid) */
	double tb_gps_sec; /* Epoch in continuous GPS seconds since 1980-01-06 */
	double clk_bias;   /* RINEX col 1 (-TauN, s) */
	double gamma_n;    /* Relative freq bias (+GammaN) */
	double x, y, z;    /* PZ-90 position (m) */
	double vx, vy, vz; /* PZ-90 velocity (m/s) */
	double ax, ay, az; /* Luni-solar acceleration (m/s^2) */
} glo_state_t;

typedef struct {
	double pr_m;
	sv_pos_t sv;
	double weight;
	uint8_t sys;       /* PVT_SYS_GPS / GLO / GAL / BDS */
} pvt_obs_t;

typedef struct {
	bool valid;
	double lat, lon, alt;       /* WGS-84 ellipsoid height (m) */
	double geoid_sep;           /* geoid undulation N (m): MSL = alt - N */
	double ecef[3];
	double clk_bias_m;          /* GPS receiver clock bias (m) */
	double glo_bias_m;          /* GLONASS - GPS inter-system bias (m) */
	double gal_bias_m;          /* Galileo - GPS inter-system bias (m) */
	double bds_bias_m;          /* BeiDou  - GPS inter-system bias (m) */
	double pdop, hdop, vdop;
	int num_used;
	int num_glo;
	int num_gal;
	int num_bds;
} pvt_sol_t;

typedef struct {
	sv_pos_t sv;
	double dop_hz;
	double freq_hz;
	double weight;
} dop_obs_t;

typedef struct {
	bool valid;
	double ve, vn, vu;    /* ENU velocity (m/s) */
	double speed_mps;
	double cog_deg;       /* Course over ground (0..360 deg, valid when speed >= 0.3 m/s) */
	double tcxo_hz;       /* Receiver TCXO offset (Hz at L1) */
	double rms_hz;        /* Post-fit Doppler residual RMS (Hz) */
	int num_used;
} vel_sol_t;

/* Default quiet mid-latitude Klobuchar coefficients & leap seconds. */
void gkiw_iono_init_default(gkiw_iono_t *iono);

/* Howard Hinnant's civil date to Unix seconds (UTC, no TZ dependency). */
double gkiw_ymdhms_to_unix(int y, int mo, int d, int h, int mi, double sec);

/* Orbit propagators. */
void gkiw_glo_propagate_rk4(const glo_state_t *g, double t_gps_sec, sv_pos_t *out);
void gkiw_gps_propagate_sv(const gps_ephem_t *e, double tow, sv_pos_t *out);

/* RINEX v3/v4 mixed navigation parser (GPS, GLONASS, Galileo, BeiDou). */
int gkiw_rinex_load_file(const char *path, double cur_gps_sec,
			 gkiw_iono_t *iono,
			 gps_ephem_t ephs[MAX_GPS_SV + 1],
			 glo_state_t glo_states[MAX_GLO_SV + 1], int *glo_count,
			 gps_ephem_t gal_ephs[MAX_GAL_SV + 1], int *gal_count,
			 gps_ephem_t bds_ephs[MAX_BDS_SV + 1], int *bds_count);

/* WGS-84 geodetic <-> ECEF & line-of-sight geometry. */
void gkiw_lla_to_ecef(double lat_deg, double lon_deg, double alt_m, double ecef[3]);
void gkiw_ecef_to_lla(const double ecef[3], double *lat_deg, double *lon_deg, double *alt_m);
void gkiw_compute_el_az_doppler(const double rx_ecef[3], double lat_deg, double lon_deg,
				sv_pos_t *sv);

/* Atmospheric & geoid models. */
double gkiw_geoid_sep_m(double lat_deg, double lon_deg);
double gkiw_tropo_saastamoinen(double el_rad, double alt_m);
double gkiw_iono_klobuchar(const gkiw_iono_t *iono, double lat_deg, double lon_deg,
			   double el_rad, double az_rad, double gps_tow);

/* Iterative Gauss-Newton WLS PVT & Doppler velocity solvers. */
bool gkiw_solve_pvt_wls(const pvt_obs_t *obs, int nobs, double gps_tow,
			const gkiw_iono_t *iono, pvt_sol_t *sol);
bool gkiw_solve_vel_doppler(const dop_obs_t *obs, int nobs, const pvt_sol_t *pos,
			    vel_sol_t *vel);

/* NMEA-0183 helpers. */
void gkiw_deg_to_nmea_dm(double deg, double *dm, char *hemi, char pos_c, char neg_c);
int gkiw_nmea_vformat(char *out, size_t out_sz, const char *fmt, ...);
void gkiw_nmea_emit_stream(FILE *fp, const char *fmt, ...);
int gkiw_nmea_emit_fd(int fd, const char *fmt, ...);

#endif /* _GKIW_GNSS_PVT_H */

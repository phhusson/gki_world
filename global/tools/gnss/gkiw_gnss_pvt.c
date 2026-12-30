// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Shared zero-dependency GNSS orbit, RINEX, PVT/velocity WLS solver,
 * atmospheric models, and NMEA-0183 formatter.
 *
 * Extracted from soc/mediatek/mt6739/gnss/mtk-gnss.c.
 */

#include "gkiw_gnss_pvt.h"

#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

void gkiw_iono_init_default(gkiw_iono_t *iono)
{
	static const double def_a[4] = { 1.118e-8, 1.490e-8, -5.960e-8, -1.192e-7 };
	static const double def_b[4] = { 1.167e5,  1.147e5,  -1.311e5,  -1.966e5  };

	memcpy(iono->a, def_a, sizeof(def_a));
	memcpy(iono->b, def_b, sizeof(def_b));
	iono->broadcast = false;
	iono->leap_sec = GPS_LEAP_SECS;
}

static double rinex_parse_double(const char *s, int width)
{
	char buf[32];
	int n = 0;

	for (int i = 0; i < width && s[i] && s[i] != '\r' && s[i] != '\n' &&
			n < (int)sizeof(buf) - 1; i++) {
		char c = s[i];
		if (c == 'D' || c == 'd')
			c = 'E';
		buf[n++] = c;
	}
	buf[n] = '\0';
	return strtod(buf, NULL);
}

double gkiw_ymdhms_to_unix(int y, int mo, int d, int h, int mi, double sec)
{
	y -= (mo <= 2);
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153 * (unsigned)(mo + (mo > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	int64_t days = era * 146097 + (int64_t)doe - 719468;
	return (double)days * 86400.0 + (double)h * 3600.0 + (double)mi * 60.0 + sec;
}

static void glo_deriv(const double s[6], const double a_ls[3], double ds[6])
{
	double x = s[0], y = s[1], z = s[2];
	double vx = s[3], vy = s[4], vz = s[5];
	double r2 = x * x + y * y + z * z;
	double r = sqrt(r2);
	double r3 = r2 * r;
	double k_j2 = 1.5 * PZ90_J20 * PZ90_MU * PZ90_AE * PZ90_AE / (r2 * r3);
	double zr = 5.0 * z * z / r2;
	double w2 = PZ90_OMEGA_E * PZ90_OMEGA_E;
	double mu_r3 = PZ90_MU / r3;

	ds[0] = vx;
	ds[1] = vy;
	ds[2] = vz;
	ds[3] = -mu_r3 * x - k_j2 * x * (1.0 - zr) + w2 * x + 2.0 * PZ90_OMEGA_E * vy + a_ls[0];
	ds[4] = -mu_r3 * y - k_j2 * y * (1.0 - zr) + w2 * y - 2.0 * PZ90_OMEGA_E * vx + a_ls[1];
	ds[5] = -mu_r3 * z - k_j2 * z * (3.0 - zr) + a_ls[2];
}

void gkiw_glo_propagate_rk4(const glo_state_t *g, double t_gps_sec, sv_pos_t *out)
{
	memset(out, 0, sizeof(*out));
	if (!g->valid)
		return;
	double dt_total = t_gps_sec - g->tb_gps_sec;
	if (fabs(dt_total) > 7200.0)
		return;

	double s[6] = { g->x, g->y, g->z, g->vx, g->vy, g->vz };
	double a_ls[3] = { g->ax, g->ay, g->az };
	double t = 0.0;
	const double max_h = 60.0;

	while (fabs(dt_total - t) > 1e-6) {
		double h = dt_total - t;
		if (h > max_h)
			h = max_h;
		if (h < -max_h)
			h = -max_h;

		double k1[6], k2[6], k3[6], k4[6], tmp[6];
		glo_deriv(s, a_ls, k1);
		for (int i = 0; i < 6; i++)
			tmp[i] = s[i] + 0.5 * h * k1[i];
		glo_deriv(tmp, a_ls, k2);
		for (int i = 0; i < 6; i++)
			tmp[i] = s[i] + 0.5 * h * k2[i];
		glo_deriv(tmp, a_ls, k3);
		for (int i = 0; i < 6; i++)
			tmp[i] = s[i] + h * k3[i];
		glo_deriv(tmp, a_ls, k4);
		for (int i = 0; i < 6; i++)
			s[i] += (h / 6.0) * (k1[i] + 2.0 * k2[i] + 2.0 * k3[i] + k4[i]);
		t += h;
	}

	out->x = s[0]; out->y = s[1]; out->z = s[2];
	out->vx = s[3]; out->vy = s[4]; out->vz = s[5];
	out->clk_bias = g->clk_bias + g->gamma_n * dt_total;
	out->valid = true;
}

int gkiw_rinex_load_file(const char *path, double cur_gps_sec,
			 gkiw_iono_t *iono,
			 gps_ephem_t ephs[MAX_GPS_SV + 1],
			 glo_state_t glo_states[MAX_GLO_SV + 1], int *glo_count,
			 gps_ephem_t gal_ephs[MAX_GAL_SV + 1], int *gal_count,
			 gps_ephem_t bds_ephs[MAX_BDS_SV + 1], int *bds_count)
{
	gkiw_iono_t local_iono;

	if (!iono) {
		gkiw_iono_init_default(&local_iono);
		iono = &local_iono;
	}
	if (glo_count)
		*glo_count = 0;
	if (gal_count)
		*gal_count = 0;
	if (bds_count)
		*bds_count = 0;

	FILE *f = fopen(path, "r");
	if (!f)
		return -errno;

	char line[256];
	bool have_gpsa = false, have_gpsb = false;
	while (fgets(line, sizeof(line), f)) {
		if (strlen(line) >= 60) {
			if (strstr(line + 60, "IONOSPHERIC CORR")) {
				if (!strncmp(line, "GPSA", 4)) {
					for (int i = 0; i < 4; i++)
						iono->a[i] = rinex_parse_double(line + 5 + i * 12, 12);
					have_gpsa = true;
				} else if (!strncmp(line, "GPSB", 4)) {
					for (int i = 0; i < 4; i++)
						iono->b[i] = rinex_parse_double(line + 5 + i * 12, 12);
					have_gpsb = true;
				}
			} else if (strstr(line + 60, "LEAP SECONDS")) {
				int ls = atoi(line);
				if (ls >= 10 && ls <= 50)
					iono->leap_sec = ls;
			} else if (strstr(line + 60, "END OF HEADER")) {
				break;
			}
		}
	}
	iono->broadcast = (have_gpsa && have_gpsb);

	double best_gps_dt[MAX_GPS_SV + 1];
	double best_glo_dt[MAX_GLO_SV + 1];
	double best_gal_dt[MAX_GAL_SV + 1];
	double best_bds_dt[MAX_BDS_SV + 1];
	for (int i = 0; i <= MAX_GPS_SV; i++) best_gps_dt[i] = 1e30;
	for (int i = 0; i <= MAX_GLO_SV; i++) best_glo_dt[i] = 1e30;
	for (int i = 0; i <= MAX_GAL_SV; i++) best_gal_dt[i] = 1e30;
	for (int i = 0; i <= MAX_BDS_SV; i++) best_bds_dt[i] = 1e30;

	while (fgets(line, sizeof(line), f)) {
		char sys = line[0];
		if (sys != 'G' && sys != 'R' && sys != 'E' && sys != 'C' &&
		    sys != 'J' && sys != 'S' && sys != 'I')
			continue;

		int prn = 0, y = 0, mo = 0, d = 0, h = 0, mi = 0;
		double sec = 0.0;
		if (sscanf(line + 1, "%d %d %d %d %d %d %lf", &prn, &y, &mo, &d, &h, &mi, &sec) < 7)
			continue;

		if (sys == 'G') {
			char l[7][256];
			bool ok = true;
			for (int i = 0; i < 7; i++) {
				if (!fgets(l[i], sizeof(l[i]), f)) { ok = false; break; }
			}
			if (!ok || !ephs || prn < 1 || prn > MAX_GPS_SV)
				continue;

			double health = rinex_parse_double(l[5] + 23, 19);
			if (health != 0.0)
				continue;

			double rec_gps_sec = gkiw_ymdhms_to_unix(y, mo, d, h, mi, sec) - (double)GPS_EPOCH_UNIX;
			double dt = fabs(cur_gps_sec - rec_gps_sec);
			if (dt >= best_gps_dt[prn])
				continue;

			gps_ephem_t e;
			memset(&e, 0, sizeof(e));
			e.valid    = true;
			e.svid     = (uint8_t)prn;
			e.gps_hour = (uint32_t)(rec_gps_sec / 3600.0);
			e.af0      = rinex_parse_double(line + 23, 19);
			e.af1      = rinex_parse_double(line + 42, 19);
			e.af2      = rinex_parse_double(line + 61, 19);

			e.crs      = rinex_parse_double(l[0] + 23, 19);
			e.delta_n  = rinex_parse_double(l[0] + 42, 19);
			e.m0       = rinex_parse_double(l[0] + 61, 19);

			e.cuc      = rinex_parse_double(l[1] + 4,  19);
			e.e        = rinex_parse_double(l[1] + 23, 19);
			e.cus      = rinex_parse_double(l[1] + 42, 19);
			e.sqrt_a   = rinex_parse_double(l[1] + 61, 19);

			e.toe      = rinex_parse_double(l[2] + 4,  19);
			e.cic      = rinex_parse_double(l[2] + 23, 19);
			e.omega0   = rinex_parse_double(l[2] + 42, 19);
			e.cis      = rinex_parse_double(l[2] + 61, 19);

			e.i0       = rinex_parse_double(l[3] + 4,  19);
			e.crc      = rinex_parse_double(l[3] + 23, 19);
			e.w        = rinex_parse_double(l[3] + 42, 19);
			e.omegadot = rinex_parse_double(l[3] + 61, 19);

			e.idot     = rinex_parse_double(l[4] + 4,  19);
			e.toc      = fmod(rec_gps_sec, SECS_PER_WEEK);
			if (e.toc < 0.0)
				e.toc += SECS_PER_WEEK;

			if (e.sqrt_a > 4900.0 && e.sqrt_a < 5300.0 && e.e < 0.1) {
				ephs[prn] = e;
				best_gps_dt[prn] = dt;
			}
		} else if (sys == 'R') {
			char l[3][256];
			bool ok = true;
			for (int i = 0; i < 3; i++) {
				if (!fgets(l[i], sizeof(l[i]), f)) { ok = false; break; }
			}
			if (!ok || !glo_states || prn < 1 || prn > MAX_GLO_SV)
				continue;

			double health = rinex_parse_double(l[0] + 61, 19);
			if (health != 0.0)
				continue;

			/* GLONASS RINEX epoch is UTC */
			double rec_gps_sec = gkiw_ymdhms_to_unix(y, mo, d, h, mi, sec)
					   - (double)GPS_EPOCH_UNIX + (double)iono->leap_sec;
			double dt = fabs(cur_gps_sec - rec_gps_sec);
			if (dt >= best_glo_dt[prn])
				continue;

			int freq_num = (int)lrint(rinex_parse_double(l[1] + 61, 19));
			glo_state_t g;
			memset(&g, 0, sizeof(g));
			g.valid      = true;
			g.slot       = (uint8_t)prn;
			g.fdma_svid  = (uint8_t)(freq_num + 8);
			g.tb_gps_sec = rec_gps_sec;
			g.clk_bias   = rinex_parse_double(line + 23, 19);
			g.gamma_n    = rinex_parse_double(line + 42, 19);
			g.x          = rinex_parse_double(l[0] + 4,  19) * 1000.0;
			g.vx         = rinex_parse_double(l[0] + 23, 19) * 1000.0;
			g.ax         = rinex_parse_double(l[0] + 42, 19) * 1000.0;
			g.y          = rinex_parse_double(l[1] + 4,  19) * 1000.0;
			g.vy         = rinex_parse_double(l[1] + 23, 19) * 1000.0;
			g.ay         = rinex_parse_double(l[1] + 42, 19) * 1000.0;
			g.z          = rinex_parse_double(l[2] + 4,  19) * 1000.0;
			g.vz         = rinex_parse_double(l[2] + 23, 19) * 1000.0;
			g.az         = rinex_parse_double(l[2] + 42, 19) * 1000.0;
			glo_states[prn] = g;
			best_glo_dt[prn] = dt;
		} else if (sys == 'E' || sys == 'C') {
			char l[7][256];
			bool ok = true;
			for (int i = 0; i < 7; i++) {
				if (!fgets(l[i], sizeof(l[i]), f)) { ok = false; break; }
			}
			if (!ok)
				continue;
			if (sys == 'E' && (!gal_ephs || prn < 1 || prn > MAX_GAL_SV))
				continue;
			if (sys == 'C' && (!bds_ephs || prn < 6 || prn > MAX_BDS_SV))
				continue; /* MEO/IGSO only */

			double health = rinex_parse_double(l[5] + 23, 19);
			if (sys == 'C' && health != 0.0)
				continue;
			/* Galileo SVs report health bits in SV health field (bits 0..8 for E1B/E5b) */
			if (sys == 'E' && ((int)lrint(health) & 0x07) != 0)
				continue;

			/* Galileo epoch is GST (~GPST); BeiDou epoch is BDT (GPST - 14s) */
			double sys_offset = (sys == 'C') ? 14.0 : 0.0;
			double rec_gps_sec = gkiw_ymdhms_to_unix(y, mo, d, h, mi, sec)
					   - (double)GPS_EPOCH_UNIX + sys_offset;
			double dt = fabs(cur_gps_sec - rec_gps_sec);
			double *best_dt = (sys == 'E') ? &best_gal_dt[prn] : &best_bds_dt[prn];
			if (dt >= *best_dt)
				continue;

			gps_ephem_t e;
			memset(&e, 0, sizeof(e));
			e.valid    = true;
			e.svid     = (uint8_t)prn;
			e.gps_hour = (uint32_t)(rec_gps_sec / 3600.0);
			e.af0      = rinex_parse_double(line + 23, 19);
			e.af1      = rinex_parse_double(line + 42, 19);
			e.af2      = rinex_parse_double(line + 61, 19);

			e.crs      = rinex_parse_double(l[0] + 23, 19);
			e.delta_n  = rinex_parse_double(l[0] + 42, 19);
			e.m0       = rinex_parse_double(l[0] + 61, 19);

			e.cuc      = rinex_parse_double(l[1] + 4,  19);
			e.e        = rinex_parse_double(l[1] + 23, 19);
			e.cus      = rinex_parse_double(l[1] + 42, 19);
			e.sqrt_a   = rinex_parse_double(l[1] + 61, 19);

			e.toe      = rinex_parse_double(l[2] + 4,  19);
			e.cic      = rinex_parse_double(l[2] + 23, 19);
			e.omega0   = rinex_parse_double(l[2] + 42, 19);
			e.cis      = rinex_parse_double(l[2] + 61, 19);

			e.i0       = rinex_parse_double(l[3] + 4,  19);
			e.crc      = rinex_parse_double(l[3] + 23, 19);
			e.w        = rinex_parse_double(l[3] + 42, 19);
			e.omegadot = rinex_parse_double(l[3] + 61, 19);

			e.idot     = rinex_parse_double(l[4] + 4,  19);
			double rec_sys_sec = rec_gps_sec - sys_offset;
			e.toc      = fmod(rec_sys_sec, SECS_PER_WEEK);
			if (e.toc < 0.0)
				e.toc += SECS_PER_WEEK;

			if (e.sqrt_a > 4900.0 && e.sqrt_a < 6600.0 && e.e < 0.1) {
				if (sys == 'E')
					gal_ephs[prn] = e;
				else
					bds_ephs[prn] = e;
				*best_dt = dt;
			}
		} else {
			int skip = (sys == 'S') ? 3 : 7;
			char dummy[256];
			for (int i = 0; i < skip; i++) {
				if (!fgets(dummy, sizeof(dummy), f))
					break;
			}
		}
	}
	fclose(f);

	int gps_cnt = 0, glo_cnt = 0, gal_cnt = 0, bds_cnt = 0;
	if (ephs) {
		for (int i = 1; i <= MAX_GPS_SV; i++)
			if (ephs[i].valid) gps_cnt++;
	}
	if (glo_states) {
		for (int i = 1; i <= MAX_GLO_SV; i++)
			if (glo_states[i].valid) glo_cnt++;
	}
	if (gal_ephs) {
		for (int i = 1; i <= MAX_GAL_SV; i++)
			if (gal_ephs[i].valid) gal_cnt++;
	}
	if (bds_ephs) {
		for (int i = 1; i <= MAX_BDS_SV; i++)
			if (bds_ephs[i].valid) bds_cnt++;
	}
	if (glo_count)
		*glo_count = glo_cnt;
	if (gal_count)
		*gal_count = gal_cnt;
	if (bds_count)
		*bds_count = bds_cnt;
	fprintf(stderr, "[RINEX] Loaded %d GPS + %d GLONASS + %d Galileo + %d BeiDou orbits from %s (iono=%s leap=%llds)\n",
		gps_cnt, glo_cnt, gal_cnt, bds_cnt, path,
		iono->broadcast ? "broadcast" : "default", (long long)iono->leap_sec);
	return gps_cnt;
}

void gkiw_gps_propagate_sv(const gps_ephem_t *e, double tow, sv_pos_t *out)
{
	memset(out, 0, sizeof(*out));
	if (!e->valid)
		return;

	double a = e->sqrt_a * e->sqrt_a;
	double n0 = sqrt(GPS_MU / (a * a * a));
	double tk = tow - e->toe;
	if (tk > 302400.0) tk -= 604800.0;
	if (tk < -302400.0) tk += 604800.0;

	double n = n0 + e->delta_n;
	double mk = e->m0 + n * tk;

	/* Solve Kepler's equation E - e*sin(E) = M via Newton-Raphson */
	double ek = mk;
	for (int it = 0; it < 10; it++) {
		double f = ek - e->e * sin(ek) - mk;
		double fp = 1.0 - e->e * cos(ek);
		double d = f / fp;
		ek -= d;
		if (fabs(d) < 1e-13)
			break;
	}

	double sin_e = sin(ek), cos_e = cos(ek);
	double one_minus_e_cos = 1.0 - e->e * cos_e;
	double sin_v = (sqrt(1.0 - e->e * e->e) * sin_e) / one_minus_e_cos;
	double cos_v = (cos_e - e->e) / one_minus_e_cos;
	double vk = atan2(sin_v, cos_v);
	double phik = vk + e->w;

	double sin2p = sin(2.0 * phik), cos2p = cos(2.0 * phik);
	double uk = phik + e->cus * sin2p + e->cuc * cos2p;
	double rk = a * one_minus_e_cos + e->crs * sin2p + e->crc * cos2p;
	double ik = e->i0 + e->idot * tk + e->cis * sin2p + e->cic * cos2p;

	double xp = rk * cos(uk);
	double yp = rk * sin(uk);
	double omk = e->omega0 + (e->omegadot - GPS_OMEGA_E) * tk - GPS_OMEGA_E * e->toe;
	double sin_om = sin(omk), cos_om = cos(omk);
	double sin_i = sin(ik), cos_i = cos(ik);

	out->x = xp * cos_om - yp * cos_i * sin_om;
	out->y = xp * sin_om + yp * cos_i * cos_om;
	out->z = yp * sin_i;

	/* Finite-difference velocity over +0.5s for Doppler aiding */
	double dt = 0.5;
	double ek2 = ek + (n / one_minus_e_cos) * dt;
	double sin_e2 = sin(ek2), cos_e2 = cos(ek2);
	double omec2 = 1.0 - e->e * cos_e2;
	double vk2 = atan2(sqrt(1.0 - e->e * e->e) * sin_e2 / omec2, (cos_e2 - e->e) / omec2);
	double ph2 = vk2 + e->w;
	double uk2 = ph2 + e->cus * sin(2.0 * ph2) + e->cuc * cos(2.0 * ph2);
	double rk2 = a * omec2 + e->crs * sin(2.0 * ph2) + e->crc * cos(2.0 * ph2);
	double ik2 = e->i0 + e->idot * (tk + dt) + e->cis * sin(2.0 * ph2) + e->cic * cos(2.0 * ph2);
	double om2 = e->omega0 + (e->omegadot - GPS_OMEGA_E) * (tk + dt) - GPS_OMEGA_E * e->toe;
	double x2 = rk2 * cos(uk2) * cos(om2) - rk2 * sin(uk2) * cos(ik2) * sin(om2);
	double y2 = rk2 * cos(uk2) * sin(om2) + rk2 * sin(uk2) * cos(ik2) * cos(om2);
	double z2 = rk2 * sin(uk2) * sin(ik2);

	out->vx = (x2 - out->x) / dt;
	out->vy = (y2 - out->y) / dt;
	out->vz = (z2 - out->z) / dt;

	/* Satellite clock bias (polynomial + relativistic) */
	double dtc = tow - e->toc;
	if (dtc > 302400.0) dtc -= 604800.0;
	if (dtc < -302400.0) dtc += 604800.0;
	double dtr = GPS_F_REL * e->e * e->sqrt_a * sin_e;
	out->clk_bias = e->af0 + e->af1 * dtc + e->af2 * dtc * dtc + dtr;
	out->valid = true;
}

void gkiw_lla_to_ecef(double lat_deg, double lon_deg, double alt_m, double ecef[3])
{
	double lat = lat_deg * GPS_PI / 180.0;
	double lon = lon_deg * GPS_PI / 180.0;
	double sin_lat = sin(lat), cos_lat = cos(lat);
	double n = WGS84_A / sqrt(1.0 - WGS84_E2 * sin_lat * sin_lat);
	ecef[0] = (n + alt_m) * cos_lat * cos(lon);
	ecef[1] = (n + alt_m) * cos_lat * sin(lon);
	ecef[2] = (n * (1.0 - WGS84_E2) + alt_m) * sin_lat;
}

void gkiw_ecef_to_lla(const double ecef[3], double *lat_deg, double *lon_deg, double *alt_m)
{
	double x = ecef[0], y = ecef[1], z = ecef[2];
	double p = sqrt(x * x + y * y);
	double lon = atan2(y, x);
	double lat = atan2(z, p * (1.0 - WGS84_E2));
	for (int i = 0; i < 6; i++) {
		double s = sin(lat);
		double n = WGS84_A / sqrt(1.0 - WGS84_E2 * s * s);
		lat = atan2(z + WGS84_E2 * n * s, p);
	}
	double s = sin(lat);
	double n = WGS84_A / sqrt(1.0 - WGS84_E2 * s * s);
	double alt = (fabs(cos(lat)) > 1e-6) ? (p / cos(lat) - n) :
		     (fabs(z) / fabs(s) - n * (1.0 - WGS84_E2));
	*lat_deg = lat * 180.0 / GPS_PI;
	*lon_deg = lon * 180.0 / GPS_PI;
	*alt_m = alt;
}

void gkiw_compute_el_az_doppler(const double rx_ecef[3], double lat_deg, double lon_deg,
				sv_pos_t *sv)
{
	if (!sv->valid)
		return;
	double dx = sv->x - rx_ecef[0];
	double dy = sv->y - rx_ecef[1];
	double dz = sv->z - rx_ecef[2];
	double rng = sqrt(dx * dx + dy * dy + dz * dz);
	if (rng < 1.0)
		return;

	double lat = lat_deg * GPS_PI / 180.0;
	double lon = lon_deg * GPS_PI / 180.0;
	double sl = sin(lat), cl = cos(lat), so = sin(lon), co = cos(lon);

	double e = -so * dx + co * dy;
	double n = -sl * co * dx - sl * so * dy + cl * dz;
	double u =  cl * co * dx + cl * so * dy + sl * dz;

	sv->el_deg = asin(u / rng) * 180.0 / GPS_PI;
	sv->az_deg = atan2(e, n) * 180.0 / GPS_PI;
	if (sv->az_deg < 0.0)
		sv->az_deg += 360.0;

	double range_rate = (dx * sv->vx + dy * sv->vy + dz * sv->vz) / rng;
	sv->doppler_hz = -range_rate * (GPS_L1_FREQ / GPS_C);
}

static bool solve_nxn(int n, double A[7][7], double b[7], double x[7])
{
	double M[7][8];

	for (int i = 0; i < n; i++) {
		for (int j = 0; j < n; j++)
			M[i][j] = A[i][j];
		M[i][n] = b[i];
	}
	for (int col = 0; col < n; col++) {
		int piv = col;
		for (int r = col + 1; r < n; r++)
			if (fabs(M[r][col]) > fabs(M[piv][col]))
				piv = r;
		if (fabs(M[piv][col]) < 1e-12)
			return false;
		if (piv != col) {
			for (int j = col; j <= n; j++) {
				double t = M[col][j];
				M[col][j] = M[piv][j];
				M[piv][j] = t;
			}
		}
		double inv = 1.0 / M[col][col];
		for (int j = col; j <= n; j++)
			M[col][j] *= inv;
		for (int r = 0; r < n; r++) {
			if (r == col)
				continue;
			double f = M[r][col];
			for (int j = col; j <= n; j++)
				M[r][j] -= f * M[col][j];
		}
	}
	for (int i = 0; i < n; i++)
		x[i] = M[i][n];
	return true;
}

double gkiw_geoid_sep_m(double lat_deg, double lon_deg)
{
	static const struct { double lat, lon, amp, sig; } lumps[] = {
		{   5.0,   79.0, -105.0, 26.0 }, /* Indian Ocean low */
		{  65.0,  -24.0,   58.0, 18.0 }, /* North Atlantic / Iceland high */
		{  46.0,   10.0,   38.0, 18.0 }, /* Western Europe / Alps high */
		{  -5.0,  140.0,   72.0, 25.0 }, /* Western Pacific / PNG high */
		{  30.0,  145.0,   42.0, 22.0 }, /* Japan / NW Pacific high */
		{ -18.0,  -70.0,   44.0, 20.0 }, /* Andes high */
		{  52.0,  -92.0,  -40.0, 26.0 }, /* Hudson Bay / North America low */
		{  28.0,  -66.0,  -42.0, 22.0 }, /* Western Atlantic low */
		{ -78.0, -150.0,  -55.0, 24.0 }, /* Ross Sea / Antarctica low */
		{ -30.0,   25.0,   32.0, 22.0 }, /* Southern Africa high */
		{  25.0,   55.0,  -35.0, 18.0 }, /* Persian Gulf / Arabia low */
	};
	double n = 0.0;
	double lat1 = lat_deg * GPS_PI / 180.0;
	double lon1 = lon_deg * GPS_PI / 180.0;
	for (size_t i = 0; i < sizeof(lumps) / sizeof(lumps[0]); i++) {
		double lat2 = lumps[i].lat * GPS_PI / 180.0;
		double lon2 = lumps[i].lon * GPS_PI / 180.0;
		double cd = sin(lat1) * sin(lat2) + cos(lat1) * cos(lat2) * cos(lon1 - lon2);
		if (cd > 1.0) cd = 1.0;
		if (cd < -1.0) cd = -1.0;
		double deg = acos(cd) * 180.0 / GPS_PI;
		double s = lumps[i].sig;
		n += lumps[i].amp * exp(-(deg * deg) / (2.0 * s * s));
	}
	return n;
}

double gkiw_tropo_saastamoinen(double el_rad, double alt_m)
{
	if (alt_m < -500.0) alt_m = -500.0;
	if (alt_m > 11000.0) alt_m = 11000.0;
	if (el_rad < 5.0 * GPS_PI / 180.0) el_rad = 5.0 * GPS_PI / 180.0;

	double h_km = alt_m * 1e-3;
	double p = 1013.25 * pow(1.0 - 2.2557e-5 * alt_m, 5.2568);
	double t = 288.15 - 6.5e-3 * alt_m;
	double rh = 0.50;
	double e = rh * 6.108 * exp((17.15 * (t - 273.15)) / (t - 38.45));
	double z = 0.5 * GPS_PI - el_rad;
	double tz = cos(z);
	if (tz < 0.08) tz = 0.08;

	double b = 1.156 - 0.145 * h_km;
	double tan_z = tan(z);
	return 0.002277 * (p + (1255.0 / t + 0.05) * e - b * tan_z * tan_z) / tz;
}

double gkiw_iono_klobuchar(const gkiw_iono_t *iono, double lat_deg, double lon_deg,
			   double el_rad, double az_rad, double gps_tow)
{
	gkiw_iono_t def;

	if (!iono) {
		gkiw_iono_init_default(&def);
		iono = &def;
	}
	const double *a = iono->a;
	const double *b = iono->b;

	if (el_rad < 0.0) el_rad = 0.0;
	double el_sc = el_rad / GPS_PI;
	double lat_sc = lat_deg / 180.0;
	double lon_sc = lon_deg / 180.0;

	double psi = 0.0137 / (el_sc + 0.11) - 0.022;
	double phi_i = lat_sc + psi * cos(az_rad);
	if (phi_i > 0.416) phi_i = 0.416;
	if (phi_i < -0.416) phi_i = -0.416;
	double lam_i = lon_sc + (psi * sin(az_rad)) / cos(phi_i * GPS_PI);
	double phi_m = phi_i + 0.064 * cos((lam_i - 1.617) * GPS_PI);

	double t = 43200.0 * lam_i + gps_tow;
	t = fmod(t, 86400.0);
	if (t < 0.0) t += 86400.0;

	double f_slant = 1.0 + 16.0 * pow(0.53 - el_sc, 3.0);

	double amp = a[0] + phi_m * (a[1] + phi_m * (a[2] + phi_m * a[3]));
	if (amp < 0.0) amp = 0.0;
	double per = b[0] + phi_m * (b[1] + phi_m * (b[2] + phi_m * b[3]));
	if (per < 72000.0) per = 72000.0;

	double x = 2.0 * GPS_PI * (t - 50400.0) / per;
	double d_iono_s;
	if (fabs(x) < 1.57)
		d_iono_s = f_slant * (5.0e-9 + amp * (1.0 - x * x * 0.5 + x * x * x * x / 24.0));
	else
		d_iono_s = f_slant * 5.0e-9;

	return d_iono_s * GPS_C;
}

bool gkiw_solve_pvt_wls(const pvt_obs_t *obs, int nobs, double gps_tow,
			const gkiw_iono_t *iono, pvt_sol_t *sol)
{
	int n_gps = 0, n_glo = 0, n_gal = 0, n_bds = 0;

	for (int i = 0; i < nobs; i++) {
		if (obs[i].sys == PVT_SYS_GLO) n_glo++;
		else if (obs[i].sys == PVT_SYS_GAL) n_gal++;
		else if (obs[i].sys == PVT_SYS_BDS) n_bds++;
		else n_gps++;
	}
	int idx_glo = -1, idx_gal = -1, idx_bds = -1;
	int nstate = 4;
	if (n_glo > 0 && n_gps > 0) idx_glo = nstate++;
	if (n_gal > 0 && n_gps > 0) idx_gal = nstate++;
	if (n_bds > 0 && n_gps > 0) idx_bds = nstate++;
	if (nobs < nstate) {
		sol->valid = false;
		return false;
	}

	double x[7] = { sol->ecef[0], sol->ecef[1], sol->ecef[2], sol->clk_bias_m, 0.0, 0.0, 0.0 };
	if (idx_glo >= 0) x[idx_glo] = sol->glo_bias_m;
	if (idx_gal >= 0) x[idx_gal] = sol->gal_bias_m;
	if (idx_bds >= 0) x[idx_bds] = sol->bds_bias_m;

	for (int it = 0; it < 12; it++) {
		double HTH[7][7] = {{0}};
		double HTy[7] = {0};

		double cur_lat = 0.0, cur_lon = 0.0, cur_alt = 0.0;
		double sl = 0.0, cl = 0.0, so = 0.0, co = 0.0;
		bool use_atmo = false;
		double r_rx = sqrt(x[0] * x[0] + x[1] * x[1] + x[2] * x[2]);
		if (r_rx > 6.0e6 && r_rx < 7.0e6) {
			gkiw_ecef_to_lla(x, &cur_lat, &cur_lon, &cur_alt);
			if (isfinite(cur_lat) && isfinite(cur_lon) && isfinite(cur_alt)) {
				double lat_r = cur_lat * GPS_PI / 180.0;
				double lon_r = cur_lon * GPS_PI / 180.0;
				sl = sin(lat_r); cl = cos(lat_r);
				so = sin(lon_r); co = cos(lon_r);
				use_atmo = true;
			}
		}

		for (int i = 0; i < nobs; i++) {
			/* Sagnac earth-rotation correction during signal flight time */
			double dx = obs[i].sv.x - x[0];
			double dy = obs[i].sv.y - x[1];
			double dz = obs[i].sv.z - x[2];
			double r0 = sqrt(dx * dx + dy * dy + dz * dz);
			double tau = r0 / GPS_C;
			double rot = GPS_OMEGA_E * tau;
			double sx = obs[i].sv.x + rot * obs[i].sv.y;
			double sy = obs[i].sv.y - rot * obs[i].sv.x;
			double sz = obs[i].sv.z;

			dx = sx - x[0]; dy = sy - x[1]; dz = sz - x[2];
			double r = sqrt(dx * dx + dy * dy + dz * dz);
			if (r < 1e3) {
				sol->valid = false;
				return false;
			}

			double atmo_m = 0.0;
			double w = obs[i].weight;
			if (use_atmo) {
				double e_enu = -so * dx + co * dy;
				double n_enu = -sl * co * dx - sl * so * dy + cl * dz;
				double u_enu =  cl * co * dx + cl * so * dy + sl * dz;
				double su = u_enu / r;
				if (su > 1.0) su = 1.0;
				if (su < -1.0) su = -1.0;
				double el_rad = asin(su);
				double az_rad = atan2(e_enu, n_enu);
				atmo_m = gkiw_tropo_saastamoinen(el_rad, cur_alt)
				       + gkiw_iono_klobuchar(iono, cur_lat, cur_lon, el_rad, az_rad, gps_tow);
				double s_el = sin(el_rad > 0.0 ? el_rad : 0.0);
				w *= (0.05 + s_el * s_el);
				if (el_rad < 5.0 * GPS_PI / 180.0 && nobs >= nstate + 1)
					w *= 0.1;
			}

			int isb_idx = -1;
			if (obs[i].sys == PVT_SYS_GLO) isb_idx = idx_glo;
			else if (obs[i].sys == PVT_SYS_GAL) isb_idx = idx_gal;
			else if (obs[i].sys == PVT_SYS_BDS) isb_idx = idx_bds;
			double clk_m = x[3] + ((isb_idx >= 0) ? x[isb_idx] : 0.0);
			double pred = r + clk_m - GPS_C * obs[i].sv.clk_bias + atmo_m;
			double res = obs[i].pr_m - pred;
			double h[7] = { -dx / r, -dy / r, -dz / r, 1.0, 0.0, 0.0, 0.0 };
			if (isb_idx >= 0)
				h[isb_idx] = 1.0;

			for (int a = 0; a < nstate; a++) {
				HTy[a] += w * h[a] * res;
				for (int b = 0; b < nstate; b++)
					HTH[a][b] += w * h[a] * h[b];
			}
		}

		double dx_sol[7] = {0};
		if (!solve_nxn(nstate, HTH, HTy, dx_sol)) {
			sol->valid = false;
			return false;
		}

		for (int a = 0; a < nstate; a++)
			x[a] += dx_sol[a];
		double step = sqrt(dx_sol[0] * dx_sol[0] + dx_sol[1] * dx_sol[1] + dx_sol[2] * dx_sol[2]);
		if (step < 1e-3)
			break;
	}

	double rx_ecef[3] = { x[0], x[1], x[2] };
	double lat = 0.0, lon = 0.0, alt = 0.0;
	gkiw_ecef_to_lla(rx_ecef, &lat, &lon, &alt);
	if (fabs(alt) >= 20000.0 || !isfinite(lat) || !isfinite(lon) || !isfinite(alt)) {
		sol->valid = false;
		return false;
	}

	/* Compute real PDOP / HDOP / VDOP in local ENU frame from (H_enu^T H_enu)^-1 */
	double lat_r = lat * GPS_PI / 180.0;
	double lon_r = lon * GPS_PI / 180.0;
	double sl = sin(lat_r), cl = cos(lat_r), so = sin(lon_r), co = cos(lon_r);
	double G[7][7] = {{0}};
	for (int i = 0; i < nobs; i++) {
		double dx = obs[i].sv.x - x[0];
		double dy = obs[i].sv.y - x[1];
		double dz = obs[i].sv.z - x[2];
		double r = sqrt(dx * dx + dy * dy + dz * dz);
		if (r < 1e3)
			continue;
		double e_u = (-so * dx + co * dy) / r;
		double n_u = (-sl * co * dx - sl * so * dy + cl * dz) / r;
		double u_u = ( cl * co * dx + cl * so * dy + sl * dz) / r;
		double h[7] = { -e_u, -n_u, -u_u, 1.0, 0.0, 0.0, 0.0 };
		if (obs[i].sys == PVT_SYS_GLO && idx_glo >= 0) h[idx_glo] = 1.0;
		else if (obs[i].sys == PVT_SYS_GAL && idx_gal >= 0) h[idx_gal] = 1.0;
		else if (obs[i].sys == PVT_SYS_BDS && idx_bds >= 0) h[idx_bds] = 1.0;
		for (int a = 0; a < nstate; a++)
			for (int b = 0; b < nstate; b++)
				G[a][b] += h[a] * h[b];
	}
	double Qdiag[7] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 };
	bool dop_ok = true;
	for (int k = 0; k < nstate; k++) {
		double rhs[7] = {0}, col[7] = {0};
		rhs[k] = 1.0;
		if (!solve_nxn(nstate, G, rhs, col)) {
			dop_ok = false;
			break;
		}
		Qdiag[k] = (col[k] > 0.0) ? col[k] : 0.0;
	}

	sol->ecef[0] = x[0];
	sol->ecef[1] = x[1];
	sol->ecef[2] = x[2];
	sol->clk_bias_m = x[3];
	sol->glo_bias_m = (idx_glo >= 0) ? x[idx_glo] : 0.0;
	sol->gal_bias_m = (idx_gal >= 0) ? x[idx_gal] : 0.0;
	sol->bds_bias_m = (idx_bds >= 0) ? x[idx_bds] : 0.0;
	sol->lat = lat;
	sol->lon = lon;
	sol->alt = alt;
	sol->geoid_sep = gkiw_geoid_sep_m(lat, lon);
	sol->num_used = nobs;
	sol->num_glo = n_glo;
	sol->num_gal = n_gal;
	sol->num_bds = n_bds;
	if (dop_ok) {
		sol->hdop = sqrt(Qdiag[0] + Qdiag[1]);
		sol->vdop = sqrt(Qdiag[2]);
		sol->pdop = sqrt(Qdiag[0] + Qdiag[1] + Qdiag[2]);
	} else {
		sol->hdop = 99.99;
		sol->vdop = 99.99;
		sol->pdop = 99.99;
	}
	sol->valid = true;
	return true;
}

bool gkiw_solve_vel_doppler(const dop_obs_t *obs, int nobs, const pvt_sol_t *pos,
			    vel_sol_t *vel)
{
	memset(vel, 0, sizeof(*vel));
	if (!pos->valid || nobs < 4)
		return false;

	double HTH[7][7] = {{0}};
	double HTy[7] = {0};
	for (int i = 0; i < nobs; i++) {
		double dx = obs[i].sv.x - pos->ecef[0];
		double dy = obs[i].sv.y - pos->ecef[1];
		double dz = obs[i].sv.z - pos->ecef[2];
		double r = sqrt(dx * dx + dy * dy + dz * dz);
		if (r < 1e3)
			continue;
		double ux = dx / r, uy = dy / r, uz = dz / r;
		double lam = GPS_C / obs[i].freq_hz;
		double sv_rr = ux * obs[i].sv.vx + uy * obs[i].sv.vy + uz * obs[i].sv.vz;
		double y = -lam * obs[i].dop_hz - sv_rr;
		double h[7] = { -ux, -uy, -uz, -1.0, 0.0, 0.0, 0.0 };
		double w = obs[i].weight;
		for (int a = 0; a < 4; a++) {
			HTy[a] += w * h[a] * y;
			for (int b = 0; b < 4; b++)
				HTH[a][b] += w * h[a] * h[b];
		}
	}

	double x[7] = {0};
	if (!solve_nxn(4, HTH, HTy, x))
		return false;

	double sum_sq = 0.0;
	for (int i = 0; i < nobs; i++) {
		double dx = obs[i].sv.x - pos->ecef[0];
		double dy = obs[i].sv.y - pos->ecef[1];
		double dz = obs[i].sv.z - pos->ecef[2];
		double r = sqrt(dx * dx + dy * dy + dz * dz);
		if (r < 1e3)
			continue;
		double ux = dx / r, uy = dy / r, uz = dz / r;
		double lam = GPS_C / obs[i].freq_hz;
		double pred = -(ux * (obs[i].sv.vx - x[0]) +
				uy * (obs[i].sv.vy - x[1]) +
				uz * (obs[i].sv.vz - x[2])) / lam
			    + (x[3] / lam);
		double res = obs[i].dop_hz - pred;
		sum_sq += res * res;
	}

	double lat_r = pos->lat * GPS_PI / 180.0;
	double lon_r = pos->lon * GPS_PI / 180.0;
	double sl = sin(lat_r), cl = cos(lat_r), so = sin(lon_r), co = cos(lon_r);
	vel->ve = -so * x[0] + co * x[1];
	vel->vn = -sl * co * x[0] - sl * so * x[1] + cl * x[2];
	vel->vu =  cl * co * x[0] + cl * so * x[1] + sl * x[2];
	vel->speed_mps = sqrt(vel->ve * vel->ve + vel->vn * vel->vn);
	if (vel->speed_mps >= 0.3) {
		vel->cog_deg = atan2(vel->ve, vel->vn) * 180.0 / GPS_PI;
		if (vel->cog_deg < 0.0)
			vel->cog_deg += 360.0;
	} else {
		vel->cog_deg = 0.0;
	}
	vel->tcxo_hz = x[3] * (GPS_L1_FREQ / GPS_C);
	vel->rms_hz = sqrt(sum_sq / (double)nobs);
	vel->num_used = nobs;
	vel->valid = true;
	return true;
}

void gkiw_deg_to_nmea_dm(double deg, double *dm, char *hemi, char pos_c, char neg_c)
{
	*hemi = (deg >= 0.0) ? pos_c : neg_c;
	double a = fabs(deg);
	int d = (int)a;
	double m = (a - d) * 60.0;
	*dm = d * 100.0 + m;
}

static int nmea_finish(char *out, size_t out_sz, const char *body)
{
	uint8_t cksum = 0;

	for (const char *p = body; *p; p++)
		cksum ^= (uint8_t)*p;
	return snprintf(out, out_sz, "$%s*%02X\r\n", body, cksum);
}

int gkiw_nmea_vformat(char *out, size_t out_sz, const char *fmt, ...)
{
	char body[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	return nmea_finish(out, out_sz, body);
}

void gkiw_nmea_emit_stream(FILE *fp, const char *fmt, ...)
{
	char body[256], line[272];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	int n = nmea_finish(line, sizeof(line), body);
	if (n > 0) {
		fwrite(line, 1, (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1, fp);
		fflush(fp);
	}
}

int gkiw_nmea_emit_fd(int fd, const char *fmt, ...)
{
	char body[256], line[272];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(body, sizeof(body), fmt, ap);
	va_end(ap);
	int n = nmea_finish(line, sizeof(line), body);
	if (n <= 0)
		return -EINVAL;
	size_t len = (size_t)n < sizeof(line) ? (size_t)n : sizeof(line) - 1;
	ssize_t wr = write(fd, line, len);
	return (wr < 0) ? -errno : (int)wr;
}

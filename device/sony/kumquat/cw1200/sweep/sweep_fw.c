/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Custom receive-only ARMv5TE spectrum sweeper firmware for ST-Ericsson CW1200 Cut 2.2
 *
 * Linked at PAC Shared SRAM 0x0900C000 (above the 32 KiB ROM download FIFO
 * 0x09004000..0x0900BFFF, which is free after STE0 EXEC). Invoked from an
 * 8-byte Thumb trampoline patched at wsm_22.bin 0xFFF23C34 (right after
 * hardware/clock/HIF init in 0xFFF23A88, before entering the ROM scheduler).
 *
 * Strictly receive-only: never enables PA/TX or transmits RF energy.
 */
#include <stdint.h>

#define REG32(a) (*(volatile uint32_t *)(a))

/* Host-visible config & telemetry in PAC Shared SRAM (free after ROM download) */
#define CFG_BASE   0x09004000u
#define OUT_BASE   0x09004100u
#define SDD_ADDR   0x0900C800u

struct sweep_cfg {
	uint32_t magic;       /* 0x43464731 "CFG1" */
	uint32_t start_mhz;   /* default 2400 (valid 2160..2750) */
	uint32_t step_mhz;    /* default 2 */
	uint32_t n_bins;      /* default 44 (max 140) */
	uint32_t dwell_loops; /* instantaneous RSSI poll count (default 200) */
	uint32_t flags;       /* bit0=RPI hist, bit1=64-pt ADC RMS, bit2=stock Ch 1..13 */
};

struct sweep_hdr {
	uint32_t magic;       /* 0x53575031 "SWP1" */
	uint32_t stage;       /* boot checkpoint: 1..5 */
	uint32_t seq;         /* increments after each full sweep */
	uint32_t start_mhz;
	uint32_t step_mhz;
	uint32_t n_bins;
	uint32_t c8_last;     /* last VCO cap/band register 0x0ABC00C8 */
	uint32_t e8_last;     /* last VCO freq counter 0x0ABC00E8 */
};

struct sweep_bin {
	uint16_t freq_mhz;
	int8_t   rssi_min;
	int8_t   rssi_avg;
	int8_t   rssi_max;
	int8_t   rssi_hwavg;
	uint16_t bb_rms_avg;
	uint16_t bb_rms_max;
	uint16_t cap_code;
	uint8_t  hist[11];    /* 11-bin 802.11k RPI histogram (-92..-55 dBm) */
	uint8_t  hist_ok;
}; /* 24 bytes per bin -> 140 bins = 3360 bytes (0x09004120..0x09004E40) */

typedef void (*fn_void_t)(void);
typedef void (*fn_u32_t)(uint32_t a);

static void busy_delay(uint32_t loops)
{
	while (loops--)
		__asm__ volatile("nop");
}

static uint32_t udiv32(uint32_t n, uint32_t d)
{
	uint32_t q = 0, r = 0;

	for (int i = 31; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1u);
		if (r >= d) {
			r -= d;
			q |= (1u << i);
		}
	}
	return q;
}

static int32_t sdiv32(int32_t n, int32_t d)
{
	int neg = 0;
	uint32_t un = (n < 0) ? (neg ^= 1, (uint32_t)(-n)) : (uint32_t)n;
	uint32_t ud = (d < 0) ? (neg ^= 1, (uint32_t)(-d)) : (uint32_t)d;
	uint32_t q = udiv32(un, ud);

	return neg ? -(int32_t)q : (int32_t)q;
}

/* Compute (N_int << 21) | N_frac for 2.4 GHz (band=0, 26 MHz TCXO): N = 1.25 * f / 26 */
static uint32_t calc_pll_24(uint32_t f_mhz)
{
	uint32_t num = f_mhz * 5u;
	uint32_t den = 104u;
	uint32_t n_int = udiv32(num, den);
	uint32_t rem = num - n_int * den;
	uint32_t n_frac = 0;

	for (int b = 20; b >= 0; b--) {
		rem <<= 1;
		if (rem >= den) {
			rem -= den;
			n_frac |= (1u << b);
		}
	}
	return (n_int << 21) | n_frac;
}

static uint32_t isqrt32(uint32_t x)
{
	uint32_t r = 0, bit = 1u << 30;

	while (bit > x)
		bit >>= 2;
	while (bit) {
		if (x >= r + bit) {
			x -= r + bit;
			r = (r >> 1) + bit;
		} else {
			r >>= 1;
		}
		bit >>= 2;
	}
	return r;
}

static uint32_t measure_bb64_rms(void)
{
	int32_t s[64];
	int32_t sum = 0;

	REG32(0x0ABB81A8u) = 2u;
	REG32(0x0ABB81ACu) = 0x003F0100u;
	for (int t = 0; t < 2000; t++) {
		if (!(REG32(0x0ABB81ACu) & 0x8000u))
			break;
	}
	for (int i = 0; i < 64; i++) {
		uint32_t w = REG32(0x0ABB81C4u + (uint32_t)i * 4u);
		int32_t v = (w & (1u << 21)) ? (int32_t)(w - (1u << 22)) : (int32_t)w;
		s[i] = v;
		sum += v;
	}
	int32_t mean = sum >> 6;
	uint32_t var = 0;
	for (int i = 0; i < 64; i++) {
		int32_t d = s[i] - mean;
		var += (uint32_t)(d * d);
	}
	return isqrt32(var >> 6);
}

__attribute__((section(".text.entry"), noreturn))
void sweep_entry(void)
{
	volatile struct sweep_hdr *hdr = (volatile struct sweep_hdr *)OUT_BASE;
	volatile struct sweep_cfg *cfg = (volatile struct sweep_cfg *)CFG_BASE;
	volatile struct sweep_bin *bins = (volatile struct sweep_bin *)(OUT_BASE + 0x20u);

	/* Mask IRQs/FIQs so stock WSM/HIF ISRs do not interfere while we own the radio */
	__asm__ volatile("mrs r0, cpsr\n orr r0, r0, #0xc0\n msr cpsr_c, r0\n" ::: "r0", "memory");

	hdr->magic = 0x53575031u; /* "SWP1" */
	hdr->stage = 1;
	hdr->seq   = 0;

	if (cfg->magic != 0x43464731u) {
		cfg->magic       = 0x43464731u;
		cfg->start_mhz   = 2400u;
		cfg->step_mhz    = 2u;
		cfg->n_bins      = 44u;
		cfg->dwell_loops = 200u;
		cfg->flags       = 3u; /* RPI histogram + 64-sample baseband RMS */
	}

	/* Stage 2: Parse full multi-section board SDD (Sec 0 TCXO/FEM + Sec 3 PHY cal) */
	hdr->stage = 2;
	((fn_u32_t)0xFFF19AF5u)(SDD_ADDR);

	/* Stage 3: Full stock wsm_22.bin 2.4 GHz PHY init + wake + cal + Cut 2.2 reglists */
	hdr->stage = 3;
	((fn_u32_t)0xFFF23D89u)(2u); /* phy_init(2): 26 MHz TCXO, band 0, SDD tables */
	((fn_void_t)0xFFF23D5Du)();  /* phy_wake(): RF + 80-entry AGC + IQ/DC cal */
	((fn_void_t)0xFFF23E03u)();  /* phy_resume(): Cut 2.2 RF/PHY/AFE reglists + Ch 7 */

	/* Stage 4: Enable PAC RX (strictly receive-only) & reset RSSI engine once */
	hdr->stage = 4;
	REG32(0x09C00600u) |= 1u;
	REG32(0x0ABC800Cu) = 0u;
	REG32(0x0ABC800Cu) = 1u;
	busy_delay(20000);

	/* Stage 5: Continuous on-chip spectrum sweep loop */
	hdr->stage = 5;
	uint32_t seq = 0;

	for (;;) {
		uint32_t start = cfg->start_mhz;
		uint32_t step  = cfg->step_mhz ? cfg->step_mhz : 2u;
		uint32_t nbins = cfg->n_bins;
		uint32_t dwell = cfg->dwell_loops ? cfg->dwell_loops : 200u;
		uint32_t flags = cfg->flags;

		if (start < 2160u) start = 2160u;
		if (start > 2750u) start = 2400u;
		if (nbins < 1u)    nbins = 1u;
		if (nbins > 140u)  nbins = 140u;

		hdr->start_mhz = start;
		hdr->step_mhz  = step;
		hdr->n_bins    = nbins;

		for (uint32_t i = 0; i < nbins; i++) {
			uint32_t f = start + i * step;
			if (f > 2755u)
				f = 2755u;

			/* Pause PAC RX before retuning PLL so AGC does not track unlock transients */
			REG32(0x09C00600u) &= ~1u;
			busy_delay(1000);

			if ((flags & 4u) && i < 13u) {
				f = 2412u + i * 5u;
				((fn_u32_t)0xFFF170CDu)(i + 1u);
			} else {
				REG32(0x0ABC00B4u) = calc_pll_24(f);
				((fn_void_t)0xFFF20729u)();
				REG32(0x0AB88020u) = (uint32_t)(-(int32_t)udiv32(20u << 14, f));
			}
			busy_delay(4000);

			/* Re-enable PAC RX and let AGC settle */
			REG32(0x09C00600u) |= 1u;
			busy_delay(4000);

			/* Hardware averaged RSSI (0x0ABC8014/18/1C/20) */
			int8_t hwavg = -128;
			REG32(0x0ABC801Cu) = 32u;
			REG32(0x0ABC8014u) = 1u;
			for (int t = 0; t < 400000; t++) {
				if (!(REG32(0x0ABC8018u) & 1u)) {
					hwavg = (int8_t)(REG32(0x0ABC8020u) & 0xFFu);
					break;
				}
			}

			/* Optional 11-bin hardware RPI histogram (0x0ABC8024/28/2C + 0x74..0x9C) */
			uint8_t h_ok = 0;
			uint8_t h[11];
			for (int j = 0; j < 11; j++)
				h[j] = 0;
			if (flags & 1u) {
				REG32(0x0ABC802Cu) = 64u;
				REG32(0x0ABC8024u) = 3u;
				for (int t = 0; t < 800000; t++) {
					if (!(REG32(0x0ABC8028u) & 1u)) {
						h_ok = 1;
						for (int j = 0; j < 11; j++)
							h[j] = (uint8_t)(REG32(0x0ABC8074u + (uint32_t)j * 4u) & 0xFFu);
						break;
					}
				}
			}

			/* Sample instantaneous RSSI register (0x0ABC8010) */
			int32_t r_min = 127, r_max = -128, r_sum = 0;
			for (uint32_t k = 0; k < dwell; k++) {
				uint32_t v = 0;
				for (int t = 0; t < 200; t++) {
					v = REG32(0x0ABC8010u);
					if (!(v & 0x10000u))
						break;
				}
				int32_t r = (int8_t)(v & 0xFFu);
				if (r < r_min) r_min = r;
				if (r > r_max) r_max = r;
				r_sum += r;
				busy_delay(120);
			}

			/* Optional 64-sample 12-bit RX baseband ADC snapshots (0x0ABB81C4) */
			uint32_t bb_sum = 0, bb_max = 0;
			if (flags & 2u) {
				for (int b = 0; b < 6; b++) {
					uint32_t rms = measure_bb64_rms();
					bb_sum += rms;
					if (rms > bb_max)
						bb_max = rms;
				}
				bb_sum = udiv32(bb_sum, 6u);
			}

			volatile struct sweep_bin *out = &bins[i];
			out->freq_mhz   = (uint16_t)f;
			out->rssi_min   = (int8_t)r_min;
			out->rssi_avg   = (int8_t)sdiv32(r_sum, (int32_t)dwell);
			out->rssi_max   = (int8_t)r_max;
			out->rssi_hwavg = hwavg;
			out->bb_rms_avg = (uint16_t)bb_sum;
			out->bb_rms_max = (uint16_t)bb_max;
			out->cap_code   = (uint16_t)(REG32(0x0ABC00C8u) & 0xFFFFu);
			for (int j = 0; j < 11; j++)
				out->hist[j] = h[j];
			out->hist_ok    = h_ok;
		}
		hdr->c8_last = REG32(0x0ABC00C8u);
		hdr->e8_last = REG32(0x0ABC00E8u);
		hdr->seq = ++seq;
	}
}

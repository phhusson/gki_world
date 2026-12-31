// SPDX-License-Identifier: GPL-2.0-only
/*
 * Standalone bare-metal PMUSRAM DDR power benchmark for R36S (RK3326 / PX30).
 *
 * Executes strictly from internal PMUSRAM (0xff020000) after stock stage-1
 * DDR init, with zero Linux/GPU/display/SD/USB noise. Uses RK817 on i2c0
 * (0xff180000, addr 0x20) under a fixed 80 mA USB ILIM clamp (0xE5 = 0xd9)
 * to measure exact battery mW deltas across:
 *   0: 664 MHz Normal (no auto-PD)
 *   1: 664 MHz auto-PD (PWRCTL = 0x0a)
 *   2: 664 MHz forced Self-Refresh (PWRCTL = 0x28)
 *   3: 332 MHz Self-Refresh (CLKSEL_CON2 = div 2)
 *   4: 166 MHz Self-Refresh (CLKSEL_CON2 = div 4)
 *   5:  83 MHz Self-Refresh (CLKSEL_CON2 = div 8)
 *   6: 664 MHz active 64-bit DRAM R/W stress
 *   7: 664 MHz auto-PD post-check
 *
 * Writes results struct (magic = "DDRB" / 0x44445242) to DRAM 0x1c180000
 * for retrieval via U-Boot fastboot: `oem uboot-cmd:"md.l 0x1c180000 0x36"`.
 */

#include <stdint.h>

#define CRU_BASE	0xff2b0000UL
#define PMUGRF_BASE	0xff010000UL
#define I2C0_BASE	0xff180000UL
#define WDT_BASE	0xff1e0000UL
#define UPCTL_BASE	0xff600000UL
#define STDBY_BASE	0xff620000UL
#define RESULTS_ADDR	0x1c180000UL
#define STRESS_ADDR	0x08000000UL

static inline void writel(uint32_t v, uint64_t a) { *(volatile uint32_t *)a = v; }
static inline uint32_t readl(uint64_t a) { return *(volatile uint32_t *)a; }

static inline uint64_t cntpct(void)
{
	uint64_t v;

	asm volatile("mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static inline uint64_t cntfrq(void)
{
	uint64_t v;

	asm volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v;
}

static void wdt_pet(void)
{
	writel(0x76, WDT_BASE + 0x0c);
}

static void delay_us(uint64_t us)
{
	uint64_t ticks = (cntfrq() * us) / 1000000ULL;
	uint64_t end = cntpct() + ticks;

	while ((int64_t)(cntpct() - end) < 0)
		asm volatile("nop");
}

static void delay_ms_pet(uint32_t ms)
{
	while (ms >= 200) {
		wdt_pet();
		delay_us(200000);
		ms -= 200;
	}
	if (ms)
		delay_us((uint64_t)ms * 1000ULL);
	wdt_pet();
}

/* Rockchip rk3x I2C0 polling driver (RK817 @ 0x20) */
#define I2C_CON		0x00
#define I2C_CLKDIV	0x04
#define I2C_MRXADDR	0x08
#define I2C_MRXRADDR	0x0c
#define I2C_MTXCNT	0x10
#define I2C_MRXCNT	0x14
#define I2C_IEN		0x18
#define I2C_IPD		0x1c
#define I2C_TXDATA0	0x100
#define I2C_RXDATA0	0x200

static void i2c0_init(void)
{
	/* Enable SCLK_I2C0 (CON12 bit 0) & PCLK_I2C0 (CON14 bit 10) */
	writel(0x00010000u, CRU_BASE + 0x230);
	writel(0x04000000u, CRU_BASE + 0x238);
	/* Mux GPIO0_PB0 (SDA) & GPIO0_PB1 (SCL) -> func 1 */
	writel(0x000f0005u, PMUGRF_BASE + 0x08);
	/* Safe ~100 kHz clkdiv */
	writel((120u << 16) | 120u, I2C0_BASE + I2C_CLKDIV);
	writel(0, I2C0_BASE + I2C_CON);
	writel(0, I2C0_BASE + I2C_IEN);
	writel(0x7f, I2C0_BASE + I2C_IPD);
}

static int i2c_wait_flag(uint32_t mask)
{
	uint64_t end = cntpct() + cntfrq() / 20;

	while ((int64_t)(cntpct() - end) < 0) {
		uint32_t ipd = readl(I2C0_BASE + I2C_IPD);

		if (ipd & (1u << 6)) /* NAK */
			return -1;
		if (ipd & mask)
			return 0;
	}
	return -2;
}

static void i2c_stop(void)
{
	writel(0x7f, I2C0_BASE + I2C_IPD);
	writel((1u << 4) | (1u << 0), I2C0_BASE + I2C_CON); /* STOP | EN */
	i2c_wait_flag(1u << 5);
	writel(0x7f, I2C0_BASE + I2C_IPD);
	writel(0, I2C0_BASE + I2C_CON);
}

static int rk_w(uint8_t reg, uint8_t val)
{
	int r;

	writel(0x7f, I2C0_BASE + I2C_IPD);
	writel((1u << 3) | (1u << 0), I2C0_BASE + I2C_CON); /* START | EN | MOD_TX */
	if (i2c_wait_flag(1u << 4) < 0) {
		i2c_stop();
		return -1;
	}
	writel(0x7f, I2C0_BASE + I2C_IPD);
	writel((0x20u << 1) | ((uint32_t)reg << 8) | ((uint32_t)val << 16),
	       I2C0_BASE + I2C_TXDATA0);
	writel(1u << 0, I2C0_BASE + I2C_CON); /* EN | MOD_TX */
	writel(3, I2C0_BASE + I2C_MTXCNT);
	r = i2c_wait_flag(1u << 2); /* MBTF */
	writel(0x7f, I2C0_BASE + I2C_IPD);
	writel((1u << 4) | (1u << 0), I2C0_BASE + I2C_CON); /* STOP | EN */
	i2c_wait_flag(1u << 5);
	writel(0, I2C0_BASE + I2C_CON);
	delay_us(200);
	return r;
}

static int rk_r(uint8_t reg, uint8_t *out)
{
	int r;

	writel(0x7f, I2C0_BASE + I2C_IPD);
	writel((1u << 3) | (1u << 1) | (1u << 0),
	       I2C0_BASE + I2C_CON); /* START | MOD_REG_TX | EN */
	if (i2c_wait_flag(1u << 4) < 0) {
		i2c_stop();
		return -1;
	}
	writel(0x7f, I2C0_BASE + I2C_IPD);
	writel((1u << 24) | (0x20u << 1), I2C0_BASE + I2C_MRXADDR);
	writel((1u << 24) | (uint32_t)reg, I2C0_BASE + I2C_MRXRADDR);
	writel((1u << 5) | (1u << 1) | (1u << 0),
	       I2C0_BASE + I2C_CON); /* LASTACK | MOD_REG_TX | EN */
	writel(1, I2C0_BASE + I2C_MRXCNT);
	r = i2c_wait_flag(1u << 3); /* MBRF */
	if (r == 0)
		*out = (uint8_t)(readl(I2C0_BASE + I2C_RXDATA0) & 0xff);
	writel(0x7f, I2C0_BASE + I2C_IPD);
	writel((1u << 4) | (1u << 0), I2C0_BASE + I2C_CON); /* STOP | EN */
	i2c_wait_flag(1u << 5);
	writel(0, I2C0_BASE + I2C_CON);
	delay_us(200);
	return r;
}

struct state_result {
	int32_t cur_adc_avg;
	uint32_t vol_adc_avg;
	uint32_t clksel2;
	uint32_t pwrctl;
	uint32_t stat;
	uint32_t eb_last;
};

struct bench_results {
	uint32_t magic;
	uint32_t version;
	uint32_t id_msb_lsb;
	uint32_t orig_clksel2;
	uint32_t orig_pwrctl;
	uint32_t orig_e5;
	struct state_result st[8];
};

static void sample_state(struct state_result *s, int stress_dram)
{
	int32_t sum_c = 0;
	uint32_t sum_v = 0;
	uint8_t eb = 0, ch = 0, cl = 0, vh = 0, vl = 0;

	/* 2.0 s settle */
	if (stress_dram) {
		uint64_t end = cntpct() + cntfrq() * 2ULL;
		volatile uint64_t *p = (volatile uint64_t *)STRESS_ADDR;

		while ((int64_t)(cntpct() - end) < 0) {
			wdt_pet();
			for (uint32_t i = 0; i < (1024 * 1024) / 8; i += 8)
				p[i] = i ^ 0x55aa55aa55aa55aaULL;
		}
	} else {
		delay_ms_pet(2000);
	}

	/* 6 samples @ 0.5 s = 3.0 s window */
	for (int k = 0; k < 6; k++) {
		if (stress_dram) {
			uint64_t end = cntpct() + cntfrq() / 2;
			volatile uint64_t *p = (volatile uint64_t *)STRESS_ADDR;
			volatile uint64_t acc = 0;

			while ((int64_t)(cntpct() - end) < 0) {
				wdt_pet();
				for (uint32_t i = 0; i < (1024 * 1024) / 8; i += 8) {
					p[i] = acc ^ i;
					acc += p[i];
				}
			}
		} else {
			delay_ms_pet(500);
		}
		rk_r(0x7a, &ch);
		rk_r(0x7b, &cl);
		rk_r(0x78, &vh);
		rk_r(0x79, &vl);
		rk_r(0xeb, &eb);
		sum_c += (int16_t)(((uint16_t)ch << 8) | cl);
		sum_v += ((uint16_t)vh << 8) | vl;
	}
	s->cur_adc_avg = sum_c / 6;
	s->vol_adc_avg = sum_v / 6;
	s->clksel2 = readl(CRU_BASE + 0x108);
	s->pwrctl  = readl(UPCTL_BASE + 0x30);
	s->stat    = readl(UPCTL_BASE + 0x04);
	s->eb_last = eb;
}

static void ddr_enter_sr(void)
{
	writel(0x00010000u, STDBY_BASE + 0x00);
	writel(0x08u, UPCTL_BASE + 0x30);
	while ((readl(UPCTL_BASE + 0x04) & 7u) != 1u)
		;
	asm volatile("dsb sy" ::: "memory");
	writel(0x28u, UPCTL_BASE + 0x30); /* selfref_sw | en_dfi_dram_clk_disable */
	while ((readl(UPCTL_BASE + 0x04) & 7u) != 3u)
		;
}

static void ddr_exit_sr(void)
{
	writel(0x08u, UPCTL_BASE + 0x30);
	while ((readl(UPCTL_BASE + 0x04) & 7u) != 1u)
		;
}

static void ddr_set_div(uint32_t div)
{
	writel((0x7u << 16) | (div & 7u), CRU_BASE + 0x108);
	asm volatile("dsb sy" ::: "memory");
	delay_us(500);
}

void ddrbench_main(void)
{
	struct bench_results res;
	uint8_t v1 = 0, v2 = 0, e5 = 0;
	volatile uint32_t *dst;
	uint32_t *src;

	wdt_pet();
	i2c0_init();

	rk_r(0xed, &v1);
	rk_r(0xee, &v2);
	rk_r(0xe5, &e5);

	/* Enable RK817 gas-gauge ADCs (average mode) */
	rk_w(0x50, 0xfc);
	rk_w(0x56, 0x04);
	/* Clamp USB input current to 80 mA fixed floor */
	rk_w(0xe5, 0xd9);

	res.magic = 0x44445242u; /* "DDRB" */
	res.version = 1;
	res.id_msb_lsb = ((uint32_t)v1 << 8) | v2;
	res.orig_clksel2 = readl(CRU_BASE + 0x108);
	res.orig_pwrctl  = readl(UPCTL_BASE + 0x30);
	res.orig_e5 = e5;

	/* 0: 664 MHz Normal (no auto-PD) */
	writel(0x08u, UPCTL_BASE + 0x30);
	sample_state(&res.st[0], 0);

	/* 1: 664 MHz auto powerdown_en */
	writel(0x0au, UPCTL_BASE + 0x30);
	sample_state(&res.st[1], 0);

	/* 2: 664 MHz forced self-refresh (zero DRAM access) */
	ddr_enter_sr();
	sample_state(&res.st[2], 0);

	/* 3: 332 MHz (div=2) while in self-refresh */
	ddr_set_div(1);
	sample_state(&res.st[3], 0);

	/* 4: 166 MHz (div=4) while in self-refresh */
	ddr_set_div(2);
	sample_state(&res.st[4], 0);

	/* 5: 83 MHz (div=8) while in self-refresh */
	ddr_set_div(3);
	sample_state(&res.st[5], 0);

	/* Restore 664 MHz (div=1) and exit self-refresh */
	ddr_set_div(0);
	ddr_exit_sr();
	writel(0x0au, UPCTL_BASE + 0x30);

	/* 6: 664 MHz active DRAM write/read bus stress */
	sample_state(&res.st[6], 1);

	/* 7: 664 MHz auto-PD post-check */
	sample_state(&res.st[7], 0);

	/* Restore USB ILIM to 1.5 A */
	rk_w(0xe5, 0xdb);

	/* Store results at DRAM 0x1c180000 for U-Boot fastboot readback */
	dst = (volatile uint32_t *)RESULTS_ADDR;
	src = (uint32_t *)&res;
	for (uint32_t i = 0; i < sizeof(res) / 4; i++)
		dst[i] = src[i];
	asm volatile("dsb sy" ::: "memory");
}

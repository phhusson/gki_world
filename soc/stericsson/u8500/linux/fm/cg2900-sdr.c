// SPDX-License-Identifier: GPL-2.0-only
/*
 * cg2900-sdr: Receive-only raw complex (I, Q) baseband SDR streamer for
 * ST-Ericsson CG2900 Catena Cobra FM DSP + AB8500 digital I2S loopback.
 *
 * Signal path (100% digital, zero analog conversion):
 *   RF Antenna -> CG2900 RF Tuner (VCO 630..823 MHz, N_div 4..11 => 57.45..204.75 MHz)
 *     -> Hardware DDC Mode 0 (D:0x08e0 = 0xac60): I = D:0x0447, Q = D:0x0449
 *     -> Custom Cobra 48-bit VLIW trampoline at 0x1fd3..0x1fd5 (ash #N gain)
 *     -> CG2900 Ext I2S (D:0x02b8 -> SLOT24, D:0x02b7 -> SLOT25) -> PORT_0_I2S
 *     -> AB8500 IF1 -> DA7/DA8 -> DAI7TOADO1/DAI8TOADO2 -> AD_OUT1/AD_OUT2
 *     -> AB8500 IF0 TDM (Slots 0 & 1) -> DB8500 MSP3 -> /dev/snd/pcmC0D1c (48 kS/s)
 */

#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sound/asound.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI 1
#define SOL_HCI 0
#define HCI_FILTER 2
#define HCIDEVUP _IOW('H', 201, int)
struct sockaddr_hci {
	unsigned short hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};
struct hci_filter {
	uint32_t type_mask;
	uint32_t event_mask[2];
	uint16_t opcode;
};

/* CG2900 FM HCI-channel protocol */
#define FM_CATENA_OPCODE 0xFE
#define FM_WRITE         0x00
#define FM_EVENT         0x01
#define FM_EVENT_ID      0x15
#define FM_FN_ENABLE     0x00
#define FM_FN_DISABLE    0x01
#define FM_FN_WRITE_CMD  0x10
#define FM_FN_FW_DOWNLOAD 0x30

/* Cobra FM DSP command IDs */
#define CMD_GEN_GOTO_MODE           0x0041
#define CMD_GEN_GOTO_STANDBY        0x0061
#define CMD_GEN_GET_REG             0x00E1
#define CMD_GEN_SET_REG             0x0101
#define CMD_GEN_POWERUP             0x0141
#define CMD_AUP_EXT_SET_MODE        0x0162
#define CMD_AUP_EXT_SET_CTRL        0x0182
#define CMD_FMR_TN_SET_GRID         0x0043
#define CMD_FMR_RP_GET_RSSI         0x0083
#define CMD_FMR_SP_TUNE_SET_CHANNEL 0x03C3
#define CMD_FMR_SET_ANTENNA         0x0663

#define IRPT_OP_SUCCEEDED    0x0001
#define IRPT_OP_FAILED       0x0002
#define IRPT_WARM_BOOT_READY 0x4000
#define IRPT_COLD_BOOT_READY 0x8000

/* CG2900 BT Audio Manager vendor-specific opcodes */
#define CG2900_MC_VS_PORT_CONFIG    0xFD64
#define CG2900_MC_VS_CREATE_STREAM  0xFD66
#define CG2900_MC_VS_DELETE_STREAM  0xFD67
#define CG2900_MC_VS_STREAM_CONTROL 0xFD68
#define CG2900_MC_PORT_I2S          0x01
#define CG2900_MC_PORT_FM_RX_1      0x08

/* Cobra DSP RAM / MMIO registers */
#define REG_EXT_PTR_Q   0x02b7 /* SLOT25 */
#define REG_EXT_PTR_I   0x02b8 /* SLOT24 */
#define REG_DDC_FIR_I   0x0447 /* 22-tap anti-aliased Mode-0 I */
#define REG_DDC_FIR_Q   0x0449 /* 22-tap anti-aliased Mode-0 Q */
#define REG_DDC_SHADOW  0x048a /* shadow of write-only 0x08e0 */
#define REG_VCO_SHADOW  0x0796 /* shadow of 0x0945 */
#define REG_NDIV_SHADOW 0x0799 /* shadow of 0x094e */
#define REG_LNA_SHADOW  0x079a /* shadow of 0x094f */
#define REG_SCRATCH_I   0x07f1 /* free scratch for selftest */
#define REG_SCRATCH_Q   0x07f2 /* free scratch for selftest */
#define REG_DDC_CTRL    0x08e0 /* write-only: 0xac60=Mode0 IQ, 0xac63=FM RX */
#define REG_PLL_STATUS  0x0944 /* 1=locked, bit2=too low, bit3=too high */
#define REG_VCO_CAP     0x0945 /* 10-bit 0..1023 (0=823M, 1023=630M) */
#define REG_PLL_LO      0x094c /* 12-bit LO freq in 50 kHz units */
#define REG_PLL_NDIV    0x094e /* 4-bit shared VCO-to-LO divider (4..11) */
#define REG_LNA_BAND    0x094f /* 4-bit RF LNA/preselector band (7..15, up w/ freq) */

#define SAMPLE_RATE 48000u
#define MIN_FREQ_KHZ 57450u
#define MAX_FREQ_KHZ 204550u /* 204.75 MHz LO ceiling minus 200 kHz IF */

static volatile sig_atomic_t g_stop = 0;
static uint16_t g_irq = 0;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static uint16_t crc16_ccitt_false(const uint8_t *data, size_t len)
{
	uint16_t crc = 0xffff;
	for (size_t i = 0; i < len; i++) {
		crc ^= (uint16_t)data[i] << 8;
		for (int b = 0; b < 8; b++)
			crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021)
					     : (uint16_t)(crc << 1);
	}
	return crc;
}

/* --- HCI Audio Manager helpers --- */
static int hci_open(void)
{
	int s = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
	if (s < 0)
		return -errno;
	struct sockaddr_hci a = { .hci_family = AF_BLUETOOTH, .hci_dev = 0 };
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) < 0) {
		int e = -errno;
		close(s);
		return e;
	}
	struct hci_filter f = {
		.type_mask = 1u << 4,
		.event_mask = { 1u << 0x0e, 0 },
		.opcode = 0,
	};
	setsockopt(s, SOL_HCI, HCI_FILTER, &f, sizeof(f));
	return s;
}

static int hci_send_vs(int hci_fd, uint16_t opcode, const uint8_t *pl, uint8_t plen)
{
	uint8_t tx[260];
	tx[0] = 0x01;
	tx[1] = opcode & 0xff;
	tx[2] = opcode >> 8;
	tx[3] = plen;
	if (plen)
		memcpy(tx + 4, pl, plen);
	if (write(hci_fd, tx, 4 + plen) != (ssize_t)(4 + plen))
		return -errno;

	struct pollfd pfd = { .fd = hci_fd, .events = POLLIN };
	uint8_t rx[260];
	for (int i = 0; i < 20; i++) {
		if (poll(&pfd, 1, 2000) <= 0)
			return -ETIMEDOUT;
		int n = read(hci_fd, rx, sizeof(rx));
		if (n >= 7 && rx[0] == 0x04 && rx[1] == 0x0e) {
			uint16_t rop = rx[4] | ((uint16_t)rx[5] << 8);
			if (rop == opcode)
				return rx[6] == 0 ? 0 : -rx[6];
		}
	}
	return -ETIMEDOUT;
}

/* --- CG2900 FM channel helpers --- */
static int fm_read(int fd, uint8_t *buf, size_t max, int ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int r = poll(&pfd, 1, ms);
	if (r <= 0)
		return r == 0 ? -ETIMEDOUT : -errno;
	return (int)read(fd, buf, max);
}

static int fm_wait_resp(int fd, uint8_t fn, uint16_t cid, uint16_t *np,
			uint16_t *p_out, int ms)
{
	uint8_t rx[270];
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &t1);
		int rem = ms - (int)((t1.tv_sec - t0.tv_sec) * 1000 +
				     (t1.tv_nsec - t0.tv_nsec) / 1000000);
		if (rem <= 0)
			return -ETIMEDOUT;
		int n = fm_read(fd, rx, sizeof(rx), rem);
		if (n < 0)
			return n;
		if (n < 5)
			continue;
		uint8_t *p = rx + 1;
		int plen = rx[0];
		if (plen >= 6 && p[0] == 0 && p[1] == FM_CATENA_OPCODE &&
		    p[2] == FM_EVENT && p[3] == FM_EVENT_ID) {
			g_irq |= p[4] | ((uint16_t)p[5] << 8);
			continue;
		}
		if (plen >= 5 && p[0] == 0 && p[1] == FM_CATENA_OPCODE &&
		    p[2] == FM_WRITE) {
			if (p[3] != 0)
				return -EIO;
			if (p[4] != fn)
				continue;
			if (fn == FM_FN_WRITE_CMD && plen >= 7) {
				uint16_t rcid = ((uint16_t)p[6] << 5) | (p[5] >> 3);
				uint16_t rnp = p[5] & 7;
				if (cid && rcid != cid) {
					if (rcid == 0x1001)
						return -EINVAL;
					continue;
				}
				if (np)
					*np = rnp;
				if (p_out) {
					for (uint16_t i = 0; i < rnp && 7 + 2 * i + 1 < plen; i++)
						p_out[i] = p[7 + 2 * i] | ((uint16_t)p[8 + 2 * i] << 8);
				}
			}
			return 0;
		}
	}
}

static int fm_wait_irq(int fd, uint16_t mask, int ms)
{
	uint8_t rx[270];
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		if (g_irq & mask) {
			uint16_t h = g_irq & mask;
			g_irq &= ~mask;
			return h;
		}
		clock_gettime(CLOCK_MONOTONIC, &t1);
		int rem = ms - (int)((t1.tv_sec - t0.tv_sec) * 1000 +
				     (t1.tv_nsec - t0.tv_nsec) / 1000000);
		if (rem <= 0)
			return -ETIMEDOUT;
		int n = fm_read(fd, rx, sizeof(rx), rem);
		if (n < 0)
			return n;
		if (n >= 7) {
			uint8_t *p = rx + 1;
			if (p[0] == 0 && p[1] == FM_CATENA_OPCODE &&
			    p[2] == FM_EVENT && p[3] == FM_EVENT_ID)
				g_irq |= p[4] | ((uint16_t)p[5] << 8);
		}
	}
}

static int fm_simple(int fd, uint8_t fn)
{
	uint8_t tx[4] = { 3, FM_CATENA_OPCODE, FM_WRITE, fn };
	if (write(fd, tx, 4) != 4)
		return -errno;
	return fm_wait_resp(fd, fn, 0, NULL, NULL, 2000);
}

static int fm_cmd(int fd, uint16_t cid, uint16_t np, const uint16_t *par,
		  uint16_t *onp, uint16_t *opar, uint16_t irq_mask, int irq_ms)
{
	uint8_t tx[260];
	tx[0] = (uint8_t)(5 + np * 2);
	tx[1] = FM_CATENA_OPCODE;
	tx[2] = FM_WRITE;
	tx[3] = FM_FN_WRITE_CMD;
	tx[4] = (uint8_t)(((cid << 3) & 0xff) | (np & 7));
	tx[5] = (uint8_t)(cid >> 5);
	for (uint16_t i = 0; i < np; i++) {
		tx[6 + 2 * i] = par[i] & 0xff;
		tx[7 + 2 * i] = par[i] >> 8;
	}
	if (irq_mask)
		g_irq &= ~(irq_mask | IRPT_OP_FAILED);
	if (write(fd, tx, 6 + np * 2) != (ssize_t)(6 + np * 2))
		return -errno;
	int e = fm_wait_resp(fd, FM_FN_WRITE_CMD, cid, onp, opar, 500);
	if (e < 0)
		return e;
	if (irq_mask) {
		int irq = fm_wait_irq(fd, irq_mask | IRPT_OP_FAILED, irq_ms);
		if (irq < 0)
			return irq;
		if (irq & IRPT_OP_FAILED)
			return -EIO;
	}
	return 0;
}

static int fm_upload_buf(int fd, const uint8_t *buf, size_t len)
{
	size_t off = 0;
	uint8_t blk = 0;
	uint8_t tx[260];
	while (off < len) {
		size_t ch = len - off;
		if (ch > 250)
			ch = 250;
		tx[0] = (uint8_t)(ch + 4);
		tx[1] = FM_CATENA_OPCODE;
		tx[2] = FM_WRITE;
		tx[3] = FM_FN_FW_DOWNLOAD;
		tx[4] = blk++;
		memcpy(tx + 5, buf + off, ch);
		if (write(fd, tx, ch + 5) != (ssize_t)(ch + 5))
			return -errno;
		int e = fm_wait_resp(fd, FM_FN_FW_DOWNLOAD, 0, NULL, NULL, 2000);
		if (e < 0)
			return e;
		off += ch;
	}
	return 0;
}

static int fm_upload_file(int fd, const char *path)
{
	int f = open(path, O_RDONLY);
	if (f < 0)
		return -errno;
	struct stat st;
	if (fstat(f, &st) < 0) {
		int e = -errno;
		close(f);
		return e;
	}
	uint8_t *buf = malloc((size_t)st.st_size);
	if (!buf) {
		close(f);
		return -ENOMEM;
	}
	if (read(f, buf, (size_t)st.st_size) != st.st_size) {
		free(buf);
		close(f);
		return -EIO;
	}
	close(f);
	int e = fm_upload_buf(fd, buf, (size_t)st.st_size);
	free(buf);
	return e;
}

/*
 * Patch R2c.2_SoC2v06_Cobra_FM_SOC2_prog.fw in memory to add a 3-instruction
 * VLIW trampoline at 0x1fd3..0x1fd5 (jumped from 0x078e) that shifts both
 * Ext-I2S channels (r0, r1) left by `shift` bits (0..7) before writing
 * 0x09c2/0x09c3.
 */
static int fm_upload_patched_prog(int fd, const char *path, int shift)
{
	if (shift <= 0)
		return fm_upload_file(fd, path);
	if (shift > 7)
		shift = 7;

	int f = open(path, O_RDONLY);
	if (f < 0)
		return -errno;
	struct stat st;
	if (fstat(f, &st) < 0 || st.st_size < 0x2d68) {
		close(f);
		return -EINVAL;
	}
	size_t orig_len = (size_t)st.st_size;
	uint8_t *buf = malloc(orig_len + 18);
	if (!buf) {
		close(f);
		return -ENOMEM;
	}
	if (read(f, buf, orig_len) != (ssize_t)orig_len) {
		free(buf);
		close(f);
		return -EIO;
	}
	close(f);

	/* Sanity-check stock Mod 7 instruction at pc = 0x078e (off = 8 + 0x078e * 6) */
	size_t off_78e = 8 + 0x078e * 6;
	uint16_t w0 = buf[off_78e] | ((uint16_t)buf[off_78e + 1] << 8);
	uint16_t w1 = buf[off_78e + 2] | ((uint16_t)buf[off_78e + 3] << 8);
	uint16_t w2 = buf[off_78e + 4] | ((uint16_t)buf[off_78e + 5] << 8);
	if (w0 != 0xf000 || w1 != 0x3b50 || w2 != 0xf000) {
		fprintf(stderr, "cg2900-sdr: unexpected prog.fw @0x078e (%04x %04x %04x), using unpatched\n",
			w0, w1, w2);
		int e = fm_upload_buf(fd, buf, orig_len);
		free(buf);
		return e;
	}

	uint16_t tramp_pc = (uint16_t)((orig_len - 8) / 6); /* 0x1fd3 on stock PG2 */
	/* 0x078e: f000 <tramp_pc> d280 (jmp tramp_pc) */
	uint16_t jmp_ins[3] = { 0xf000, tramp_pc, 0xd280 };
	memcpy(buf + off_78e, jmp_ins, 6);

	/* Trampoline:
	 *   tramp+0: ash r0, r0, #shift ; nop ; nop
	 *   tramp+1: ash r1, r1, #shift ; st [a5 - 10], r0 ; nop
	 *   tramp+2: nop                ; st [a5 - 9], r1  ; ret
	 */
	uint16_t ash_r0 = (uint16_t)(0xd000 | ((shift & 0xf) << 6) | (0 << 3) | 0);
	uint16_t ash_r1 = (uint16_t)(0xd000 | ((shift & 0xf) << 6) | (1 << 3) | 1);
	uint16_t tramp[9] = {
		ash_r0, 0x7000, 0xf000,
		ash_r1, 0x3b50, 0xf000,
		0xf000, 0x3bd1, 0xd008,
	};
	memcpy(buf + orig_len, tramp, sizeof(tramp));
	size_t new_total = orig_len + sizeof(tramp);
	uint16_t new_len = (uint16_t)(new_total - 4);
	buf[4] = new_len & 0xff;
	buf[5] = new_len >> 8;
	uint16_t new_crc = crc16_ccitt_false(buf + 4, new_total - 4);
	buf[2] = new_crc & 0xff;
	buf[3] = new_crc >> 8;

	int e = fm_upload_buf(fd, buf, new_total);
	free(buf);
	return e;
}

static int rd_reg(int fd, uint16_t addr, uint16_t *val)
{
	uint16_t np = 0, out[8] = { 0 };
	int e = fm_cmd(fd, CMD_GEN_GET_REG, 1, &addr, &np, out, 0, 0);
	if (e == 0 && np >= 1)
		*val = out[0];
	return e;
}

static int wr_reg(int fd, uint16_t addr, uint16_t val)
{
	uint16_t p[2] = { addr, val };
	return fm_cmd(fd, CMD_GEN_SET_REG, 2, p, NULL, NULL, 0, 0);
}

/*
 * RF LNA/preselector band code D:0x094f (shadow D:0x079a).
 * Stock coef.fw (D:0x15d7..0x15db) steps 7..11 upwards across 50..108 MHz;
 * values 12..15 continue tuning the high-VHF front-end tank above 112 MHz.
 */
static uint16_t select_lna_band(uint32_t freq_khz)
{
	if (freq_khz < 74000)
		return 7;
	if (freq_khz < 83250)
		return 8;
	if (freq_khz < 92500)
		return 9;
	if (freq_khz < 101750)
		return 10;
	if (freq_khz < 112000)
		return 11;
	if (freq_khz < 125000)
		return 12;
	if (freq_khz < 140000)
		return 13;
	if (freq_khz < 160000)
		return 14;
	return 15;
}

static uint16_t g_last_ndiv = 0;
static int g_last_cap = 512;

/*
 * Continuous wideband tuning across 57.45 .. 204.55 MHz (50 kHz grid).
 * For in-band 87.50..108.00 MHz (unless force_direct), uses stock
 * CMD_FMR_SP_TUNE_SET_CHANNEL then switches DDC to `ddc_mode` (0xac60 or 0xac63).
 * For out-of-band frequencies, sets D:0x094e (N_div), D:0x094f (LNA band),
 * D:0x094c (LO = f_RF + if_offset_khz), and locks 10-bit VCO cap D:0x0945
 * (fast incremental nudge when staying on the same N_div, else binary search).
 */
static int fm_tune_freq_mode(int fd, uint32_t freq_khz, int if_offset_khz,
			     bool force_direct, uint16_t ddc_mode,
			     uint16_t *out_ndiv, uint16_t *out_cap)
{
	if (freq_khz < MIN_FREQ_KHZ)
		freq_khz = MIN_FREQ_KHZ;
	if (freq_khz > MAX_FREQ_KHZ)
		freq_khz = MAX_FREQ_KHZ;
	freq_khz = ((freq_khz + 25) / 50) * 50;

	if (!force_direct && freq_khz >= 87500 && freq_khz <= 108000) {
		wr_reg(fd, REG_DDC_SHADOW, 0xac63);
		wr_reg(fd, REG_DDC_CTRL, 0xac63);
		uint16_t ch = (uint16_t)((freq_khz - 87500) / 50);
		int e = fm_cmd(fd, CMD_FMR_SP_TUNE_SET_CHANNEL, 1, &ch,
			       NULL, NULL, IRPT_OP_SUCCEEDED, 1000);
		if (ddc_mode != 0xac63) {
			wr_reg(fd, REG_DDC_SHADOW, ddc_mode);
			wr_reg(fd, REG_DDC_CTRL, ddc_mode);
		}
		if (e == 0) {
			uint16_t nd = 0, cp = 0;
			rd_reg(fd, REG_PLL_NDIV, &nd);
			rd_reg(fd, REG_VCO_CAP, &cp);
			g_last_ndiv = nd;
			g_last_cap = cp;
			if (out_ndiv)
				*out_ndiv = nd;
			if (out_cap)
				*out_cap = cp;
		}
		return e;
	}

	int32_t lo_khz = (int32_t)freq_khz + if_offset_khz;
	if (lo_khz > 204750)
		lo_khz = 204750;
	if (lo_khz < 57450)
		lo_khz = 57450;

	/* Prefer staying on g_last_ndiv if VCO stays comfortably in 638..815 MHz */
	uint16_t best_n = 0;
	if (g_last_ndiv >= 4 && g_last_ndiv <= 11) {
		int32_t v = (int32_t)g_last_ndiv * lo_khz;
		if (v >= 638000 && v <= 815000)
			best_n = g_last_ndiv;
	}
	if (!best_n) {
		int32_t best_err = 1000000;
		for (uint16_t n = 4; n <= 11; n++) {
			int32_t vco = (int32_t)n * lo_khz;
			if (vco < 632000 || vco > 821000)
				continue;
			int32_t err = abs(vco - 725000);
			if (err < best_err) {
				best_err = err;
				best_n = n;
			}
		}
	}
	if (!best_n)
		best_n = 7;

	bool ndiv_changed = (best_n != g_last_ndiv);
	uint16_t lna = select_lna_band(freq_khz);
	if (ndiv_changed) {
		wr_reg(fd, REG_PLL_NDIV, best_n);
		wr_reg(fd, REG_NDIV_SHADOW, best_n);
		g_last_ndiv = best_n;
	}
	wr_reg(fd, REG_LNA_BAND, lna);
	wr_reg(fd, REG_LNA_SHADOW, lna);
	wr_reg(fd, REG_PLL_LO, (uint16_t)(lo_khz / 50));

	int locked_cap = -1;
	if (!ndiv_changed) {
		usleep(1200);
		uint16_t st = 0;
		if (rd_reg(fd, REG_PLL_STATUS, &st) == 0 && st == 0x0001) {
			locked_cap = g_last_cap;
		} else {
			int c = g_last_cap;
			for (int k = 0; k < 4; k++) {
				if (st & 0x0004)
					c -= 3;
				else if (st & 0x0008)
					c += 3;
				else
					break;
				if (c < 0)
					c = 0;
				if (c > 1023)
					c = 1023;
				wr_reg(fd, REG_VCO_CAP, (uint16_t)c);
				wr_reg(fd, REG_VCO_SHADOW, (uint16_t)c);
				usleep(1200);
				if (rd_reg(fd, REG_PLL_STATUS, &st) == 0 && st == 0x0001) {
					locked_cap = c;
					break;
				}
			}
		}
	}

	/* Binary search 10-bit VCO cap bank D:0x0945 (0=high VCO, 1023=low VCO) */
	if (locked_cap < 0) {
		int lo = 0, hi = 1023;
		for (int iter = 0; iter < 12 && lo <= hi; iter++) {
			int mid = (lo + hi) / 2;
			wr_reg(fd, REG_VCO_CAP, (uint16_t)mid);
			wr_reg(fd, REG_VCO_SHADOW, (uint16_t)mid);
			usleep(1500);
			uint16_t st = 0;
			if (rd_reg(fd, REG_PLL_STATUS, &st) < 0)
				return -EIO;
			if (st == 0x0001) {
				locked_cap = mid;
				break;
			} else if (st & 0x0004) {
				hi = mid - 1;
			} else if (st & 0x0008) {
				lo = mid + 1;
			} else {
				hi = mid - 1;
			}
		}
	}

	if (locked_cap >= 0)
		g_last_cap = locked_cap;

	wr_reg(fd, REG_DDC_SHADOW, ddc_mode);
	wr_reg(fd, REG_DDC_CTRL, ddc_mode);
	if (out_ndiv)
		*out_ndiv = best_n;
	if (out_cap)
		*out_cap = (uint16_t)(locked_cap >= 0 ? locked_cap : 0xffff);
	return locked_cap >= 0 ? 0 : -EAGAIN;
}

static int fm_tune_freq(int fd, uint32_t freq_khz, int if_offset_khz,
			bool force_direct, uint16_t *out_ndiv, uint16_t *out_cap)
{
	return fm_tune_freq_mode(fd, freq_khz, if_offset_khz, force_direct,
				 0xac60, out_ndiv, out_cap);
}

/* --- Raw ALSA control & PCM helpers (no libasound dependency) --- */
static int ctl_set(int cfd, const char *name, const char *eval, long ival, bool is_enum)
{
	struct snd_ctl_elem_list list = { 0 };
	if (ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0)
		return -errno;
	struct snd_ctl_elem_id *pids = calloc(list.count, sizeof(*pids));
	if (!pids)
		return -ENOMEM;
	list.space = list.count;
	list.pids = pids;
	if (ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0) {
		free(pids);
		return -errno;
	}
	int rc = -ENOENT;
	for (unsigned i = 0; i < list.used; i++) {
		if (strcmp((const char *)pids[i].name, name) != 0)
			continue;
		struct snd_ctl_elem_info info = { 0 };
		info.id = pids[i];
		if (ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0)
			break;
		struct snd_ctl_elem_value val = { 0 };
		val.id = pids[i];
		if (is_enum) {
			int found = -1;
			for (unsigned e = 0; e < info.value.enumerated.items; e++) {
				info.value.enumerated.item = e;
				if (ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) == 0 &&
				    strcmp(info.value.enumerated.name, eval) == 0) {
					found = (int)e;
					break;
				}
			}
			if (found < 0) {
				rc = -EINVAL;
				break;
			}
			for (unsigned c = 0; c < info.count; c++)
				val.value.enumerated.item[c] = (unsigned)found;
		} else {
			for (unsigned c = 0; c < info.count; c++)
				val.value.integer.value[c] = ival;
		}
		rc = ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val) < 0 ? -errno : 0;
		break;
	}
	free(pids);
	return rc;
}

static void mask_set(struct snd_mask *m, unsigned bit)
{
	m->bits[bit / 32] |= 1u << (bit % 32);
}

static void iv_set(struct snd_interval *iv, unsigned val)
{
	iv->min = iv->max = val;
	iv->integer = 1;
}

static int pcm_open_capture(const char *dev, unsigned ch, unsigned rate,
			    unsigned period_frames, unsigned periods)
{
	int pfd = open(dev, O_RDWR);
	if (pfd < 0)
		return -errno;
	struct snd_pcm_hw_params hp;
	memset(&hp, 0, sizeof(hp));
	for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_MASK - SNDRV_PCM_HW_PARAM_FIRST_MASK; i++)
		memset(hp.masks[i].bits, 0xff, sizeof(hp.masks[i].bits));
	for (int i = 0; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i++) {
		hp.intervals[i].min = 0;
		hp.intervals[i].max = ~0u;
	}
	hp.rmask = ~0u;
	memset(hp.masks[SNDRV_PCM_HW_PARAM_ACCESS - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits, 0, 32);
	mask_set(&hp.masks[SNDRV_PCM_HW_PARAM_ACCESS - SNDRV_PCM_HW_PARAM_FIRST_MASK],
		 SNDRV_PCM_ACCESS_RW_INTERLEAVED);
	memset(hp.masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits, 0, 32);
	mask_set(&hp.masks[SNDRV_PCM_HW_PARAM_FORMAT - SNDRV_PCM_HW_PARAM_FIRST_MASK],
		 SNDRV_PCM_FORMAT_S16_LE);
	iv_set(&hp.intervals[SNDRV_PCM_HW_PARAM_CHANNELS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], ch);
	iv_set(&hp.intervals[SNDRV_PCM_HW_PARAM_RATE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL], rate);
	iv_set(&hp.intervals[SNDRV_PCM_HW_PARAM_PERIOD_SIZE - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL],
	       period_frames);
	iv_set(&hp.intervals[SNDRV_PCM_HW_PARAM_PERIODS - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL],
	       periods);
	if (ioctl(pfd, SNDRV_PCM_IOCTL_HW_PARAMS, &hp) < 0) {
		int e = -errno;
		close(pfd);
		return e;
	}
	struct snd_pcm_sw_params sp = { 0 };
	sp.period_step = 1;
	sp.avail_min = period_frames;
	sp.start_threshold = 1;
	sp.stop_threshold = period_frames * periods;
	sp.boundary = period_frames * periods;
	if (ioctl(pfd, SNDRV_PCM_IOCTL_SW_PARAMS, &sp) < 0 ||
	    ioctl(pfd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
		int e = -errno;
		close(pfd);
		return e;
	}
	return pfd;
}

static int pcm_read_frames(int pfd, int16_t *buf, unsigned frames)
{
	struct snd_xferi x = { .buf = buf, .frames = frames };
	int r = ioctl(pfd, SNDRV_PCM_IOCTL_READI_FRAMES, &x);
	if (r < 0 && errno == EPIPE) {
		ioctl(pfd, SNDRV_PCM_IOCTL_PREPARE);
		x.buf = buf;
		x.frames = frames;
		r = ioctl(pfd, SNDRV_PCM_IOCTL_READI_FRAMES, &x);
	}
	return r < 0 ? -errno : (int)x.result;
}

static void ab8500_routing_enable(int cfd, bool stereo)
{
	ctl_set(cfd, "Digital Interface DA 7 From Slot Map", "SLOT24", 0, true);
	ctl_set(cfd, "Digital Interface AD 1 Loopback Switch", NULL, 1, false);
	ctl_set(cfd, "Digital Interface AD To Slot 0 Map", "AD_OUT1", 0, true);

	if (stereo) {
		ctl_set(cfd, "Digital Interface DA 8 From Slot Map", "SLOT25", 0, true);
		ctl_set(cfd, "Digital Interface AD 2 Loopback Switch", NULL, 1, false);
		ctl_set(cfd, "Digital Interface AD To Slot 1 Map", "AD_OUT2", 0, true);
	}

	/* Silent DAPM clock enablers for IF1 + AD_OUT1/AD_OUT2 */
	ctl_set(cfd, "Headset Source", "Audio Path", 0, true);
	ctl_set(cfd, "Headset Master Volume", NULL, 0, false);
	ctl_set(cfd, "Headset Volume", NULL, 0, false);
	ctl_set(cfd, "Headset Left", NULL, 1, false);
	ctl_set(cfd, "Headset Right", NULL, 1, false);
	ctl_set(cfd, "IF1 Headset Playback Switch", NULL, 1, false);

	ctl_set(cfd, "LineIn Left", NULL, 1, false);
	ctl_set(cfd, "AD1 Source Select", "LineIn Left", 0, true);
	if (stereo) {
		ctl_set(cfd, "LineIn Right", NULL, 1, false);
		ctl_set(cfd, "Mic 2 or LINR Select", "LineIn Right", 0, true);
		ctl_set(cfd, "AD2 Source Select", "LineIn Right", 0, true);
	}
}

static void ab8500_routing_disable(int cfd)
{
	ctl_set(cfd, "Digital Interface AD 1 Loopback Switch", NULL, 0, false);
	ctl_set(cfd, "Digital Interface AD 2 Loopback Switch", NULL, 0, false);
	ctl_set(cfd, "IF1 Headset Playback Switch", NULL, 0, false);
	ctl_set(cfd, "Headset Left", NULL, 0, false);
	ctl_set(cfd, "Headset Right", NULL, 0, false);
	ctl_set(cfd, "LineIn Left", NULL, 0, false);
	ctl_set(cfd, "LineIn Right", NULL, 0, false);
}

static uint32_t parse_freq_khz(const char *s)
{
	char *end = NULL;
	double v = strtod(s, &end);
	if (!end || *end == '\0') {
		/* Heuristic: <= 300 => MHz, <= 300000 => kHz, else Hz */
		if (v <= 300.0)
			return (uint32_t)llround(v * 1000.0);
		if (v <= 300000.0)
			return (uint32_t)llround(v);
		return (uint32_t)llround(v / 1000.0);
	}
	if (*end == 'M' || *end == 'm')
		return (uint32_t)llround(v * 1000.0);
	if (*end == 'K' || *end == 'k')
		return (uint32_t)llround(v);
	return (uint32_t)llround(v / 1000.0);
}

static void pcm_drain(int pfd, int16_t *tmp, unsigned periods)
{
	for (unsigned i = 0; i < periods; i++)
		pcm_read_frames(pfd, tmp, 256);
}

/*
 * Because AB8500 drives IF0 TDM clocks continuously, MSP3 RX can occasionally
 * latch onto Slot 1 before Slot 0 on stream start, swapping ch0/ch1.
 * Probe with (+500, -500) via D:0x07f1/0x07f2 once after starting the PCM
 * stream and return whether to swap REG_EXT_PTR_I/Q so ch0 is always I.
 */
static bool align_iq_channels(int fm_fd, int pfd, unsigned ch)
{
	if (ch < 2)
		return false;
	wr_reg(fm_fd, REG_EXT_PTR_I, REG_SCRATCH_I);
	wr_reg(fm_fd, REG_EXT_PTR_Q, REG_SCRATCH_Q);
	wr_reg(fm_fd, REG_SCRATCH_I, (uint16_t)500);
	wr_reg(fm_fd, REG_SCRATCH_Q, (uint16_t)(int16_t)(-500));
	int16_t buf[512];
	pcm_drain(pfd, buf, 4); /* ~21 ms settle */
	pcm_read_frames(pfd, buf, 256);
	int16_t c0 = buf[128 * ch + 0];
	int16_t c1 = buf[128 * ch + 1];
	bool swapped = (c0 < 0 && c1 > 0);
	if (swapped)
		fprintf(stderr, "cg2900-sdr: MSP3 TDM started on Slot 1 (%+d, %+d) -> hardware-swapping I/Q pointers\n",
			c0, c1);
	return swapped;
}

static int run_selftest(int fm_fd, int pfd, unsigned ch, int shift, bool swapped)
{
	uint16_t ptr_i = swapped ? REG_EXT_PTR_Q : REG_EXT_PTR_I;
	uint16_t ptr_q = swapped ? REG_EXT_PTR_I : REG_EXT_PTR_Q;
	fprintf(stderr, "=== Stereo Digital Loopback Self-Test (ch=%u, shift=%d, swapped=%d => expected %.3fx) ===\n",
		ch, shift, swapped ? 1 : 0, (1 << shift) * 0.8841);
	wr_reg(fm_fd, ptr_i, REG_SCRATCH_I);
	wr_reg(fm_fd, ptr_q, REG_SCRATCH_Q);

	const int16_t test_i[5] = { 0, 50, 100, 500, -250 };
	const int16_t test_q[5] = { 0, -75, 200, -400, 300 };
	int16_t buf[512];
	int ok = 1;

	for (int t = 0; t < 5; t++) {
		wr_reg(fm_fd, REG_SCRATCH_I, (uint16_t)test_i[t]);
		wr_reg(fm_fd, REG_SCRATCH_Q, (uint16_t)test_q[t]);
		pcm_drain(pfd, buf, 3); /* ~16 ms continuous read, no DROP/PREPARE */
		pcm_read_frames(pfd, buf, 256);
		int16_t out_i = buf[128 * ch + 0];
		int16_t out_q = (ch >= 2) ? buf[128 * ch + 1] : 0;
		double exp_g = (1 << shift) * 0.8841;
		int exp_i = (int)llround(test_i[t] * exp_g);
		int exp_q = (int)llround(test_q[t] * exp_g);
		if (abs(out_i - exp_i) > 15 || (ch >= 2 && abs(out_q - exp_q) > 15))
			ok = 0;
		fprintf(stderr, "  I: %+5d -> %+6d (exp %+6d) | Q: %+5d -> %+6d (exp %+6d)\n",
			test_i[t], out_i, exp_i, test_q[t], out_q, exp_q);
	}

	wr_reg(fm_fd, ptr_i, REG_DDC_FIR_I);
	wr_reg(fm_fd, ptr_q, REG_DDC_FIR_Q);
	fprintf(stderr, "Self-test: %s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}

static void run_spectrum(int pfd, unsigned ch, uint32_t freq_khz)
{
	int16_t skip[512], buf[2048];
	pcm_drain(pfd, skip, 6); /* ~32 ms continuous settle */
	for (unsigned off = 0; off < 1024; off += 256)
		pcm_read_frames(pfd, buf + off * ch, 256);

	double sum_i = 0, sum_q = 0, sq_i = 0, sq_q = 0, dot_iq = 0;
	for (int n = 0; n < 1024; n++) {
		double vi = buf[n * ch];
		double vq = (ch >= 2) ? buf[n * ch + 1] : 0.0;
		sum_i += vi;
		sum_q += vq;
		sq_i += vi * vi;
		sq_q += vq * vq;
		dot_iq += vi * vq;
	}
	double mi = sum_i / 1024.0, mq = sum_q / 1024.0;
	double ri = sqrt(sq_i / 1024.0), rq = sqrt(sq_q / 1024.0);
	double corr = (ri > 1e-3 && rq > 1e-3) ? ((dot_iq / 1024.0 - mi * mq) / (ri * rq)) : 0.0;
	fprintf(stderr, "Complex capture @ %.2f MHz (ch=%u): I_rms=%.1f (mean=%+.1f) Q_rms=%.1f (mean=%+.1f) corr(I,Q)=%+.3f\n",
		freq_khz / 1000.0, ch, ri, mi, rq, mq, corr);

	/* 256-pt complex DFT averaged over 4 blocks (-24 kHz .. +24 kHz) */
	double pwr[256] = { 0 };
	for (int blk = 0; blk < 4; blk++) {
		const int16_t *b = buf + blk * 256 * ch;
		for (int k = 0; k < 256; k++) {
			int kf = k - 128; /* -128..+127 */
			double re = 0, im = 0;
			double w0 = 2.0 * M_PI * kf / 256.0;
			for (int n = 0; n < 256; n++) {
				double win = 0.5 - 0.5 * cos(2.0 * M_PI * n / 255.0);
				double xi = (b[n * ch] - mi) * win;
				double xq = ((ch >= 2) ? (b[n * ch + 1] - mq) : 0.0) * win;
				double c = cos(w0 * n), s = sin(w0 * n);
				/* (xi + j*xq) * (c - j*s) */
				re += xi * c + xq * s;
				im += xq * c - xi * s;
			}
			pwr[k] += (re * re + im * im) / (256.0 * 256.0 * 4.0);
		}
	}

	/* Print 16-bin coarse complex spectrum (-24..+24 kHz, 3 kHz/bin) */
	fprintf(stderr, "Complex spectrum (-24..+24 kHz, 3 kHz/bin, dBFS):\n");
	for (int b = 0; b < 16; b++) {
		double s = 0;
		for (int j = 0; j < 16; j++)
			s += pwr[b * 16 + j];
		double db = 10.0 * log10(fmax(s / (32768.0 * 32768.0), 1e-12));
		int bars = (int)((db + 90.0) * 0.5);
		if (bars < 0) bars = 0;
		if (bars > 40) bars = 40;
		fprintf(stderr, "  %+5.1f..%+5.1f kHz | %6.1f dBFS | ",
			-24.0 + b * 3.0, -21.0 + b * 3.0, db);
		for (int i = 0; i < bars; i++)
			fputc('#', stderr);
		fputc('\n', stderr);
	}
}

static int write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;
	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static void convert_and_emit(int out_fd, const int16_t *pcm, unsigned frames,
			     unsigned ch, const char *fmt, int sw_scale)
{
	if (strcmp(fmt, "cs16") == 0) {
		if (ch == 2 && sw_scale == 1) {
			write_all(out_fd, pcm, frames * 4);
		} else {
			int16_t out[1024];
			for (unsigned i = 0; i < frames; i++) {
				int vi = pcm[i * ch] * sw_scale;
				int vq = (ch >= 2 ? pcm[i * ch + 1] : 0) * sw_scale;
				if (vi > 32767) vi = 32767; else if (vi < -32768) vi = -32768;
				if (vq > 32767) vq = 32767; else if (vq < -32768) vq = -32768;
				out[2 * i] = (int16_t)vi;
				out[2 * i + 1] = (int16_t)vq;
			}
			write_all(out_fd, out, frames * 4);
		}
	} else if (strcmp(fmt, "cf32") == 0) {
		float out[1024];
		float inv = (float)sw_scale / 32768.0f;
		for (unsigned i = 0; i < frames; i++) {
			out[2 * i] = pcm[i * ch] * inv;
			out[2 * i + 1] = (ch >= 2 ? pcm[i * ch + 1] : 0) * inv;
		}
		write_all(out_fd, out, frames * 8);
	} else { /* cu8 */
		uint8_t out[1024];
		for (unsigned i = 0; i < frames; i++) {
			int vi = ((pcm[i * ch] * sw_scale) >> 8) + 128;
			int vq = (((ch >= 2 ? pcm[i * ch + 1] : 0) * sw_scale) >> 8) + 128;
			if (vi < 0) vi = 0; else if (vi > 255) vi = 255;
			if (vq < 0) vq = 0; else if (vq > 255) vq = 255;
			out[2 * i] = (uint8_t)vi;
			out[2 * i + 1] = (uint8_t)vq;
		}
		write_all(out_fd, out, frames * 2);
	}
}

static int run_rtl_tcp(int fm_fd, int pfd, unsigned ch, int if_offset_khz,
		       const char *bind_ip, int port, bool force_direct)
{
	int srv = socket(AF_INET, SOCK_STREAM, 0);
	if (srv < 0)
		return -errno;
	int one = 1;
	setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa = { 0 };
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	inet_pton(AF_INET, bind_ip, &sa.sin_addr);
	if (bind(srv, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(srv, 1) < 0) {
		int e = -errno;
		close(srv);
		return e;
	}
	fprintf(stderr, "rtl_tcp listening on %s:%d (48 kS/s cu8, range 57.45..204.55 MHz)\n",
		bind_ip, port);

	while (!g_stop) {
		struct pollfd apfd = { .fd = srv, .events = POLLIN };
		if (poll(&apfd, 1, 500) <= 0)
			continue;
		int cli = accept(srv, NULL, NULL);
		if (cli < 0)
			continue;
		setsockopt(cli, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		fprintf(stderr, "rtl_tcp client connected\n");

		/* 12-byte RTL0 header: "RTL0", tuner=5 (R820T), gain_count=8 */
		uint8_t hdr[12] = { 'R', 'T', 'L', '0', 0, 0, 0, 5, 0, 0, 0, 8 };
		if (write_all(cli, hdr, 12) < 0) {
			close(cli);
			continue;
		}

		int sw_scale = 1;
		int16_t pcm[1024];
		pcm_drain(pfd, pcm, 2);

		while (!g_stop) {
			/* Handle any pending 5-byte rtl_tcp control commands */
			struct pollfd cpfd = { .fd = cli, .events = POLLIN };
			while (poll(&cpfd, 1, 0) > 0) {
				uint8_t cmd[5];
				ssize_t n = recv(cli, cmd, 5, MSG_WAITALL);
				if (n <= 0)
					goto client_done;
				uint32_t param = ((uint32_t)cmd[1] << 24) |
						 ((uint32_t)cmd[2] << 16) |
						 ((uint32_t)cmd[3] << 8) | cmd[4];
				if (cmd[0] == 0x01) { /* SET_FREQ (Hz) */
					uint32_t fkhz = (param + 500) / 1000;
					uint16_t nd = 0, cap = 0;
					int r = fm_tune_freq(fm_fd, fkhz, if_offset_khz,
							     force_direct, &nd, &cap);
					fprintf(stderr, "rtl_tcp SET_FREQ %.3f MHz -> %s (N=%u cap=%u)\n",
						fkhz / 1000.0, r == 0 ? "LOCK" : "ERR", nd, cap);
				} else if (cmd[0] == 0x04) { /* SET_GAIN (tenths of dB) */
					int idx = (int)(param / 60);
					if (idx < 0) idx = 0;
					if (idx > 4) idx = 4;
					sw_scale = 1 << idx;
					fprintf(stderr, "rtl_tcp SET_GAIN %.1f dB -> sw_scale=%dx\n",
						param / 10.0, sw_scale);
				}
			}

			int r = pcm_read_frames(pfd, pcm, 256);
			if (r < 0)
				break;
			convert_and_emit(cli, pcm, 256, ch, "cu8", sw_scale);
		}
client_done:
		fprintf(stderr, "rtl_tcp client disconnected\n");
		close(cli);
	}

	close(srv);
	return 0;
}

static uint16_t fm_get_rssi(int fd)
{
	uint16_t np = 0, r = 0;
	fm_cmd(fd, CMD_FMR_RP_GET_RSSI, 0, NULL, &np, &r, 0, 0);
	return r;
}

/*
 * Multi-pass wideband RSSI burst hunter across [start_khz .. stop_khz].
 * Pass 1 learns per-frequency baseline; passes 2..loops report any transient
 * burst whose RSSI jumps by >= delta_thr above baseline, plus peak-hold summary.
 */
static int run_sweep(int fm_fd, uint32_t start_khz, uint32_t stop_khz,
		     uint32_t step_khz, int loops, int delta_thr, int if_off)
{
	if (step_khz < 50)
		step_khz = 50;
	if (stop_khz < start_khz)
		stop_khz = start_khz;
	size_t n = (size_t)((stop_khz - start_khz) / step_khz) + 1;
	if (n > 4096)
		n = 4096;

	uint16_t *base = calloc(n, sizeof(uint16_t));
	uint16_t *peak = calloc(n, sizeof(uint16_t));
	uint32_t *hits = calloc(n, sizeof(uint32_t));
	if (!base || !peak || !hits) {
		free(base);
		free(peak);
		free(hits);
		return -ENOMEM;
	}

	wr_reg(fm_fd, REG_DDC_SHADOW, 0xac63);
	wr_reg(fm_fd, REG_DDC_CTRL, 0xac63);

	struct timespec t0;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	fprintf(stderr, "=== Burst Hunter Sweep: %.2f .. %.2f MHz (step %u kHz, %zu ch, %d pass%s, delta>=%d) ===\n",
		start_khz / 1000.0, (start_khz + (n - 1) * step_khz) / 1000.0,
		step_khz, n, loops, loops == 1 ? "" : "es", delta_thr);

	int total_bursts = 0;
	for (int pass = 0; pass < loops && !g_stop; pass++) {
		for (size_t i = 0; i < n && !g_stop; i++) {
			uint32_t f = start_khz + (uint32_t)i * step_khz;
			if (fm_tune_freq_mode(fm_fd, f, if_off, true, 0xac63, NULL, NULL) < 0)
				continue;
			usleep(3500);
			uint16_t r = fm_get_rssi(fm_fd);
			if (pass == 0) {
				base[i] = r;
				peak[i] = r;
			} else {
				if (r > peak[i])
					peak[i] = r;
				int delta = (int)r - (int)base[i];
				if (delta >= delta_thr) {
					struct timespec now;
					clock_gettime(CLOCK_MONOTONIC, &now);
					double dt = (now.tv_sec - t0.tv_sec) +
						    (now.tv_nsec - t0.tv_nsec) * 1e-9;
					hits[i]++;
					total_bursts++;
					printf("  [%6.1fs] BURST %7.2f MHz : RSSI=%3u (base=%3u, delta=%+4d, hits=%u)\n",
					       dt, f / 1000.0, r, base[i], delta, hits[i]);
				} else if (r < base[i]) {
					/* Slowly track baseline downward if pass 1 caught a burst */
					base[i] = (uint16_t)((base[i] * 3 + r) / 4);
				}
			}
		}
		if (pass == 0) {
			uint64_t sum = 0;
			uint16_t mn = 65535, mx = 0;
			for (size_t i = 0; i < n; i++) {
				sum += base[i];
				if (base[i] < mn) mn = base[i];
				if (base[i] > mx) mx = base[i];
			}
			fprintf(stderr, "  Baseline pass done: avg=%u min=%u max=%u\n",
				(unsigned)(sum / n), mn, mx);
		}
	}

	/* Print summary: all burst channels + top steady peaks above band avg + 20 */
	uint64_t sum = 0;
	for (size_t i = 0; i < n; i++)
		sum += base[i];
	uint16_t avg = (uint16_t)(sum / n);
	printf("\n--- Summary (%d bursts detected, band baseline avg=%u) ---\n", total_bursts, avg);
	int printed = 0;
	for (size_t i = 0; i < n; i++) {
		bool is_burst = hits[i] > 0;
		bool is_steady = (base[i] >= avg + 25) &&
				 (i == 0 || base[i] >= base[i - 1]) &&
				 (i + 1 == n || base[i] > base[i + 1]);
		if (is_burst || is_steady) {
			uint32_t f = start_khz + (uint32_t)i * step_khz;
			printf("  %7.2f MHz | base=%3u peak=%3u delta=%+4d hits=%2u %s\n",
			       f / 1000.0, base[i], peak[i], (int)peak[i] - (int)base[i],
			       hits[i], is_burst ? "[BURST]" : "[STEADY]");
			if (++printed >= 30)
				break;
		}
	}
	if (printed == 0)
		printf("  (quiet band; no steady peaks >= %u or bursts >= +%d)\n", avg + 25, delta_thr);

	free(base);
	free(peak);
	free(hits);
	return 0;
}

/*
 * Single-frequency real-time stereo (I, Q) squelch/waterfall monitor & recorder.
 * Computes 2048-frame (~42.7 ms) blocks of complex power, AM modulation depth,
 * NBFM deviation, and peak offset frequency (Hz). Saves triggered bursts to out_path.
 */
static int run_hunt(int pfd, unsigned ch, uint32_t freq_khz, double seconds,
		    double squelch_db, const char *out_path)
{
	int out_fd = -1;
	if (out_path && out_path[0]) {
		out_fd = open(out_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
		if (out_fd < 0)
			perror("open --out");
	}

	int16_t pcm[4096]; /* 2048 stereo frames = 42.67 ms */
	pcm_drain(pfd, pcm, 6);

	double floor_db = -99.0;
	int blocks = (seconds > 0.0) ? (int)ceil(seconds * SAMPLE_RATE / 2048.0) : 0;
	int bursts = 0;
	uint64_t saved_frames = 0;

	fprintf(stderr, "=== Live I/Q Hunt @ %.3f MHz (ch=%u, squelch=+%.1f dB, dur=%.1fs%s%s) ===\n",
		freq_khz / 1000.0, ch, squelch_db, seconds,
		out_fd >= 0 ? ", rec=" : "", out_fd >= 0 ? out_path : "");

	for (int b = 0; !g_stop && (blocks == 0 || b < blocks); b++) {
		for (unsigned off = 0; off < 2048; off += 256) {
			if (pcm_read_frames(pfd, pcm + off * ch, 256) < 0)
				goto done;
		}
		double sum_i = 0, sum_q = 0, pwr = 0, env_sum = 0, env_sq = 0, fm_sq = 0;
		for (int n = 0; n < 2048; n++) {
			sum_i += pcm[n * ch];
			sum_q += (ch >= 2) ? pcm[n * ch + 1] : 0.0;
		}
		double mi = sum_i / 2048.0, mq = sum_q / 2048.0;
		double pi = 0, pq = 0;
		for (int n = 0; n < 2048; n++) {
			double vi = pcm[n * ch] - mi;
			double vq = (ch >= 2 ? pcm[n * ch + 1] : 0.0) - mq;
			double e2 = vi * vi + vq * vq;
			pwr += e2;
			double e = sqrt(e2);
			env_sum += e;
			env_sq += e2;
			if (n > 0) {
				double re = vi * pi + vq * pq;
				double im = vq * pi - vi * pq;
				double f = atan2(im, re) * (SAMPLE_RATE / (2.0 * M_PI));
				fm_sq += f * f;
			}
			pi = vi;
			pq = vq;
		}
		double db = 10.0 * log10(fmax(pwr / (2048.0 * 32768.0 * 32768.0), 1e-12));
		if (b < 8) {
			floor_db = (b == 0) ? db : (floor_db * 0.7 + db * 0.3);
			continue;
		}
		if (db < floor_db)
			floor_db = floor_db * 0.9 + db * 0.1;

		if (db >= floor_db + squelch_db) {
			double env_mean = env_sum / 2048.0;
			double env_var = fmax(env_sq / 2048.0 - env_mean * env_mean, 0.0);
			double am_idx = (env_mean > 1.0) ? sqrt(env_var) / env_mean : 0.0;
			double fm_rms = sqrt(fm_sq / 2047.0);
			/* Quick 128-pt complex DFT to locate peak frequency offset in -24..+24 kHz */
			int best_k = 0;
			double best_p = 0;
			for (int k = -64; k < 64; k++) {
				double re = 0, im = 0, w = 2.0 * M_PI * k / 128.0;
				for (int n = 0; n < 128; n++) {
					double xi = pcm[n * ch] - mi;
					double xq = (ch >= 2 ? pcm[n * ch + 1] : 0.0) - mq;
					double c = cos(w * n), s = sin(w * n);
					re += xi * c + xq * s;
					im += xq * c - xi * s;
				}
				double pk = re * re + im * im;
				if (pk > best_p) {
					best_p = pk;
					best_k = k;
				}
			}
			double peak_hz = best_k * (SAMPLE_RATE / 128.0);
			bursts++;
			printf("  [%5.2fs] TRIGGER %+5.1f dB (%.1f vs floor %.1f dBFS) | peak=%+6.0f Hz | AM_idx=%.2f FM_rms=%.0f Hz\n",
			       b * (2048.0 / SAMPLE_RATE), db - floor_db, db, floor_db,
			       peak_hz, am_idx, fm_rms);
			if (out_fd >= 0) {
				convert_and_emit(out_fd, pcm, 2048, ch, "cs16", 1);
				saved_frames += 2048;
			}
		}
	}
done:
	fprintf(stderr, "Hunt finished: floor=%.1f dBFS, triggered_blocks=%d, saved_frames=%llu\n",
		floor_db, bursts, (unsigned long long)saved_frames);
	if (out_fd >= 0)
		close(out_fd);
	return 0;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [options]\n"
		"  -f, --freq <freq>      Center/start freq, e.g. 91.7M, 118M, 144.8M (default 91.7M)\n"
		"  -e, --end <freq>       End freq for sweep mode (default freq + 10M)\n"
		"  -S, --step <kHz>       Step size in kHz for sweep mode (default 100)\n"
		"  -l, --loops <N>        Number of passes for sweep burst-hunter (default 5)\n"
		"  -t, --delta <RSSI>     Burst delta threshold for sweep mode (default 25)\n"
		"  -q, --squelch <dB>     Trigger threshold above floor for hunt mode (default 4.0)\n"
		"  -o, --out <file>       Output cs16 file for hunt burst recording\n"
		"  -m, --mode <mode>      iq | rtl_tcp | spectrum | sweep | hunt | selftest (default iq)\n"
		"  -F, --format <fmt>     cs16 | cf32 | cu8 for iq mode (default cs16)\n"
		"  -s, --shift <0..7>     Cobra DSP hardware ash gain shift (default 5 = 32x)\n"
		"  -a, --antenna <0|1>    0=embedded, 1=headset wire (default 1)\n"
		"  -n, --seconds <sec>    Capture duration in seconds for iq/hunt mode (0=infinite)\n"
		"  -p, --port <port>      TCP port for rtl_tcp mode (default 1234)\n"
		"  -b, --bind <ip>        Bind address for rtl_tcp mode (default 0.0.0.0)\n"
		"  -D, --direct-pll       Force direct VCO/N_div tuning even in 87.5-108 MHz\n"
		"  --fw-dir <dir>         Firmware directory (default /system/etc/firmware)\n"
		"  --pcm <dev>            ALSA capture device (default /dev/snd/pcmC0D1c)\n",
		prog);
}

int main(int argc, char **argv)
{
	const char *mode = "iq";
	const char *fmt = "cs16";
	const char *fw_dir = NULL;
	const char *pcm_dev = "/dev/snd/pcmC0D1c";
	const char *bind_ip = "0.0.0.0";
	const char *out_path = NULL;
	uint32_t freq_khz = 91700;
	uint32_t end_khz = 0;
	uint32_t step_khz = 100;
	int loops = 5;
	int delta_thr = 25;
	double squelch_db = 4.0;
	int shift = 5;
	int antenna = 1;
	int port = 1234;
	double seconds = 0.0;
	bool force_direct = false;

	for (int i = 1; i < argc; i++) {
		if ((strcmp(argv[i], "-f") == 0 || strcmp(argv[i], "--freq") == 0) && i + 1 < argc)
			freq_khz = parse_freq_khz(argv[++i]);
		else if ((strcmp(argv[i], "-e") == 0 || strcmp(argv[i], "--end") == 0) && i + 1 < argc)
			end_khz = parse_freq_khz(argv[++i]);
		else if ((strcmp(argv[i], "-S") == 0 || strcmp(argv[i], "--step") == 0) && i + 1 < argc)
			step_khz = (uint32_t)atoi(argv[++i]);
		else if ((strcmp(argv[i], "-l") == 0 || strcmp(argv[i], "--loops") == 0) && i + 1 < argc)
			loops = atoi(argv[++i]);
		else if ((strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "--delta") == 0) && i + 1 < argc)
			delta_thr = atoi(argv[++i]);
		else if ((strcmp(argv[i], "-q") == 0 || strcmp(argv[i], "--squelch") == 0) && i + 1 < argc)
			squelch_db = atof(argv[++i]);
		else if ((strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--out") == 0) && i + 1 < argc)
			out_path = argv[++i];
		else if ((strcmp(argv[i], "-m") == 0 || strcmp(argv[i], "--mode") == 0) && i + 1 < argc)
			mode = argv[++i];
		else if ((strcmp(argv[i], "-F") == 0 || strcmp(argv[i], "--format") == 0) && i + 1 < argc)
			fmt = argv[++i];
		else if ((strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "--shift") == 0) && i + 1 < argc)
			shift = atoi(argv[++i]);
		else if ((strcmp(argv[i], "-a") == 0 || strcmp(argv[i], "--antenna") == 0) && i + 1 < argc)
			antenna = atoi(argv[++i]);
		else if ((strcmp(argv[i], "-n") == 0 || strcmp(argv[i], "--seconds") == 0) && i + 1 < argc)
			seconds = atof(argv[++i]);
		else if ((strcmp(argv[i], "-p") == 0 || strcmp(argv[i], "--port") == 0) && i + 1 < argc)
			port = atoi(argv[++i]);
		else if ((strcmp(argv[i], "-b") == 0 || strcmp(argv[i], "--bind") == 0) && i + 1 < argc)
			bind_ip = argv[++i];
		else if (strcmp(argv[i], "-D") == 0 || strcmp(argv[i], "--direct-pll") == 0)
			force_direct = true;
		else if (strcmp(argv[i], "--fw-dir") == 0 && i + 1 < argc)
			fw_dir = argv[++i];
		else if (strcmp(argv[i], "--pcm") == 0 && i + 1 < argc)
			pcm_dev = argv[++i];
		else {
			usage(argv[0]);
			return 1;
		}
	}
	setvbuf(stdout, NULL, _IONBF, 0);

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGPIPE, SIG_IGN);

	int rc = 1;
	/* Ensure hci0 is UP so /dev/cg2900_fm is attached */
	{
		int hs = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
		if (hs >= 0) {
			if (ioctl(hs, HCIDEVUP, 0) == 0)
				usleep(300000);
			close(hs);
		}
	}
	int fm_fd = open("/dev/cg2900_fm", O_RDWR);
	if (fm_fd < 0) {
		perror("open /dev/cg2900_fm");
		return 1;
	}
	fm_simple(fm_fd, FM_FN_DISABLE);
	if (fm_simple(fm_fd, FM_FN_ENABLE) < 0) {
		fprintf(stderr, "cg2900-sdr: FM_FN_ENABLE failed\n");
		close(fm_fd);
		return 1;
	}

	if (!fw_dir) {
		fw_dir = access("/lib/firmware/R2c.2_SoC2v06_Cobra_FM_SOC2_prog.fw", R_OK) == 0
			? "/lib/firmware"
			: "/system/etc/firmware";
	}

	char fw_path[512];
	const char *static_fws[3] = {
		"R2c.2_SoC2v06_BT_src_coeff_1.1.fw",
		"R2c.2_SoC2v06_EXT_src_coeff_1.1.fw",
		"R2c.2_SoC2v06_Cobra_FM_SOC2_coef.fw",
	};
	for (int i = 0; i < 3; i++) {
		snprintf(fw_path, sizeof(fw_path), "%s/%s", fw_dir, static_fws[i]);
		if (fm_upload_file(fm_fd, fw_path) < 0) {
			fprintf(stderr, "cg2900-sdr: failed uploading %s\n", fw_path);
			goto err_fm;
		}
	}
	snprintf(fw_path, sizeof(fw_path), "%s/R2c.2_SoC2v06_Cobra_FM_SOC2_prog.fw", fw_dir);
	if (fm_upload_patched_prog(fm_fd, fw_path, shift) < 0) {
		fprintf(stderr, "cg2900-sdr: failed uploading patched %s\n", fw_path);
		goto err_fm;
	}

	if (fm_cmd(fm_fd, CMD_GEN_POWERUP, 0, NULL, NULL, NULL,
		   IRPT_OP_SUCCEEDED | IRPT_WARM_BOOT_READY | IRPT_COLD_BOOT_READY, 3000) < 0) {
		fprintf(stderr, "cg2900-sdr: CMD_GEN_POWERUP failed\n");
		goto err_fm;
	}

	uint16_t m = 0;
	fm_cmd(fm_fd, CMD_GEN_GOTO_MODE, 1, &m, NULL, NULL, IRPT_OP_SUCCEEDED, 2000);
	m = 1; /* FM RX */
	fm_cmd(fm_fd, CMD_GEN_GOTO_MODE, 1, &m, NULL, NULL, IRPT_OP_SUCCEEDED, 2000);

	uint16_t ant = (uint16_t)(antenna ? 1 : 0), grid = 0;
	fm_cmd(fm_fd, CMD_FMR_SET_ANTENNA, 1, &ant, NULL, NULL, IRPT_OP_SUCCEEDED, 1000);
	fm_cmd(fm_fd, CMD_FMR_TN_SET_GRID, 1, &grid, NULL, NULL, 0, 0);

	/* Seed RF/IF state with a clean stock tune on 104.00 MHz to read active IF sign */
	uint16_t seed_ch = (104000 - 87500) / 50;
	fm_cmd(fm_fd, CMD_FMR_SP_TUNE_SET_CHANNEL, 1, &seed_ch, NULL, NULL, IRPT_OP_SUCCEEDED, 1000);
	uint16_t seed_lo = 0;
	rd_reg(fm_fd, REG_PLL_LO, &seed_lo);
	int if_offset_khz = (int)seed_lo * 50 - 104000;
	if (abs(if_offset_khz) != 200)
		if_offset_khz = 200;

	/* Enable Ext I2S audio output and BT Audio Manager stream FM_RX_1 -> PORT_0_I2S */
	uint16_t p = 2;
	fm_cmd(fm_fd, CMD_AUP_EXT_SET_MODE, 1, &p, NULL, NULL, 0, 0);
	p = 0;
	fm_cmd(fm_fd, CMD_AUP_EXT_SET_CTRL, 1, &p, NULL, NULL, 0, 0);

	int hci = hci_open();
	if (hci < 0) {
		fprintf(stderr, "cg2900-sdr: hci_open failed (%d)\n", hci);
		goto err_fm;
	}
	uint8_t dl_cfg[1] = { 0x00 };
	uint8_t i2s_cfg[4] = { CG2900_MC_PORT_I2S, 0x11, 0x43, 0x01 };
	uint8_t fm_cfg[2] = { CG2900_MC_PORT_FM_RX_1, 0x30 };
	uint8_t cr_cfg[4] = { 0x00, CG2900_MC_PORT_FM_RX_1, CG2900_MC_PORT_I2S, 0x00 };
	uint8_t st_cfg[3] = { 0x00, 0x01, 0x00 };
	hci_send_vs(hci, CG2900_MC_VS_DELETE_STREAM, dl_cfg, 1);
	hci_send_vs(hci, CG2900_MC_VS_PORT_CONFIG, i2s_cfg, 4);
	hci_send_vs(hci, CG2900_MC_VS_PORT_CONFIG, fm_cfg, 2);
	hci_send_vs(hci, CG2900_MC_VS_CREATE_STREAM, cr_cfg, 4);
	hci_send_vs(hci, CG2900_MC_VS_STREAM_CONTROL, st_cfg, 3);

	/* Open ALSA control & capture (try 2-ch stereo I/Q first, fall back to 1-ch mono) */
	int cfd = open("/dev/snd/controlC0", O_RDWR);
	if (cfd < 0) {
		perror("open /dev/snd/controlC0");
		goto err_hci;
	}

	unsigned ch = 2;
	ab8500_routing_enable(cfd, true);
	int pfd = pcm_open_capture(pcm_dev, 2, SAMPLE_RATE, 256, 8);
	if (pfd < 0) {
		fprintf(stderr, "cg2900-sdr: 2-ch stereo capture unavailable (%d), falling back to 1-ch\n", pfd);
		ch = 1;
		pfd = pcm_open_capture(pcm_dev, 1, SAMPLE_RATE, 256, 8);
		if (pfd < 0) {
			fprintf(stderr, "cg2900-sdr: failed opening %s (%d)\n", pcm_dev, pfd);
			goto err_ctl;
		}
	}

	/* Auto-align stereo I/Q channel order once, then route Mode-0 I & Q */
	bool swapped = align_iq_channels(fm_fd, pfd, ch);
	wr_reg(fm_fd, swapped ? REG_EXT_PTR_Q : REG_EXT_PTR_I, REG_DDC_FIR_I);
	wr_reg(fm_fd, swapped ? REG_EXT_PTR_I : REG_EXT_PTR_Q, REG_DDC_FIR_Q);

	uint16_t ndiv = 0, cap = 0;
	int tr = fm_tune_freq(fm_fd, freq_khz, if_offset_khz, force_direct, &ndiv, &cap);
	fprintf(stderr, "cg2900-sdr: tuned %.2f MHz (IF=%+d kHz, N_div=%u, cap=%u, lock=%s, ch=%u, gain=%dx)\n",
		freq_khz / 1000.0, if_offset_khz, ndiv, cap,
		tr == 0 ? "OK" : "FAIL", ch, 1 << shift);

	rc = 0;
	if (strcmp(mode, "selftest") == 0) {
		rc = run_selftest(fm_fd, pfd, ch, shift, swapped);
	} else if (strcmp(mode, "spectrum") == 0) {
		run_spectrum(pfd, ch, freq_khz);
	} else if (strcmp(mode, "sweep") == 0) {
		if (end_khz == 0)
			end_khz = freq_khz + 10000;
		rc = run_sweep(fm_fd, freq_khz, end_khz, step_khz, loops, delta_thr, if_offset_khz);
	} else if (strcmp(mode, "hunt") == 0) {
		rc = run_hunt(pfd, ch, freq_khz, seconds > 0.0 ? seconds : 15.0, squelch_db, out_path);
	} else if (strcmp(mode, "rtl_tcp") == 0) {
		rc = run_rtl_tcp(fm_fd, pfd, ch, if_offset_khz, bind_ip, port, force_direct);
	} else {
		uint64_t max_frames = (seconds > 0.0) ? (uint64_t)(seconds * SAMPLE_RATE) : 0;
		uint64_t emitted = 0;
		int16_t pcm[1024];
		pcm_drain(pfd, pcm, 4);
		while (!g_stop && (max_frames == 0 || emitted < max_frames)) {
			unsigned want = 256;
			if (max_frames && max_frames - emitted < want)
				want = (unsigned)(max_frames - emitted);
			int r = pcm_read_frames(pfd, pcm, want);
			if (r < 0)
				break;
			convert_and_emit(STDOUT_FILENO, pcm, want, ch, fmt, 1);
			emitted += want;
		}
	}

	/* Clean teardown */
	wr_reg(fm_fd, REG_DDC_SHADOW, 0xac63);
	wr_reg(fm_fd, REG_DDC_CTRL, 0xac63);
	close(pfd);
err_ctl:
	ab8500_routing_disable(cfd);
	close(cfd);
err_hci:
	{
		uint8_t sp_cfg[3] = { 0x01, 0x01, 0x00 };
		hci_send_vs(hci, CG2900_MC_VS_STREAM_CONTROL, sp_cfg, 3);
		hci_send_vs(hci, CG2900_MC_VS_DELETE_STREAM, dl_cfg, 1);
		close(hci);
	}
err_fm:
	fm_cmd(fm_fd, CMD_GEN_GOTO_STANDBY, 0, NULL, NULL, NULL, IRPT_OP_SUCCEEDED, 500);
	fm_simple(fm_fd, FM_FN_DISABLE);
	close(fm_fd);
	return rc;
}

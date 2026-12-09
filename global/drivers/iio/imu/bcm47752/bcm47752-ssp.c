// SPDX-License-Identifier: GPL-2.0-only
/*
 * BCM47752 SSP sensor protocol over BBD.
 *
 * The hub sends the four-byte SSP header ([options][length]) and the payload
 * as separate RPC 0x21 messages.  Commands are paced: one header is sent,
 * then the next only after the hub has requested the write payload or sent
 * the read reply, matching the vendor's blocking ssp_spi_sync.
 */

#include <linux/string.h>
#include <linux/unaligned.h>

#include "bcm47752.h"

#define SSP_OPT_READ		0
#define SSP_OPT_WRITE		1
#define SSP_OPT_HUB_WRITE	2

#define SSP_INST_BYPASS_DATA	0x37
#define SSP_INST_VDIS_DATA	0x38
#define SSP_INST_DEBUG_DATA	0x03
#define SSP_INST_GYRO_CAL	0x08
#define SSP_INST_SENSOR_INIT	0x0a

#define SSP_AP_WHOAMI		0x0f
#define SSP_AP_SENSOR_SCANNING	0xf4
#define SSP_AP_INFORMATION	0xb6
#define SSP_AP_SENSOR_FORMATION	0xf1
#define SSP_AP_GLASS_TYPE	0xec
#define SSP_AP_SET_MAG_MATRIX	0xfd
#define SSP_AP_MAG_CAL_PARAM	0x46
#define SSP_AP_SET_THERMISTOR	0xb3
#define SSP_AP_FIRMWARE_REV	0xf0
#define SSP_AP_GET_ACCEL_RANGE	0xe1
#define SSP_AP_HALL_IC		0x96
#define SSP_AP_SET_GYRO_CAL	0xcd
#define SSP_AP_SET_ACCEL_CAL	0xce
#define SSP_AP_SET_PROX_THRESH	0xf2
#define SSP_AP_SET_LIGHT_COEF	0x49
#define SSP_AP_MCU_SET_DUMPMODE	0xdb
#define SSP_AP_STATUS_WAKEUP	0xd1
#define SSP_INST_SENSOR_ADD	0xa1

enum {
	SSP_WAIT_NONE,
	SSP_WAIT_WRITE,
	SSP_WAIT_READ,
	SSP_WAIT_DONE,
};

struct ssp_cmd {
	u8 cmd;
	u8 opts;
	u16 len;
	const u8 *data;
};

static u8 ssp_mag_matrix[27] = {
	0x86, 0x54, 0x5b, 0x3f, 0xed, 0xde, 0x00, 0x45, 0xd2, 0x36, 0x98, 0x7b,
	0xf0, 0xa4, 0x00, 0xf9, 0xff, 0x1e, 0x3e, 0x29, 0xbe, 0xfc, 0x5f, 0xfd,
	0x0a, 0xb8, 0xf9,
};
static u8 ssp_ap_info[2] = { 0, 26 };
static u8 ssp_formation[3] = { 7, 7, 7 };
static u8 ssp_zero1[1] = { 0 };
static const u8 ssp_mag_cal[13] = { 0 };
static const u8 ssp_thermi[4] = { 0x1a, 0x04, 0x21, 0x04 };
static const u8 ssp_gyro_cal[12] = { 0 };
static const u8 ssp_accel_cal[6] = { 0 };
static const u8 ssp_prox[8] = { 0 };
static const u8 ssp_light_coef[28] = { 0 };
static u8 ssp_accel_add[10] = { BCM_SSP_ACCEL, 200, 0, 0, 0, 0, 0, 0, 0, 0 };
static u8 ssp_gyro_add[10] = { BCM_SSP_GYRO, 100, 0, 0, 0, 0, 0, 0, 0, 0 };
static u8 ssp_mag_add[10] = { BCM_SSP_MAG, 200, 0, 0, 0, 0, 0, 0, 0, 0 };
static u8 ssp_pressure_add[10] = { BCM_SSP_PRESSURE, 200, 0, 0, 0, 0, 0, 0, 0, 0 };
static u8 ssp_light_add[10] = { BCM_SSP_LIGHT, 200, 0, 0, 0, 0, 0, 0, 0, 0 };
static u8 ssp_prox_add[10] = { BCM_SSP_PROX, 200, 0, 0, 0, 0, 0, 0, 0, 0 };

static const struct ssp_cmd ssp_init_cmds[] = {
	{ SSP_AP_WHOAMI,		SSP_OPT_READ,  1, NULL },
	{ SSP_AP_INFORMATION,		SSP_OPT_WRITE, 2, ssp_ap_info },
	{ SSP_AP_SENSOR_FORMATION,	SSP_OPT_WRITE, 3, ssp_formation },
	{ SSP_AP_GLASS_TYPE,		SSP_OPT_WRITE, 1, ssp_zero1 },
	{ SSP_AP_SENSOR_SCANNING,	SSP_OPT_READ,  8, NULL },
	{ 0x01,				SSP_OPT_READ,  3, NULL },
	{ SSP_AP_SET_MAG_MATRIX,	SSP_OPT_WRITE, 27, ssp_mag_matrix },
	{ SSP_AP_MAG_CAL_PARAM,		SSP_OPT_WRITE, 13, ssp_mag_cal },
	{ SSP_AP_SET_THERMISTOR,	SSP_OPT_WRITE, 4, ssp_thermi },
	{ SSP_AP_FIRMWARE_REV,		SSP_OPT_READ,  4, NULL },
	{ SSP_AP_GET_ACCEL_RANGE,	SSP_OPT_READ,  1, NULL },
	{ SSP_AP_HALL_IC,		SSP_OPT_WRITE, 1, ssp_zero1 },
	{ SSP_AP_SET_GYRO_CAL,		SSP_OPT_WRITE, 12, ssp_gyro_cal },
	{ SSP_AP_SET_ACCEL_CAL,		SSP_OPT_WRITE, 6, ssp_accel_cal },
	{ SSP_AP_SET_PROX_THRESH,	SSP_OPT_WRITE, 8, ssp_prox },
	{ SSP_AP_SET_LIGHT_COEF,	SSP_OPT_WRITE, 28, ssp_light_coef },
	{ SSP_AP_MCU_SET_DUMPMODE,	SSP_OPT_WRITE, 0, NULL },
};

static const struct ssp_cmd ssp_enable_cmds[] = {
	{ SSP_AP_SET_ACCEL_CAL,		SSP_OPT_WRITE, 6, ssp_accel_cal },
	{ SSP_INST_SENSOR_ADD,		SSP_OPT_WRITE, 10, ssp_accel_add },
	{ SSP_INST_SENSOR_ADD,		SSP_OPT_WRITE, 10, ssp_gyro_add },
	{ SSP_INST_SENSOR_ADD,		SSP_OPT_WRITE, 10, ssp_mag_add },
	{ SSP_INST_SENSOR_ADD,		SSP_OPT_WRITE, 10, ssp_pressure_add },
	{ SSP_INST_SENSOR_ADD,		SSP_OPT_WRITE, 10, ssp_light_add },
	{ SSP_INST_SENSOR_ADD,		SSP_OPT_WRITE, 10, ssp_prox_add },
	{ SSP_AP_STATUS_WAKEUP,		SSP_OPT_WRITE, 0, NULL },
};

static const struct ssp_cmd *ssp_table(struct bcm47752 *priv, int *count)
{
	if (priv->ssp.phase == 0) {
		*count = ARRAY_SIZE(ssp_init_cmds);
		return ssp_init_cmds;
	}
	*count = ARRAY_SIZE(ssp_enable_cmds);
	return ssp_enable_cmds;
}

static void ssp_send_header(struct bcm47752 *priv, u8 cmd, u16 len,
			    u16 opts, u32 data)
{
	u8 hdr[9];
	u8 rec[2 + sizeof(hdr)];
	u8 rpc[24];
	int n;

	hdr[0] = cmd;
	put_unaligned_le16(len, hdr + 1);
	put_unaligned_le16(opts, hdr + 3);
	put_unaligned_le32(data, hdr + 5);
	put_unaligned_le16(sizeof(hdr), rec);
	memcpy(rec + 2, hdr, sizeof(hdr));
	n = bcm47752_rpc_encode(rpc, sizeof(rpc), BCM_RPC_SENSOR_REQ, rec,
				sizeof(rec));
	dev_dbg(priv->dev, "ssp-> cmd=0x%02x len=%u opts=%u\n",
		cmd, len, opts);
	if (n > 0)
		bcm47752_tl_send(priv, rpc, n, false);
}

static void ssp_send_payload(struct bcm47752 *priv, const u8 *data, u16 len)
{
	u8 rec[2 + 32];
	u8 rpc[48];
	int n;

	put_unaligned_le16(len, rec);
	memcpy(rec + 2, data, len);
	n = bcm47752_rpc_encode(rpc, sizeof(rpc), BCM_RPC_SENSOR_REQ, rec,
				2 + len);
	if (n > 0)
		bcm47752_tl_send(priv, rpc, n, false);
}

static void ssp_cmd_done(struct bcm47752 *priv)
{
	priv->ssp.cmd_idx++;
	priv->ssp.cmd_wait = SSP_WAIT_NONE;
	priv->ssp.cmd_next = jiffies + msecs_to_jiffies(30);
}

static void ssp_parse(struct bcm47752 *priv, const u8 *p, size_t len)
{
	size_t i = 0;

	while (i < len) {
		u8 op = p[i++];
		u8 type;
		u16 n;

		if (op == SSP_INST_SENSOR_INIT) {
			priv->ssp.init_done = true;
			continue;
		}
		if (op == SSP_INST_DEBUG_DATA) {
			if (i + 2 > len)
				return;
			n = get_unaligned_le16(p + i);
			i += 2;
			if (i + n > len)
				return;
			i += n;
			continue;
		}
		if (op == SSP_INST_GYRO_CAL) {
			if (i + 12 > len)
				return;
			i += 12;
			continue;
		}
		if (op == 0x09)
			return;
		if (op != SSP_INST_BYPASS_DATA && op != SSP_INST_VDIS_DATA)
			return;
		if (i >= len)
			return;
		type = p[i++];
		switch (type) {
		case BCM_SSP_ACCEL:
			if (i + 6 > len)
				return;
			priv->accel[0] = get_unaligned_le16(p + i);
			priv->accel[1] = get_unaligned_le16(p + i + 2);
			priv->accel[2] = get_unaligned_le16(p + i + 4);
			i += 6;
			if (i + 8 > len)
				return;
			priv->accel_ts = get_unaligned_le64(p + i);
			i += 8;
			priv->accel_valid = true;
			break;
		case BCM_SSP_GYRO:
			if (i + 12 > len)
				return;
			priv->gyro[0] = get_unaligned_le32(p + i);
			priv->gyro[1] = get_unaligned_le32(p + i + 4);
			priv->gyro[2] = get_unaligned_le32(p + i + 8);
			i += 12;
			if (i + 8 > len)
				return;
			priv->gyro_ts = get_unaligned_le64(p + i);
			i += 8;
			priv->gyro_valid = true;
			break;
		case BCM_SSP_MAG:
			if (i + 8 > len)
				return;
			priv->mag[0] = get_unaligned_le16(p + i);
			priv->mag[1] = get_unaligned_le16(p + i + 2);
			priv->mag[2] = get_unaligned_le16(p + i + 4);
			priv->mag_accuracy = p[i + 6];
			i += 8;
			if (i + 8 > len)
				return;
			priv->mag_ts = get_unaligned_le64(p + i);
			i += 8;
			priv->mag_valid = true;
			break;
		case BCM_SSP_PRESSURE:
			if (i + 6 > len)
				return;
			priv->pressure = get_unaligned_le32(p + i);
			priv->temperature = get_unaligned_le16(p + i + 4);
			i += 6;
			if (i + 8 > len)
				return;
			priv->pressure_ts = get_unaligned_le64(p + i);
			i += 8;
			priv->pressure_valid = true;
			break;
		case BCM_SSP_LIGHT:
			if (i + 21 > len)
				return;
			priv->lux = get_unaligned_le32(p + i);
			i += 21;
			if (i + 8 > len)
				return;
			priv->light_ts = get_unaligned_le64(p + i);
			i += 8;
			priv->light_valid = true;
			break;
		case BCM_SSP_PROX:
			if (i + 7 > len)
				return;
			priv->prox = p[i];
			priv->prox_adc = get_unaligned_le16(p + i + 1);
			i += 7;
			if (i + 8 > len)
				return;
			priv->prox_ts = get_unaligned_le64(p + i);
			i += 8;
			priv->prox_valid = true;
			break;
		default:
			return;
		}
	}
}

static void ssp_feed(struct bcm47752 *priv, const u8 *p, u16 n)
{
	while (n) {
		u16 need, take;

		if (priv->ssp.rxstate == 0) {
			need = 4 - priv->ssp.rxlen;
			take = min(n, need);
			memcpy(priv->ssp.rxbuf + priv->ssp.rxlen, p, take);
			priv->ssp.rxlen += take;
			p += take;
			n -= take;
			if (priv->ssp.rxlen < 4)
				continue;
			priv->ssp.rx_type = get_unaligned_le16(priv->ssp.rxbuf) & 3;
			priv->ssp.rx_required =
				get_unaligned_le16(priv->ssp.rxbuf + 2);
			priv->ssp.rxlen = 0;
			if (priv->ssp.rx_type == SSP_OPT_WRITE) {
				int count;
				const struct ssp_cmd *t =
					ssp_table(priv, &count);

				if (priv->ssp.cmd_wait == SSP_WAIT_WRITE &&
				    priv->ssp.cmd_idx < count &&
				    t[priv->ssp.cmd_idx].len)
					ssp_send_payload(priv,
						t[priv->ssp.cmd_idx].data,
						t[priv->ssp.cmd_idx].len);
				ssp_cmd_done(priv);
				priv->ssp.rxstate = 0;
			} else if (priv->ssp.rx_required) {
				priv->ssp.rxstate = 1;
			} else {
				priv->ssp.rxstate = 0;
			}
		} else {
			need = priv->ssp.rx_required - priv->ssp.rxlen;
			take = min(n, need);
			if (take > sizeof(priv->ssp.rxbuf) - priv->ssp.rxlen)
				take = sizeof(priv->ssp.rxbuf) - priv->ssp.rxlen;
			memcpy(priv->ssp.rxbuf + priv->ssp.rxlen, p, take);
			priv->ssp.rxlen += take;
			p += take;
			n -= take;
			if (priv->ssp.rxlen < priv->ssp.rx_required)
				continue;
			if (priv->ssp.rx_type == SSP_OPT_HUB_WRITE)
				ssp_parse(priv, priv->ssp.rxbuf,
					  priv->ssp.rx_required);
			else if (priv->ssp.rx_type == SSP_OPT_READ &&
				 priv->ssp.cmd_wait == SSP_WAIT_READ)
				ssp_cmd_done(priv);
			priv->ssp.rxlen = 0;
			priv->ssp.rxstate = 0;
		}
	}
}

void bcm47752_ssp_rpc(struct bcm47752 *priv, const u8 *data, u16 len)
{
	u16 size;

	if (len < 2)
		return;
	size = get_unaligned_le16(data);
	if (size + 2 > len)
		size = len - 2;
	ssp_feed(priv, data + 2, size);
}

int bcm47752_ssp_start(struct bcm47752 *priv)
{
	memcpy(ssp_ap_info, priv->ap_info, sizeof(ssp_ap_info));
	ssp_formation[0] = priv->formation[0];
	ssp_formation[1] = priv->formation[1];
	ssp_formation[2] = priv->formation[2];
	ssp_zero1[0] = priv->glass;
	memcpy(ssp_mag_matrix, priv->mag_array, sizeof(ssp_mag_matrix));

	priv->ssp.ready = true;
	priv->ssp.phase = 0;
	priv->ssp.cmd_idx = 0;
	priv->ssp.cmd_wait = SSP_WAIT_NONE;
	priv->ssp.cmd_next = jiffies;
	priv->ssp.rxstate = 0;
	priv->ssp.rxlen = 0;
	return 0;
}

void bcm47752_ssp_tick(struct bcm47752 *priv)
{
	int count = 0;
	const struct ssp_cmd *t;

	if (!priv->ssp.ready)
		return;

	if (priv->ssp.cmd_wait == SSP_WAIT_DONE)
		return;

	if (priv->ssp.cmd_wait == SSP_WAIT_WRITE ||
	    priv->ssp.cmd_wait == SSP_WAIT_READ) {
		if (time_after(jiffies, priv->ssp.cmd_next)) {
			dev_warn(priv->dev, "ssp cmd %u timeout (wait %u)\n",
				 priv->ssp.cmd_idx, priv->ssp.cmd_wait);
			ssp_cmd_done(priv);
		}
		return;
	}

	if (!time_after(jiffies, priv->ssp.cmd_next))
		return;

	t = ssp_table(priv, &count);
	if (priv->ssp.cmd_idx >= count) {
		if (priv->ssp.phase == 0) {
			priv->ssp.phase = 1;
			priv->ssp.cmd_idx = 0;
			priv->ssp.cmd_next = jiffies + msecs_to_jiffies(500);
		} else {
			priv->ssp.cmd_wait = SSP_WAIT_DONE;
		}
		return;
	}

	if (priv->ssp.phase == 0 && !priv->ssp.init_done &&
	    priv->ssp.cmd_idx == 0) {
		/* Wait for the hub's sensor-init-done before the first
		 * command, with a bounded fallback.
		 */
		if (!time_after(jiffies, priv->ssp.cmd_next +
				msecs_to_jiffies(3000)))
			return;
		dev_warn(priv->dev, "no sensor-init-done, starting anyway\n");
	}

	ssp_send_header(priv, t[priv->ssp.cmd_idx].cmd,
			t[priv->ssp.cmd_idx].len,
			t[priv->ssp.cmd_idx].opts, 0);
	if (t[priv->ssp.cmd_idx].opts == SSP_OPT_READ) {
		priv->ssp.cmd_wait = SSP_WAIT_READ;
		priv->ssp.cmd_next = jiffies + msecs_to_jiffies(500);
	} else if (t[priv->ssp.cmd_idx].len) {
		priv->ssp.cmd_wait = SSP_WAIT_WRITE;
		priv->ssp.cmd_next = jiffies + msecs_to_jiffies(300);
	} else {
		ssp_cmd_done(priv);
	}
}

void bcm47752_ssp_stop(struct bcm47752 *priv)
{
	priv->ssp.ready = false;
	priv->ssp.cmd_wait = SSP_WAIT_DONE;
	priv->ssp.rxstate = 0;
	priv->ssp.rxlen = 0;
}

void bcm47752_ssp_enable(struct bcm47752 *priv, bool on)
{
	priv->ssp.ready = on;
}

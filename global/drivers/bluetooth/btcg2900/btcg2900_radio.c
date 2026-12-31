// SPDX-License-Identifier: GPL-2.0-only
/*
 * V4L2 Radio (/dev/radio*) driver for ST-Ericsson CG2900 PG2 Cobra FM.
 *
 * Exposes standard Linux V4L2 radio UAPI (tuning, band enumeration, hardware
 * seek, stereo/RSSI reporting, mute/volume/de-emphasis/RDS controls, and
 * 3-byte struct v4l2_rds_data block read/poll) over CG2900 UART H:4 channel
 * 0x08, while automatically configuring the CG2900 PG2 FM_RX_1 -> PORT_0_I2S
 * slave audio stream for zero-CPU hardware playback through the SoC codec.
 *
 * Raw /dev/cg2900_fm remains available for SDR/VLIW experiments with strict
 * open-time mutual exclusion against /dev/radio*.
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/jiffies.h>
#include <linux/kfifo.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/sched/signal.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/videodev2.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-fh.h>
#include <media/v4l2-ioctl.h>

#include "btcg2900.h"

#define CG2900_RADIO_NAME		"cg2900-fm"

/* CG2900 FM H:4 channel 0x08 framing */
#define FM_CATENA_OPCODE		0xFE
#define FM_WRITE			0x00
#define FM_EVENT			0x01
#define FM_EVENT_ID			0x15
#define FM_FN_ENABLE			0x00
#define FM_FN_DISABLE			0x01
#define FM_FN_WRITE_CMD			0x10
#define FM_FN_FW_DOWNLOAD		0x30
#define FM_FW_CHUNK_MAX			250

/* Cobra FM DSP commands */
#define CMD_GEN_GOTO_MODE		0x0041
#define CMD_GEN_GET_VERSION		0x00C1
#define CMD_GEN_POWERUP			0x0141
#define CMD_AUP_SET_VOLUME		0x0022
#define CMD_AUP_SET_MUTE		0x0062
#define CMD_AUP_EXT_SET_MODE		0x0162
#define CMD_AUP_EXT_SET_CTRL		0x0182
#define CMD_AUP_EXT_SET_MUTE		0x01E2
#define CMD_FMR_TN_SET_BAND		0x0023
#define CMD_FMR_TN_SET_GRID		0x0043
#define CMD_FMR_RP_GET_STATE		0x0063
#define CMD_FMR_RP_GET_RSSI		0x0083
#define CMD_FMR_RP_SET_DEEMPHASIS	0x00C3
#define CMD_FMR_RP_STEREO_SET_MODE	0x0123
#define CMD_FMR_RP_STEREO_BLENDING_RSSI	0x0143
#define CMD_FMR_DP_SET_CONTROL		0x02A3
#define CMD_FMR_DP_BUFFER_GET_GROUP	0x0303
#define CMD_FMR_DP_BUFFER_GET_COUNT	0x0323
#define CMD_FMR_DP_BUFFER_SET_SIZE	0x0343
#define CMD_FMR_DP_SET_GROUP_REJ	0x0543
#define CMD_FMR_DP_BUFFER_SET_THRESH	0x06C3
#define CMD_FMR_SP_TUNE_SET_CHANNEL	0x03C3
#define CMD_FMR_SET_ANTENNA		0x0663

/* Cobra FM interrupt status bits */
#define IRPT_OP_SUCCEEDED		0x0001
#define IRPT_OP_FAILED			0x0002
#define IRPT_RX_BUFFERFULL		0x0008
#define IRPT_WARM_BOOT_READY		0x4000
#define IRPT_COLD_BOOT_READY		0x8000

/* CG2900 PG2 HCI VS audio routing opcodes */
#define CG2900_MC_VS_PORT_CONFIG	0xFD64
#define CG2900_MC_VS_CREATE_STREAM	0xFD66
#define CG2900_MC_VS_DELETE_STREAM	0xFD67
#define CG2900_MC_VS_STREAM_CONTROL	0xFD68
#define CG2900_MC_PORT_I2S		0x01
#define CG2900_MC_PORT_FM_RX_1		0x08

/* V4L2 frequency unit with V4L2_TUNER_CAP_LOW: 62.5 Hz (16 units = 1 kHz) */
#define FREQ_MUL_KHZ			16U
#define CG2900_FREQ_MIN_KHZ		70000U
#define CG2900_FREQ_MAX_KHZ		108000U
#define CG2900_FREQ_STEP_KHZ		50U

#define CG2900_RDS_FIFO_BLOCKS		256
#define CG2900_RDS_POLL_MS		250

static unsigned int fm_seek_rssi = 180;
module_param(fm_seek_rssi, uint, 0644);
MODULE_PARM_DESC(fm_seek_rssi, "CG2900 FM V4L2 seek RSSI threshold (default 180)");

static bool fm_i2s_enable = true;
module_param(fm_i2s_enable, bool, 0644);
MODULE_PARM_DESC(fm_i2s_enable, "Auto-start CG2900 PG2 PORT_0_I2S FM audio stream on open");

static const char * const cg2900_fm_fw_files[4] = {
	"R2c.2_SoC2v06_BT_src_coeff_1.1.fw",
	"R2c.2_SoC2v06_EXT_src_coeff_1.1.fw",
	"R2c.2_SoC2v06_Cobra_FM_SOC2_coef.fw",
	"R2c.2_SoC2v06_Cobra_FM_SOC2_prog.fw",
};

#define CG2900_TUNER_CAPS (V4L2_TUNER_CAP_LOW | V4L2_TUNER_CAP_STEREO | \
			   V4L2_TUNER_CAP_RDS | V4L2_TUNER_CAP_RDS_BLOCK_IO | \
			   V4L2_TUNER_CAP_FREQ_BANDS | \
			   V4L2_TUNER_CAP_HWSEEK_BOUNDED | \
			   V4L2_TUNER_CAP_HWSEEK_WRAP | \
			   V4L2_TUNER_CAP_HWSEEK_PROG_LIM)

struct cg2900_band_cfg {
	u16 hw_band;
	u16 max_ch;
	u32 low_khz;
	u32 high_khz;
};

static const struct cg2900_band_cfg cg2900_bands[] = {
	{ .hw_band = 0, .max_ch = 410, .low_khz = 87500, .high_khz = 108000 },
	{ .hw_band = 1, .max_ch = 280, .low_khz = 76000, .high_khz =  90000 },
	{ .hw_band = 2, .max_ch = 760, .low_khz = 70000, .high_khz = 108000 },
};

static const struct v4l2_frequency_band cg2900_v4l2_bands[] = {
	{
		.type = V4L2_TUNER_RADIO,
		.index = 0,
		.capability = CG2900_TUNER_CAPS,
		.rangelow = 87500 * FREQ_MUL_KHZ,
		.rangehigh = 108000 * FREQ_MUL_KHZ,
		.modulation = V4L2_BAND_MODULATION_FM,
	},
	{
		.type = V4L2_TUNER_RADIO,
		.index = 1,
		.capability = CG2900_TUNER_CAPS,
		.rangelow = 76000 * FREQ_MUL_KHZ,
		.rangehigh = 90000 * FREQ_MUL_KHZ,
		.modulation = V4L2_BAND_MODULATION_FM,
	},
	{
		.type = V4L2_TUNER_RADIO,
		.index = 2,
		.capability = CG2900_TUNER_CAPS,
		.rangelow = 70000 * FREQ_MUL_KHZ,
		.rangehigh = 108000 * FREQ_MUL_KHZ,
		.modulation = V4L2_BAND_MODULATION_FM,
	},
};

struct btcg2900_radio {
	struct btcg2900_dev	*bdev;
	struct device		*dev;
	struct v4l2_device	v4l2_dev;
	struct video_device	vdev;
	struct v4l2_ctrl_handler ctrl_hdl;
	struct mutex		lock;

	/* Protocol response & IRQ state (protected by rx_lock) */
	spinlock_t		rx_lock;
	struct completion	resp_comp;
	struct completion	irq_comp;
	u8			expect_fn;
	u16			expect_cmd;
	u8			resp_status;
	u16			resp_nparams;
	u16			resp_params[8];
	bool			resp_waiting;
	u16			irq_accum;
	u16			irq_wait_mask;

	/* Hardware state (protected by lock) */
	unsigned int		users;
	bool			hw_up;
	bool			i2s_active;
	u32			freq_khz;
	u8			band_idx;
	u32			audmode;
	bool			muted;
	u16			volume;
	u8			deemphasis;
	bool			rds_enabled;

	/* RDS block FIFO */
	DECLARE_KFIFO(rds_fifo, struct v4l2_rds_data, CG2900_RDS_FIFO_BLOCKS);
	spinlock_t		rds_lock;
	wait_queue_head_t	rds_wq;
	struct delayed_work	rds_work;
};

/* Called from serdev RX context when FM H:4 channel 0x08 packet arrives */
void btcg2900_radio_rx_pkt(struct btcg2900_radio *radio, struct sk_buff *skb)
{
	unsigned long flags;
	const u8 *p;
	int plen;

	if (!radio || skb->len < 5) {
		kfree_skb(skb);
		return;
	}

	plen = skb->data[0];
	p = skb->data + 1;
	if (plen + 1 > skb->len)
		plen = skb->len - 1;

	/* Asynchronous Cobra FM IRQ event */
	if (plen >= 6 && p[0] == 0x00 && p[1] == FM_CATENA_OPCODE &&
	    p[2] == FM_EVENT && p[3] == FM_EVENT_ID) {
		u16 irq = p[4] | ((u16)p[5] << 8);
		bool schedule_rds = false;

		spin_lock_irqsave(&radio->rx_lock, flags);
		radio->irq_accum |= irq;
		if (radio->irq_wait_mask && (radio->irq_accum & radio->irq_wait_mask))
			complete(&radio->irq_comp);
		if (irq & IRPT_RX_BUFFERFULL)
			schedule_rds = true;
		spin_unlock_irqrestore(&radio->rx_lock, flags);

		if (schedule_rds && READ_ONCE(radio->hw_up) &&
		    READ_ONCE(radio->rds_enabled))
			mod_delayed_work(system_wq, &radio->rds_work, 0);

		kfree_skb(skb);
		return;
	}

	/* Command response */
	if (plen >= 5 && p[0] == 0x00 && p[1] == FM_CATENA_OPCODE &&
	    p[2] == FM_WRITE) {
		u8 st = p[3];
		u8 fn = p[4];

		spin_lock_irqsave(&radio->rx_lock, flags);
		if (radio->resp_waiting && fn == radio->expect_fn) {
			bool match = true;
			u16 np = 0;

			if (fn == FM_FN_WRITE_CMD && plen >= 7) {
				u16 cid = ((u16)p[6] << 5) | (p[5] >> 3);

				np = p[5] & 0x07;
				if (radio->expect_cmd && cid != radio->expect_cmd)
					match = false;
			}
			if (match) {
				u16 i;

				radio->resp_status = st;
				radio->resp_nparams = np;
				memset(radio->resp_params, 0,
				       sizeof(radio->resp_params));
				if (fn == FM_FN_WRITE_CMD) {
					for (i = 0; i < np && i < 8 &&
					     7 + 2 * i + 1 < plen; i++)
						radio->resp_params[i] =
							p[7 + 2 * i] |
							((u16)p[7 + 2 * i + 1] << 8);
				}
				radio->resp_waiting = false;
				complete(&radio->resp_comp);
			}
		}
		spin_unlock_irqrestore(&radio->rx_lock, flags);
	}

	kfree_skb(skb);
}

void btcg2900_radio_hci_down(struct btcg2900_radio *radio)
{
	unsigned long flags;

	if (!radio)
		return;

	WRITE_ONCE(radio->hw_up, false);
	WRITE_ONCE(radio->i2s_active, false);
	cancel_delayed_work(&radio->rds_work);

	spin_lock_irqsave(&radio->rx_lock, flags);
	if (radio->resp_waiting) {
		radio->resp_status = 0xff;
		radio->resp_waiting = false;
		complete(&radio->resp_comp);
	}
	radio->irq_wait_mask = 0;
	complete(&radio->irq_comp);
	spin_unlock_irqrestore(&radio->rx_lock, flags);

	wake_up_interruptible_all(&radio->rds_wq);
}

static int cg2900_fm_xfer(struct btcg2900_radio *radio, const u8 *tx, size_t len,
			  u8 expect_fn, u16 expect_cmd, u16 *out_np,
			  u16 *out_params, u16 wait_irq_mask, unsigned int timeout_ms)
{
	unsigned long flags;
	int err;

	if (!btcg2900_is_powered(radio->bdev))
		return -ENODEV;

	spin_lock_irqsave(&radio->rx_lock, flags);
	reinit_completion(&radio->resp_comp);
	radio->expect_fn = expect_fn;
	radio->expect_cmd = expect_cmd;
	radio->resp_status = 0xff;
	radio->resp_nparams = 0;
	radio->resp_waiting = true;
	if (wait_irq_mask) {
		radio->irq_accum &= ~(wait_irq_mask | IRPT_OP_FAILED);
		radio->irq_wait_mask = wait_irq_mask | IRPT_OP_FAILED;
		reinit_completion(&radio->irq_comp);
	} else {
		radio->irq_wait_mask = 0;
	}
	spin_unlock_irqrestore(&radio->rx_lock, flags);

	err = btcg2900_fm_send_pkt(radio->bdev, tx, len);
	if (err)
		goto err_cancel;

	if (!wait_for_completion_timeout(&radio->resp_comp,
					 msecs_to_jiffies(timeout_ms))) {
		err = -ETIMEDOUT;
		goto err_cancel;
	}

	if (!btcg2900_is_powered(radio->bdev)) {
		err = -ENODEV;
		goto err_cancel;
	}

	spin_lock_irqsave(&radio->rx_lock, flags);
	err = radio->resp_status ? -EIO : 0;
	if (!err && out_np)
		*out_np = radio->resp_nparams;
	if (!err && out_params)
		memcpy(out_params, radio->resp_params,
		       sizeof(radio->resp_params));
	spin_unlock_irqrestore(&radio->rx_lock, flags);

	if (err)
		goto err_cancel;

	if (wait_irq_mask) {
		u16 hit;

		spin_lock_irqsave(&radio->rx_lock, flags);
		hit = radio->irq_accum & (wait_irq_mask | IRPT_OP_FAILED);
		spin_unlock_irqrestore(&radio->rx_lock, flags);

		if (!hit && !wait_for_completion_timeout(&radio->irq_comp,
							 msecs_to_jiffies(5000))) {
			err = -ETIMEDOUT;
			goto err_cancel;
		}

		spin_lock_irqsave(&radio->rx_lock, flags);
		hit = radio->irq_accum & (wait_irq_mask | IRPT_OP_FAILED);
		radio->irq_accum &= ~(wait_irq_mask | IRPT_OP_FAILED);
		radio->irq_wait_mask = 0;
		spin_unlock_irqrestore(&radio->rx_lock, flags);

		if (!btcg2900_is_powered(radio->bdev))
			return -ENODEV;
		if (hit & IRPT_OP_FAILED)
			return -EIO;
		if (!(hit & wait_irq_mask))
			return -ETIMEDOUT;
	}

	return 0;

err_cancel:
	spin_lock_irqsave(&radio->rx_lock, flags);
	radio->resp_waiting = false;
	radio->irq_wait_mask = 0;
	spin_unlock_irqrestore(&radio->rx_lock, flags);
	return err;
}

static int cg2900_fm_simple(struct btcg2900_radio *radio, u8 fn)
{
	u8 tx[4] = { 3, FM_CATENA_OPCODE, FM_WRITE, fn };

	return cg2900_fm_xfer(radio, tx, sizeof(tx), fn, 0, NULL, NULL, 0, 3000);
}

static int cg2900_fm_cmd(struct btcg2900_radio *radio, u16 cmd_id,
			 u16 nparams, const u16 *params,
			 u16 *out_np, u16 *out_params, u16 wait_irq_mask)
{
	u8 tx[6 + 16];
	u16 i;

	if (nparams > 8)
		return -EINVAL;

	tx[0] = (u8)(5 + nparams * 2);
	tx[1] = FM_CATENA_OPCODE;
	tx[2] = FM_WRITE;
	tx[3] = FM_FN_WRITE_CMD;
	tx[4] = (u8)(((cmd_id << 3) & 0xFF) | (nparams & 0x07));
	tx[5] = (u8)(cmd_id >> 5);
	for (i = 0; i < nparams; i++) {
		tx[6 + 2 * i] = params[i] & 0xFF;
		tx[6 + 2 * i + 1] = params[i] >> 8;
	}

	return cg2900_fm_xfer(radio, tx, 6 + nparams * 2, FM_FN_WRITE_CMD,
			      cmd_id, out_np, out_params, wait_irq_mask, 3000);
}

static int cg2900_fm_upload_fw(struct btcg2900_radio *radio, const char *name)
{
	const struct firmware *fw;
	u8 *tx;
	size_t off = 0;
	u8 blk_id = 0;
	int err;

	err = request_firmware(&fw, name, radio->dev);
	if (err) {
		dev_err(radio->dev, "FM firmware %s request failed (%d)\n",
			name, err);
		return err;
	}

	tx = kmalloc(FM_FW_CHUNK_MAX + 5, GFP_KERNEL);
	if (!tx) {
		release_firmware(fw);
		return -ENOMEM;
	}

	while (off < fw->size) {
		size_t chunk = min_t(size_t, FM_FW_CHUNK_MAX, fw->size - off);

		tx[0] = (u8)(chunk + 4);
		tx[1] = FM_CATENA_OPCODE;
		tx[2] = FM_WRITE;
		tx[3] = FM_FN_FW_DOWNLOAD;
		tx[4] = blk_id;
		memcpy(tx + 5, fw->data + off, chunk);

		err = cg2900_fm_xfer(radio, tx, chunk + 5, FM_FN_FW_DOWNLOAD,
				     0, NULL, NULL, 0, 3000);
		if (err) {
			dev_err(radio->dev, "FM FW %s blk %u failed (%d)\n",
				name, blk_id, err);
			break;
		}
		off += chunk;
		blk_id++;
	}

	kfree(tx);
	release_firmware(fw);
	return err;
}

static void cg2900_rds_flush(struct btcg2900_radio *radio)
{
	unsigned long flags;

	spin_lock_irqsave(&radio->rds_lock, flags);
	kfifo_reset(&radio->rds_fifo);
	spin_unlock_irqrestore(&radio->rds_lock, flags);
}

static void cg2900_rds_push_block(struct btcg2900_radio *radio, u16 word,
				  u8 st, u8 block_id)
{
	struct v4l2_rds_data d;
	unsigned long flags;
	u8 err_bits = st & 0x03;

	d.lsb = word & 0xff;
	d.msb = (word >> 8) & 0xff;
	d.block = block_id;

	if (err_bits == 3)
		d.block |= V4L2_RDS_BLOCK_ERROR;
	else if (err_bits != 0)
		d.block |= V4L2_RDS_BLOCK_CORRECTED;

	spin_lock_irqsave(&radio->rds_lock, flags);
	if (kfifo_is_full(&radio->rds_fifo))
		kfifo_skip(&radio->rds_fifo);
	kfifo_put(&radio->rds_fifo, d);
	spin_unlock_irqrestore(&radio->rds_lock, flags);
}

static void cg2900_rds_work_fn(struct work_struct *work)
{
	struct btcg2900_radio *radio =
		container_of(work, struct btcg2900_radio, rds_work.work);
	u16 np = 0, cnt[8] = { 0 };
	u16 i, n;
	bool pushed = false;

	mutex_lock(&radio->lock);
	if (!radio->hw_up || !radio->rds_enabled) {
		mutex_unlock(&radio->lock);
		return;
	}

	if (cg2900_fm_cmd(radio, CMD_FMR_DP_BUFFER_GET_COUNT, 0, NULL,
			  &np, cnt, 0) == 0) {
		n = min_t(u16, cnt[0], 16);
		for (i = 0; i < n; i++) {
			u16 g[8] = { 0 };

			if (cg2900_fm_cmd(radio, CMD_FMR_DP_BUFFER_GET_GROUP,
					  0, NULL, &np, g, 0))
				break;

			cg2900_rds_push_block(radio, g[0], g[4] & 0xff,
					      V4L2_RDS_BLOCK_A);
			cg2900_rds_push_block(radio, g[1], g[4] >> 8,
					      V4L2_RDS_BLOCK_B);
			cg2900_rds_push_block(radio, g[2], g[5] & 0xff,
					      V4L2_RDS_BLOCK_C);
			cg2900_rds_push_block(radio, g[3], g[5] >> 8,
					      V4L2_RDS_BLOCK_D);
			pushed = true;
		}
	}

	if (radio->hw_up && radio->rds_enabled)
		schedule_delayed_work(&radio->rds_work,
				      msecs_to_jiffies(CG2900_RDS_POLL_MS));
	mutex_unlock(&radio->lock);

	if (pushed)
		wake_up_interruptible(&radio->rds_wq);
}

static int cg2900_fm_set_band(struct btcg2900_radio *radio, u8 band_idx)
{
	const struct cg2900_band_cfg *b;
	u16 params[3];
	int err;

	if (band_idx >= ARRAY_SIZE(cg2900_bands))
		return -EINVAL;

	b = &cg2900_bands[band_idx];
	params[0] = b->hw_band;
	params[1] = 0;
	params[2] = b->max_ch;
	err = cg2900_fm_cmd(radio, CMD_FMR_TN_SET_BAND, 3, params, NULL, NULL, 0);
	if (!err)
		radio->band_idx = band_idx;
	return err;
}

static int cg2900_fm_tune_khz(struct btcg2900_radio *radio, u32 freq_khz)
{
	const struct cg2900_band_cfg *b;
	u8 target_band;
	u16 ch;
	int err;

	freq_khz = clamp(freq_khz, CG2900_FREQ_MIN_KHZ, CG2900_FREQ_MAX_KHZ);
	freq_khz = DIV_ROUND_CLOSEST(freq_khz, CG2900_FREQ_STEP_KHZ) *
		   CG2900_FREQ_STEP_KHZ;
	freq_khz = clamp(freq_khz, CG2900_FREQ_MIN_KHZ, CG2900_FREQ_MAX_KHZ);

	/* Keep EU/US band 0 for standard 87.5-108 MHz; use wide band 2 below */
	target_band = (freq_khz >= 87500) ? 0 : 2;
	if (radio->band_idx != target_band) {
		err = cg2900_fm_set_band(radio, target_band);
		if (err)
			return err;
	}

	b = &cg2900_bands[radio->band_idx];
	ch = (u16)((freq_khz - b->low_khz) / CG2900_FREQ_STEP_KHZ);

	err = cg2900_fm_cmd(radio, CMD_FMR_SP_TUNE_SET_CHANNEL, 1, &ch,
			    NULL, NULL, IRPT_OP_SUCCEEDED);
	if (err)
		return err;

	radio->freq_khz = freq_khz;
	cg2900_rds_flush(radio);
	return 0;
}

static int cg2900_fm_apply_mute(struct btcg2900_radio *radio, bool mute)
{
	u16 mute_p[2] = { mute ? 1 : 0, 1 };
	u16 ext_mute = mute ? 1 : 0;
	int err;

	err = cg2900_fm_cmd(radio, CMD_AUP_SET_MUTE, 2, mute_p, NULL, NULL,
			    IRPT_OP_SUCCEEDED);
	if (err)
		return err;

	err = cg2900_fm_cmd(radio, CMD_AUP_EXT_SET_MUTE, 1, &ext_mute,
			    NULL, NULL, 0);
	if (!err)
		radio->muted = mute;
	return err;
}

static int cg2900_fm_apply_volume(struct btcg2900_radio *radio, u16 vol_pct)
{
	u16 hw_vol = (u16)DIV_ROUND_CLOSEST((u32)vol_pct * 0x7FFFU, 100U);
	int err;

	err = cg2900_fm_cmd(radio, CMD_AUP_SET_VOLUME, 1, &hw_vol,
			    NULL, NULL, 0);
	if (!err)
		radio->volume = vol_pct;
	return err;
}

static int cg2900_fm_apply_deemphasis(struct btcg2900_radio *radio, u8 deemph)
{
	u16 p = deemph;
	int err;

	err = cg2900_fm_cmd(radio, CMD_FMR_RP_SET_DEEMPHASIS, 1, &p,
			    NULL, NULL, 0);
	if (!err)
		radio->deemphasis = deemph;
	return err;
}

static int cg2900_fm_apply_audmode(struct btcg2900_radio *radio, u32 audmode)
{
	u16 p = (audmode == V4L2_TUNER_MODE_MONO) ? 0 : 2; /* 0=mono, 2=blend */
	int err;

	err = cg2900_fm_cmd(radio, CMD_FMR_RP_STEREO_SET_MODE, 1, &p,
			    NULL, NULL, 0);
	if (!err)
		radio->audmode = (audmode == V4L2_TUNER_MODE_MONO) ?
				 V4L2_TUNER_MODE_MONO : V4L2_TUNER_MODE_STEREO;
	return err;
}

static int cg2900_fm_apply_rds(struct btcg2900_radio *radio, bool enable)
{
	u16 p;
	int err;

	if (enable) {
		p = 16;
		cg2900_fm_cmd(radio, CMD_FMR_DP_BUFFER_SET_SIZE, 1, &p,
			      NULL, NULL, 0);
		p = 4;
		cg2900_fm_cmd(radio, CMD_FMR_DP_BUFFER_SET_THRESH, 1, &p,
			      NULL, NULL, 0);
		p = 0;
		cg2900_fm_cmd(radio, CMD_FMR_DP_SET_GROUP_REJ, 1, &p,
			      NULL, NULL, 0);
	}

	p = enable ? 1 : 0;
	err = cg2900_fm_cmd(radio, CMD_FMR_DP_SET_CONTROL, 1, &p,
			    NULL, NULL, 0);
	if (err)
		return err;

	radio->rds_enabled = enable;
	if (enable) {
		cg2900_rds_flush(radio);
		schedule_delayed_work(&radio->rds_work,
				      msecs_to_jiffies(CG2900_RDS_POLL_MS));
	} else {
		cancel_delayed_work(&radio->rds_work);
		cg2900_rds_flush(radio);
	}
	return 0;
}

static int cg2900_fm_start_i2s(struct btcg2900_radio *radio)
{
	static const u8 i2s_cfg[4] = { CG2900_MC_PORT_I2S, 0x11, 0x43, 0x01 };
	static const u8 fm_cfg[2] = { CG2900_MC_PORT_FM_RX_1, 0x30 };
	static const u8 create_cfg[4] = {
		0x00, CG2900_MC_PORT_FM_RX_1, CG2900_MC_PORT_I2S, 0x00
	};
	static const u8 start_cfg[3] = { 0x00, 0x01, 0x00 };
	u16 p;
	int err;

	if (!fm_i2s_enable)
		return 0;

	/* External SRC: parallel mode (2), up-convert (0) for 48 kHz I2S */
	p = 2;
	err = cg2900_fm_cmd(radio, CMD_AUP_EXT_SET_MODE, 1, &p, NULL, NULL, 0);
	if (err)
		return err;
	p = 0;
	err = cg2900_fm_cmd(radio, CMD_AUP_EXT_SET_CTRL, 1, &p, NULL, NULL, 0);
	if (err)
		return err;

	err = btcg2900_hci_vs_cmd(radio->bdev, CG2900_MC_VS_PORT_CONFIG,
				  i2s_cfg, sizeof(i2s_cfg));
	if (err)
		return err;
	err = btcg2900_hci_vs_cmd(radio->bdev, CG2900_MC_VS_PORT_CONFIG,
				  fm_cfg, sizeof(fm_cfg));
	if (err)
		return err;
	err = btcg2900_hci_vs_cmd(radio->bdev, CG2900_MC_VS_CREATE_STREAM,
				  create_cfg, sizeof(create_cfg));
	if (err)
		return err;
	err = btcg2900_hci_vs_cmd(radio->bdev, CG2900_MC_VS_STREAM_CONTROL,
				  start_cfg, sizeof(start_cfg));
	if (err) {
		static const u8 del_cfg[1] = { 0x00 };

		btcg2900_hci_vs_cmd(radio->bdev, CG2900_MC_VS_DELETE_STREAM,
				    del_cfg, sizeof(del_cfg));
		return err;
	}

	radio->i2s_active = true;
	return 0;
}

static void cg2900_fm_stop_i2s(struct btcg2900_radio *radio)
{
	static const u8 stop_cfg[3] = { 0x01, 0x01, 0x00 };
	static const u8 del_cfg[1] = { 0x00 };

	if (!radio->i2s_active)
		return;

	if (btcg2900_is_powered(radio->bdev)) {
		btcg2900_hci_vs_cmd(radio->bdev, CG2900_MC_VS_STREAM_CONTROL,
				    stop_cfg, sizeof(stop_cfg));
		btcg2900_hci_vs_cmd(radio->bdev, CG2900_MC_VS_DELETE_STREAM,
				    del_cfg, sizeof(del_cfg));
	}
	radio->i2s_active = false;
}

static int cg2900_radio_hw_power_on(struct btcg2900_radio *radio)
{
	u16 np = 0, ver[8] = { 0 };
	u16 blend_p[2] = { 0x0005, 0x0100 };
	u16 p;
	int err, i;

	err = cg2900_fm_simple(radio, FM_FN_ENABLE);
	if (err) {
		dev_err(radio->dev, "CG2900 FM enable failed (%d)\n", err);
		return err;
	}

	for (i = 0; i < ARRAY_SIZE(cg2900_fm_fw_files); i++) {
		err = cg2900_fm_upload_fw(radio, cg2900_fm_fw_files[i]);
		if (err)
			goto err_disable;
	}

	err = cg2900_fm_cmd(radio, CMD_GEN_POWERUP, 0, NULL, NULL, NULL,
			    IRPT_OP_SUCCEEDED | IRPT_WARM_BOOT_READY |
			    IRPT_COLD_BOOT_READY);
	if (err) {
		dev_err(radio->dev, "CG2900 FM powerup failed (%d)\n", err);
		goto err_disable;
	}

	if (cg2900_fm_cmd(radio, CMD_GEN_GET_VERSION, 0, NULL,
			  &np, ver, 0) == 0)
		dev_info(radio->dev,
			 "CG2900 Cobra FM ready (ver %04x %04x %04x %04x)\n",
			 ver[0], ver[1], ver[2], ver[3]);

	p = 0; /* IDLE */
	err = cg2900_fm_cmd(radio, CMD_GEN_GOTO_MODE, 1, &p, NULL, NULL,
			    IRPT_OP_SUCCEEDED);
	if (err)
		goto err_disable;

	p = 1; /* RX */
	err = cg2900_fm_cmd(radio, CMD_GEN_GOTO_MODE, 1, &p, NULL, NULL,
			    IRPT_OP_SUCCEEDED);
	if (err)
		goto err_disable;

	/* Wired 3.5 mm headset antenna */
	p = 1;
	cg2900_fm_cmd(radio, CMD_FMR_SET_ANTENNA, 1, &p, NULL, NULL,
		      IRPT_OP_SUCCEEDED);

	/* 50 kHz internal channel grid */
	p = 0;
	cg2900_fm_cmd(radio, CMD_FMR_TN_SET_GRID, 1, &p, NULL, NULL, 0);

	radio->band_idx = 0xff; /* force initial band programming */
	err = cg2900_fm_set_band(radio, radio->freq_khz >= 87500 ? 0 : 2);
	if (err)
		goto err_disable;

	cg2900_fm_cmd(radio, CMD_FMR_RP_STEREO_BLENDING_RSSI, 2, blend_p,
		      NULL, NULL, 0);
	cg2900_fm_apply_deemphasis(radio, radio->deemphasis);
	cg2900_fm_apply_audmode(radio, radio->audmode);
	cg2900_fm_apply_volume(radio, radio->volume);
	cg2900_fm_apply_mute(radio, radio->muted);

	err = cg2900_fm_tune_khz(radio, radio->freq_khz);
	if (err)
		goto err_disable;

	err = cg2900_fm_start_i2s(radio);
	if (err)
		dev_warn(radio->dev,
			 "CG2900 FM PG2 I2S stream setup failed (%d); tuner/RDS still active\n",
			 err);

	WRITE_ONCE(radio->hw_up, true);
	cg2900_fm_apply_rds(radio, radio->rds_enabled);
	return 0;

err_disable:
	cg2900_fm_simple(radio, FM_FN_DISABLE);
	return err;
}

static void cg2900_radio_hw_power_off(struct btcg2900_radio *radio)
{
	WRITE_ONCE(radio->hw_up, false);
	cancel_delayed_work(&radio->rds_work);
	cg2900_fm_stop_i2s(radio);
	if (btcg2900_is_powered(radio->bdev))
		cg2900_fm_simple(radio, FM_FN_DISABLE);
	cg2900_rds_flush(radio);
}

/* V4L2 controls */
static int cg2900_radio_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct btcg2900_radio *radio =
		container_of(ctrl->handler, struct btcg2900_radio, ctrl_hdl);

	switch (ctrl->id) {
	case V4L2_CID_AUDIO_MUTE:
		radio->muted = ctrl->val != 0;
		return radio->hw_up ? cg2900_fm_apply_mute(radio, radio->muted) : 0;
	case V4L2_CID_AUDIO_VOLUME:
		radio->volume = ctrl->val;
		return radio->hw_up ? cg2900_fm_apply_volume(radio, radio->volume) : 0;
	case V4L2_CID_TUNE_DEEMPHASIS:
		radio->deemphasis = ctrl->val;
		return radio->hw_up ? cg2900_fm_apply_deemphasis(radio, radio->deemphasis) : 0;
	case V4L2_CID_RDS_RECEPTION:
		radio->rds_enabled = ctrl->val != 0;
		return radio->hw_up ? cg2900_fm_apply_rds(radio, radio->rds_enabled) : 0;
	default:
		return -EINVAL;
	}
}

static const struct v4l2_ctrl_ops cg2900_radio_ctrl_ops = {
	.s_ctrl = cg2900_radio_s_ctrl,
};

/* V4L2 ioctl operations */
static int cg2900_vidioc_querycap(struct file *file, void *priv,
				  struct v4l2_capability *cap)
{
	struct btcg2900_radio *radio = video_drvdata(file);

	strscpy(cap->driver, CG2900_RADIO_NAME, sizeof(cap->driver));
	strscpy(cap->card, "ST-Ericsson CG2900 FM Radio", sizeof(cap->card));
	snprintf(cap->bus_info, sizeof(cap->bus_info), "platform:%s",
		 dev_name(radio->dev));
	return 0;
}

static int cg2900_vidioc_g_tuner(struct file *file, void *priv,
				 struct v4l2_tuner *tuner)
{
	struct btcg2900_radio *radio = video_drvdata(file);
	u16 np = 0, rssi_p[8] = { 0 }, st_p[8] = { 0 };
	u32 sig;
	int err;

	if (tuner->index != 0)
		return -EINVAL;

	strscpy(tuner->name, "CG2900 FM", sizeof(tuner->name));
	tuner->type = V4L2_TUNER_RADIO;
	tuner->capability = CG2900_TUNER_CAPS;
	tuner->rangelow = CG2900_FREQ_MIN_KHZ * FREQ_MUL_KHZ;
	tuner->rangehigh = CG2900_FREQ_MAX_KHZ * FREQ_MUL_KHZ;
	tuner->audmode = radio->audmode;
	tuner->rxsubchans = V4L2_TUNER_SUB_MONO | V4L2_TUNER_SUB_RDS;
	tuner->signal = 0;
	tuner->afc = 0;

	if (!radio->hw_up)
		return 0;

	err = cg2900_fm_cmd(radio, CMD_FMR_RP_GET_RSSI, 0, NULL,
			    &np, rssi_p, 0);
	if (err)
		return err;

	err = cg2900_fm_cmd(radio, CMD_FMR_RP_GET_STATE, 0, NULL,
			    &np, st_p, 0);
	if (err)
		return err;

	/*
	 * CG2900 Cobra FM reports RSSI roughly in 0..1800 across noise floor to
	 * strong local broadcast stations; scale linearly into V4L2 0..65535.
	 */
	sig = (u32)rssi_p[0] * 36U;
	tuner->signal = min_t(u32, sig, 0xFFFFU);
	tuner->rxsubchans = (st_p[1] ? V4L2_TUNER_SUB_STEREO :
				       V4L2_TUNER_SUB_MONO) |
			    V4L2_TUNER_SUB_RDS;
	return 0;
}

static int cg2900_vidioc_s_tuner(struct file *file, void *priv,
				 const struct v4l2_tuner *tuner)
{
	struct btcg2900_radio *radio = video_drvdata(file);
	u32 mode;

	if (tuner->index != 0)
		return -EINVAL;

	mode = (tuner->audmode == V4L2_TUNER_MODE_MONO) ?
	       V4L2_TUNER_MODE_MONO : V4L2_TUNER_MODE_STEREO;
	if (!radio->hw_up) {
		radio->audmode = mode;
		return 0;
	}

	return cg2900_fm_apply_audmode(radio, mode);
}

static int cg2900_vidioc_g_frequency(struct file *file, void *priv,
				     struct v4l2_frequency *freq)
{
	struct btcg2900_radio *radio = video_drvdata(file);

	if (freq->tuner != 0)
		return -EINVAL;

	freq->type = V4L2_TUNER_RADIO;
	freq->frequency = radio->freq_khz * FREQ_MUL_KHZ;
	return 0;
}

static int cg2900_vidioc_s_frequency(struct file *file, void *priv,
				     const struct v4l2_frequency *freq)
{
	struct btcg2900_radio *radio = video_drvdata(file);
	u32 f, freq_khz;

	if (freq->tuner != 0 || freq->type != V4L2_TUNER_RADIO)
		return -EINVAL;

	f = clamp_t(u32, freq->frequency,
		    CG2900_FREQ_MIN_KHZ * FREQ_MUL_KHZ,
		    CG2900_FREQ_MAX_KHZ * FREQ_MUL_KHZ);
	freq_khz = DIV_ROUND_CLOSEST(f, FREQ_MUL_KHZ * CG2900_FREQ_STEP_KHZ) *
		   CG2900_FREQ_STEP_KHZ;

	if (!radio->hw_up) {
		radio->freq_khz = clamp(freq_khz, CG2900_FREQ_MIN_KHZ,
					CG2900_FREQ_MAX_KHZ);
		return 0;
	}

	return cg2900_fm_tune_khz(radio, freq_khz);
}

static int cg2900_vidioc_enum_freq_bands(struct file *file, void *priv,
					 struct v4l2_frequency_band *band)
{
	if (band->tuner != 0 || band->index >= ARRAY_SIZE(cg2900_v4l2_bands))
		return -EINVAL;

	*band = cg2900_v4l2_bands[band->index];
	return 0;
}

static int cg2900_vidioc_s_hw_freq_seek(struct file *file, void *priv,
					const struct v4l2_hw_freq_seek *seek)
{
	struct btcg2900_radio *radio = video_drvdata(file);
	u32 low_khz, high_khz, step_khz, orig_khz, cur_khz;
	u32 max_steps, steps;
	int err = 0;

	if (seek->tuner != 0 || seek->type != V4L2_TUNER_RADIO)
		return -EINVAL;

	if (file->f_flags & O_NONBLOCK)
		return -EWOULDBLOCK;

	if (seek->rangelow || seek->rangehigh) {
		if (seek->rangelow > seek->rangehigh ||
		    seek->rangelow < CG2900_FREQ_MIN_KHZ * FREQ_MUL_KHZ ||
		    seek->rangehigh > CG2900_FREQ_MAX_KHZ * FREQ_MUL_KHZ)
			return -EINVAL;
		low_khz = DIV_ROUND_UP(seek->rangelow,
				       FREQ_MUL_KHZ * CG2900_FREQ_STEP_KHZ) *
			  CG2900_FREQ_STEP_KHZ;
		high_khz = (seek->rangehigh /
			    (FREQ_MUL_KHZ * CG2900_FREQ_STEP_KHZ)) *
			   CG2900_FREQ_STEP_KHZ;
		if (low_khz > high_khz)
			return -EINVAL;
	} else {
		const struct cg2900_band_cfg *b =
			&cg2900_bands[radio->band_idx < ARRAY_SIZE(cg2900_bands) ?
				      radio->band_idx : 0];
		low_khz = b->low_khz;
		high_khz = b->high_khz;
	}

	if (seek->spacing == 0) {
		step_khz = 100;
	} else {
		/* spacing is in Hz */
		step_khz = DIV_ROUND_CLOSEST(seek->spacing, 1000U * CG2900_FREQ_STEP_KHZ) *
			   CG2900_FREQ_STEP_KHZ;
		step_khz = clamp(step_khz, 50U, 200U);
	}

	if (!radio->hw_up)
		return -ENODEV;

	orig_khz = radio->freq_khz;
	cur_khz = clamp(orig_khz, low_khz, high_khz);
	max_steps = (high_khz - low_khz) / step_khz + 1;

	for (steps = 0; steps < max_steps; steps++) {
		u16 np = 0, rssi_p[8] = { 0 }, st_p[8] = { 0 };

		if (signal_pending(current)) {
			err = -ERESTARTSYS;
			break;
		}

		if (seek->seek_upward) {
			if (cur_khz + step_khz <= high_khz) {
				cur_khz += step_khz;
			} else if (seek->wrap_around) {
				cur_khz = low_khz;
			} else {
				err = -ENODATA;
				break;
			}
		} else {
			if (cur_khz >= low_khz + step_khz) {
				cur_khz -= step_khz;
			} else if (seek->wrap_around) {
				cur_khz = high_khz;
			} else {
				err = -ENODATA;
				break;
			}
		}

		err = cg2900_fm_tune_khz(radio, cur_khz);
		if (err)
			break;

		msleep(20);

		if (cg2900_fm_cmd(radio, CMD_FMR_RP_GET_RSSI, 0, NULL,
				  &np, rssi_p, 0) == 0 &&
		    cg2900_fm_cmd(radio, CMD_FMR_RP_GET_STATE, 0, NULL,
				  &np, st_p, 0) == 0) {
			if (rssi_p[0] >= fm_seek_rssi || st_p[1])
				return 0;
		}

		if (cur_khz == orig_khz) {
			err = -ENODATA;
			break;
		}
	}

	if (err == 0)
		err = -ENODATA;

	/* Restore original frequency when seek finds nothing */
	cg2900_fm_tune_khz(radio, orig_khz);
	return err;
}

static const struct v4l2_ioctl_ops cg2900_radio_ioctl_ops = {
	.vidioc_querycap		= cg2900_vidioc_querycap,
	.vidioc_g_tuner			= cg2900_vidioc_g_tuner,
	.vidioc_s_tuner			= cg2900_vidioc_s_tuner,
	.vidioc_g_frequency		= cg2900_vidioc_g_frequency,
	.vidioc_s_frequency		= cg2900_vidioc_s_frequency,
	.vidioc_enum_freq_bands		= cg2900_vidioc_enum_freq_bands,
	.vidioc_s_hw_freq_seek		= cg2900_vidioc_s_hw_freq_seek,
	.vidioc_subscribe_event		= v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event	= v4l2_event_unsubscribe,
};

/* V4L2 file operations */
static int cg2900_radio_open(struct file *file)
{
	struct btcg2900_radio *radio = video_drvdata(file);
	int err;

	mutex_lock(&radio->lock);

	err = v4l2_fh_open(file);
	if (err)
		goto out_unlock;

	if (radio->users == 0) {
		err = btcg2900_fm_acquire_v4l2(radio->bdev);
		if (err) {
			v4l2_fh_release(file);
			goto out_unlock;
		}

		err = cg2900_radio_hw_power_on(radio);
		if (err) {
			btcg2900_fm_release_v4l2(radio->bdev);
			v4l2_fh_release(file);
			goto out_unlock;
		}
	}

	radio->users++;

out_unlock:
	mutex_unlock(&radio->lock);
	return err;
}

static int cg2900_radio_release(struct file *file)
{
	struct btcg2900_radio *radio = video_drvdata(file);
	bool last = false;

	mutex_lock(&radio->lock);
	if (radio->users > 0 && --radio->users == 0) {
		last = true;
		cg2900_radio_hw_power_off(radio);
		btcg2900_fm_release_v4l2(radio->bdev);
	}
	v4l2_fh_release(file);
	mutex_unlock(&radio->lock);

	if (last)
		cancel_delayed_work_sync(&radio->rds_work);

	return 0;
}

static ssize_t cg2900_radio_read(struct file *file, char __user *buf,
				 size_t count, loff_t *ppos)
{
	struct btcg2900_radio *radio = video_drvdata(file);
	unsigned int copied = 0;
	size_t blocks;
	int err;

	if (count < sizeof(struct v4l2_rds_data))
		return -EINVAL;

	blocks = count / sizeof(struct v4l2_rds_data);

	while (kfifo_is_empty(&radio->rds_fifo)) {
		if (!READ_ONCE(radio->hw_up))
			return -ENODEV;
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(radio->rds_wq,
					     !kfifo_is_empty(&radio->rds_fifo) ||
					     !READ_ONCE(radio->hw_up)))
			return -ERESTARTSYS;
	}

	while (blocks--) {
		struct v4l2_rds_data d;
		unsigned long flags;
		bool got;

		spin_lock_irqsave(&radio->rds_lock, flags);
		got = kfifo_get(&radio->rds_fifo, &d);
		spin_unlock_irqrestore(&radio->rds_lock, flags);
		if (!got)
			break;

		err = copy_to_user(buf + copied, &d, sizeof(d));
		if (err)
			return copied ? copied : -EFAULT;
		copied += sizeof(d);
	}

	return copied;
}

static __poll_t cg2900_radio_poll(struct file *file, poll_table *wait)
{
	struct btcg2900_radio *radio = video_drvdata(file);
	__poll_t mask = v4l2_ctrl_poll(file, wait);

	poll_wait(file, &radio->rds_wq, wait);
	if (!kfifo_is_empty(&radio->rds_fifo))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (!READ_ONCE(radio->hw_up))
		mask |= EPOLLHUP;
	return mask;
}

static const struct v4l2_file_operations cg2900_radio_fops = {
	.owner		= THIS_MODULE,
	.open		= cg2900_radio_open,
	.release	= cg2900_radio_release,
	.read		= cg2900_radio_read,
	.poll		= cg2900_radio_poll,
	.unlocked_ioctl	= video_ioctl2,
};

int btcg2900_radio_register(struct btcg2900_dev *bdev,
			    struct btcg2900_radio **out)
{
	struct device *dev = btcg2900_dev(bdev);
	struct btcg2900_radio *radio;
	int err;

	radio = kzalloc(sizeof(*radio), GFP_KERNEL);
	if (!radio)
		return -ENOMEM;

	radio->bdev = bdev;
	radio->dev = dev;
	mutex_init(&radio->lock);
	spin_lock_init(&radio->rx_lock);
	spin_lock_init(&radio->rds_lock);
	init_completion(&radio->resp_comp);
	init_completion(&radio->irq_comp);
	init_waitqueue_head(&radio->rds_wq);
	INIT_KFIFO(radio->rds_fifo);
	INIT_DELAYED_WORK(&radio->rds_work, cg2900_rds_work_fn);

	radio->freq_khz = 87500;
	radio->band_idx = 0;
	radio->audmode = V4L2_TUNER_MODE_STEREO;
	radio->muted = false;
	radio->volume = 100;
	radio->deemphasis = V4L2_DEEMPHASIS_50_uS;
	radio->rds_enabled = true;

	err = v4l2_device_register(dev, &radio->v4l2_dev);
	if (err) {
		dev_err(dev, "Failed to register V4L2 radio device (%d)\n", err);
		goto err_free;
	}

	v4l2_ctrl_handler_init(&radio->ctrl_hdl, 4);
	v4l2_ctrl_new_std(&radio->ctrl_hdl, &cg2900_radio_ctrl_ops,
			  V4L2_CID_AUDIO_MUTE, 0, 1, 1, 0);
	v4l2_ctrl_new_std(&radio->ctrl_hdl, &cg2900_radio_ctrl_ops,
			  V4L2_CID_AUDIO_VOLUME, 0, 100, 1, 100);
	v4l2_ctrl_new_std_menu(&radio->ctrl_hdl, &cg2900_radio_ctrl_ops,
			       V4L2_CID_TUNE_DEEMPHASIS,
			       V4L2_DEEMPHASIS_75_uS, 0,
			       V4L2_DEEMPHASIS_50_uS);
	v4l2_ctrl_new_std(&radio->ctrl_hdl, &cg2900_radio_ctrl_ops,
			  V4L2_CID_RDS_RECEPTION, 0, 1, 1, 1);
	if (radio->ctrl_hdl.error) {
		err = radio->ctrl_hdl.error;
		dev_err(dev, "Failed to init V4L2 radio controls (%d)\n", err);
		goto err_ctrl;
	}
	radio->v4l2_dev.ctrl_handler = &radio->ctrl_hdl;

	strscpy(radio->vdev.name, CG2900_RADIO_NAME, sizeof(radio->vdev.name));
	radio->vdev.v4l2_dev = &radio->v4l2_dev;
	radio->vdev.fops = &cg2900_radio_fops;
	radio->vdev.ioctl_ops = &cg2900_radio_ioctl_ops;
	radio->vdev.release = video_device_release_empty;
	radio->vdev.lock = &radio->lock;
	radio->vdev.device_caps = V4L2_CAP_RADIO | V4L2_CAP_TUNER |
				  V4L2_CAP_HW_FREQ_SEEK |
				  V4L2_CAP_RDS_CAPTURE |
				  V4L2_CAP_READWRITE;
	video_set_drvdata(&radio->vdev, radio);

	err = video_register_device(&radio->vdev, VFL_TYPE_RADIO, -1);
	if (err) {
		dev_err(dev, "Failed to register /dev/radio* (%d)\n", err);
		goto err_ctrl;
	}

	dev_info(dev, "ST-Ericsson CG2900 FM V4L2 radio registered as /dev/%s\n",
		 video_device_node_name(&radio->vdev));
	*out = radio;
	return 0;

err_ctrl:
	v4l2_ctrl_handler_free(&radio->ctrl_hdl);
	v4l2_device_unregister(&radio->v4l2_dev);
err_free:
	kfree(radio);
	return err;
}

void btcg2900_radio_unregister(struct btcg2900_radio *radio)
{
	if (!radio)
		return;

	cancel_delayed_work_sync(&radio->rds_work);
	video_unregister_device(&radio->vdev);
	v4l2_ctrl_handler_free(&radio->ctrl_hdl);
	v4l2_device_unregister(&radio->v4l2_dev);
	kfree(radio);
}

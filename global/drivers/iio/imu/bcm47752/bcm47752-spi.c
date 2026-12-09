// SPDX-License-Identifier: GPL-2.0-only
/*
 * BCM47752 SPI transport: Broadcom SSI framing and the BBD byte pipe.
 *
 * The vendor stack exposed the pipe as /dev/ttyBCM.  This driver keeps the
 * pipe internal: TL frames go into a kfifo, the work item moves them over
 * SPI, and bytes coming back are fed to the TL decoder.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/kfifo.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>

#include "bcm47752.h"

#define SSI_MODE_FULL_DUPLEX	0x40
#define SSI_WRITE_TRANS		0x00
#define SSI_READ_TRANS		0x20
#define SSI_PCKT_2B_LENGTH	0x10

static const u8 bcm47752_default_mag[27] = {
	0x86, 0x54, 0x5b, 0x3f, 0xed, 0xde, 0x00, 0x45, 0xd2, 0x36, 0x98, 0x7b,
	0xf0, 0xa4, 0x00, 0xf9, 0xff, 0x1e, 0x3e, 0x29, 0xbe, 0xfc, 0x5f, 0xfd,
	0x0a, 0xb8, 0xf9,
};
#define SSI_FLOW_CONTROL	0x08

/* Same defaults as the vendor driver: full duplex, 2-byte length, 3 FC
 * retries.  The frame buffer holds one command byte, the length and payload,
 * plus the flow-control field.
 */
#define SSI_PCKT_LEN		2
#define SSI_FC_LEN		2
#define SSI_CTRL_LEN		(SSI_PCKT_LEN + SSI_FC_LEN + 1)
#define SSI_FRAME_DATA		(BCM47752_SPI_FRAME_MAX - SSI_CTRL_LEN)
#define SSI_TX_CTRL		(SSI_MODE_FULL_DUPLEX | SSI_PCKT_2B_LENGTH | \
				 SSI_WRITE_TRANS | SSI_FLOW_CONTROL)
#define SSI_RX_CTRL		(SSI_MODE_FULL_DUPLEX | SSI_PCKT_2B_LENGTH | \
				 SSI_READ_TRANS)

static inline u16 ssi_get_len(unsigned char ctrl, const u8 *data)
{
	if (ctrl & SSI_PCKT_2B_LENGTH)
		return get_unaligned_le16(data);
	return data[0];
}

static inline void ssi_set_len(unsigned char ctrl, u8 *data, u16 len)
{
	if (ctrl & SSI_PCKT_2B_LENGTH)
		put_unaligned_le16(len, data);
	else
		data[0] = len;
}

static int bcm47752_spi_sync(struct bcm47752 *priv, void *tx, void *rx,
			     int len, int bits)
{
	struct spi_transfer xfer = {
		.tx_buf = tx,
		.rx_buf = rx,
		.len = len,
		.bits_per_word = bits,
	};

	return spi_sync_transfer(priv->spi, &xfer, 1);
}

static void bcm47752_feed(struct bcm47752 *priv, const u8 *data, size_t len)
{
	size_t i;

	for (i = 0; i < len; i++)
		bcm47752_tl_rx_byte(priv, data[i]);
}

/* Receive one SSI frame.  The payload starts after the status byte and the
 * two-byte length field.
 */
static int bcm47752_ssi_rx(struct bcm47752 *priv, size_t *length)
{
	u8 *tx = priv->tx_frame;
	u8 *rx = priv->rx_frame;
	u16 payload, xfer;

	/* Ask for the packet length first. */
	tx[0] = SSI_RX_CTRL;
	ssi_set_len(SSI_RX_CTRL, tx + 1, 0);
	if (bcm47752_spi_sync(priv, tx, rx, 1 + SSI_PCKT_LEN, 8))
		return -EIO;

	payload = ssi_get_len(SSI_RX_CTRL, rx + 1);
	if (!payload)
		payload = 254;
	if (payload > SSI_FRAME_DATA)
		payload = SSI_FRAME_DATA;

	xfer = payload + 1 + SSI_PCKT_LEN;
	tx[0] = SSI_RX_CTRL;
	ssi_set_len(SSI_RX_CTRL, tx + 1, 0);
	memset(tx + 1 + SSI_PCKT_LEN, 0, payload);
	if (bcm47752_spi_sync(priv, tx, rx, xfer, 8))
		return -EIO;

	payload = ssi_get_len(SSI_RX_CTRL, rx + 1);
	if (payload > SSI_FRAME_DATA)
		payload = SSI_FRAME_DATA;
	*length = payload;
	return 0;
}

/* Send one SSI frame.  In full duplex the same transfer can carry received
 * bytes, so they are fed back into the TL decoder here too.
 */
static int bcm47752_ssi_tx(struct bcm47752 *priv, const u8 *data, int length)
{
	u8 *tx = priv->tx_frame;
	u8 *rx = priv->rx_frame;
	int bits = 8;
	int ret = 0, retry = 20;
	u16 mwrite = length, nread = 0;
	u16 bwritten;

	do {
		int xfer;

		tx[0] = SSI_TX_CTRL;
		ssi_set_len(SSI_TX_CTRL, tx + 1, mwrite);
		memcpy(tx + 1 + SSI_PCKT_LEN, data, mwrite);
		/* Clear the flow-control field. */
		ssi_set_len(SSI_TX_CTRL, tx + 1 + SSI_PCKT_LEN + mwrite, 0);

		xfer = max(mwrite, nread) + SSI_CTRL_LEN;
		ret = bcm47752_spi_sync(priv, tx, rx, xfer, bits);
		if (ret)
			break;

		/* Full-duplex read, mirroring the vendor driver's buffer
		 * bookkeeping: the first part is interleaved with the bytes
		 * we sent, the rest follows after the flow-control field.
		 */
		{
			const u8 *data_p = rx + 1 + SSI_PCKT_LEN;
			u16 bytes = max(mwrite, nread);

			nread = ssi_get_len(SSI_TX_CTRL, rx + 1);
			if (nread > SSI_FRAME_DATA)
				nread = SSI_FRAME_DATA;
			if (mwrite < nread) {
				bcm47752_feed(priv, data_p, mwrite);
				nread -= mwrite;
				bytes -= mwrite;
				data_p += mwrite + SSI_FC_LEN;
			} else {
				bytes = nread;
				nread = 0;
			}
			if (bytes)
				bcm47752_feed(priv, data_p, bytes);
		}

		bwritten = ssi_get_len(SSI_TX_CTRL,
				       rx + 1 + SSI_PCKT_LEN + mwrite);
		if (mwrite < bwritten) {
			ret = -EIO;
			break;
		}
		if (mwrite == bwritten)
			break;
		if (!bwritten)
			usleep_range(200, 400);
		mwrite -= bwritten;
		memmove(tx + 1 + SSI_PCKT_LEN,
			tx + 1 + SSI_PCKT_LEN + bwritten, mwrite);
	} while (--retry > 0);

	return ret;
}

static bool bcm47752_hello(struct bcm47752 *priv)
{
	int count = 0;

	gpiod_set_raw_value(priv->mcu_req, 1);
	while (!gpiod_get_raw_value(priv->mcu_resp)) {
		if (count++ > 100) {
			gpiod_set_raw_value(priv->mcu_req, 0);
			dev_err_ratelimited(priv->dev,
					    "MCU_REQ/MCU_RESP timeout\n");
			return false;
		}
		if (count <= 100)
			udelay(1000);
		if (count % 20 == 0) {
			gpiod_set_raw_value(priv->mcu_req, 0);
			mdelay(1);
			gpiod_set_raw_value(priv->mcu_req, 1);
			mdelay(1);
		}
	}
	return true;
}

static void bcm47752_bye(struct bcm47752 *priv)
{
	gpiod_set_raw_value(priv->mcu_req, 0);
}

void bcm47752_tl_write(struct bcm47752 *priv, const u8 *buf, size_t len)
{
	size_t written;

	if (priv->dbg_tx < 24) {
		dev_info(priv->dev, "tl tx[%u] %zu: %*ph", priv->dbg_tx, len,
			 (int)min_t(size_t, len, 24), buf);
		priv->dbg_tx++;
	}
	written = kfifo_in(&priv->tx_fifo, buf, len);
	if (written != len)
		dev_err_ratelimited(priv->dev, "TL TX fifo overrun\n");
	bcm47752_queue_rx(priv);
}

void bcm47752_queue_rx(struct bcm47752 *priv)
{
	if (!priv->suspended)
		queue_work(priv->wq, &priv->rx_work);
}

static void bcm47752_rx_work(struct work_struct *work)
{
	struct bcm47752 *priv = container_of(work, struct bcm47752, rx_work);
	unsigned long flags;
	size_t avail;

	if (!bcm47752_hello(priv))
		return;

	do {
		if (gpiod_get_raw_value(priv->host_req)) {
			size_t len;

			if (bcm47752_ssi_rx(priv, &len) == 0 && len) {
				if (priv->dbg_rx < 24) {
					dev_info(priv->dev,
						 "ssi rx[%u] %zu: %*ph",
						 priv->dbg_rx, len,
						 (int)min_t(size_t, len, 24),
						 priv->rx_frame + 1 +
						 SSI_PCKT_LEN);
					priv->dbg_rx++;
				}
				bcm47752_feed(priv, priv->rx_frame + 1 +
					      SSI_PCKT_LEN, len);
			}
		}

		avail = kfifo_len(&priv->tx_fifo);
		while (avail) {
			size_t n = min(avail, BCM47752_TL_MAX_FRAME * 2 + 8);

			n = kfifo_out(&priv->tx_fifo, priv->tx_chunk, n);
			if (bcm47752_ssi_tx(priv, priv->tx_chunk, n))
				break;
			avail = kfifo_len(&priv->tx_fifo);
		}
	} while (!priv->suspended &&
		 (gpiod_get_raw_value(priv->host_req) ||
		  kfifo_len(&priv->tx_fifo)));

	bcm47752_bye(priv);

	spin_lock_irqsave(&priv->irq_lock, flags);
	if (!priv->suspended && !atomic_xchg(&priv->irq_enabled, 1))
		enable_irq(priv->spi->irq);
	spin_unlock_irqrestore(&priv->irq_lock, flags);
}

static irqreturn_t bcm47752_irq(int irq, void *data)
{
	struct bcm47752 *priv = data;
	unsigned long flags;

	if (!gpiod_get_raw_value(priv->host_req))
		return IRQ_HANDLED;

	spin_lock_irqsave(&priv->irq_lock, flags);
	if (atomic_xchg(&priv->irq_enabled, 0))
		disable_irq_nosync(irq);
	spin_unlock_irqrestore(&priv->irq_lock, flags);

	if (!priv->suspended)
		queue_work(priv->wq, &priv->rx_work);

	return IRQ_HANDLED;
}

static void bcm47752_timer_work(struct work_struct *work)
{
	struct bcm47752 *priv = container_of(to_delayed_work(work),
					     struct bcm47752, timer_work);

	mutex_lock(&priv->lock);
	bcm47752_tl_tick(priv);
	bcm47752_fw_tick(priv);
	mutex_unlock(&priv->lock);

	schedule_delayed_work(&priv->timer_work, msecs_to_jiffies(20));
}

static void bcm47752_parse_board(struct bcm47752 *priv)
{
	struct device_node *np = priv->dev->of_node;
	u32 v;

	if (!np)
		return;
	if (!of_property_read_u32(np, "brcm,ap-type", &v))
		priv->ap_info[0] = v;
	if (!of_property_read_u32(np, "brcm,ap-rev", &v))
		priv->ap_info[1] = v;
	if (!of_property_read_u32(np, "brcm,acc-position", &v))
		priv->formation[0] = priv->formation[1] = v;
	if (!of_property_read_u32(np, "brcm,mag-position", &v))
		priv->formation[2] = v;
	if (!of_property_read_u32(np, "brcm,glass-type", &v))
		priv->glass = v;
	if (!of_property_read_u32(np, "brcm,prox-near", &v))
		priv->prox_near = v;
	of_property_read_u8_array(np, "brcm,mag-array", priv->mag_array, 27);
}

static int bcm47752_probe(struct spi_device *spi)
{
	struct bcm47752 *priv;
	int ret;

	priv = devm_kzalloc(&spi->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = &spi->dev;
	priv->spi = spi;
	mutex_init(&priv->lock);
	spin_lock_init(&priv->irq_lock);
	spin_lock_init(&priv->tx_lock);
	init_completion(&priv->fw_ready);
	INIT_LIST_HEAD(&priv->tl.inflight);
	INIT_WORK(&priv->rx_work, bcm47752_rx_work);
	INIT_DELAYED_WORK(&priv->timer_work, bcm47752_timer_work);
	atomic_set(&priv->irq_enabled, 0);

	ret = kfifo_alloc(&priv->tx_fifo, BCM47752_TX_FIFO, GFP_KERNEL);
	if (ret)
		return ret;

	priv->tx_frame = devm_kzalloc(&spi->dev, BCM47752_SPI_FRAME_MAX,
				      GFP_KERNEL);
	priv->rx_frame = devm_kzalloc(&spi->dev, BCM47752_SPI_FRAME_MAX,
				      GFP_KERNEL);
	priv->tx_chunk = devm_kzalloc(&spi->dev,
				      BCM47752_TL_MAX_FRAME * 2 + 8,
				      GFP_KERNEL);
	if (!priv->tx_frame || !priv->rx_frame || !priv->tx_chunk) {
		ret = -ENOMEM;
		goto err_free_fifo;
	}

	priv->host_req = devm_gpiod_get(&spi->dev, "host-req", GPIOD_IN);
	if (IS_ERR(priv->host_req)) {
		ret = PTR_ERR(priv->host_req);
		goto err_free_fifo;
	}
	priv->mcu_req = devm_gpiod_get(&spi->dev, "mcu-req", GPIOD_ASIS);
	if (IS_ERR(priv->mcu_req)) {
		ret = PTR_ERR(priv->mcu_req);
		goto err_free_fifo;
	}
	priv->mcu_resp = devm_gpiod_get(&spi->dev, "mcu-resp", GPIOD_IN);
	if (IS_ERR(priv->mcu_resp)) {
		ret = PTR_ERR(priv->mcu_resp);
		goto err_free_fifo;
	}
	priv->gps_pwr_en = devm_gpiod_get(&spi->dev, "gps-pwr-en",
					  GPIOD_ASIS);
	if (IS_ERR(priv->gps_pwr_en)) {
		ret = PTR_ERR(priv->gps_pwr_en);
		goto err_free_fifo;
	}
	priv->batch_wake = devm_gpiod_get_optional(&spi->dev, "batch-wake",
						   GPIOD_ASIS);
	if (IS_ERR(priv->batch_wake)) {
		ret = PTR_ERR(priv->batch_wake);
		goto err_free_fifo;
	}

	priv->vdd = devm_regulator_get_optional(&spi->dev, "vdd_mcu_1p8");
	if (IS_ERR(priv->vdd)) {
		if (PTR_ERR(priv->vdd) != -ENODEV) {
			ret = PTR_ERR(priv->vdd);
			goto err_free_fifo;
		}
		priv->vdd = NULL;
	}

	gpiod_direction_output_raw(priv->mcu_req, 0);
	gpiod_direction_output_raw(priv->gps_pwr_en, 0);
	if (priv->batch_wake)
		gpiod_direction_output_raw(priv->batch_wake, 1);

	spi->mode = SPI_MODE_3;
	spi->bits_per_word = 8;
	ret = spi_setup(spi);
	if (ret)
		goto err_free_fifo;

	priv->wq = alloc_workqueue("bcm47752", WQ_HIGHPRI | WQ_UNBOUND, 1);
	if (!priv->wq) {
		ret = -ENOMEM;
		goto err_free_fifo;
	}

	priv->ap_info[0] = 0;
	priv->ap_info[1] = 26;
	priv->formation[0] = priv->formation[1] = priv->formation[2] = 7;
	priv->glass = 0;
	priv->prox_near = 3200;
	memcpy(priv->mag_array, bcm47752_default_mag,
	       sizeof(priv->mag_array));
	bcm47752_parse_board(priv);

	priv->tl.priv = priv;
	priv->fw.priv = priv;
	bcm47752_tl_init(priv);

	ret = devm_request_irq(&spi->dev, gpiod_to_irq(priv->host_req),
			       bcm47752_irq, IRQF_TRIGGER_HIGH,
			       "bcm47752", priv);
	if (ret)
		goto err_destroy_wq;

	disable_irq(gpiod_to_irq(priv->host_req));
	spi_set_drvdata(spi, priv);

	ret = bcm47752_iio_register(priv);
	if (ret)
		goto err_destroy_wq;

	ret = bcm47752_fw_load(priv);
	if (ret)
		goto err_destroy_wq;

	schedule_delayed_work(&priv->timer_work, msecs_to_jiffies(20));

	dev_info(priv->dev, "BCM47752 sensor hub probed\n");
	return 0;

err_destroy_wq:
	destroy_workqueue(priv->wq);
err_free_fifo:
	kfifo_free(&priv->tx_fifo);
	return ret;
}

static void bcm47752_remove(struct spi_device *spi)
{
	struct bcm47752 *priv = spi_get_drvdata(spi);

	cancel_delayed_work_sync(&priv->timer_work);
	priv->suspended = true;
	cancel_work_sync(&priv->rx_work);
	disable_irq(priv->spi->irq);
	bcm47752_fw_stop(priv);
	bcm47752_ssp_stop(priv);
	destroy_workqueue(priv->wq);
	kfifo_free(&priv->tx_fifo);
}

static const struct of_device_id bcm47752_of_match[] = {
	{ .compatible = "brcm,bcm47752" },
	{ }
};
MODULE_DEVICE_TABLE(of, bcm47752_of_match);

static const struct spi_device_id bcm47752_spi_ids[] = {
	{ "bcm47752", 0 },
	{ }
};
MODULE_DEVICE_TABLE(spi, bcm47752_spi_ids);

static struct spi_driver bcm47752_driver = {
	.driver = {
		.name = "bcm47752",
		.of_match_table = bcm47752_of_match,
	},
	.probe = bcm47752_probe,
	.remove = bcm47752_remove,
	.id_table = bcm47752_spi_ids,
};
module_spi_driver(bcm47752_driver);

MODULE_DESCRIPTION("Broadcom BCM47752 GNSS/sensor hub");
MODULE_LICENSE("GPL");

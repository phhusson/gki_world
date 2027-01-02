// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal raw NCI 2.0 I2C driver for STMicroelectronics ST21NFC/ST21NFCD.
 *
 * Unlike mainline st21nfca (SHDLC) and st-nci (NDLC), Android ST21NFC firmware
 * (e.g. FW 01.11.78.77 on Motorola Razr 2019 / olson) speaks plain NCI 2.0 over
 * I2C with 0x7e idle padding bytes and requires the proprietary enable command
 * (2f 02 02 02 01) followed by re-running CORE_INIT after the reset NTF.
 */

#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/nfc.h>
#include <linux/of.h>
#include <linux/skbuff.h>
#include <net/nfc/nci.h>
#include <net/nfc/nci_core.h>

#define ST21NFC_SUPPORTED_PROTOS \
	(NFC_PROTO_JEWEL_MASK | NFC_PROTO_MIFARE_MASK | \
	 NFC_PROTO_ISO14443_MASK | NFC_PROTO_ISO14443_B_MASK | \
	 NFC_PROTO_FELICA_MASK | NFC_PROTO_NFC_DEP_MASK)

#define ST21NFC_IDLE_BYTE	0x7e
#define ST21NFC_PROP_CORE_OID	0x02

struct st21nfc_nci {
	struct i2c_client *client;
	struct nci_dev *ndev;
	struct gpio_desc *gpiod_reset;
	struct clk *ref_clk;
	struct completion reset_done;
	u8 rx_buf[512];
	int rx_pos;
	int rx_len;
	bool irq_enabled;
	bool powered;
};

static int st21nfc_nci_rx_fill(struct st21nfc_nci *st)
{
	int n;

	n = i2c_master_recv(st->client, st->rx_buf, 64);
	if (n < 0) {
		usleep_range(1000, 3000);
		n = i2c_master_recv(st->client, st->rx_buf, 64);
	}
	if (n <= 0)
		return n ? n : -EAGAIN;

	st->rx_pos = 0;
	st->rx_len = n;
	return 0;
}

static int st21nfc_nci_rx_byte(struct st21nfc_nci *st, u8 *out, bool skip_idle)
{
	int tries;

	for (tries = 0; tries < 8; tries++) {
		while (st->rx_pos < st->rx_len) {
			u8 c = st->rx_buf[st->rx_pos++];

			if (skip_idle && c == ST21NFC_IDLE_BYTE)
				continue;
			*out = c;
			return 0;
		}
		if (st21nfc_nci_rx_fill(st) < 0)
			return -EAGAIN;
	}
	return -EAGAIN;
}

static int st21nfc_nci_i2c_read_pkt(struct st21nfc_nci *st,
				    struct sk_buff **out_skb)
{
	u8 buf[300];
	int i, need;
	struct sk_buff *skb;

	/* Skip leading 0x7e idle padding bytes until a valid NCI header byte. */
	for (;;) {
		if (st21nfc_nci_rx_byte(st, &buf[0], true) < 0)
			return -EAGAIN;
		if ((buf[0] & 0xe0) == 0x40 ||
		    (buf[0] & 0xe0) == 0x60 ||
		    (buf[0] & 0xe0) == 0x00)
			break;
	}

	if (st21nfc_nci_rx_byte(st, &buf[1], false) < 0 ||
	    st21nfc_nci_rx_byte(st, &buf[2], false) < 0)
		return -EIO;

	need = NCI_CTRL_HDR_SIZE + buf[2];
	if (need > (int)sizeof(buf))
		return -EBADMSG;

	for (i = NCI_CTRL_HDR_SIZE; i < need; i++) {
		if (st21nfc_nci_rx_byte(st, &buf[i], false) < 0)
			return -EIO;
	}

	skb = alloc_skb(need, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	skb_put_data(skb, buf, need);
	*out_skb = skb;
	return 0;
}

static irqreturn_t st21nfc_nci_irq_thread(int irq, void *data)
{
	struct st21nfc_nci *st = data;
	struct sk_buff *skb = NULL;
	int pkts = 0;

	if (!st->powered)
		return IRQ_HANDLED;

	while (st->powered && pkts < 16) {
		int rc = st21nfc_nci_i2c_read_pkt(st, &skb);

		if (rc)
			break;

		pkts++;
		if (skb->len >= 2 && skb->data[0] == 0x60 && skb->data[1] == 0x00)
			complete(&st->reset_done);

		nci_recv_frame(st->ndev, skb);
		skb = NULL;
	}

	return IRQ_HANDLED;
}

static int st21nfc_nci_open(struct nci_dev *ndev)
{
	struct st21nfc_nci *st = nci_get_drvdata(ndev);
	int rc;

	if (st->ref_clk) {
		rc = clk_prepare_enable(st->ref_clk);
		if (rc)
			return rc;
	}

	gpiod_set_value(st->gpiod_reset, 0);
	usleep_range(10000, 15000);
	gpiod_set_value(st->gpiod_reset, 1);
	usleep_range(80000, 85000);

	st->powered = true;
	if (!st->irq_enabled) {
		enable_irq(st->client->irq);
		st->irq_enabled = true;
	}
	return 0;
}

static int st21nfc_nci_close(struct nci_dev *ndev)
{
	struct st21nfc_nci *st = nci_get_drvdata(ndev);

	st->powered = false;
	if (st->irq_enabled) {
		disable_irq(st->client->irq);
		st->irq_enabled = false;
	}
	if (st->ref_clk)
		clk_disable_unprepare(st->ref_clk);
	return 0;
}

static int st21nfc_nci_send(struct nci_dev *ndev, struct sk_buff *skb)
{
	struct st21nfc_nci *st = nci_get_drvdata(ndev);
	int r;

	r = i2c_master_send(st->client, skb->data, skb->len);
	if (r < 0) {
		/* Retry once to wake ST21NFC from standby. */
		usleep_range(2000, 5000);
		r = i2c_master_send(st->client, skb->data, skb->len);
	}
	if (r >= 0 && r != skb->len)
		r = -EREMOTEIO;
	else if (r > 0)
		r = 0;

	kfree_skb(skb);
	return r;
}

static int st21nfc_nci_post_setup(struct nci_dev *ndev)
{
	struct st21nfc_nci *st = nci_get_drvdata(ndev);
	const u8 mode_enable[2] = { 0x02, 0x01 };
	const u8 init_v2[2] = { 0x00, 0x00 };
	int rc;

	reinit_completion(&st->reset_done);
	rc = nci_prop_cmd(ndev, ST21NFC_PROP_CORE_OID,
			  sizeof(mode_enable), mode_enable);
	if (rc) {
		dev_err(&st->client->dev, "enable NFC mode failed: %d\n", rc);
		return rc;
	}

	/* ST21NFC emits CORE_RESET_NTF (60 00 1f a0 01 ...) after mode enable. */
	if (wait_for_completion_timeout(&st->reset_done, msecs_to_jiffies(1000))) {
		msleep(20);
		rc = nci_core_cmd(ndev, NCI_OP_CORE_INIT_CMD,
				  sizeof(init_v2), init_v2);
		if (rc) {
			dev_err(&st->client->dev, "CORE_INIT after mode enable failed: %d\n", rc);
			return rc;
		}
		dev_info(&st->client->dev, "NFC mode enabled (NCI 2.0)\n");
	}

	return 0;
}

static const struct nci_ops st21nfc_nci_ops = {
	.open = st21nfc_nci_open,
	.close = st21nfc_nci_close,
	.send = st21nfc_nci_send,
	.post_setup = st21nfc_nci_post_setup,
};

static int st21nfc_nci_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct st21nfc_nci *st;
	int rc;

	if (!i2c_check_functionality(client->adapter, I2C_FUNC_I2C))
		return -ENODEV;

	st = devm_kzalloc(dev, sizeof(*st), GFP_KERNEL);
	if (!st)
		return -ENOMEM;

	st->client = client;
	init_completion(&st->reset_done);
	i2c_set_clientdata(client, st);

	st->gpiod_reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(st->gpiod_reset))
		return dev_err_probe(dev, PTR_ERR(st->gpiod_reset),
				     "failed to get reset GPIO\n");

	st->ref_clk = devm_clk_get_optional(dev, NULL);
	if (IS_ERR(st->ref_clk))
		return dev_err_probe(dev, PTR_ERR(st->ref_clk),
				     "failed to get reference clock\n");

	st->ndev = nci_allocate_device(&st21nfc_nci_ops,
				       ST21NFC_SUPPORTED_PROTOS,
				       0, 0);
	if (!st->ndev)
		return -ENOMEM;

	nci_set_parent_dev(st->ndev, dev);
	nci_set_drvdata(st->ndev, st);

	rc = devm_request_threaded_irq(dev, client->irq, NULL,
				       st21nfc_nci_irq_thread,
				       IRQF_TRIGGER_RISING | IRQF_ONESHOT |
				       IRQF_NO_AUTOEN,
				       "st21nfc_nci", st);
	if (rc) {
		dev_err(dev, "request_threaded_irq failed: %d\n", rc);
		goto err_free;
	}

	rc = nci_register_device(st->ndev);
	if (rc) {
		dev_err(dev, "nci_register_device failed: %d\n", rc);
		goto err_free;
	}

	dev_info(dev, "registered ST21NFC raw NCI 2.0 device\n");
	return 0;

err_free:
	nci_free_device(st->ndev);
	return rc;
}

static void st21nfc_nci_remove(struct i2c_client *client)
{
	struct st21nfc_nci *st = i2c_get_clientdata(client);

	st->powered = false;
	nci_unregister_device(st->ndev);
	nci_free_device(st->ndev);
}

static const struct of_device_id st21nfc_nci_of_match[] = {
	{ .compatible = "st,st21nfc-nci-i2c" },
	{ }
};
MODULE_DEVICE_TABLE(of, st21nfc_nci_of_match);

static struct i2c_driver st21nfc_nci_driver = {
	.driver = {
		.name = "st21nfc_nci_i2c",
		.of_match_table = st21nfc_nci_of_match,
	},
	.probe = st21nfc_nci_probe,
	.remove = st21nfc_nci_remove,
};

module_i2c_driver(st21nfc_nci_driver);

MODULE_DESCRIPTION("STMicroelectronics ST21NFC raw NCI 2.0 I2C driver");
MODULE_LICENSE("GPL");

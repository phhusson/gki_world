// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bluetooth HCI serdev driver for ST-Ericsson CG2900 / CG2905 / CG2910
 * connectivity controllers (UART H:4 transport).
 *
 * Implements the power-on reset sequence (GBF_ENA_RESET + shared PMU_EN
 * supply), HCI_OP_RESET autobaud handshake, chip revision identification,
 * patch/settings firmware download, BD_ADDR store, system reset, and
 * selftest polling per ST-Ericsson's CG2900 specification.
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/poll.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/serdev.h>
#include <linux/skbuff.h>
#include <linux/wait.h>

#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci.h>
#include <net/bluetooth/hci_core.h>

#include "hci_uart.h"
#include "btcg2900.h"

#define CG2900_MANUFACTURER			0x0030

#define CG2900_PG1_REV				0x0101
#define CG2900_PG2_REV				0x0200
#define CG2900_PG1_SPECIAL_REV			0x0700
#define CG2905_PG1_05_REV			0x1805
#define CG2905_PG2_REV				0x1806
#define CG2910_PG1_REV				0x1004
#define CG2910_PG1_05_REV			0x1005
#define CG2910_PG2_REV				0x1008

/* Vendor-specific HCI opcodes */
#define CG2900_OP_VS_READ_SELFTEST_RESULT	0xFC10
#define CG2900_OP_VS_STORE_IN_FS		0xFC22
#define CG2900_OP_VS_WRITE_FILE_BLOCK		0xFC2E
#define CG2900_OP_VS_POWER_SWITCH_OFF		0xFD40
#define CG2900_OP_VS_SYSTEM_RESET		0xFF12

#define CG2900_FS_USER_ID_BD_ADDR		0xFE
#define CG2900_EV_VS_WRITE_FILE_BLOCK_COMPLETE	0x60
#define CG2900_ERR_WRONG_SEQ			0xF1

#define CG2900_SELFTEST_SUCCESSFUL		0x00
#define CG2900_SELFTEST_FAILED			0x01
#define CG2900_SELFTEST_NOT_COMPLETED		0x02

#define CG2900_FW_MAX_CHUNK_SIZE		254
#define CG2900_DEFAULT_BAUDRATE			115200

#define CG2900_TX_ACTIVE			1
#define CG2900_TX_WAKEUP			2

#define CG2900_H4_FM_PKT			0x08
#define CG2900_FM_MAX_LEN			260
#define CG2900_FM_RXQ_MAX			64

#define CG2900_H4_GNSS_PKT			0x09
#define CG2900_GNSS_MAX_LEN			2048
#define CG2900_GNSS_RXQ_MAX			64

static bool debug_gnss;
module_param(debug_gnss, bool, 0644);
MODULE_PARM_DESC(debug_gnss, "Log CG2900 GNSS H:4 channel 0x09 traffic");

static bool debug_fm;
module_param(debug_fm, bool, 0644);
MODULE_PARM_DESC(debug_fm, "Log CG2900 FM H:4 channel 0x08 traffic");

struct btcg2900_dev {
	struct hci_dev		*hdev;
	struct serdev_device	*serdev;
	struct regulator	*vbat;
	struct regulator	*vdd;
	struct gpio_desc	*enable_gpio;

	struct work_struct	tx_work;
	unsigned long		tx_state;
	struct sk_buff_head	txq;
	struct sk_buff		*tx_skb;
	struct sk_buff		*rx_skb;

	struct miscdevice	gnss_misc;
	struct sk_buff_head	gnss_rxq;
	wait_queue_head_t	gnss_wq;
	bool			gnss_registered;

	struct miscdevice	fm_misc;
	struct sk_buff_head	fm_rxq;
	wait_queue_head_t	fm_wq;
	struct mutex		fm_lock;
	spinlock_t		fm_rx_lock;
	unsigned int		fm_raw_users;
	bool			fm_v4l2_active;
	bool			fm_registered;
	struct btcg2900_radio	*radio;

	struct hci_uart		hu;
	u16			hci_rev;
	u16			lmp_subver;
	bool			serdev_open;
	bool			powered;
};

static void btcg2900_tx_wakeup(struct btcg2900_dev *bdev);

static int btcg2900_recv_fm(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct btcg2900_dev *bdev = hci_get_drvdata(hdev);
	unsigned long flags;
	bool to_v4l2;

	if (debug_fm)
		bt_dev_info(hdev, "FM RX (%u): %*ph", skb->len,
			    min_t(unsigned int, skb->len, 48), skb->data);

	spin_lock_irqsave(&bdev->fm_rx_lock, flags);
	to_v4l2 = bdev->fm_v4l2_active && bdev->radio;
	spin_unlock_irqrestore(&bdev->fm_rx_lock, flags);

	if (to_v4l2) {
		btcg2900_radio_rx_pkt(bdev->radio, skb);
		return 0;
	}

	if (skb_queue_len(&bdev->fm_rxq) >= CG2900_FM_RXQ_MAX) {
		kfree_skb(skb);
		return -ENOBUFS;
	}

	skb_queue_tail(&bdev->fm_rxq, skb);
	wake_up_interruptible(&bdev->fm_wq);
	return 0;
}

int btcg2900_fm_acquire_v4l2(struct btcg2900_dev *bdev)
{
	unsigned long flags;
	int err = 0;

	mutex_lock(&bdev->fm_lock);
	if (!bdev->powered) {
		err = -ENODEV;
	} else if (bdev->fm_raw_users > 0) {
		err = -EBUSY;
	} else {
		spin_lock_irqsave(&bdev->fm_rx_lock, flags);
		bdev->fm_v4l2_active = true;
		spin_unlock_irqrestore(&bdev->fm_rx_lock, flags);
	}
	mutex_unlock(&bdev->fm_lock);
	return err;
}

void btcg2900_fm_release_v4l2(struct btcg2900_dev *bdev)
{
	unsigned long flags;

	mutex_lock(&bdev->fm_lock);
	spin_lock_irqsave(&bdev->fm_rx_lock, flags);
	bdev->fm_v4l2_active = false;
	spin_unlock_irqrestore(&bdev->fm_rx_lock, flags);
	mutex_unlock(&bdev->fm_lock);
}

bool btcg2900_is_powered(struct btcg2900_dev *bdev)
{
	return READ_ONCE(bdev->powered);
}

struct device *btcg2900_dev(struct btcg2900_dev *bdev)
{
	return &bdev->serdev->dev;
}

int btcg2900_fm_send_pkt(struct btcg2900_dev *bdev, const u8 *data, size_t len)
{
	struct sk_buff *skb;
	u8 *p;

	if (!bdev->powered)
		return -ENODEV;
	if (len == 0 || len > CG2900_FM_MAX_LEN)
		return -EINVAL;

	skb = bt_skb_alloc(len + 1, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	p = skb_put(skb, 1 + len);
	p[0] = CG2900_H4_FM_PKT;
	memcpy(p + 1, data, len);

	if (debug_fm)
		bt_dev_info(bdev->hdev, "FM TX (%zu): %*ph", len,
			    (int)min_t(size_t, len, 48), p + 1);

	hci_skb_pkt_type(skb) = CG2900_H4_FM_PKT;
	skb_queue_tail(&bdev->txq, skb);
	btcg2900_tx_wakeup(bdev);
	return 0;
}

int btcg2900_hci_vs_cmd(struct btcg2900_dev *bdev, u16 opcode,
			const u8 *params, u8 plen)
{
	struct sk_buff *skb;
	u8 st, vs_err;

	if (!bdev->powered)
		return -ENODEV;

	skb = hci_cmd_sync(bdev->hdev, opcode, plen, params,
			   msecs_to_jiffies(2000));
	if (IS_ERR(skb))
		return PTR_ERR(skb);

	st = skb->len >= 1 ? skb->data[0] : 0xff;
	vs_err = skb->len >= 2 ? skb->data[1] : 0;
	kfree_skb(skb);

	if (st || vs_err) {
		bt_dev_err(bdev->hdev,
			   "HCI VS 0x%04x failed (status=0x%02x vs_err=0x%02x)",
			   opcode, st, vs_err);
		return -EIO;
	}

	return 0;
}

static int btcg2900_recv_gnss(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct btcg2900_dev *bdev = hci_get_drvdata(hdev);

	if (debug_gnss)
		bt_dev_info(hdev, "GNSS RX (%u): %*ph", skb->len,
			    min_t(unsigned int, skb->len, 48), skb->data);

	if (skb_queue_len(&bdev->gnss_rxq) >= CG2900_GNSS_RXQ_MAX) {
		kfree_skb(skb);
		return -ENOBUFS;
	}

	skb_queue_tail(&bdev->gnss_rxq, skb);
	wake_up_interruptible(&bdev->gnss_wq);
	return 0;
}

static const struct h4_recv_pkt btcg2900_recv_pkts[] = {
	{ H4_RECV_ACL,   .recv = hci_recv_frame },
	{ H4_RECV_SCO,   .recv = hci_recv_frame },
	{ H4_RECV_EVENT, .recv = hci_recv_frame },
	{ H4_RECV_ISO,   .recv = hci_recv_frame },
	{
		.type = CG2900_H4_FM_PKT,
		.hlen = 1,	/* param_len(1) */
		.loff = 0,
		.lsize = 1,
		.maxlen = CG2900_FM_MAX_LEN,
		.recv = btcg2900_recv_fm,
	},
	{
		.type = CG2900_H4_GNSS_PKT,
		.hlen = 3,	/* opcode(1) + len_le16(2) */
		.loff = 1,
		.lsize = 2,
		.maxlen = CG2900_GNSS_MAX_LEN,
		.recv = btcg2900_recv_gnss,
	},
};

static void btcg2900_tx_wakeup(struct btcg2900_dev *bdev)
{
	if (test_and_set_bit(CG2900_TX_ACTIVE, &bdev->tx_state)) {
		set_bit(CG2900_TX_WAKEUP, &bdev->tx_state);
		return;
	}

	schedule_work(&bdev->tx_work);
}

static void btcg2900_tx_work(struct work_struct *work)
{
	struct btcg2900_dev *bdev = container_of(work, struct btcg2900_dev,
						 tx_work);
	struct serdev_device *serdev = bdev->serdev;
	struct hci_dev *hdev = bdev->hdev;
	struct sk_buff *skb;

	do {
		clear_bit(CG2900_TX_WAKEUP, &bdev->tx_state);

		while (true) {
			int len;

			skb = bdev->tx_skb;
			if (skb)
				bdev->tx_skb = NULL;
			else
				skb = skb_dequeue(&bdev->txq);

			if (!skb)
				break;

			len = serdev_device_write_buf(serdev, skb->data,
						      skb->len);
			if (len < 0) {
				bt_dev_err(hdev, "serdev write failed (%d)",
					   len);
				kfree_skb(skb);
				continue;
			}

			hdev->stat.byte_tx += len;
			skb_pull(skb, len);
			if (skb->len) {
				bdev->tx_skb = skb;
				break;
			}

			switch (hci_skb_pkt_type(skb)) {
			case HCI_COMMAND_PKT:
				hdev->stat.cmd_tx++;
				break;
			case HCI_ACLDATA_PKT:
				hdev->stat.acl_tx++;
				break;
			case HCI_SCODATA_PKT:
				hdev->stat.sco_tx++;
				break;
			}
			kfree_skb(skb);
		}

		clear_bit(CG2900_TX_ACTIVE, &bdev->tx_state);
	} while (test_bit(CG2900_TX_WAKEUP, &bdev->tx_state));
}

static size_t btcg2900_receive_buf(struct serdev_device *serdev,
				   const u8 *data, size_t count)
{
	struct btcg2900_dev *bdev = serdev_device_get_drvdata(serdev);

	if (debug_gnss && count > 0 && (!bdev->rx_skb && data[0] == CG2900_H4_GNSS_PKT))
		bt_dev_info(bdev->hdev, "GNSS RAW RX (%zu): %*ph", count,
			    (int)min_t(size_t, count, 48), data);

	bdev->rx_skb = h4_recv_buf(&bdev->hu, bdev->rx_skb, data, count,
				   btcg2900_recv_pkts,
				   ARRAY_SIZE(btcg2900_recv_pkts));
	if (IS_ERR(bdev->rx_skb)) {
		int err = PTR_ERR(bdev->rx_skb);

		bt_dev_err(bdev->hdev, "H4 frame reassembly failed (%d) first=%*ph",
			   err, (int)min_t(size_t, count, 16), data);
		bdev->rx_skb = NULL;
	}

	bdev->hdev->stat.byte_rx += count;
	return count;
}

static void btcg2900_write_wakeup(struct serdev_device *serdev)
{
	struct btcg2900_dev *bdev = serdev_device_get_drvdata(serdev);

	btcg2900_tx_wakeup(bdev);
}

static const struct serdev_device_ops btcg2900_client_ops = {
	.receive_buf = btcg2900_receive_buf,
	.write_wakeup = btcg2900_write_wakeup,
};

static int btcg2900_power_on(struct btcg2900_dev *bdev)
{
	int err;

	if (bdev->powered)
		return 0;

	if (bdev->vdd) {
		err = regulator_enable(bdev->vdd);
		if (err)
			return err;
	}

	/*
	 * CG2900 hardware erratum: GBF_ENA_RESET must be held low for >100 ms,
	 * then PMU_EN asserted for >=300 us before driving GBF_ENA_RESET high.
	 */
	if (bdev->enable_gpio) {
		gpiod_set_value_cansleep(bdev->enable_gpio, 0);
		msleep(110);
	}

	if (bdev->vbat) {
		err = regulator_enable(bdev->vbat);
		if (err) {
			if (bdev->vdd)
				regulator_disable(bdev->vdd);
			return err;
		}
		usleep_range(500, 1000);
	}

	if (bdev->enable_gpio) {
		gpiod_set_value_cansleep(bdev->enable_gpio, 1);
		msleep(100);
	}

	bdev->powered = true;
	return 0;
}

static void btcg2900_power_off(struct btcg2900_dev *bdev)
{
	if (!bdev->powered)
		return;

	if (bdev->enable_gpio)
		gpiod_set_value_cansleep(bdev->enable_gpio, 0);

	if (bdev->vbat)
		regulator_disable(bdev->vbat);

	if (bdev->vdd)
		regulator_disable(bdev->vdd);

	msleep(100);
	bdev->powered = false;
}

static int btcg2900_open(struct hci_dev *hdev)
{
	struct btcg2900_dev *bdev = hci_get_drvdata(hdev);
	int err;

	bdev->tx_state = 0;

	if (!bdev->serdev_open) {
		err = serdev_device_open(bdev->serdev);
		if (err) {
			bt_dev_err(hdev, "Unable to open UART device (%d)", err);
			return err;
		}
		serdev_device_set_baudrate(bdev->serdev, CG2900_DEFAULT_BAUDRATE);
		serdev_device_set_rts(bdev->serdev, true);
		serdev_device_set_flow_control(bdev->serdev, true);
		bdev->serdev_open = true;
	}

	err = btcg2900_power_on(bdev);
	if (err) {
		bt_dev_err(hdev, "Unable to power on CG2900 (%d)", err);
		return err;
	}

	return 0;
}

static int btcg2900_flush(struct hci_dev *hdev)
{
	struct btcg2900_dev *bdev = hci_get_drvdata(hdev);

	cancel_work_sync(&bdev->tx_work);
	bdev->tx_state = 0;
	kfree_skb(bdev->tx_skb);
	bdev->tx_skb = NULL;
	skb_queue_purge(&bdev->txq);
	if (bdev->serdev_open)
		serdev_device_write_flush(bdev->serdev);

	return 0;
}

static int btcg2900_close(struct hci_dev *hdev)
{
	struct btcg2900_dev *bdev = hci_get_drvdata(hdev);

	btcg2900_radio_hci_down(bdev->radio);
	btcg2900_flush(hdev);
	kfree_skb(bdev->rx_skb);
	bdev->rx_skb = NULL;
	btcg2900_power_off(bdev);
	wake_up_interruptible_all(&bdev->fm_wq);
	wake_up_interruptible_all(&bdev->gnss_wq);

	return 0;
}

static int btcg2900_send_frame(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct btcg2900_dev *bdev = hci_get_drvdata(hdev);

	memcpy(skb_push(skb, 1), &hci_skb_pkt_type(skb), 1);
	skb_queue_tail(&bdev->txq, skb);
	btcg2900_tx_wakeup(bdev);

	return 0;
}

static bool btcg2900_uses_vs_block_evt(u16 hci_rev)
{
	return hci_rev != CG2900_PG1_REV &&
	       hci_rev != CG2900_PG2_REV &&
	       hci_rev != CG2900_PG1_SPECIAL_REV;
}

static bool btcg2900_has_first_chunk_erratum(u16 hci_rev)
{
	return hci_rev == CG2905_PG1_05_REV ||
	       hci_rev == CG2910_PG1_REV ||
	       hci_rev == CG2910_PG1_05_REV;
}

static bool btcg2900_needs_selftest(u16 hci_rev)
{
	return hci_rev == CG2900_PG2_REV ||
	       hci_rev == CG2905_PG1_05_REV ||
	       hci_rev == CG2905_PG2_REV ||
	       hci_rev == CG2910_PG1_REV ||
	       hci_rev == CG2910_PG1_05_REV ||
	       hci_rev == CG2910_PG2_REV;
}

static int btcg2900_download_file(struct hci_dev *hdev, const char *name,
				  const struct firmware *fw, u16 hci_rev)
{
	bool vs_evt = btcg2900_uses_vs_block_evt(hci_rev);
	u8 buf[1 + CG2900_FW_MAX_CHUNK_SIZE];
	size_t offset = 0;
	u8 chunk_id = 0;
	bool retried_first = false;

	bt_dev_info(hdev, "Downloading %s (%zu bytes, mode=%s)",
		    name, fw->size, vs_evt ? "vs-evt" : "cmd-complete");

	while (offset < fw->size) {
		size_t chunk = min_t(size_t, CG2900_FW_MAX_CHUNK_SIZE,
				     fw->size - offset);
		struct sk_buff *skb;
		u8 status;

		buf[0] = chunk_id;
		memcpy(&buf[1], fw->data + offset, chunk);

		if (vs_evt)
			skb = __hci_cmd_sync_ev(hdev,
						CG2900_OP_VS_WRITE_FILE_BLOCK,
						chunk + 1, buf, HCI_EV_VENDOR,
						HCI_INIT_TIMEOUT);
		else
			skb = __hci_cmd_sync_ev(hdev,
						CG2900_OP_VS_WRITE_FILE_BLOCK,
						chunk + 1, buf,
						HCI_EV_CMD_COMPLETE,
						HCI_INIT_TIMEOUT);

		if (IS_ERR(skb)) {
			bt_dev_err(hdev, "%s chunk %u (off %zu) failed (%ld)",
				   name, chunk_id, offset, PTR_ERR(skb));
			return PTR_ERR(skb);
		}

		if (vs_evt) {
			if (skb->len < 2 ||
			    skb->data[0] != CG2900_EV_VS_WRITE_FILE_BLOCK_COMPLETE) {
				bt_dev_err(hdev, "Unexpected VS event 0x%02x (len %u)",
					   skb->len ? skb->data[0] : 0, skb->len);
				kfree_skb(skb);
				return -EIO;
			}
			status = skb->data[1];
		} else {
			/*
			 * CG2900 sends CmdStatus(0) followed by CmdComplete for
			 * 0xFC2E; __hci_cmd_sync_ev(..., HCI_EV_CMD_COMPLETE)
			 * leaves struct hci_ev_cmd_complete (3 bytes) at head.
			 */
			if (skb->len < sizeof(struct hci_ev_cmd_complete) + 1) {
				bt_dev_err(hdev, "Short CmdComplete for 0xFC2E (len %u)",
					   skb->len);
				kfree_skb(skb);
				return -EIO;
			}
			status = skb->data[sizeof(struct hci_ev_cmd_complete)];
		}
		kfree_skb(skb);

		if (status == CG2900_ERR_WRONG_SEQ && chunk_id == 0 &&
		    !retried_first && btcg2900_has_first_chunk_erratum(hci_rev)) {
			retried_first = true;
			continue;
		}

		if (status) {
			bt_dev_err(hdev, "%s chunk %u rejected (status 0x%02x)",
				   name, chunk_id, status);
			return -EIO;
		}

		offset += chunk;
		chunk_id++;
	}

	return 0;
}

static int btcg2900_set_bdaddr(struct hci_dev *hdev, const bdaddr_t *bdaddr)
{
	u8 cmd[8];
	struct sk_buff *skb;
	u8 status;

	cmd[0] = CG2900_FS_USER_ID_BD_ADDR;
	cmd[1] = sizeof(*bdaddr);
	memcpy(&cmd[2], bdaddr->b, sizeof(*bdaddr));

	skb = __hci_cmd_sync(hdev, CG2900_OP_VS_STORE_IN_FS, sizeof(cmd), cmd,
			     HCI_INIT_TIMEOUT);
	if (IS_ERR(skb))
		return PTR_ERR(skb);

	status = skb->len ? skb->data[0] : 0xff;
	kfree_skb(skb);

	if (status) {
		bt_dev_err(hdev, "VS StoreInFS BD_ADDR failed (0x%02x)", status);
		return -EIO;
	}

	return 0;
}

static int btcg2900_setup(struct hci_dev *hdev)
{
	struct btcg2900_dev *bdev = hci_get_drvdata(hdev);
	struct hci_rp_read_local_version *ver;
	const struct firmware *fw_ptc = NULL;
	const struct firmware *fw_ssf = NULL;
	char patch_name[48];
	char settings_name[48];
	bdaddr_t bdaddr;
	struct sk_buff *skb;
	ktime_t t0;
	int err, i;

	t0 = ktime_get();

	/* Initial HCI Reset lets CG2900 autobaud-lock on UART0 at 115200 bps. */
	skb = __hci_cmd_sync(hdev, HCI_OP_RESET, 0, NULL, HCI_INIT_TIMEOUT);
	if (IS_ERR(skb)) {
		bt_dev_err(hdev, "Initial HCI Reset failed (%ld)", PTR_ERR(skb));
		return PTR_ERR(skb);
	}
	kfree_skb(skb);

	skb = __hci_cmd_sync(hdev, HCI_OP_READ_LOCAL_VERSION, 0, NULL,
			     HCI_INIT_TIMEOUT);
	if (IS_ERR(skb)) {
		bt_dev_err(hdev, "Read Local Version failed (%ld)", PTR_ERR(skb));
		return PTR_ERR(skb);
	}

	if (skb->len < sizeof(*ver)) {
		kfree_skb(skb);
		return -EIO;
	}

	ver = (struct hci_rp_read_local_version *)skb->data;
	bdev->hci_rev = le16_to_cpu(ver->hci_rev);
	bdev->lmp_subver = le16_to_cpu(ver->lmp_subver);

	bt_dev_info(hdev,
		    "CG29xx detected: mfr=0x%04x hci_ver=0x%02x hci_rev=0x%04x lmp_ver=0x%02x lmp_subver=0x%04x",
		    le16_to_cpu(ver->manufacturer), ver->hci_ver,
		    bdev->hci_rev, ver->lmp_ver, bdev->lmp_subver);
	kfree_skb(skb);

	snprintf(patch_name, sizeof(patch_name), "CG29XX_%04X_%04X_patch.fw",
		 bdev->hci_rev, bdev->lmp_subver);
	snprintf(settings_name, sizeof(settings_name),
		 "CG29XX_%04X_%04X_settings.fw",
		 bdev->hci_rev, bdev->lmp_subver);

	err = request_firmware(&fw_ptc, patch_name, &bdev->serdev->dev);
	if (err) {
		bt_dev_err(hdev, "Failed to request patch %s (%d)",
			   patch_name, err);
		return err;
	}

	err = request_firmware(&fw_ssf, settings_name, &bdev->serdev->dev);
	if (err) {
		bt_dev_err(hdev, "Failed to request settings %s (%d)",
			   settings_name, err);
		goto out_release;
	}

	err = btcg2900_download_file(hdev, patch_name, fw_ptc, bdev->hci_rev);
	if (err)
		goto out_release;

	err = btcg2900_download_file(hdev, settings_name, fw_ssf, bdev->hci_rev);
	if (err)
		goto out_release;

	/* Store BD_ADDR in controller FS prior to system reset. */
	if (bacmp(&hdev->public_addr, BDADDR_ANY)) {
		bacpy(&bdaddr, &hdev->public_addr);
	} else {
		static const u8 default_bdaddr[6] = {
			0x2e, 0x60, 0xae, 0xe1, 0x80, 0x02
		};
		memcpy(bdaddr.b, default_bdaddr, sizeof(bdaddr.b));
	}

	err = btcg2900_set_bdaddr(hdev, &bdaddr);
	if (err)
		goto out_release;

	/* Activate downloaded patches and static settings. */
	skb = __hci_cmd_sync(hdev, CG2900_OP_VS_SYSTEM_RESET, 0, NULL,
			     HCI_INIT_TIMEOUT);
	if (IS_ERR(skb)) {
		err = PTR_ERR(skb);
		bt_dev_err(hdev, "VS SystemReset failed (%d)", err);
		goto out_release;
	}
	if (skb->len && skb->data[0]) {
		bt_dev_err(hdev, "VS SystemReset status 0x%02x", skb->data[0]);
		kfree_skb(skb);
		err = -EIO;
		goto out_release;
	}
	kfree_skb(skb);

	if (btcg2900_needs_selftest(bdev->hci_rev)) {
		msleep(500);
		for (i = 0; i < 50; i++) {
			u8 status, result;

			skb = __hci_cmd_sync(hdev,
					     CG2900_OP_VS_READ_SELFTEST_RESULT,
					     0, NULL, HCI_INIT_TIMEOUT);
			if (IS_ERR(skb)) {
				err = PTR_ERR(skb);
				bt_dev_err(hdev, "ReadSelftests failed (%d)",
					   err);
				goto out_release;
			}
			status = skb->len >= 1 ? skb->data[0] : 0xff;
			result = skb->len >= 2 ? skb->data[1] : 0xff;
			kfree_skb(skb);

			if (status) {
				bt_dev_err(hdev, "ReadSelftests status 0x%02x",
					   status);
				err = -EIO;
				goto out_release;
			}
			if (result == CG2900_SELFTEST_SUCCESSFUL) {
				bt_dev_info(hdev, "CG29xx selftest passed (poll %d)",
					    i);
				break;
			}
			if (result == CG2900_SELFTEST_FAILED) {
				bt_dev_warn(hdev, "CG29xx selftest reported failure");
				break;
			}
			msleep(20);
		}
	}

	bt_dev_info(hdev, "CG29xx setup completed in %lld ms",
		    ktime_ms_delta(ktime_get(), t0));
	err = 0;

out_release:
	release_firmware(fw_ssf);
	release_firmware(fw_ptc);
	return err;
}

static int btcg2900_shutdown(struct hci_dev *hdev)
{
	/* Sleep pull-up/pull-down masks for UX500 CG2900 GPIO0..20. */
	static const u8 pwr_off_cfg[6] = { 0x18, 0x00, 0x00, 0x42, 0x1c, 0x03 };
	struct sk_buff *skb;

	skb = __hci_cmd_sync(hdev, CG2900_OP_VS_POWER_SWITCH_OFF,
			     sizeof(pwr_off_cfg), pwr_off_cfg,
			     HCI_INIT_TIMEOUT);
	if (!IS_ERR(skb))
		kfree_skb(skb);

	msleep(500);
	return 0;
}

static int btcg2900_gnss_open(struct inode *inode, struct file *file)
{
	struct btcg2900_dev *bdev = container_of(file->private_data,
						 struct btcg2900_dev,
						 gnss_misc);

	if (!bdev->powered)
		return -ENODEV;

	file->private_data = bdev;
	skb_queue_purge(&bdev->gnss_rxq);
	return 0;
}

static ssize_t btcg2900_gnss_read(struct file *file, char __user *buf,
				  size_t count, loff_t *ppos)
{
	struct btcg2900_dev *bdev = file->private_data;
	struct sk_buff *skb;
	size_t n;

	if (skb_queue_empty(&bdev->gnss_rxq)) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(bdev->gnss_wq,
					     !skb_queue_empty(&bdev->gnss_rxq) ||
					     !bdev->powered))
			return -ERESTARTSYS;
		if (!bdev->powered)
			return -ENODEV;
	}

	skb = skb_dequeue(&bdev->gnss_rxq);
	if (!skb)
		return -EAGAIN;

	n = min_t(size_t, count, skb->len);
	if (copy_to_user(buf, skb->data, n)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	kfree_skb(skb);
	return n;
}

static ssize_t btcg2900_gnss_write(struct file *file, const char __user *buf,
				   size_t count, loff_t *ppos)
{
	struct btcg2900_dev *bdev = file->private_data;
	struct sk_buff *skb;
	u8 *p;

	if (!bdev->powered)
		return -ENODEV;
	if (count == 0 || count > CG2900_GNSS_MAX_LEN)
		return -EINVAL;

	skb = bt_skb_alloc(count + 1, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	p = skb_put(skb, 1 + count);
	p[0] = CG2900_H4_GNSS_PKT;
	if (copy_from_user(p + 1, buf, count)) {
		kfree_skb(skb);
		return -EFAULT;
	}

	if (debug_gnss)
		bt_dev_info(bdev->hdev, "GNSS TX (%zu): %*ph", count,
			    (int)min_t(size_t, count, 48), p + 1);

	hci_skb_pkt_type(skb) = CG2900_H4_GNSS_PKT;
	skb_queue_tail(&bdev->txq, skb);
	btcg2900_tx_wakeup(bdev);
	return count;
}

static __poll_t btcg2900_gnss_poll(struct file *file, poll_table *wait)
{
	struct btcg2900_dev *bdev = file->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(file, &bdev->gnss_wq, wait);
	if (!skb_queue_empty(&bdev->gnss_rxq))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (!bdev->powered)
		mask |= EPOLLHUP;
	return mask;
}

static const struct file_operations btcg2900_gnss_fops = {
	.owner		= THIS_MODULE,
	.open		= btcg2900_gnss_open,
	.read		= btcg2900_gnss_read,
	.write		= btcg2900_gnss_write,
	.poll		= btcg2900_gnss_poll,
};

static int btcg2900_fm_open(struct inode *inode, struct file *file)
{
	struct btcg2900_dev *bdev = container_of(file->private_data,
						 struct btcg2900_dev,
						 fm_misc);
	int err = 0;

	mutex_lock(&bdev->fm_lock);
	if (!bdev->powered) {
		err = -ENODEV;
	} else if (bdev->fm_v4l2_active) {
		err = -EBUSY;
	} else {
		if (bdev->fm_raw_users == 0)
			skb_queue_purge(&bdev->fm_rxq);
		bdev->fm_raw_users++;
		file->private_data = bdev;
	}
	mutex_unlock(&bdev->fm_lock);
	return err;
}

static int btcg2900_fm_release(struct inode *inode, struct file *file)
{
	struct btcg2900_dev *bdev = file->private_data;

	mutex_lock(&bdev->fm_lock);
	if (bdev->fm_raw_users > 0)
		bdev->fm_raw_users--;
	mutex_unlock(&bdev->fm_lock);
	return 0;
}

static ssize_t btcg2900_fm_read(struct file *file, char __user *buf,
				size_t count, loff_t *ppos)
{
	struct btcg2900_dev *bdev = file->private_data;
	struct sk_buff *skb;
	size_t n;

	if (skb_queue_empty(&bdev->fm_rxq)) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(bdev->fm_wq,
					     !skb_queue_empty(&bdev->fm_rxq) ||
					     !bdev->powered))
			return -ERESTARTSYS;
		if (!bdev->powered)
			return -ENODEV;
	}

	skb = skb_dequeue(&bdev->fm_rxq);
	if (!skb)
		return -EAGAIN;

	n = min_t(size_t, count, skb->len);
	if (copy_to_user(buf, skb->data, n)) {
		kfree_skb(skb);
		return -EFAULT;
	}
	kfree_skb(skb);
	return n;
}

static ssize_t btcg2900_fm_write(struct file *file, const char __user *buf,
				 size_t count, loff_t *ppos)
{
	struct btcg2900_dev *bdev = file->private_data;
	struct sk_buff *skb;
	u8 *p;

	if (!bdev->powered)
		return -ENODEV;
	if (count == 0 || count > CG2900_FM_MAX_LEN)
		return -EINVAL;

	skb = bt_skb_alloc(count + 1, GFP_KERNEL);
	if (!skb)
		return -ENOMEM;

	p = skb_put(skb, 1 + count);
	p[0] = CG2900_H4_FM_PKT;
	if (copy_from_user(p + 1, buf, count)) {
		kfree_skb(skb);
		return -EFAULT;
	}

	if (debug_fm)
		bt_dev_info(bdev->hdev, "FM TX (%zu): %*ph", count,
			    (int)min_t(size_t, count, 48), p + 1);

	hci_skb_pkt_type(skb) = CG2900_H4_FM_PKT;
	skb_queue_tail(&bdev->txq, skb);
	btcg2900_tx_wakeup(bdev);
	return count;
}

static __poll_t btcg2900_fm_poll(struct file *file, poll_table *wait)
{
	struct btcg2900_dev *bdev = file->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(file, &bdev->fm_wq, wait);
	if (!skb_queue_empty(&bdev->fm_rxq))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (!bdev->powered)
		mask |= EPOLLHUP;
	return mask;
}

static const struct file_operations btcg2900_fm_fops = {
	.owner		= THIS_MODULE,
	.open		= btcg2900_fm_open,
	.release	= btcg2900_fm_release,
	.read		= btcg2900_fm_read,
	.write		= btcg2900_fm_write,
	.poll		= btcg2900_fm_poll,
};

static bool btcg2900_bdaddr_valid(const bdaddr_t *ba)
{
	static const u8 ones[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };

	return bacmp(ba, BDADDR_ANY) != 0 &&
	       memcmp(ba->b, ones, sizeof(ones)) != 0;
}

static int btcg2900_get_bdaddr(struct device *dev, bdaddr_t *out)
{
	struct nvmem_cell *cell;
	bdaddr_t tmp;
	size_t len = 0;
	u8 *buf;

	cell = nvmem_cell_get(dev, "bd-address");
	if (IS_ERR(cell)) {
		if (PTR_ERR(cell) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
	} else {
		buf = nvmem_cell_read(cell, &len);
		nvmem_cell_put(cell);
		if (!IS_ERR(buf)) {
			if (len == sizeof(tmp.b)) {
				memcpy(tmp.b, buf, sizeof(tmp.b));
				if (btcg2900_bdaddr_valid(&tmp)) {
					bacpy(out, &tmp);
					kfree(buf);
					return 0;
				}
			}
			kfree(buf);
		}
	}

	if (!device_property_read_u8_array(dev, "local-bd-address",
					   tmp.b, sizeof(tmp.b)) &&
	    btcg2900_bdaddr_valid(&tmp)) {
		bacpy(out, &tmp);
		return 0;
	}

	return -ENOENT;
}

static int btcg2900_probe(struct serdev_device *serdev)
{
	struct btcg2900_dev *bdev;
	struct hci_dev *hdev;
	bdaddr_t factory_bdaddr = { };
	int err;

	err = btcg2900_get_bdaddr(&serdev->dev, &factory_bdaddr);
	if (err == -EPROBE_DEFER)
		return -EPROBE_DEFER;

	bdev = devm_kzalloc(&serdev->dev, sizeof(*bdev), GFP_KERNEL);
	if (!bdev)
		return -ENOMEM;

	bdev->serdev = serdev;
	serdev_device_set_drvdata(serdev, bdev);
	serdev_device_set_client_ops(serdev, &btcg2900_client_ops);

	bdev->vbat = devm_regulator_get_optional(&serdev->dev, "vbat");
	if (IS_ERR(bdev->vbat)) {
		if (PTR_ERR(bdev->vbat) == -ENODEV)
			bdev->vbat = NULL;
		else
			return dev_err_probe(&serdev->dev, PTR_ERR(bdev->vbat),
					     "failed to get vbat supply\n");
	}

	bdev->vdd = devm_regulator_get_optional(&serdev->dev, "vdd");
	if (IS_ERR(bdev->vdd)) {
		if (PTR_ERR(bdev->vdd) == -ENODEV)
			bdev->vdd = NULL;
		else
			return dev_err_probe(&serdev->dev, PTR_ERR(bdev->vdd),
					     "failed to get vdd supply\n");
	}

	bdev->enable_gpio = devm_gpiod_get_optional(&serdev->dev, "enable",
						    GPIOD_OUT_LOW);
	if (IS_ERR(bdev->enable_gpio))
		return dev_err_probe(&serdev->dev, PTR_ERR(bdev->enable_gpio),
				     "failed to get enable gpio\n");

	INIT_WORK(&bdev->tx_work, btcg2900_tx_work);
	skb_queue_head_init(&bdev->txq);
	skb_queue_head_init(&bdev->gnss_rxq);
	init_waitqueue_head(&bdev->gnss_wq);
	skb_queue_head_init(&bdev->fm_rxq);
	init_waitqueue_head(&bdev->fm_wq);
	mutex_init(&bdev->fm_lock);
	spin_lock_init(&bdev->fm_rx_lock);

	hdev = hci_alloc_dev();
	if (!hdev)
		return -ENOMEM;

	bdev->hdev = hdev;
	bdev->hu.hdev = hdev;

	hdev->bus = HCI_UART;
	hdev->manufacturer = CG2900_MANUFACTURER;
	hci_set_drvdata(hdev, bdev);

	hdev->open = btcg2900_open;
	hdev->close = btcg2900_close;
	hdev->flush = btcg2900_flush;
	hdev->setup = btcg2900_setup;
	hdev->shutdown = btcg2900_shutdown;
	hdev->send = btcg2900_send_frame;
	hdev->set_bdaddr = btcg2900_set_bdaddr;
	if (btcg2900_bdaddr_valid(&factory_bdaddr))
		bacpy(&hdev->public_addr, &factory_bdaddr);
	SET_HCIDEV_DEV(hdev, &serdev->dev);

	hci_set_quirk(hdev, HCI_QUIRK_NON_PERSISTENT_SETUP);

	err = hci_register_dev(hdev);
	if (err) {
		dev_err(&serdev->dev, "Failed to register HCI device (%d)\n",
			err);
		hci_free_dev(hdev);
		return err;
	}

	bdev->gnss_misc.minor = MISC_DYNAMIC_MINOR;
	bdev->gnss_misc.name = "cg2900_gnss";
	bdev->gnss_misc.fops = &btcg2900_gnss_fops;
	bdev->gnss_misc.parent = &serdev->dev;
	if (misc_register(&bdev->gnss_misc) == 0)
		bdev->gnss_registered = true;
	else
		dev_warn(&serdev->dev, "Failed to register /dev/cg2900_gnss\n");

	bdev->fm_misc.minor = MISC_DYNAMIC_MINOR;
	bdev->fm_misc.name = "cg2900_fm";
	bdev->fm_misc.fops = &btcg2900_fm_fops;
	bdev->fm_misc.parent = &serdev->dev;
	if (misc_register(&bdev->fm_misc) == 0)
		bdev->fm_registered = true;
	else
		dev_warn(&serdev->dev, "Failed to register /dev/cg2900_fm\n");

	if (btcg2900_radio_register(bdev, &bdev->radio))
		dev_warn(&serdev->dev, "Failed to register CG2900 V4L2 radio\n");

	dev_info(&serdev->dev, "ST-Ericsson CG2900 Bluetooth HCI registered\n");
	return 0;
}

static void btcg2900_remove(struct serdev_device *serdev)
{
	struct btcg2900_dev *bdev = serdev_device_get_drvdata(serdev);

	btcg2900_radio_unregister(bdev->radio);
	bdev->radio = NULL;
	if (bdev->fm_registered) {
		misc_deregister(&bdev->fm_misc);
		bdev->fm_registered = false;
	}
	skb_queue_purge(&bdev->fm_rxq);
	if (bdev->gnss_registered) {
		misc_deregister(&bdev->gnss_misc);
		bdev->gnss_registered = false;
	}
	skb_queue_purge(&bdev->gnss_rxq);
	hci_unregister_dev(bdev->hdev);
	hci_free_dev(bdev->hdev);
	if (bdev->serdev_open) {
		serdev_device_close(bdev->serdev);
		bdev->serdev_open = false;
	}
	btcg2900_power_off(bdev);
}

static const struct of_device_id btcg2900_of_match[] = {
	{ .compatible = "stericsson,cg2900-bt" },
	{ }
};
MODULE_DEVICE_TABLE(of, btcg2900_of_match);

static struct serdev_device_driver btcg2900_driver = {
	.probe = btcg2900_probe,
	.remove = btcg2900_remove,
	.driver = {
		.name = "btcg2900",
		.of_match_table = btcg2900_of_match,
	},
};

module_serdev_device_driver(btcg2900_driver);

MODULE_DESCRIPTION("ST-Ericsson CG2900/CG2905/CG2910 Bluetooth serdev driver");
MODULE_LICENSE("GPL");

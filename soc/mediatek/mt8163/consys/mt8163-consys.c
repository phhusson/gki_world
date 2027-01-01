// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT8163 CONSYS / BTIF / STP / WMT driver.
 *
 * Adapted from gki_world's mt6739-consys.c for MT8163:
 * - Legacy MT8173/MT6735 SPM layout (CONN_PWR_CON=0x280, PWR_STATUS=0x60c/0x610)
 * - MT6323 PMIC vcn18/vcn28/vcn33_bt/vcn33_wifi via DT regulators
 * - Standalone 26 MHz crystal (WMT_SOC.cfg: co_clock_flag=0)
 * - Exposes sysfs boot/wifi knobs and mt8163_consys_wifi_power()
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kfifo.h>
#include <linux/kthread.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#if IS_ENABLED(CONFIG_BT)
#include <net/bluetooth/bluetooth.h>
#include <net/bluetooth/hci_core.h>
#endif

#define CONSYS_MCU_BASE		0x18070000
#define CONSYS_WIFI_BASE	0x180f0000
#define TOPRGU_BASE		0x10007000
#define TOP_INFRA_BASE		0x10000000
#define SPM_BASE		0x10006000
#define BTIF_BASE		0x1100c000

/* SPM legacy layout (MT8163 / MT8167 / MT6735 / MT2701) */
#define SPM_CONN_PWR_CON	0x0280
#define SPM_PWR_STATUS		0x060c
#define SPM_PWR_STATUS_2ND	0x0610
#define PWR_STATUS_CONN		BIT(1)

/* INFRACFG_AO offsets from 0x10000000 */
#define INFRA_CG0_CLR		0x1084
#define INFRA_CG1_CLR		0x108c
#define INFRA_TOPAXI_PROT_EN	0x1220
#define INFRA_CONN_EMI_MAP	0x1320	/* MT8163 stock: INFRACFG_AO + 0x320 */
#define INFRA_CONN_OSC_EN	0x1f00

/* TOPRGU */
#define WDT_SWSYSRST		0x018
#define WDT_SWSYSRST_KEY	0x88000000u
#define WDT_SWSYSRST_CONNSYS	BIT(12)

/* CONSYS MCU registers (0x18070000) */
#define CONSYS_CHIP_ID		0x008
#define CONSYS_MCU_CFG		0x110
#define CONSYS_CPUPCR		0x160

/* BTIF PIO registers (0x1100c000) */
#define BTIF_RBR		0x00
#define BTIF_THR		0x00
#define BTIF_IER		0x04
#define BTIF_IIR		0x08
#define BTIF_FIFOCTRL		0x08
#define BTIF_FAKELCR		0x0c
#define BTIF_LSR		0x14
#define BTIF_SLEEP_EN		0x48
#define BTIF_DMA_EN		0x4c
#define BTIF_WAK		0x64

#define BTIF_LSR_DR		BIT(0)
#define BTIF_LSR_THRE		BIT(5)
#define BTIF_IER_RXIEN		BIT(0)

/* STP task indices */
#define STP_TYPE_BT		0
#define STP_TYPE_FM		1
#define STP_TYPE_GPS		2
#define STP_TYPE_WIFI		3
#define STP_TYPE_WMT		4

/* WMT opcodes */
#define WMT_OP_PATCH		0x01
#define WMT_OP_FUNC_CTRL	0x06
#define WMT_OP_RESET		0x07
#define WMT_OP_COEX		0x10

struct mt8163_consys {
	struct device *dev;
	void __iomem *mcu;
	void __iomem *wifi;
	void __iomem *rgu;
	void __iomem *top_infra;
	void __iomem *spm;
	void __iomem *btif;
	phys_addr_t emi_phys;
	size_t emi_size;
	void __iomem *emi_virt;

	struct mutex pwr_lock;
	struct mutex stp_lock;
	struct regulator *vcn33_bt;
	bool vcn33_bt_on;
	struct task_struct *rx_thread;
	int btif_irq;
	bool powered;
#if IS_ENABLED(CONFIG_BT)
	struct hci_dev *hdev;
	struct delayed_work hci_reg_work;
	int hci_reg_tries;
	bool bt_on;
#endif

	struct completion wmt_done;
	wait_queue_head_t rx_wq;
	u8 wmt_rx[256];
	int wmt_rx_len;
	u8 wmt_expected_op;
	bool wmt_waiting;

	/* GNSS (/dev/stpgps, STP_TYPE_GPS) */
	struct mutex gps_lock;
	struct miscdevice gps_miscdev;
	struct gpio_desc *gps_lna_gpio;
	bool gps_on;
	spinlock_t gps_rx_lock;
	wait_queue_head_t gps_rx_wq;
	DECLARE_KFIFO(gps_rx_fifo, u8, 16384);
};

static struct mt8163_consys *g_consys;

int mt8163_consys_wifi_power(bool on);
EXPORT_SYMBOL_GPL(mt8163_consys_wifi_power);

static void consys_vcn33_bt_set(struct mt8163_consys *c, bool on)
{
	if (!c->vcn33_bt) {
		struct regulator *reg = devm_regulator_get_optional(c->dev,
								    "vcn33_bt");

		if (IS_ERR(reg))
			return;
		regulator_set_voltage(reg, 3300000, 3300000);
		c->vcn33_bt = reg;
	}
	if (on && !c->vcn33_bt_on) {
		if (!regulator_enable(c->vcn33_bt))
			c->vcn33_bt_on = true;
	} else if (!on && c->vcn33_bt_on) {
		regulator_disable(c->vcn33_bt);
		c->vcn33_bt_on = false;
	}
}

static void __maybe_unused consys_pmic_on(struct mt8163_consys *c)
{
	static const struct {
		const char *name;
		int min_uv;
		int max_uv;
	} rails[] = {
		{ "vcn18", 1800000, 1800000 },
		{ "vcn28", 2800000, 2800000 },
		{ "vcn33_wifi", 3300000, 3300000 },
	};
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(rails); i++) {
		struct regulator *reg = devm_regulator_get_optional(c->dev,
								    rails[i].name);

		if (IS_ERR(reg)) {
			dev_warn(c->dev, "regulator %s err=%ld\n",
				 rails[i].name, PTR_ERR(reg));
			continue;
		}
		regulator_set_voltage(reg, rails[i].min_uv, rails[i].max_uv);
		ret = regulator_enable(reg);
		dev_dbg(c->dev, "regulator %s enabled ret=%d\n", rails[i].name, ret);
	}
	/* Enable vcn33_bt briefly for WMT RF calibration, then gate until BT opens. */
	consys_vcn33_bt_set(c, true);
}

static void consys_btif_init(struct mt8163_consys *c)
{
	/* Ensure BTIF clock gate is ungated (infra0 bit 31 / infra1 bit 26) */
	writel(BIT(31), c->top_infra + INFRA_CG0_CLR);
	writel(BIT(26), c->top_infra + INFRA_CG1_CLR);

	writel(0, c->btif + BTIF_IER);
	writel(0, c->btif + BTIF_DMA_EN);
	writel(0, c->btif + BTIF_SLEEP_EN);
	writel(0, c->btif + BTIF_FAKELCR);
	writel(0x06, c->btif + BTIF_FIFOCTRL);
	writel(0x01, c->btif + BTIF_WAK);
	msleep(2);
	while (readl(c->btif + BTIF_LSR) & BTIF_LSR_DR)
		(void)readl(c->btif + BTIF_RBR);
}

static int btif_tx_bytes(struct mt8163_consys *c, const u8 *buf, int len)
{
	int i, tries;

	writel(0x01, c->btif + BTIF_WAK);
	for (i = 0; i < len; i++) {
		for (tries = 0; tries < 50000; tries++) {
			if (readl(c->btif + BTIF_LSR) & BTIF_LSR_THRE)
				break;
			udelay(1);
		}
		if (tries == 50000)
			return -ETIMEDOUT;
		writel(buf[i], c->btif + BTIF_THR);
	}
	return len;
}

static bool consys_bt_running(struct mt8163_consys *c)
{
#if IS_ENABLED(CONFIG_BT)
	return c->bt_on || (c->hdev && test_bit(HCI_RUNNING, &c->hdev->flags));
#else
	return false;
#endif
}

static irqreturn_t consys_btif_irq(int irq, void *dev_id)
{
	struct mt8163_consys *c = dev_id;

	/* Mask RX IRQ until rx_thread drains BTIF FIFO (level-triggered). */
	writel(0, c->btif + BTIF_IER);
	wake_up(&c->rx_wq);
	return IRQ_HANDLED;
}

static int btif_rx_byte(struct mt8163_consys *c, u8 *out, int timeout_ms,
			bool fast)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);

	while (!kthread_should_stop() && time_before(jiffies, deadline)) {
		if (readl(c->btif + BTIF_LSR) & BTIF_LSR_DR) {
			*out = (u8)(readl(c->btif + BTIF_RBR) & 0xff);
			return 0;
		}
		if (c->btif_irq > 0) {
			long rem = deadline - jiffies;

			if (rem <= 0)
				break;
			writel(BTIF_IER_RXIEN, c->btif + BTIF_IER);
			wait_event_interruptible_timeout(c->rx_wq,
							 kthread_should_stop() ||
							 (readl(c->btif + BTIF_LSR) &
							  BTIF_LSR_DR),
							 rem);
			writel(0, c->btif + BTIF_IER);
			continue;
		}
		if (fast)
			usleep_range(50, 150);
		else if (consys_bt_running(c) || c->gps_on)
			usleep_range(1000, 2000);
		else
			return -ETIMEDOUT;
	}
	return -ETIMEDOUT;
}

static int stp_send_pkt(struct mt8163_consys *c, u8 type,
			const u8 *data, u16 len)
{
	u8 hdr[4], ftr[2] = { 0, 0 };
	int ret;

	hdr[0] = 0x80;
	hdr[1] = (u8)((type << 4) | ((len >> 8) & 0x0f));
	hdr[2] = (u8)(len & 0xff);
	hdr[3] = 0x00;

	mutex_lock(&c->stp_lock);
	ret = btif_tx_bytes(c, hdr, 4);
	if (ret >= 0 && len)
		ret = btif_tx_bytes(c, data, len);
	if (ret >= 0)
		ret = btif_tx_bytes(c, ftr, 2);
	mutex_unlock(&c->stp_lock);
	return ret < 0 ? ret : 0;
}

static int consys_rx_thread_fn(void *arg)
{
	struct mt8163_consys *c = arg;
	u8 b, hdr[4], ftr[2];
	u8 *buf;

	buf = kmalloc(2048, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	while (!kthread_should_stop()) {
		u8 type;
		u16 len;
		int i;

		if (!(readl(c->btif + BTIF_LSR) & BTIF_LSR_DR)) {
			if (c->btif_irq > 0) {
				writel(BTIF_IER_RXIEN, c->btif + BTIF_IER);
				wait_event_interruptible(c->rx_wq,
							 kthread_should_stop() ||
							 (readl(c->btif + BTIF_LSR) &
							  BTIF_LSR_DR));
				writel(0, c->btif + BTIF_IER);
				if (kthread_should_stop())
					break;
			} else if (!c->wmt_waiting && !consys_bt_running(c) && !c->gps_on) {
				wait_event_timeout(c->rx_wq,
						   kthread_should_stop() ||
						   c->wmt_waiting ||
						   consys_bt_running(c) ||
						   c->gps_on ||
						   (readl(c->btif + BTIF_LSR) &
						    BTIF_LSR_DR),
						   msecs_to_jiffies(1000));
				continue;
			}
		}

		if (btif_rx_byte(c, &b, 50, c->wmt_waiting) < 0)
			continue;
		if ((b & 0x80) == 0)
			continue;
		hdr[0] = b;
		if (btif_rx_byte(c, &hdr[1], 100, true) < 0 ||
		    btif_rx_byte(c, &hdr[2], 100, true) < 0 ||
		    btif_rx_byte(c, &hdr[3], 100, true) < 0)
			continue;

		type = (hdr[1] >> 4) & 0x0f;
		len = ((u16)(hdr[1] & 0x0f) << 8) | hdr[2];
		if (len > 2048)
			continue;
		for (i = 0; i < len; i++) {
			if (btif_rx_byte(c, &buf[i], 100, true) < 0)
				break;
		}
		if (i < len)
			continue;
		btif_rx_byte(c, &ftr[0], 100, true);
		btif_rx_byte(c, &ftr[1], 100, true);

		if (type == STP_TYPE_WMT) {
			if (c->wmt_waiting && len >= 2 &&
			    buf[0] == 0x02 && buf[1] == c->wmt_expected_op) {
				int copy = min_t(int, len, sizeof(c->wmt_rx));

				memcpy(c->wmt_rx, buf, copy);
				c->wmt_rx_len = copy;
				c->wmt_waiting = false;
				complete(&c->wmt_done);
			} else {
				dev_dbg(c->dev, "WMT async evt len=%u: %*ph\n",
					len, min_t(int, len, 16), buf);
			}
		} else if (type == STP_TYPE_GPS) {
			unsigned long flags;

			spin_lock_irqsave(&c->gps_rx_lock, flags);
			kfifo_in(&c->gps_rx_fifo, buf, len);
			spin_unlock_irqrestore(&c->gps_rx_lock, flags);
			wake_up_interruptible(&c->gps_rx_wq);
#if IS_ENABLED(CONFIG_BT)
		} else if (type == STP_TYPE_BT && c->hdev && len > 1) {
			struct sk_buff *skb;

			/*
			 * MT8163 CONSYS firmware supports BT 4.0 LE commands
			 * (and reports LE Supported + all 29 LE states) but
			 * leaves octets 25..28 zero in Read Local Supported
			 * Commands (0x1002), causing Linux to omit LE
			 * Advertising Report and LE Connection Complete from
			 * LE Set Event Mask. Fill in the BT 4.0 LE command
			 * mask when missing.
			 */
			if (len == 71 && buf[0] == HCI_EVENT_PKT &&
			    buf[1] == HCI_EV_CMD_COMPLETE && buf[2] == 68 &&
			    buf[4] == (HCI_OP_READ_LOCAL_COMMANDS & 0xff) &&
			    buf[5] == (HCI_OP_READ_LOCAL_COMMANDS >> 8) &&
			    buf[6] == 0 &&
			    !(buf[7 + 25] | buf[7 + 26] |
			      buf[7 + 27] | buf[7 + 28])) {
				buf[7 + 25] = 0xf7;
				buf[7 + 26] = 0xff;
				buf[7 + 27] = 0xff;
				buf[7 + 28] = 0x7f;
			}

			skb = bt_skb_alloc(len - 1, GFP_KERNEL);
			if (skb) {
				hci_skb_pkt_type(skb) = buf[0];
				skb_put_data(skb, buf + 1, len - 1);
				hci_recv_frame(c->hdev, skb);
			}
#endif
		} else {
			dev_dbg(c->dev, "STP rx type=%u len=%u: %*ph\n",
				type, len, min_t(int, len, 24), buf);
		}
	}

	kfree(buf);
	return 0;
}

static int wmt_cmd(struct mt8163_consys *c, u8 op, const u8 *param, u16 plen,
		   u8 *evt, int evt_max, int timeout_ms)
{
	u8 *pkt;
	int ret;

	pkt = kmalloc(4 + plen, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;
	pkt[0] = 0x01;
	pkt[1] = op;
	pkt[2] = plen & 0xff;
	pkt[3] = (plen >> 8) & 0xff;
	if (plen)
		memcpy(pkt + 4, param, plen);

	reinit_completion(&c->wmt_done);
	c->wmt_rx_len = 0;
	c->wmt_expected_op = op;
	c->wmt_waiting = true;
	wake_up(&c->rx_wq);

	ret = stp_send_pkt(c, STP_TYPE_WMT, pkt, 4 + plen);
	kfree(pkt);
	if (ret) {
		c->wmt_waiting = false;
		return ret;
	}

	if (!wait_for_completion_timeout(&c->wmt_done,
					 msecs_to_jiffies(timeout_ms))) {
		u32 pc1 = readl(c->mcu + CONSYS_CPUPCR);
		u32 pc2;

		udelay(500);
		pc2 = readl(c->mcu + CONSYS_CPUPCR);
		c->wmt_waiting = false;
		dev_err(c->dev, "WMT cmd op=%#x timeout (cpupcr=%#x->%#x lsr=%#x)\n",
			op, pc1, pc2, readl(c->btif + BTIF_LSR));
		return -ETIMEDOUT;
	}
	if (evt && evt_max > 0)
		memcpy(evt, c->wmt_rx, min(evt_max, c->wmt_rx_len));
	return c->wmt_rx_len;
}

static int consys_set_patch_addr(struct mt8163_consys *c, u32 addr)
{
	/* Exact MT8163 stock kernel (patched for chip_id 0x8163 at 0x552770):
	 * WMT_PATCH_ADDRESS_CMD:   0x02090240 = 0x00000000
	 * WMT_PATCH_P_ADDRESS_CMD: 0x020904c8 = addr
	 */
	u8 cmd1[16] = {
		0x01, 0x01, 0x00, 0x01,
		0x40, 0x02, 0x09, 0x02,
		0x00, 0x00, 0x00, 0x00,
		0xff, 0xff, 0xff, 0xff,
	};
	u8 cmd2[16] = {
		0x01, 0x01, 0x00, 0x01,
		0xc8, 0x04, 0x09, 0x02,
		addr & 0xff, (addr >> 8) & 0xff, (addr >> 16) & 0xff, (addr >> 24) & 0xff,
		0xff, 0xff, 0xff, 0xff,
	};
	u8 evt[16];
	int ret;

	ret = wmt_cmd(c, 0x08, cmd1, sizeof(cmd1), evt, sizeof(evt), 2000);
	dev_dbg(c->dev, "WMT_PATCH_ADDRESS_CMD(0x02090240=0) ret=%d evt=%*ph\n",
		ret, max(0, min(ret, 8)), evt);
	if (ret < 8)
		return -EIO;

	ret = wmt_cmd(c, 0x08, cmd2, sizeof(cmd2), evt, sizeof(evt), 2000);
	dev_dbg(c->dev, "WMT_PATCH_P_ADDRESS_CMD(0x020904c8=%#x) ret=%d evt=%*ph\n",
		addr, ret, max(0, min(ret, 8)), evt);
	if (ret < 8)
		return -EIO;

	return 0;
}

static int consys_download_patch_file(struct mt8163_consys *c, const char *name,
				      bool is_first, bool is_final)
{
	const struct firmware *fw;
	size_t size, pos = 28;
	const u8 *buf;
	u8 *chunk;
	const int max_frag = 1000;
	u32 addr;
	int ret = 0, frag = 0;

	ret = request_firmware(&fw, name, c->dev);
	if (ret) {
		dev_err(c->dev, "request_firmware %s failed: %d\n", name, ret);
		return ret;
	}
	buf = fw->data;
	size = fw->size;
	if (size <= 28) {
		release_firmware(fw);
		return -EINVAL;
	}
	chunk = kmalloc(1 + max_frag, GFP_KERNEL);
	if (!chunk) {
		release_firmware(fw);
		return -ENOMEM;
	}

	addr = ((u32)buf[0x19] << 8) | ((u32)buf[0x1a] << 16) | ((u32)buf[0x1b] << 24);
	dev_dbg(c->dev, "downloading patch %s (seq=%u/%u addr=%#x payload=%zu)\n",
		name, buf[0x18] & 0xf, buf[0x18] >> 4, addr, size - 28);
	ret = consys_set_patch_addr(c, addr);
	if (ret) {
		kfree(chunk);
		release_firmware(fw);
		return ret;
	}

	while (pos < size) {
		int n = min_t(size_t, max_frag, size - pos);
		u8 flag, evt[16];
		int elen;

		if (pos == 28 && pos + n >= size)
			flag = (is_first && is_final) ? 0x00 :
			       is_first ? 0x01 :
			       is_final ? 0x03 : 0x02;
		else if (pos == 28)
			flag = is_first ? 0x01 : 0x02;
		else if (pos + n >= size)
			flag = is_final ? 0x03 : 0x02;
		else
			flag = 0x02;

		chunk[0] = flag;
		memcpy(chunk + 1, buf + pos, n);
		elen = wmt_cmd(c, WMT_OP_PATCH, chunk, 1 + n, evt, sizeof(evt),
			       flag == 0x03 ? 3000 : 2000);
		if (elen < 5 || evt[4] != 0x00) {
			dev_err(c->dev, "patch %s frag %d (flag=%u) failed: elen=%d evt=%*ph\n",
				name, frag, flag, elen, max(0, min(elen, 8)), evt);
			ret = (flag == 0x03 && elen == -ETIMEDOUT) ?
			      -ETIMEDOUT : -EIO;
			break;
		}
		pos += n;
		frag++;
	}

	if (!ret)
		dev_dbg(c->dev, "patch %s OK (%d frags)\n", name, frag);
	kfree(chunk);
	release_firmware(fw);
	return ret;
}

static int consys_power_on(struct mt8163_consys *c)
{
	u32 v, id = 0, pc1, pc2;
	u8 evt[32];
	int i, ret;

	if (c->powered)
		return 0;

	dev_dbg(c->dev, "pre-pwr: pwr_con=%#x pwr_sta=%#x/%#x prot_en=%#x emi_map=%#x osc_en=%#x\n",
		readl(c->spm + SPM_CONN_PWR_CON),
		 readl(c->spm + SPM_PWR_STATUS),
		 readl(c->spm + SPM_PWR_STATUS_2ND),
		 readl(c->top_infra + INFRA_TOPAXI_PROT_EN),
		 readl(c->top_infra + INFRA_CONN_EMI_MAP),
		 readl(c->top_infra + INFRA_CONN_OSC_EN));

	/* 1. Enable MT6323 VCN18/VCN28/VCN33_BT/VCN33_WIFI rails */
	consys_pmic_on(c);
	msleep(5);

	/* 2. Assert CONSYS SW reset (TOPRGU WDT_SWSYSRST bit 12) */
	v = readl(c->rgu + WDT_SWSYSRST);
	writel((v | WDT_SWSYSRST_CONNSYS) | WDT_SWSYSRST_KEY,
	       c->rgu + WDT_SWSYSRST);

	/* 3. Power on CONSYS MTCMOS (legacy SPM_CONN_PWR_CON=0x280) */
	writel(readl(c->spm + SPM_CONN_PWR_CON) | 0x4u,
	       c->spm + SPM_CONN_PWR_CON);
	writel(readl(c->spm + SPM_CONN_PWR_CON) | 0x8u,
	       c->spm + SPM_CONN_PWR_CON);
	for (i = 0; i < 1000; i++) {
		if ((readl(c->spm + SPM_PWR_STATUS) & PWR_STATUS_CONN) &&
		    (readl(c->spm + SPM_PWR_STATUS_2ND) & PWR_STATUS_CONN))
			break;
		udelay(10);
	}
	if (i == 1000) {
		dev_err(c->dev, "CONSYS MTCMOS timeout (sta=%#x/%#x con=%#x)\n",
			readl(c->spm + SPM_PWR_STATUS),
			readl(c->spm + SPM_PWR_STATUS_2ND),
			readl(c->spm + SPM_CONN_PWR_CON));
		return -ETIMEDOUT;
	}
	writel(readl(c->spm + SPM_CONN_PWR_CON) & ~0x10u,
	       c->spm + SPM_CONN_PWR_CON);
	writel(readl(c->spm + SPM_CONN_PWR_CON) & ~0x2u,
	       c->spm + SPM_CONN_PWR_CON);
	writel(readl(c->spm + SPM_CONN_PWR_CON) | 0x1u,
	       c->spm + SPM_CONN_PWR_CON);

	/* Release legacy CONN AXI bus protect bits (MT2701: BIT(2) | BIT(8)) */
	v = readl(c->top_infra + INFRA_TOPAXI_PROT_EN);
	writel(v & ~(BIT(2) | BIT(8)), c->top_infra + INFRA_TOPAXI_PROT_EN);

	/* 4. Program CONSYS EMI mapping (exact MT8163 stock: 0x10001320) */
	if (c->emi_phys) {
		u32 emi = (u32)(((c->emi_phys >> 20) & 0xfff) - 0x400);

		v = readl(c->top_infra + INFRA_CONN_EMI_MAP);
		v |= emi | 0x1000u;
		writel(v, c->top_infra + INFRA_CONN_EMI_MAP);
		dsb(sy);
		dev_dbg(c->dev, "CONSYS EMI phys=%#llx map_reg=%#x (wrote %#x)\n",
			(unsigned long long)c->emi_phys,
			readl(c->top_infra + INFRA_CONN_EMI_MAP), v);
	}

	/* 5. Deassert CONSYS SW reset */
	v = readl(c->rgu + WDT_SWSYSRST);
	writel((v & ~(WDT_SWSYSRST_CONNSYS | 0xff000000u)) | WDT_SWSYSRST_KEY,
	       c->rgu + WDT_SWSYSRST);
	msleep(10);

	/* 6. Poll CONSYS Chip ID (0x18070008), set MCU_CFG bit 18, check CPUPCR */
	for (i = 0; i < 20; i++) {
		id = readl(c->mcu + CONSYS_CHIP_ID);
		if (id && id != 0xffffffff)
			break;
		msleep(20);
	}
	writel(readl(c->mcu + CONSYS_MCU_CFG) | BIT(18),
	       c->mcu + CONSYS_MCU_CFG);
	msleep(10);
	pc1 = readl(c->mcu + CONSYS_CPUPCR);
	msleep(5);
	pc2 = readl(c->mcu + CONSYS_CPUPCR);
	dev_dbg(c->dev, "CONSYS alive: chip_id=%#x cpupcr=%#x -> %#x pwr_con=%#x btif_lsr=%#x\n",
		id, pc1, pc2, readl(c->spm + SPM_CONN_PWR_CON),
		readl(c->btif + BTIF_LSR));
	if (!id || id == 0xffffffff)
		return -ENODEV;

	/* 7. Init BTIF PIO + start STP RX thread */
	if (c->rx_thread) {
		kthread_stop(c->rx_thread);
		c->rx_thread = NULL;
	}
	consys_btif_init(c);
	c->rx_thread = kthread_run(consys_rx_thread_fn, c, "mt8163-stp-rx");
	if (IS_ERR(c->rx_thread)) {
		ret = PTR_ERR(c->rx_thread);
		c->rx_thread = NULL;
		return ret;
	}

	/* 8. WMT RESET handshake */
	{
		u8 rst_param = 0x04;

		ret = wmt_cmd(c, WMT_OP_RESET, &rst_param, 1, evt, sizeof(evt), 2000);
		dev_dbg(c->dev, "WMT RESET ret=%d evt=%*ph (btif_lsr=%#x cpupcr=%#x)\n",
			ret, max(0, min(ret, 12)), evt,
			readl(c->btif + BTIF_LSR), readl(c->mcu + CONSYS_CPUPCR));
		if (ret < 0)
			return ret;
	}

	/* 9. Power on CONSYS DLM/ILM SRAM banks & boost MCU clk to 138.67MHz */
	{
		static const u8 dlm1[] = { 0x01, 0x01, 0x00, 0x01, 0x60, 0x00, 0x10, 0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0f, 0x00, 0x00 };
		static const u8 dlm2[] = { 0x01, 0x01, 0x00, 0x01, 0x60, 0x00, 0x10, 0x80, 0x00, 0x00, 0x00, 0x00, 0xf0, 0x00, 0x00, 0x00 };
		static const u8 dlm3[] = { 0x01, 0x01, 0x00, 0x01, 0x60, 0x00, 0x10, 0x80, 0x00, 0x00, 0x00, 0x00, 0x08, 0x00, 0x00, 0x00 };
		static const u8 clk_en[] = { 0x01, 0x01, 0x00, 0x01, 0x34, 0x03, 0x00, 0x80, 0x00, 0x00, 0x01, 0x00, 0xff, 0xff, 0xff, 0xff };
		static const u8 clk_138[] = { 0x01, 0x01, 0x00, 0x01, 0x0c, 0x01, 0x00, 0x80, 0x59, 0x4d, 0x84, 0x00, 0xff, 0xff, 0xff, 0xff };
		int r1, r2, r3, r4, r5;

		r1 = wmt_cmd(c, 0x08, dlm1, sizeof(dlm1), evt, sizeof(evt), 2000);
		r2 = wmt_cmd(c, 0x08, dlm2, sizeof(dlm2), evt, sizeof(evt), 2000);
		r3 = wmt_cmd(c, 0x08, dlm3, sizeof(dlm3), evt, sizeof(evt), 2000);
		r4 = wmt_cmd(c, 0x08, clk_en, sizeof(clk_en), evt, sizeof(evt), 2000);
		r5 = wmt_cmd(c, 0x08, clk_138, sizeof(clk_138), evt, sizeof(evt), 2000);
		dev_dbg(c->dev, "CONSYS DLM/clk rets=%d/%d/%d/%d/%d\n",
			r1, r2, r3, r4, r5);
	}

	/* 10. Download BOTH ROMv2 patch sections in order */
	ret = consys_download_patch_file(c, "ROMv2_lm_patch_1_1_hdr.bin", true, true);
	if (ret)
		return ret;
	{
		u8 rst_param = 0x04;

		ret = wmt_cmd(c, WMT_OP_RESET, &rst_param, 1, evt, sizeof(evt), 2000);
		dev_dbg(c->dev, "WMT RESET(after 1_1) ret=%d evt=%*ph\n",
			ret, max(0, min(ret, 8)), evt);
		if (ret < 0)
			return ret;
	}
	ret = consys_download_patch_file(c, "ROMv2_lm_patch_1_0_hdr.bin", true, true);
	if (ret == -ETIMEDOUT)
		dev_warn(c->dev, "ROMv2_lm_patch_1_0_hdr.bin final ACK deferred, issuing WMT RESET\n");
	else if (ret)
		return ret;
	{
		u8 rst_param = 0x04;
		static const u8 clk_26[] = { 0x01, 0x01, 0x00, 0x01, 0x0c, 0x01, 0x00, 0x80, 0x00, 0x4d, 0x84, 0x00, 0xff, 0xff, 0xff, 0xff };
		static const u8 clk_dis[] = { 0x01, 0x01, 0x00, 0x01, 0x34, 0x03, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0xff, 0xff, 0xff, 0xff };

		ret = wmt_cmd(c, WMT_OP_RESET, &rst_param, 1, evt, sizeof(evt), 2000);
		dev_dbg(c->dev, "WMT RESET(after 1_0) ret=%d evt=%*ph\n",
			ret, max(0, min(ret, 8)), evt);
		if (ret < 0)
			return ret;
		wmt_cmd(c, 0x08, clk_26, sizeof(clk_26), evt, sizeof(evt), 2000);
		wmt_cmd(c, 0x08, clk_dis, sizeof(clk_dis), evt, sizeof(evt), 2000);
	}

	/* 11. WMT_SOC.cfg: coex_wmt_ant_mode=1, co_clock_flag=0 (standalone 26 MHz xtal) */
	{
		static const u8 ant_mode[] = { 0x01, 0x01 };
		static const u8 co_clk[] = { 0x14, 0x00 };
		static const u8 cal_param = 0x01;

		ret = wmt_cmd(c, WMT_OP_COEX, ant_mode, sizeof(ant_mode), evt, sizeof(evt), 2000);
		dev_dbg(c->dev, "WMT COEX ant_mode=1 ret=%d evt=%*ph\n",
			ret, max(0, min(ret, 8)), evt);
		ret = wmt_cmd(c, WMT_OP_COEX, co_clk, sizeof(co_clk), evt, sizeof(evt), 2000);
		dev_dbg(c->dev, "WMT COEX co_clk=0 ret=%d evt=%*ph\n",
			ret, max(0, min(ret, 8)), evt);
		ret = wmt_cmd(c, 0x14, &cal_param, 1, evt, sizeof(evt), 5000);
		dev_dbg(c->dev, "WMT RF_CAL ret=%d evt=%*ph\n",
			ret, max(0, min(ret, 8)), evt);
	}
	msleep(20);

	c->powered = true;
	if (!consys_bt_running(c))
		consys_vcn33_bt_set(c, false);
	dev_info(c->dev, "MT8163 CONSYS powered and patched!\n");
#if IS_ENABLED(CONFIG_BT)
	if (!c->hdev)
		mod_delayed_work(system_wq, &c->hci_reg_work, 0);
#endif
	return 0;
}

static int consys_func_ctrl(struct mt8163_consys *c, u8 subsys, bool on)
{
	u8 param[2] = { subsys, on ? 1 : 0 };
	u8 evt[16];
	int ret;

	mutex_lock(&c->pwr_lock);
	if (subsys == 0 && on)
		consys_vcn33_bt_set(c, true);
	ret = consys_power_on(c);
	if (ret) {
		if (subsys == 0 && on)
			consys_vcn33_bt_set(c, false);
		mutex_unlock(&c->pwr_lock);
		return ret;
	}

	ret = wmt_cmd(c, WMT_OP_FUNC_CTRL, param, 2, evt, sizeof(evt), 3000);
	if (subsys == 0 && (!on || ret < 5 || evt[4] != 0x00))
		consys_vcn33_bt_set(c, false);
	mutex_unlock(&c->pwr_lock);
	dev_dbg(c->dev, "WMT FUNC_CTRL subsys=%u on=%u ret=%d evt=%*ph\n",
		subsys, on, ret, max(0, min(ret, 8)), evt);
	if (ret < 5 || evt[4] != 0x00)
		return -EIO;
	return 0;
}

int mt8163_consys_wifi_power(bool on)
{
	if (!g_consys)
		return -ENODEV;
	return consys_func_ctrl(g_consys, 3, on);
}

#if IS_ENABLED(CONFIG_BT)
static int consys_hci_open(struct hci_dev *hdev)
{
	struct mt8163_consys *c = hci_get_drvdata(hdev);
	int ret;

	ret = consys_func_ctrl(c, 0, true);
	if (!ret) {
		c->bt_on = true;
		wake_up(&c->rx_wq);
	}
	return ret;
}

static int consys_hci_close(struct hci_dev *hdev)
{
	struct mt8163_consys *c = hci_get_drvdata(hdev);

	if (c->bt_on) {
		consys_func_ctrl(c, 0, false);
		c->bt_on = false;
	}
	return 0;
}

static int consys_hci_flush(struct hci_dev *hdev)
{
	return 0;
}

static int consys_hci_set_bdaddr(struct hci_dev *hdev, const bdaddr_t *bdaddr)
{
	struct sk_buff *skb;
	int err;

	/* MediaTek vendor HCI_SET_BDADDR (OGF 0x3f, OCF 0x001a) */
	skb = __hci_cmd_sync(hdev, 0xfc1a, 6, bdaddr, HCI_INIT_TIMEOUT);
	if (IS_ERR(skb)) {
		err = PTR_ERR(skb);
		bt_dev_err(hdev, "changing MediaTek BD_ADDR failed (%d)", err);
		return err;
	}
	kfree_skb(skb);
	return 0;
}

static int consys_hci_send_frame(struct hci_dev *hdev, struct sk_buff *skb)
{
	struct mt8163_consys *c = hci_get_drvdata(hdev);
	u8 *buf;
	int ret;

	buf = kmalloc(1 + skb->len, GFP_KERNEL);
	if (!buf) {
		kfree_skb(skb);
		return -ENOMEM;
	}
	buf[0] = hci_skb_pkt_type(skb);
	memcpy(buf + 1, skb->data, skb->len);
	ret = stp_send_pkt(c, STP_TYPE_BT, buf, 1 + skb->len);
	kfree(buf);
	kfree_skb(skb);
	return ret;
}

static void consys_hci_reg_work_fn(struct work_struct *work)
{
	struct mt8163_consys *c =
		container_of(work, struct mt8163_consys, hci_reg_work.work);
	struct hci_dev *hdev;

	if (c->hdev)
		return;

	/*
	 * Defer hci_register_dev() until CONSYS firmware is accessible so the
	 * initial HCI_SETUP power-on succeeds and BlueZ mgmt registers hci0.
	 */
	if (!c->powered) {
		const struct firmware *fw;

		if (firmware_request_nowarn(&fw, "ROMv2_lm_patch_1_1_hdr.bin",
					    c->dev)) {
			if (++c->hci_reg_tries < 30)
				schedule_delayed_work(&c->hci_reg_work,
						      msecs_to_jiffies(2000));
			return;
		}
		release_firmware(fw);
	}

	hdev = hci_alloc_dev();
	if (!hdev)
		return;

	hdev->bus = HCI_SMD;
	hci_set_drvdata(hdev, c);
	hdev->open = consys_hci_open;
	hdev->close = consys_hci_close;
	hdev->flush = consys_hci_flush;
	hdev->send = consys_hci_send_frame;
	hdev->set_bdaddr = consys_hci_set_bdaddr;
	hci_set_quirk(hdev, HCI_QUIRK_BROKEN_LOCAL_EXT_FEATURES_PAGE_2);
	SET_HCIDEV_DEV(hdev, c->dev);
	if (hci_register_dev(hdev) < 0) {
		hci_free_dev(hdev);
		return;
	}
	c->hdev = hdev;
	dev_info(c->dev, "registered Bluetooth %s\n", hdev->name);
}
#endif

/* ===================== /dev/stpgps (STP_TYPE_GPS) ===================== */

#define COMBO_IOC_GPS_HWVER		6
#define COMBO_IOC_GPS_IC_HW_VERSION	7
#define COMBO_IOC_GPS_IC_FW_VERSION	8
#define COMBO_IOC_D1_EFUSE_GET		9
#define COMBO_IOC_RTC_FLAG		10
#define COMBO_IOC_CO_CLOCK_FLAG		11
#define COMBO_IOC_TRIGGER_WMT_ASSERT	12
#define COMBO_IOC_WMT_STATUS		13
#define COMBO_IOC_TAKE_GPS_WAKELOCK	14
#define COMBO_IOC_GIVE_GPS_WAKELOCK	15
#define COMBO_IOC_GET_GPS_LNA_PIN	16

static int stpgps_open(struct inode *inode, struct file *file)
{
	struct mt8163_consys *c = container_of(file->private_data,
					       struct mt8163_consys,
					       gps_miscdev);
	unsigned long flags;
	int ret = 0;

	file->private_data = c;

	mutex_lock(&c->gps_lock);
	if (!c->gps_on) {
		spin_lock_irqsave(&c->gps_rx_lock, flags);
		kfifo_reset(&c->gps_rx_fifo);
		spin_unlock_irqrestore(&c->gps_rx_lock, flags);

		if (c->gps_lna_gpio)
			gpiod_set_value_cansleep(c->gps_lna_gpio, 1);

		ret = consys_func_ctrl(c, STP_TYPE_GPS, true);
		if (ret) {
			if (c->gps_lna_gpio)
				gpiod_set_value_cansleep(c->gps_lna_gpio, 0);
			dev_err(c->dev, "stpgps: WMT GPS power-on failed: %d\n", ret);
		} else {
			c->gps_on = true;
			wake_up(&c->rx_wq);
			dev_info(c->dev, "stpgps: GPS powered on%s\n",
				 c->gps_lna_gpio ? " (LNA enabled)" : "");
		}
	}
	mutex_unlock(&c->gps_lock);
	return ret;
}

static int stpgps_release(struct inode *inode, struct file *file)
{
	struct mt8163_consys *c = file->private_data;

	mutex_lock(&c->gps_lock);
	if (c->gps_on) {
		consys_func_ctrl(c, STP_TYPE_GPS, false);
		if (c->gps_lna_gpio)
			gpiod_set_value_cansleep(c->gps_lna_gpio, 0);
		c->gps_on = false;
		wake_up_interruptible(&c->gps_rx_wq);
		dev_info(c->dev, "stpgps: GPS powered off\n");
	}
	mutex_unlock(&c->gps_lock);
	return 0;
}

static ssize_t stpgps_read(struct file *file, char __user *buf,
			   size_t count, loff_t *ppos)
{
	struct mt8163_consys *c = file->private_data;
	unsigned int copied = 0;
	u8 tmp[1024];
	unsigned long flags;
	int ret;

	if (!count)
		return 0;

	if (kfifo_is_empty(&c->gps_rx_fifo)) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(c->gps_rx_wq,
					       !kfifo_is_empty(&c->gps_rx_fifo) ||
					       !c->gps_on);
		if (ret)
			return ret;
		if (!c->gps_on && kfifo_is_empty(&c->gps_rx_fifo))
			return 0;
	}

	spin_lock_irqsave(&c->gps_rx_lock, flags);
	copied = kfifo_out(&c->gps_rx_fifo, tmp, min_t(size_t, count, sizeof(tmp)));
	spin_unlock_irqrestore(&c->gps_rx_lock, flags);

	if (copied && copy_to_user(buf, tmp, copied))
		return -EFAULT;
	return copied;
}

static ssize_t stpgps_write(struct file *file, const char __user *buf,
			    size_t count, loff_t *ppos)
{
	struct mt8163_consys *c = file->private_data;
	u8 kbuf[1024];
	size_t sent = 0;
	int ret;

	if (!count)
		return 0;

	while (sent < count) {
		size_t chunk = min_t(size_t, count - sent, sizeof(kbuf));

		if (copy_from_user(kbuf, buf + sent, chunk))
			return sent ? sent : -EFAULT;
		ret = stp_send_pkt(c, STP_TYPE_GPS, kbuf, chunk);
		if (ret)
			return sent ? sent : ret;
		sent += chunk;
	}
	return sent;
}

static __poll_t stpgps_poll(struct file *file, poll_table *wait)
{
	struct mt8163_consys *c = file->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(file, &c->gps_rx_wq, wait);
	if (!kfifo_is_empty(&c->gps_rx_fifo))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static long stpgps_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	u32 val;

	switch (cmd) {
	case COMBO_IOC_GPS_HWVER:
	case COMBO_IOC_GPS_IC_HW_VERSION:
	case COMBO_IOC_GPS_IC_FW_VERSION:
		val = 0x8a00;
		if (copy_to_user((void __user *)arg, &val, sizeof(val)))
			return -EFAULT;
		return 0;
	case COMBO_IOC_RTC_FLAG:
	case COMBO_IOC_CO_CLOCK_FLAG:
	case COMBO_IOC_D1_EFUSE_GET:
	case COMBO_IOC_TRIGGER_WMT_ASSERT:
	case COMBO_IOC_WMT_STATUS:
	case COMBO_IOC_TAKE_GPS_WAKELOCK:
	case COMBO_IOC_GIVE_GPS_WAKELOCK:
		return 0;
	case COMBO_IOC_GET_GPS_LNA_PIN:
		val = 118;
		if (copy_to_user((void __user *)arg, &val, sizeof(val)))
			return -EFAULT;
		return 0;
	default:
		return 0;
	}
}

static long stpgps_compat_ioctl(struct file *file, unsigned int cmd,
				unsigned long arg)
{
	return stpgps_ioctl(file, cmd, (unsigned long)compat_ptr(arg));
}

static const struct file_operations stpgps_fops = {
	.owner		= THIS_MODULE,
	.open		= stpgps_open,
	.release	= stpgps_release,
	.read		= stpgps_read,
	.write		= stpgps_write,
	.poll		= stpgps_poll,
	.unlocked_ioctl	= stpgps_ioctl,
	.compat_ioctl	= stpgps_compat_ioctl,
};

static ssize_t boot_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct mt8163_consys *c = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&c->pwr_lock);
	ret = consys_power_on(c);
	mutex_unlock(&c->pwr_lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(boot);

static ssize_t bt_store(struct device *dev, struct device_attribute *attr,
			const char *buf, size_t count)
{
	struct mt8163_consys *c = dev_get_drvdata(dev);
	int ret = consys_func_ctrl(c, 0, buf[0] != '0');

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(bt);

static ssize_t wifi_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct mt8163_consys *c = dev_get_drvdata(dev);
	int ret = consys_func_ctrl(c, 3, buf[0] != '0');

	if (!ret && buf[0] != '0') {
		dev_dbg(c->dev, "WIFI HIF 0x180f0000: chip_id=%#x whlpcr=%#x whcr=%#x whisr=%#x\n",
			readl(c->wifi + 0x00), readl(c->wifi + 0x04),
			readl(c->wifi + 0x0c), readl(c->wifi + 0x10));
	}
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(wifi);

static struct attribute *consys_attrs[] = {
	&dev_attr_boot.attr,
	&dev_attr_bt.attr,
	&dev_attr_wifi.attr,
	NULL,
};
ATTRIBUTE_GROUPS(consys);

static int mt8163_consys_probe(struct platform_device *pdev)
{
	struct mt8163_consys *c;
	struct device_node *rmem_np;
	struct reserved_mem *rmem;
	int ret;

	c = devm_kzalloc(&pdev->dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->dev = &pdev->dev;
	mutex_init(&c->pwr_lock);
	mutex_init(&c->stp_lock);
	mutex_init(&c->gps_lock);
	spin_lock_init(&c->gps_rx_lock);
	init_completion(&c->wmt_done);
	init_waitqueue_head(&c->rx_wq);
	init_waitqueue_head(&c->gps_rx_wq);
	INIT_KFIFO(c->gps_rx_fifo);

	c->mcu = devm_ioremap(&pdev->dev, CONSYS_MCU_BASE, 0x1000);
	c->wifi = devm_ioremap(&pdev->dev, CONSYS_WIFI_BASE, 0x100);
	c->rgu = devm_ioremap(&pdev->dev, TOPRGU_BASE, 0x100);
	c->top_infra = devm_ioremap(&pdev->dev, TOP_INFRA_BASE, 0x2000);
	c->spm = devm_ioremap(&pdev->dev, SPM_BASE, 0x1000);
	c->btif = devm_ioremap(&pdev->dev, BTIF_BASE, 0x1000);
	if (!c->mcu || !c->wifi || !c->rgu || !c->top_infra || !c->spm || !c->btif)
		return -ENOMEM;

	rmem_np = of_find_compatible_node(NULL, NULL, "mediatek,consys-reserve-memory");
	if (rmem_np) {
		rmem = of_reserved_mem_lookup(rmem_np);
		of_node_put(rmem_np);
		if (rmem) {
			c->emi_phys = rmem->base;
			c->emi_size = rmem->size;
			c->emi_virt = devm_ioremap(&pdev->dev, c->emi_phys, c->emi_size);
			dev_dbg(&pdev->dev, "reserved EMI %#llx+%#zx\n",
				(unsigned long long)c->emi_phys, c->emi_size);
		}
	}

	platform_set_drvdata(pdev, c);
	g_consys = c;

	c->btif_irq = platform_get_irq_byname_optional(pdev, "btif");
	if (c->btif_irq > 0) {
		writel(BIT(31), c->top_infra + INFRA_CG0_CLR);
		writel(BIT(26), c->top_infra + INFRA_CG1_CLR);
		writel(0, c->btif + BTIF_IER);
		ret = devm_request_irq(&pdev->dev, c->btif_irq, consys_btif_irq,
				       0, "mt8163-btif", c);
		if (ret) {
			dev_warn(&pdev->dev, "btif irq %d failed: %d (using polling)\n",
				 c->btif_irq, ret);
			c->btif_irq = 0;
		}
	}

	ret = sysfs_create_groups(&pdev->dev.kobj, consys_groups);
	if (ret)
		return ret;

	c->gps_lna_gpio = devm_gpiod_get_optional(&pdev->dev, "gps-lna",
						  GPIOD_OUT_LOW);
	if (IS_ERR(c->gps_lna_gpio)) {
		dev_warn(&pdev->dev, "gps-lna gpio err=%ld\n",
			 PTR_ERR(c->gps_lna_gpio));
		c->gps_lna_gpio = NULL;
	}

	c->gps_miscdev.minor = MISC_DYNAMIC_MINOR;
	c->gps_miscdev.name = "stpgps";
	c->gps_miscdev.fops = &stpgps_fops;
	c->gps_miscdev.parent = &pdev->dev;
	ret = misc_register(&c->gps_miscdev);
	if (ret)
		dev_warn(&pdev->dev, "failed to register /dev/stpgps: %d\n", ret);
	else
		dev_info(&pdev->dev, "registered GNSS char device /dev/stpgps\n");

#if IS_ENABLED(CONFIG_BT)
	INIT_DELAYED_WORK(&c->hci_reg_work, consys_hci_reg_work_fn);
	schedule_delayed_work(&c->hci_reg_work, msecs_to_jiffies(2000));
#endif

	dev_info(&pdev->dev, "MT8163 CONSYS driver ready\n");
	return 0;
}

static int mt8163_consys_suspend(struct device *dev)
{
	struct mt8163_consys *c = dev_get_drvdata(dev);

	if (c->powered && c->btif) {
		writel(0x01, c->btif + BTIF_SLEEP_EN);
		writel(0x00, c->btif + BTIF_WAK);
	}
	return 0;
}

static int mt8163_consys_resume(struct device *dev)
{
	struct mt8163_consys *c = dev_get_drvdata(dev);

	if (c->powered && c->btif) {
		writel(0x00, c->btif + BTIF_SLEEP_EN);
		writel(0x00, c->btif + BTIF_WAK);
		udelay(80);
		writel(0x01, c->btif + BTIF_WAK);
	}
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mt8163_consys_pm_ops,
				mt8163_consys_suspend,
				mt8163_consys_resume);

static const struct of_device_id mt8163_consys_of_match[] = {
	{ .compatible = "mediatek,mt8163-consys" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt8163_consys_of_match);

static struct platform_driver mt8163_consys_driver = {
	.probe = mt8163_consys_probe,
	.driver = {
		.name = "mt8163-consys",
		.of_match_table = mt8163_consys_of_match,
		.pm = pm_sleep_ptr(&mt8163_consys_pm_ops),
	},
};
builtin_platform_driver(mt8163_consys_driver);

MODULE_DESCRIPTION("MediaTek MT8163 CONSYS/BTIF/STP/WMT driver");
MODULE_LICENSE("GPL");

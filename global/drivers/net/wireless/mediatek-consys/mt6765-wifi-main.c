// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6765 CONNSYS/CONNAC1 WiFi cfg80211 driver
 */

#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/etherdevice.h>
#include <linux/firmware.h>
#include <linux/ieee80211.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/skbuff.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>

/* CONNAC bus offsets (base 0x18000000, size 0x100000) */
#define CONNAC_MCU_BASE		0x02000
#define CONNAC_WPDMA_BASE	0x04000
#define CONNAC_DMASCH_BASE	0x06000
#define CONNAC_HOST_CSR_BASE	0x07000
#define CONNAC_CFG_BASE		0xb1000
#define CONNAC_AFE_BASE		0xc1000

#define CONNAC_HW_VER		(CONNAC_MCU_BASE + 0x000)
#define CONNAC_FW_VER		(CONNAC_MCU_BASE + 0x004)
#define CONNAC_COCLK_CFG	(CONNAC_MCU_BASE + 0x114)
#define CONNAC_MCU_MISC		(CONNAC_MCU_BASE + 0x150)
#define CONNAC_MCU_POLL_RDY	(CONNAC_MCU_BASE + 0x600)

#define CONNAC_CHIP_VER		(CONNAC_CFG_BASE + 0x010)
#define CONNAC_SW_SYNC0		(CONNAC_AFE_BASE + 0x140)
#define CONNAC_AFE_COCLK	(CONNAC_AFE_BASE + 0x204)

#define CONNAC_LPCTL		(CONNAC_HOST_CSR_BASE + 0x000)
#define CONNAC_HOST_IRQ_EN	(CONNAC_HOST_CSR_BASE + 0x008)

/* WPDMA registers (offsets from 0x18000000) */
#define WPDMA_HIF_RST		0x04100
#define WPDMA_MISC_CFG		0x04160
#define WPDMA_PAUSE_RCR		0x041f4
#define WPDMA_INT_STA		0x04200
#define WPDMA_INT_MASK		0x04204
#define WPDMA_GLO_CFG		0x04208
#define WPDMA_RST_IDX		0x0420c
#define WPDMA_TX_RING_BASE(n)	(0x04300 + (n) * 0x10)
#define WPDMA_RX_RING_BASE(n)	(0x04400 + (n) * 0x10)
#define WPDMA_TX_RING_EXT(n)	(0x04500 + (n) * 0x4)
#define WPDMA_RX_RING_EXT(n)	(0x04580 + (n) * 0x4)

#define RING_OFF_BASE		0x0
#define RING_OFF_CNT		0x4
#define RING_OFF_CIDX		0x8
#define RING_OFF_DIDX		0xc

#define WPDMA_TX_RING_DATA0	0
#define WPDMA_TX_RING_FWDL	3
#define WPDMA_TX_RING_CMD	15
#define WPDMA_RX_RING_DATA	0
#define WPDMA_RX_RING_EVT	1

#define WPDMA_INT_RX0		BIT(0)
#define WPDMA_INT_RX1		BIT(1)
#define WPDMA_INT_MASK_VAL	(WPDMA_INT_RX0 | WPDMA_INT_RX1)

#define TX_DATA_DESC_CNT	64
#define TX_CMD_DESC_CNT		64
#define TX_FWDL_DESC_CNT	64
#define RX_DATA_DESC_CNT	64
#define RX_EVT_DESC_CNT		64

#define TX_DATA_BUF_SIZE	2048
#define TX_CMD_BUF_SIZE		4096
#define TX_FWDL_BUF_SIZE	4096
#define RX_DATA_BUF_SIZE	2352
#define RX_EVT_BUF_SIZE		3840

#define TX_QUEUE_STOP_THRESH	64
#define TX_QUEUE_WAKE_THRESH	32

/* TOPRGU WDT_SWSYSRST (0x10007018) */
#define WDT_SWSYSRST		0x018
#define WDT_SWSYSRST_KEY	0x88000000
#define WDT_SWSYSRST_CONNSYS	BIT(12)

/* INFRACFG_AO (0x10001000) */
#define INFRA_CONN_EMI_MAP	0x380
#define INFRA_CONN_EMI_CTRL	0x388

/* MT6357 PMIC DCXO_CW00_SET (0x78a) */
#define MT6357_DCXO_CW00_SET	0x78a
#define MT6357_XO_EXTBUF2_EN_M	BIT(5)

/* Gen4m runtime MCU Command IDs */
#define CMD_ID_BASIC_CONFIG		0x02
#define CMD_ID_SCAN_REQ_V2		0x03
#define CMD_ID_ADD_REMOVE_KEY		0x07
#define CMD_ID_ACTIVATE_NETWORK		0x11
#define CMD_ID_UPDATE_BSS_INFO		0x12
#define CMD_ID_UPDATE_STA_RECORD	0x13
#define CMD_ID_CH_PRIVILEGE		0x1c
#define CMD_ID_GET_NIC_CAPABILITY	0x80

/* Gen4m MCU Event IDs */
#define EVENT_ID_SCAN_DONE		0x0d
#define EVENT_ID_CH_PRIVILEGE		0x18

#define AP_WLAN_IDX			1
#define BMC_WLAN_IDX			0

struct wpdma_desc {
	__le32 buf0;
	__le32 ctrl;
	__le32 buf1;
	__le32 info;
} __packed;

struct connac_fw_region {
	__le32 decomp_crc;
	__le32 decomp_len;
	__le32 decomp_blk_sz;
	u8 rsv[4];
	__le32 addr;
	__le32 len;
	u8 feature_set;
	u8 rsv1[15];
} __packed;

struct connac_fw_trailer {
	u8 chip_info;
	u8 eco_code;
	u8 n_region;
	u8 format_ver;
	u8 format_flag;
	u8 rsv[2];
	char fw_ver[10];
	char build_date[15];
	__le32 crc;
} __packed;

struct wpdma_ring {
	int hw_idx;
	bool is_rx;
	u32 cnt;
	u32 buf_size;
	u32 cidx;
	struct wpdma_desc *desc;
	phys_addr_t desc_phys;
	u8 *buf_va;
	phys_addr_t buf_phys;
};

struct mt6765_wifi_priv {
	struct device *dev;
	struct wiphy *wiphy;
	struct net_device *ndev;
	struct wireless_dev wdev;

	void __iomem *connac;
	void __iomem *infracfg;
	void __iomem *gpio;
	void __iomem *toprgu;
	void __iomem *emi;
	phys_addr_t emi_phys;
	resource_size_t emi_size;
	void __iomem *rsv;
	phys_addr_t rsv_phys;
	resource_size_t rsv_size;
	size_t rsv_used;

	struct regulator *vcn18;
	struct regulator *vcn28;
	struct regulator *vcn33;
	int irq;
	bool irq_requested;
	bool powered;
	bool hw_up;
	bool suspended;

	struct wpdma_ring tx_fwdl;
	struct wpdma_ring tx_cmd;
	struct wpdma_ring tx_data;
	struct wpdma_ring rx_data;
	struct wpdma_ring rx_evt;

	struct mutex state_lock;
	struct mutex cmd_lock;
	struct mutex tx_cmd_lock;

	u8 seq;
	u8 scan_seq;
	u8 ch_token;
	u16 tx_seq;

	/* Synchronous MCU event wait */
	struct completion cmd_done;
	u8 cmd_wait_seq;
	bool cmd_waiting;
	u8 cmd_resp[512];
	size_t cmd_resp_len;

	/* Channel grant wait */
	struct completion ch_done;
	bool ch_waiting;

	/* Management Auth/Assoc response wait */
	struct completion mgmt_done;
	u16 mgmt_wait_stype;
	bool mgmt_waiting;
	u8 mgmt_rx[1024];
	size_t mgmt_rx_len;

	/* Active scan state */
	struct cfg80211_scan_request *scan_req;
	struct delayed_work scan_timeout_work;

	/* Connection state */
	bool connected;
	bool ptk_installed;
	u8 bssid[ETH_ALEN];
	u8 ssid[IEEE80211_MAX_SSID_LEN];
	u8 ssid_len;
	u8 cur_ch;
	u16 aid;
	u16 beacon_int;
	bool ap_ht;
	bool ap_wmm;
	u8 auth_mode;
	u8 enc_status;

	/* 802.11 Data/EAPOL TX workqueue */
	struct sk_buff_head tx_q;
	struct work_struct tx_work;

	u32 wake_rx_pkts;
};

#define CHAN2G(_channel, _freq) {			\
	.band = NL80211_BAND_2GHZ,			\
	.center_freq = (_freq),				\
	.hw_value = (_channel),				\
	.max_power = 20,				\
}

static struct ieee80211_channel mt6765_channels_2ghz[] = {
	CHAN2G(1, 2412), CHAN2G(2, 2417), CHAN2G(3, 2422), CHAN2G(4, 2427),
	CHAN2G(5, 2432), CHAN2G(6, 2437), CHAN2G(7, 2442), CHAN2G(8, 2447),
	CHAN2G(9, 2452), CHAN2G(10, 2457), CHAN2G(11, 2462), CHAN2G(12, 2467),
	CHAN2G(13, 2472),
};

static struct ieee80211_rate mt6765_rates_2ghz[] = {
	{ .bitrate = 10,  .hw_value = 0x00 },
	{ .bitrate = 20,  .hw_value = 0x01, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 55,  .hw_value = 0x02, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 110, .hw_value = 0x03, .flags = IEEE80211_RATE_SHORT_PREAMBLE },
	{ .bitrate = 60,  .hw_value = 0x0b },
	{ .bitrate = 90,  .hw_value = 0x0f },
	{ .bitrate = 120, .hw_value = 0x0a },
	{ .bitrate = 180, .hw_value = 0x0e },
	{ .bitrate = 240, .hw_value = 0x09 },
	{ .bitrate = 360, .hw_value = 0x0d },
	{ .bitrate = 480, .hw_value = 0x08 },
	{ .bitrate = 540, .hw_value = 0x0c },
};

static struct ieee80211_supported_band mt6765_band_2ghz = {
	.channels = mt6765_channels_2ghz,
	.n_channels = ARRAY_SIZE(mt6765_channels_2ghz),
	.bitrates = mt6765_rates_2ghz,
	.n_bitrates = ARRAY_SIZE(mt6765_rates_2ghz),
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_SGI_20 | IEEE80211_HT_CAP_RX_STBC,
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K,
		.ampdu_density = IEEE80211_HT_MPDU_DENSITY_4,
		.mcs = {
			.rx_mask = { 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
};

static const u32 mt6765_cipher_suites[] = {
	WLAN_CIPHER_SUITE_WEP40,
	WLAN_CIPHER_SUITE_WEP104,
	WLAN_CIPHER_SUITE_TKIP,
	WLAN_CIPHER_SUITE_CCMP,
	WLAN_CIPHER_SUITE_AES_CMAC,
};

/* ---------------- Reserved memory & CONNSYS power-on ---------------- */

static int mt6765_rsv_alloc(struct mt6765_wifi_priv *priv, size_t size,
			    size_t align, void **va_out, phys_addr_t *pa_out)
{
	size_t off = ALIGN(priv->rsv_used, align);

	if (off + size > priv->rsv_size)
		return -ENOMEM;

	*va_out = (void __force *)(priv->rsv + off);
	*pa_out = priv->rsv_phys + off;
	memset_io(priv->rsv + off, 0, size);
	priv->rsv_used = off + size;
	return 0;
}

static void mt6765_enable_clk_buf(struct device *dev)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct regmap *pmic_regmap;
	void __iomem *pwrap;
	u32 val;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6357");
	if (np) {
		pdev = of_find_device_by_node(np);
		of_node_put(np);
		if (pdev) {
			pmic_regmap = dev_get_regmap(pdev->dev.parent, NULL);
			if (pmic_regmap)
				regmap_write(pmic_regmap, MT6357_DCXO_CW00_SET,
					     BIT(3) | MT6357_XO_EXTBUF2_EN_M);
			put_device(&pdev->dev);
		}
	}

	pwrap = ioremap(0x1000d000, 0x200);
	if (pwrap) {
		val = readl(pwrap + 0x188);
		writel(val | BIT(1), pwrap + 0x188);
		iounmap(pwrap);
	}
}

static int mt6765_load_emi_patch(struct mt6765_wifi_priv *priv,
				 const char *name, u32 emi_off, bool optional)
{
	const struct firmware *fw;
	int ret;

	ret = request_firmware(&fw, name, priv->dev);
	if (ret) {
		if (!optional)
			dev_err(priv->dev, "request_firmware(%s) failed: %d\n",
				name, ret);
		return optional ? 0 : ret;
	}

	if (fw->size <= 48 || emi_off + (fw->size - 48) > priv->emi_size) {
		release_firmware(fw);
		return -EINVAL;
	}

	memcpy_toio(priv->emi + emi_off, fw->data + 48, fw->size - 48);
	dsb(sy);
	release_firmware(fw);
	return 0;
}

static int mt6765_consys_power_on(struct mt6765_wifi_priv *priv)
{
	struct device *dev = priv->dev;
	u32 val;
	int ret;

	memset_io(priv->emi + 0x68000, 0, 0x400);
	memset_io(priv->emi + 0x70400, 0, 0x8000);

	if (priv->vcn18 && regulator_enable(priv->vcn18))
		dev_warn(dev, "vcn18 enable failed\n");

	/* CONNSYS GPIO muxing */
	val = readl(priv->gpio + 0x3f0);
	writel((val & ~0x77U) | 0x11U, priv->gpio + 0x3f0);
	dsb(sy);

	val = readl(priv->gpio + 0x3e0);
	writel((val & 0x8888888fU) | 0x11111110U, priv->gpio + 0x3e0);
	dsb(sy);

	udelay(500);
	mt6765_enable_clk_buf(dev);

	if (priv->vcn28 && regulator_enable(priv->vcn28))
		dev_warn(dev, "vcn28 enable failed\n");
	if (priv->vcn33 && regulator_enable(priv->vcn33))
		dev_warn(dev, "vcn33 enable failed\n");

	/* Map CONNSYS EMI base in INFRACFG_AO */
	val = readl(priv->infracfg + INFRA_CONN_EMI_MAP);
	val = (val & 0xfffff000U) | ((priv->emi_phys >> 24) & 0xfffU);
	writel(val, priv->infracfg + INFRA_CONN_EMI_MAP);
	dsb(sy);

	val = readl(priv->infracfg + INFRA_CONN_EMI_CTRL);
	writel((val & 0xf000ffffU) | 0x00100000U,
	       priv->infracfg + INFRA_CONN_EMI_CTRL);
	dsb(sy);

	/* Assert CONNSYS SW reset before powering CONN domain */
	val = readl(priv->toprgu + WDT_SWSYSRST);
	writel(val | WDT_SWSYSRST_KEY | WDT_SWSYSRST_CONNSYS,
	       priv->toprgu + WDT_SWSYSRST);
	dsb(sy);

	if (!priv->powered) {
		ret = pm_runtime_resume_and_get(dev);
		if (ret < 0) {
			dev_err(dev, "pm_runtime_resume_and_get failed: %d\n",
				ret);
			return ret;
		}
		priv->powered = true;
	}
	udelay(50);

	ret = readl_poll_timeout(priv->connac + CONNAC_CHIP_VER, val,
				 val == 0x10020300, 20000, 200000);
	if (ret) {
		dev_err(dev, "CONNSYS CHIP_VER poll failed: 0x%08x\n", val);
		return ret;
	}

	mt6765_load_emi_patch(priv, "soc1_0_ram_bt_1_1_hdr.bin", 0x80000, true);
	ret = mt6765_load_emi_patch(priv, "soc1_0_ram_wifi_1_1_hdr.bin",
				    0x140000, false);
	if (ret)
		return ret;
	ret = mt6765_load_emi_patch(priv, "soc1_0_ram_mcu_1_1_hdr.bin",
				    0x0, false);
	if (ret)
		return ret;

	val = readl(priv->connac + CONNAC_COCLK_CFG);
	writel((val & ~0xffffU) | 0x17U, priv->connac + CONNAC_COCLK_CFG);
	dsb(sy);

	val = readl(priv->connac + CONNAC_AFE_COCLK);
	writel(val & ~BIT(0), priv->connac + CONNAC_AFE_COCLK);
	dsb(sy);

	val = readl(priv->connac + CONNAC_MCU_MISC);
	writel(val | 0x00208001U, priv->connac + CONNAC_MCU_MISC);
	dsb(sy);

	/* Release CONNSYS reset */
	val = readl(priv->toprgu + WDT_SWSYSRST);
	writel((val & ~WDT_SWSYSRST_CONNSYS) | WDT_SWSYSRST_KEY,
	       priv->toprgu + WDT_SWSYSRST);
	dsb(sy);

	ret = readl_poll_timeout(priv->connac + CONNAC_MCU_POLL_RDY, val,
				 val == 0x1d1e, 20000, 300000);
	if (ret) {
		dev_err(dev, "CONNSYS boot poll failed: 0x%08x\n", val);
		return ret;
	}
	msleep(20);

	/* Claim Driver Own */
	writel(0x2, priv->connac + CONNAC_LPCTL);
	ret = readl_poll_timeout(priv->connac + CONNAC_LPCTL, val,
				 (val & BIT(0)) == 0, 1000, 100000);
	if (ret) {
		dev_err(dev, "LPCTL driver own failed: 0x%08x\n", val);
		return ret;
	}
	writel(0x1, priv->connac + CONNAC_HOST_IRQ_EN);
	dev_info(dev, "CONNSYS booted (HW=0x%04x FW=0x%04x)\n",
		 readl(priv->connac + CONNAC_HW_VER) & 0xffff,
		 readl(priv->connac + CONNAC_FW_VER) & 0xffff);
	return 0;
}

/* ---------------- WPDMA Ring & Firmware Loading ---------------- */

static int mt6765_wpdma_alloc_ring(struct mt6765_wifi_priv *priv,
				   struct wpdma_ring *ring, int hw_idx,
				   bool is_rx, u32 cnt, u32 buf_size)
{
	void *va;
	int i, ret;

	ring->hw_idx = hw_idx;
	ring->is_rx = is_rx;
	ring->cnt = cnt;
	ring->buf_size = buf_size;
	ring->cidx = is_rx ? (cnt - 1) : 0;

	ret = mt6765_rsv_alloc(priv, cnt * sizeof(struct wpdma_desc), 64,
			       &va, &ring->desc_phys);
	if (ret)
		return ret;
	ring->desc = va;

	ret = mt6765_rsv_alloc(priv, cnt * buf_size, 64,
			       &va, &ring->buf_phys);
	if (ret)
		return ret;
	ring->buf_va = va;

	if (is_rx) {
		for (i = 0; i < cnt; i++) {
			phys_addr_t p = ring->buf_phys + (phys_addr_t)i * buf_size;

			ring->desc[i].buf0 = cpu_to_le32(lower_32_bits(p));
			ring->desc[i].ctrl = cpu_to_le32((buf_size & 0x3fffU) << 16);
			ring->desc[i].buf1 = 0;
			ring->desc[i].info = cpu_to_le32(upper_32_bits(p) & 0xf);
		}
	}
	wmb();
	return 0;
}

static void mt6765_wpdma_program_ring(struct mt6765_wifi_priv *priv,
				      struct wpdma_ring *ring)
{
	u32 base = ring->is_rx ? WPDMA_RX_RING_BASE(ring->hw_idx)
			       : WPDMA_TX_RING_BASE(ring->hw_idx);
	u32 ext = ring->is_rx ? WPDMA_RX_RING_EXT(ring->hw_idx)
			      : WPDMA_TX_RING_EXT(ring->hw_idx);

	writel(lower_32_bits(ring->desc_phys), priv->connac + base + RING_OFF_BASE);
	writel(upper_32_bits(ring->desc_phys) & 0xf, priv->connac + ext);
	writel(ring->cnt, priv->connac + base + RING_OFF_CNT);
	writel(ring->cidx, priv->connac + base + RING_OFF_CIDX);
}

static int mt6765_wpdma_init(struct mt6765_wifi_priv *priv)
{
	u32 val;
	int ret;

	priv->rsv_used = 0;
	ret = mt6765_wpdma_alloc_ring(priv, &priv->tx_data, WPDMA_TX_RING_DATA0,
				      false, TX_DATA_DESC_CNT, TX_DATA_BUF_SIZE);
	if (ret)
		return ret;
	ret = mt6765_wpdma_alloc_ring(priv, &priv->tx_cmd, WPDMA_TX_RING_CMD,
				      false, TX_CMD_DESC_CNT, TX_CMD_BUF_SIZE);
	if (ret)
		return ret;
	ret = mt6765_wpdma_alloc_ring(priv, &priv->tx_fwdl, WPDMA_TX_RING_FWDL,
				      false, TX_FWDL_DESC_CNT, TX_FWDL_BUF_SIZE);
	if (ret)
		return ret;
	ret = mt6765_wpdma_alloc_ring(priv, &priv->rx_data, WPDMA_RX_RING_DATA,
				      true, RX_DATA_DESC_CNT, RX_DATA_BUF_SIZE);
	if (ret)
		return ret;
	ret = mt6765_wpdma_alloc_ring(priv, &priv->rx_evt, WPDMA_RX_RING_EVT,
				      true, RX_EVT_DESC_CNT, RX_EVT_BUF_SIZE);
	if (ret)
		return ret;

	/* Reset HIF & WPDMA */
	writel(0x0, priv->connac + WPDMA_HIF_RST);
	dsb(sy);
	writel(0x30, priv->connac + WPDMA_HIF_RST);
	dsb(sy);

	/* DMASCH init */
	val = readl(priv->connac + CONNAC_DMASCH_BASE + 0x1c);
	writel((val & 0xf000f000U) | 0x00180001U,
	       priv->connac + CONNAC_DMASCH_BASE + 0x1c);
	writel(0xfffe0000U, priv->connac + CONNAC_DMASCH_BASE + 0x10);
	writel(0x0fff0003U, priv->connac + CONNAC_DMASCH_BASE + 0x20);
	dsb(sy);

	/* Disable DMA & wait idle */
	val = readl(priv->connac + WPDMA_GLO_CFG);
	writel(val & ~0x5U, priv->connac + WPDMA_GLO_CFG);
	readl_poll_timeout(priv->connac + WPDMA_GLO_CFG, val,
			   (val & 0xaU) == 0, 100, 10000);

	writel(0xffffffffU, priv->connac + WPDMA_RST_IDX);
	dsb(sy);

	mt6765_wpdma_program_ring(priv, &priv->tx_data);
	mt6765_wpdma_program_ring(priv, &priv->tx_cmd);
	mt6765_wpdma_program_ring(priv, &priv->tx_fwdl);
	mt6765_wpdma_program_ring(priv, &priv->rx_data);
	mt6765_wpdma_program_ring(priv, &priv->rx_evt);

	/* Keep IRQs masked during synchronous FW download */
	writel(0, priv->connac + WPDMA_INT_MASK);
	writel(0xffffffffU, priv->connac + WPDMA_INT_STA);

	val = readl(priv->connac + WPDMA_GLO_CFG);
	val &= 0xfbfffbffU;
	val |= 0x44001875U;
	writel(val, priv->connac + WPDMA_GLO_CFG);

	writel(0x3c, priv->connac + WPDMA_PAUSE_RCR);
	val = readl(priv->connac + WPDMA_MISC_CFG);
	writel(val | 0x10U, priv->connac + WPDMA_MISC_CFG);
	dsb(sy);
	return 0;
}

static int mt6765_wpdma_tx_sync(struct mt6765_wifi_priv *priv,
				struct wpdma_ring *ring, const void *data,
				size_t len)
{
	u32 idx = ring->cidx;
	u32 base = WPDMA_TX_RING_BASE(ring->hw_idx);
	phys_addr_t p = ring->buf_phys + (phys_addr_t)idx * ring->buf_size;
	u8 *dst = ring->buf_va + idx * ring->buf_size;
	u32 didx;
	int ret;

	if (len > ring->buf_size)
		return -EMSGSIZE;

	memcpy(dst, data, len);
	wmb();

	ring->desc[idx].buf0 = cpu_to_le32(lower_32_bits(p));
	ring->desc[idx].ctrl = cpu_to_le32(BIT(30) | (((u32)len & 0x3fffU) << 16));
	ring->desc[idx].buf1 = 0;
	ring->desc[idx].info = cpu_to_le32(upper_32_bits(p) & 0xf);
	wmb();

	ring->cidx = (idx + 1) % ring->cnt;
	writel(ring->cidx, priv->connac + base + RING_OFF_CIDX);

	ret = readl_poll_timeout(priv->connac + base + RING_OFF_DIDX, didx,
				 didx == ring->cidx, 50, 500000);
	if (ret)
		dev_err(priv->dev, "TX ring %d timeout: cidx=%u didx=%u\n",
			ring->hw_idx, ring->cidx, didx);
	return ret;
}

static int mt6765_wpdma_rx_poll(struct mt6765_wifi_priv *priv,
				struct wpdma_ring *ring, u8 *out,
				size_t max_len, size_t *out_len, int timeout_ms)
{
	u32 base = WPDMA_RX_RING_BASE(ring->hw_idx);
	u32 next = (ring->cidx + 1) % ring->cnt;
	u32 ctrl, rlen;
	int tries;

	for (tries = 0; tries < timeout_ms * 2; tries++) {
		rmb();
		ctrl = le32_to_cpu(ring->desc[next].ctrl);
		if (ctrl & BIT(31))
			break;
		udelay(500);
	}
	if (!(ctrl & BIT(31)))
		return -ETIMEDOUT;

	rlen = (ctrl >> 16) & 0x3fffU;
	if (rlen > max_len)
		rlen = max_len;
	memcpy(out, ring->buf_va + next * ring->buf_size, rlen);
	*out_len = rlen;

	ring->desc[next].ctrl = cpu_to_le32((ring->buf_size & 0x3fffU) << 16);
	wmb();
	ring->cidx = next;
	writel(ring->cidx, priv->connac + base + RING_OFF_CIDX);
	writel(BIT(ring->hw_idx), priv->connac + WPDMA_INT_STA);
	return 0;
}

static int mt6765_fw_cmd_config(struct mt6765_wifi_priv *priv, u8 cid,
				u32 addr, u32 len, u32 mode)
{
	u8 buf[76] = { 0 };
	u8 evt[128];
	size_t elen = 0;
	int ret;

	put_unaligned_le16(sizeof(buf), &buf[0]);
	put_unaligned_le16(0x8000, &buf[2]);
	buf[5] = 0xa0;
	buf[7] = 0x02;
	buf[36] = cid;
	buf[37] = 0xa0;
	buf[39] = ++priv->seq;
	put_unaligned_le32(addr, &buf[64]);
	put_unaligned_le32(len, &buf[68]);
	put_unaligned_le32(mode, &buf[72]);

	ret = mt6765_wpdma_tx_sync(priv, &priv->tx_fwdl, buf, sizeof(buf));
	if (ret)
		return ret;
	return mt6765_wpdma_rx_poll(priv, &priv->rx_evt, evt, sizeof(evt),
				    &elen, 1000);
}

static int mt6765_fw_cmd_u32(struct mt6765_wifi_priv *priv, u8 cid, u32 val)
{
	u8 buf[68] = { 0 };
	u8 evt[128];
	size_t elen = 0;
	int ret;

	put_unaligned_le16(sizeof(buf), &buf[0]);
	put_unaligned_le16(0x8000, &buf[2]);
	buf[5] = 0xa0;
	buf[7] = 0x02;
	buf[36] = cid;
	buf[37] = 0xa0;
	buf[39] = ++priv->seq;
	put_unaligned_le32(val, &buf[64]);

	ret = mt6765_wpdma_tx_sync(priv, &priv->tx_fwdl, buf, sizeof(buf));
	if (ret)
		return ret;
	return mt6765_wpdma_rx_poll(priv, &priv->rx_evt, evt, sizeof(evt),
				    &elen, 1000);
}

static int mt6765_fw_cmd_scatter(struct mt6765_wifi_priv *priv,
				 const u8 *data, size_t len)
{
	u8 *buf;
	size_t off = 0;
	int ret = 0;

	buf = kmalloc(64 + 0x800, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	while (off < len) {
		size_t chunk = min_t(size_t, len - off, 0x800);
		size_t tot = 64 + chunk;

		memset(buf, 0, 64);
		put_unaligned_le16(tot, &buf[0]);
		put_unaligned_le16(0xf800, &buf[2]);
		buf[5] = 0xa0;
		buf[7] = 0x03;
		buf[36] = 0x00;
		buf[37] = 0xa0;
		buf[39] = 0x00;
		memcpy(buf + 64, data + off, chunk);

		ret = mt6765_wpdma_tx_sync(priv, &priv->tx_fwdl, buf, tot);
		if (ret)
			break;
		off += chunk;
	}

	kfree(buf);
	return ret;
}

static int mt6765_fw_cmd_start(struct mt6765_wifi_priv *priv)
{
	u8 buf[72] = { 0 };
	u8 evt[128];
	size_t elen = 0;
	int ret;

	put_unaligned_le16(sizeof(buf), &buf[0]);
	put_unaligned_le16(0x8000, &buf[2]);
	buf[5] = 0xa0;
	buf[7] = 0x02;
	buf[36] = 0x02; /* INIT_CMD_ID_WIFI_START */
	buf[37] = 0xa0;
	buf[39] = ++priv->seq;

	ret = mt6765_wpdma_tx_sync(priv, &priv->tx_fwdl, buf, sizeof(buf));
	if (ret)
		return ret;
	return mt6765_wpdma_rx_poll(priv, &priv->rx_evt, evt, sizeof(evt),
				    &elen, 2000);
}

static int mt6765_download_mcu_patch(struct mt6765_wifi_priv *priv)
{
	const struct firmware *fw;
	u32 val;
	int ret;

	ret = request_firmware(&fw, "soc1_0_patch_mcu_1_1_hdr.bin", priv->dev);
	if (ret)
		return ret;
	if (fw->size <= 30) {
		release_firmware(fw);
		return -EINVAL;
	}

	val = readl(priv->connac + WPDMA_GLO_CFG);
	writel(val | BIT(9), priv->connac + WPDMA_GLO_CFG);
	dsb(sy);

	ret = mt6765_fw_cmd_u32(priv, 0x10, 1);
	if (ret)
		goto out;
	ret = mt6765_fw_cmd_config(priv, 0x05, 0x0001c000, fw->size - 30,
				   0x80000000U);
	if (ret)
		goto out;
	ret = mt6765_fw_cmd_scatter(priv, fw->data + 30, fw->size - 30);
	if (ret)
		goto out;
	ret = mt6765_fw_cmd_u32(priv, 0x07, 0);
out:
	val = readl(priv->connac + WPDMA_GLO_CFG);
	writel(val & ~BIT(9), priv->connac + WPDMA_GLO_CFG);
	dsb(sy);
	release_firmware(fw);
	return ret;
}

static int mt6765_download_wifi_fw(struct mt6765_wifi_priv *priv)
{
	const struct firmware *fw;
	const struct connac_fw_trailer *hdr;
	const struct connac_fw_region *reg;
	char fw_ver[11] = { 0 };
	size_t off = 0;
	u32 val;
	int i, ret;

	ret = request_firmware(&fw, "WIFI_RAM_CODE_soc1_0_1_1.bin", priv->dev);
	if (ret)
		return ret;
	if (fw->size < sizeof(*hdr)) {
		release_firmware(fw);
		return -EINVAL;
	}

	hdr = (const struct connac_fw_trailer *)(fw->data + fw->size - sizeof(*hdr));
	memcpy(fw_ver, hdr->fw_ver, sizeof(hdr->fw_ver));
	reg = (const struct connac_fw_region *)((const u8 *)hdr -
						hdr->n_region * sizeof(*reg));

	val = readl(priv->connac + WPDMA_GLO_CFG);
	writel(val | BIT(9), priv->connac + WPDMA_GLO_CFG);
	dsb(sy);

	for (i = 0; i < hdr->n_region; i++) {
		u32 addr = le32_to_cpu(reg[i].addr);
		u32 len = le32_to_cpu(reg[i].len);
		u8 feat = reg[i].feature_set;

		if (off + len > fw->size) {
			ret = -EINVAL;
			break;
		}
		if (feat & 0x80) {
			u32 emi_off = addr & 0xffffffU;

			if (emi_off + len > priv->emi_size) {
				ret = -EINVAL;
				break;
			}
			memcpy_toio(priv->emi + emi_off, fw->data + off, len);
			dsb(sy);
		} else {
			u32 mode = 0x80000000U;

			if (feat & 0x01)
				mode |= (feat & 0x06U) | 0x09U;
			ret = mt6765_fw_cmd_config(priv, 0x01, addr, len, mode);
			if (ret)
				break;
			ret = mt6765_fw_cmd_scatter(priv, fw->data + off, len);
			if (ret)
				break;
		}
		off += len;
	}

	if (!ret)
		ret = mt6765_fw_cmd_start(priv);

	val = readl(priv->connac + WPDMA_GLO_CFG);
	writel(val & ~BIT(9), priv->connac + WPDMA_GLO_CFG);
	dsb(sy);
	release_firmware(fw);
	if (ret)
		return ret;

	ret = readl_poll_timeout(priv->connac + CONNAC_SW_SYNC0, val,
				 (val & 0x6U) == 0x6U, 5000, 1000000);
	dev_info(priv->dev, "WiFi FW ready (ver=%s SW_SYNC0=0x%08x rc=%d)\n",
		 fw_ver, val, ret);
	return ret;
}

/* ---------------- Runtime MCU Commands & 802.11 TX ---------------- */

static int mt6765_mcu_cmd(struct mt6765_wifi_priv *priv, u8 cid, u8 set_query,
			  const void *payload, size_t plen, bool wait_resp)
{
	size_t tot = ALIGN(64 + plen, 4);
	u8 *buf;
	u8 seq;
	int ret;

	buf = kzalloc(tot, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	mutex_lock(&priv->cmd_lock);
	seq = ++priv->seq;
	if (wait_resp) {
		reinit_completion(&priv->cmd_done);
		priv->cmd_wait_seq = seq;
		priv->cmd_waiting = true;
	}

	put_unaligned_le16(tot, &buf[0]);
	put_unaligned_le16(0x8000, &buf[2]);
	buf[5] = 0xa0;
	buf[7] = 0x02;
	put_unaligned_le16(tot - 32, &buf[32]);
	put_unaligned_le16(0x8000, &buf[34]);
	buf[36] = cid;
	buf[37] = 0xa0;
	buf[38] = set_query;
	buf[39] = seq;
	if (payload && plen)
		memcpy(buf + 64, payload, plen);

	mutex_lock(&priv->tx_cmd_lock);
	ret = mt6765_wpdma_tx_sync(priv, &priv->tx_cmd, buf, tot);
	mutex_unlock(&priv->tx_cmd_lock);
	kfree(buf);

	if (!ret && wait_resp) {
		if (!wait_for_completion_timeout(&priv->cmd_done,
						 msecs_to_jiffies(1000))) {
			dev_warn(priv->dev, "MCU cmd 0x%02x seq=%u timeout\n",
				 cid, seq);
			ret = -ETIMEDOUT;
		}
	}
	priv->cmd_waiting = false;
	mutex_unlock(&priv->cmd_lock);
	return ret;
}

static int mt6765_tx_mgmt_frame(struct mt6765_wifi_priv *priv,
				const u8 *frame, size_t flen, u8 wlan_idx)
{
	size_t tot = ALIGN(32 + flen, 4);
	u8 *buf;
	u16 fc = get_unaligned_le16(frame);
	u8 ftype = (fc >> 2) & 0x3;
	u8 stype = (fc >> 4) & 0xf;
	int ret;

	buf = kzalloc(tot, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	put_unaligned_le16(32 + flen, &buf[0]);
	buf[2] = (24 + 4) / 2;
	buf[3] = 0x84;         /* P_IDX=1 (MCU), Q_IDX=1 (MCU RQ1) */
	buf[4] = wlan_idx;
	buf[5] = 0xc0 | 12;    /* LONG_FORMAT | 802.11 | 24B */
	buf[7] = 0x02;         /* PKT_FMT=2 (NON_CT), OWN_MAC=0 */
	buf[8] = (ftype << 4) | stype;
	put_unaligned_le16(0x3800, &buf[12]);
	memcpy(buf + 32, frame, flen);

	mutex_lock(&priv->tx_cmd_lock);
	ret = mt6765_wpdma_tx_sync(priv, &priv->tx_cmd, buf, tot);
	mutex_unlock(&priv->tx_cmd_lock);
	kfree(buf);
	return ret;
}

static void mt6765_tx_work(struct work_struct *work)
{
	static const u8 rfc1042[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
	struct mt6765_wifi_priv *priv =
		container_of(work, struct mt6765_wifi_priv, tx_work);
	struct sk_buff *skb;

	while ((skb = skb_dequeue(&priv->tx_q)) != NULL) {
		size_t eth_len = skb->len;

		if (priv->hw_up && priv->connected &&
		    eth_len >= ETH_HLEN && eth_len <= 1600) {
			size_t body_len = eth_len - ETH_HLEN;
			size_t flen = 24 + 8 + body_len;
			size_t tot = ALIGN(32 + flen, 4);
			u8 *buf = kzalloc(tot, GFP_KERNEL);

			if (buf) {
				u8 *f = buf + 32;
				bool prot = skb->cb[0] != 0;
				u16 fc = IEEE80211_FTYPE_DATA |
					 IEEE80211_STYPE_DATA |
					 IEEE80211_FCTL_TODS |
					 (prot ? IEEE80211_FCTL_PROTECTED : 0);

				put_unaligned_le16(32 + flen, &buf[0]);
				buf[2] = (24 + 4) / 2;
				buf[3] = 0x84;         /* P_IDX=1, Q_IDX=1 */
				buf[4] = AP_WLAN_IDX;
				buf[5] = 0xc0 | 12;    /* LONG | 802.11 | 24B */
				buf[7] = 0x02;         /* PKT_FMT=2 (NON_CT) */
				buf[8] = 0x20;         /* DATA, subtype 0 */
				buf[10] = 0x3d;
				put_unaligned_le16(prot ? 0xf002 : 0xf000,
						   &buf[12]);

				put_unaligned_le16(fc, &f[0]);
				memcpy(&f[4], priv->bssid, ETH_ALEN);
				memcpy(&f[10], skb->data + 6, ETH_ALEN);
				memcpy(&f[16], skb->data, ETH_ALEN);
				put_unaligned_le16((++priv->tx_seq) << 4,
						   &f[22]);
				memcpy(&f[24], rfc1042, 6);
				memcpy(&f[30], skb->data + 12, 2);
				skb_copy_bits(skb, ETH_HLEN, &f[32], body_len);

				mutex_lock(&priv->tx_cmd_lock);
				mt6765_wpdma_tx_sync(priv, &priv->tx_cmd,
						     buf, tot);
				mutex_unlock(&priv->tx_cmd_lock);
				kfree(buf);
			}
		}
		dev_kfree_skb(skb);

		if (netif_queue_stopped(priv->ndev) &&
		    skb_queue_len(&priv->tx_q) <= TX_QUEUE_WAKE_THRESH)
			netif_wake_queue(priv->ndev);
	}
}

static int mt6765_send_sta_rec(struct mt6765_wifi_priv *priv, u8 state,
			       bool is_remove, u16 aid)
{
	u8 req[136] = { 0 };

	req[0] = 0;            /* ucIndex */
	req[1] = 0x41;         /* ucStaType = STA_TYPE_LEGACY_AP */
	memcpy(&req[2], priv->bssid, ETH_ALEN);
	put_unaligned_le16(aid, &req[8]);
	put_unaligned_le16(10, &req[10]);     /* u2ListenInterval */
	req[12] = 0;           /* ucBssIndex = 0 */
	req[13] = 0x07;        /* ucDesiredPhyTypeSet: 11b/g/n */
	put_unaligned_le16(0x0fff, &req[14]); /* u2DesiredNonHTRateSet */
	put_unaligned_le16(0x000f, &req[16]); /* u2BSSBasicRateSet */
	req[18] = priv->ap_wmm ? 1 : 0;       /* fgIsQoS */
	req[20] = state;       /* ucStaState: 1=UNAUTH, 3=AUTH_ASSOC */
	if (priv->ap_ht) {
		req[21] = 0xff;               /* ucMcsSet */
		req[24] = 0xff;               /* aucRxMcsBitmask[0] */
		put_unaligned_le16(0x002c, &req[32]); /* u2HtCapInfo */
		req[48] = 0x1b;               /* ucAmpduParam */
	}
	put_unaligned_le16(0x0431, &req[40]); /* u2CapInfo */
	req[51] = is_remove ? 1 : 0;          /* fgIsFree */
	req[54] = AP_WLAN_IDX;                /* ucWlanIndex */
	req[55] = 0xff;                       /* WTBL_RESERVED_ENTRY */
	req[68] = 1;                          /* ucTxNss */
	return mt6765_mcu_cmd(priv, CMD_ID_UPDATE_STA_RECORD, 1, req,
			      sizeof(req), false);
}

static int mt6765_send_bss_info(struct mt6765_wifi_priv *priv, u8 conn_state)
{
	u8 req[116] = { 0 };

	req[0] = 0;            /* ucBssIndex */
	req[1] = conn_state;   /* 0=DISCONNECTED, 1=CONNECTED */
	req[2] = 0;            /* ucCurrentOPMode = OP_MODE_INFRASTRUCTURE */
	req[3] = priv->ssid_len;
	memcpy(&req[4], priv->ssid, priv->ssid_len);
	memcpy(&req[36], priv->bssid, ETH_ALEN);
	req[42] = priv->ap_wmm ? 1 : 0;
	put_unaligned_le16(priv->beacon_int ? priv->beacon_int : 100, &req[44]);
	req[48] = conn_state ? 0 : 0xfe;      /* ucStaRecIndexOfAP */
	req[53] = priv->auth_mode;
	req[54] = priv->enc_status;
	req[55] = 0x07;        /* ucPhyTypeSet */
	req[58] = BMC_WLAN_IDX;
	/* rlmFillSyncCmdParam at offset 68 (0x44) */
	req[68] = 0;           /* ucBssIndex */
	req[69] = 1;           /* eBand = BAND_2G4 */
	req[70] = priv->cur_ch ? priv->cur_ch : 1;
	req[71] = 0;           /* eBssSCO = SCN */
	req[81] = 1;           /* fgUseShortPreamble */
	req[82] = 1;           /* fgUseShortSlotTime */
	req[88] = 1;           /* ucRxNss */
	req[89] = 1;           /* ucTxNss */
	req[90] = 4;
	return mt6765_mcu_cmd(priv, CMD_ID_UPDATE_BSS_INFO, 1, req,
			      sizeof(req), false);
}

static int mt6765_send_ch_priv(struct mt6765_wifi_priv *priv, u8 action,
			       u8 ch, u32 interval_ms)
{
	u8 req[24] = { 0 };

	req[0] = 0;            /* bss_idx */
	req[1] = ++priv->ch_token;
	req[2] = action;       /* 0=REQ, 1=ABORT */
	req[3] = ch;
	req[4] = 0;            /* SCO_SCN */
	req[5] = 1;            /* BAND_2G4 */
	req[6] = 0;            /* BW20 */
	req[9] = 0;            /* REQ_TYPE_JOIN */
	put_unaligned_le32(interval_ms, &req[12]);

	if (action == 0) {
		reinit_completion(&priv->ch_done);
		priv->ch_waiting = true;
	}
	mt6765_mcu_cmd(priv, CMD_ID_CH_PRIVILEGE, 1, req, sizeof(req), false);
	if (action == 0) {
		wait_for_completion_timeout(&priv->ch_done,
					    msecs_to_jiffies(200));
		priv->ch_waiting = false;
	}
	return 0;
}

/* ---------------- RX Processing (IRQ Thread) ---------------- */

static void mt6765_handle_mgmt_rx(struct mt6765_wifi_priv *priv,
				  const u8 *frame, size_t flen,
				  u8 ch, s32 signal_mbm)
{
	u16 fc, stype;

	if (flen < 24)
		return;
	fc = get_unaligned_le16(frame);
	stype = fc & IEEE80211_FCTL_STYPE;

	if (stype == IEEE80211_STYPE_BEACON ||
	    stype == IEEE80211_STYPE_PROBE_RESP) {
		int freq = ieee80211_channel_to_frequency(ch, NL80211_BAND_2GHZ);
		struct ieee80211_channel *chan;
		struct cfg80211_bss *bss;

		if (!freq)
			return;
		chan = ieee80211_get_channel(priv->wiphy, freq);
		if (!chan)
			return;
		bss = cfg80211_inform_bss_frame(priv->wiphy, chan,
						(struct ieee80211_mgmt *)frame,
						flen, signal_mbm, GFP_KERNEL);
		if (bss)
			cfg80211_put_bss(priv->wiphy, bss);
		return;
	}

	if (priv->mgmt_waiting && stype == priv->mgmt_wait_stype) {
		size_t cpy = min_t(size_t, flen, sizeof(priv->mgmt_rx));

		memcpy(priv->mgmt_rx, frame, cpy);
		priv->mgmt_rx_len = cpy;
		priv->mgmt_waiting = false;
		complete(&priv->mgmt_done);
		return;
	}

	if ((stype == IEEE80211_STYPE_DEAUTH ||
	     stype == IEEE80211_STYPE_DISASSOC) &&
	    priv->connected && ether_addr_equal(frame + 10, priv->bssid)) {
		u16 reason = (flen >= 26) ? get_unaligned_le16(frame + 24) : 1;

		dev_info(priv->dev, "RX deauth/disassoc from %pM reason=%u\n",
			 priv->bssid, reason);
		priv->connected = false;
		priv->ptk_installed = false;
		netif_carrier_off(priv->ndev);
		cfg80211_disconnected(priv->ndev, reason, NULL, 0, false,
				      GFP_KERNEL);
	}
}

static void mt6765_deliver_eth(struct mt6765_wifi_priv *priv,
			       const u8 *data, size_t len)
{
	struct sk_buff *skb;

	if (len < ETH_HLEN || len > 2048)
		return;

	skb = netdev_alloc_skb_ip_align(priv->ndev, len);
	if (!skb) {
		priv->ndev->stats.rx_dropped++;
		return;
	}
	skb_put_data(skb, data, len);
	skb->protocol = eth_type_trans(skb, priv->ndev);
	priv->ndev->stats.rx_packets++;
	priv->ndev->stats.rx_bytes += len;
	if (priv->suspended)
		priv->wake_rx_pkts++;
	netif_rx(skb);
}

static void mt6765_handle_80211_data(struct mt6765_wifi_priv *priv,
				     const u8 *frame, size_t flen)
{
	static const u8 rfc1042[6] = { 0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00 };
	struct sk_buff *skb;
	u16 fc;
	size_t hdr_len = 24, eth_len;
	const u8 *da, *sa, *payload;
	size_t plen;

	if (flen < 32)
		return;
	fc = get_unaligned_le16(frame);
	if ((fc & (IEEE80211_FCTL_TODS | IEEE80211_FCTL_FROMDS)) ==
	    (IEEE80211_FCTL_TODS | IEEE80211_FCTL_FROMDS))
		hdr_len += 6;
	if (fc & IEEE80211_STYPE_QOS_DATA)
		hdr_len += 2;
	if (fc & IEEE80211_FCTL_ORDER)
		hdr_len += 4;
	if (flen < hdr_len + 8)
		return;

	da = frame + 4;
	sa = (fc & IEEE80211_FCTL_FROMDS) ? (frame + 16) : (frame + 10);
	payload = frame + hdr_len;
	plen = flen - hdr_len;

	if (memcmp(payload, rfc1042, 6) != 0) {
		if (plen >= 16 && memcmp(payload + 8, rfc1042, 6) == 0) {
			payload += 8;
			plen -= 8;
		} else {
			return;
		}
	}

	eth_len = 14 + (plen - 8);
	if (eth_len > 2048)
		return;

	skb = netdev_alloc_skb_ip_align(priv->ndev, eth_len);
	if (!skb) {
		priv->ndev->stats.rx_dropped++;
		return;
	}
	skb_put_data(skb, da, ETH_ALEN);
	skb_put_data(skb, sa, ETH_ALEN);
	skb_put_data(skb, payload + 6, 2);
	skb_put_data(skb, payload + 8, plen - 8);
	skb->protocol = eth_type_trans(skb, priv->ndev);
	priv->ndev->stats.rx_packets++;
	priv->ndev->stats.rx_bytes += eth_len;
	if (priv->suspended)
		priv->wake_rx_pkts++;
	netif_rx(skb);
}

static void mt6765_process_rx_pkt(struct mt6765_wifi_priv *priv,
				  const u8 *pkt, size_t len)
{
	u32 dw0, dw1;
	u8 pkt_type;
	size_t hdr_len = 16;
	s32 signal_mbm = -6000;

	if (len < 16)
		return;

	dw0 = get_unaligned_le32(&pkt[0]);
	dw1 = get_unaligned_le32(&pkt[4]);
	pkt_type = (dw0 >> 29) & 0x7;

	/* MCU event packet: PKT_TYPE=7, no RXD groups, event header at +16 */
	if (pkt_type == 7 && (dw0 & 0x1e000000U) == 0 && len >= 24 &&
	    get_unaligned_le16(&pkt[18]) == 0xe000) {
		u8 eid = pkt[20];
		u8 seq = pkt[21];

		if (priv->cmd_waiting && seq == priv->cmd_wait_seq) {
			size_t cpy = min_t(size_t, len, sizeof(priv->cmd_resp));

			memcpy(priv->cmd_resp, pkt, cpy);
			priv->cmd_resp_len = cpy;
			priv->cmd_waiting = false;
			complete(&priv->cmd_done);
		}

		if (eid == EVENT_ID_SCAN_DONE) {
			mutex_lock(&priv->state_lock);
			if (priv->scan_req) {
				struct cfg80211_scan_info info = { .aborted = false };

				cancel_delayed_work(&priv->scan_timeout_work);
				cfg80211_scan_done(priv->scan_req, &info);
				priv->scan_req = NULL;
			}
			mutex_unlock(&priv->state_lock);
		} else if (eid == EVENT_ID_CH_PRIVILEGE && priv->ch_waiting) {
			priv->ch_waiting = false;
			complete(&priv->ch_done);
		}
		return;
	}

	/* TXS / TX_FREE_DONE / MSDU_REPORT */
	if (pkt_type == 1 || pkt_type == 3)
		return;

	/* Normal RX packet (Data or Mgmt) */
	if (dw0 & BIT(28))
		hdr_len += 16; /* Group 4 */
	if (dw0 & BIT(25))
		hdr_len += 16; /* Group 1 */
	if (dw0 & BIT(26))
		hdr_len += 8;  /* Group 2 */
	if (dw0 & BIT(27)) {
		if (hdr_len + 13 <= len) {
			int rssi = (int)(pkt[hdr_len + 12] / 2) - 110;

			rssi = clamp(rssi, -95, -25);
			signal_mbm = rssi * 100;
		}
		hdr_len += 24; /* Group 3 */
	}
	if (dw1 & BIT(22))
		hdr_len += 2;  /* HdrOffset 2-byte align pad */

	if (hdr_len >= len)
		return;

	if (dw1 & BIT(23)) {
		/* Hardware-translated 802.3 Ethernet frame */
		mt6765_deliver_eth(priv, pkt + hdr_len, len - hdr_len);
	} else {
		const u8 *f = pkt + hdr_len;
		size_t flen = len - hdr_len;
		u16 fc;

		if (flen < 2)
			return;
		fc = get_unaligned_le16(f);
		if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_MGMT) {
			u8 ch = (dw1 >> 8) & 0xff;

			mt6765_handle_mgmt_rx(priv, f, flen, ch, signal_mbm);
		} else if ((fc & IEEE80211_FCTL_FTYPE) == IEEE80211_FTYPE_DATA) {
			mt6765_handle_80211_data(priv, f, flen);
		}
	}
}

static void mt6765_drain_rx_ring(struct mt6765_wifi_priv *priv,
				 struct wpdma_ring *ring)
{
	u32 base = WPDMA_RX_RING_BASE(ring->hw_idx);
	int budget = ring->cnt;

	while (budget--) {
		u32 next = (ring->cidx + 1) % ring->cnt;
		u32 ctrl, rlen;

		rmb();
		ctrl = le32_to_cpu(ring->desc[next].ctrl);
		if (!(ctrl & BIT(31)))
			break;

		rlen = (ctrl >> 16) & 0x3fffU;
		if (rlen > ring->buf_size)
			rlen = ring->buf_size;

		mt6765_process_rx_pkt(priv, ring->buf_va + next * ring->buf_size,
				      rlen);

		ring->desc[next].ctrl = cpu_to_le32((ring->buf_size & 0x3fffU) << 16);
		wmb();
		ring->cidx = next;
		writel(ring->cidx, priv->connac + base + RING_OFF_CIDX);
	}
}

static irqreturn_t mt6765_wifi_isr(int irq, void *dev_id)
{
	struct mt6765_wifi_priv *priv = dev_id;
	u32 sta = readl(priv->connac + WPDMA_INT_STA);

	if (!sta)
		return IRQ_NONE;

	writel(0, priv->connac + WPDMA_INT_MASK);
	writel(sta, priv->connac + WPDMA_INT_STA);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t mt6765_wifi_irq_thread(int irq, void *dev_id)
{
	struct mt6765_wifi_priv *priv = dev_id;

	mt6765_drain_rx_ring(priv, &priv->rx_evt);
	mt6765_drain_rx_ring(priv, &priv->rx_data);
	writel(priv->suspended ? WPDMA_INT_RX0 : WPDMA_INT_MASK_VAL,
	       priv->connac + WPDMA_INT_MASK);
	return IRQ_HANDLED;
}

/* ---------------- Hardware Bring-up ---------------- */

static int mt6765_wifi_hw_up(struct mt6765_wifi_priv *priv)
{
	u8 cap_req[116] = { 0 };
	u8 basic_cfg[12] = { 0 };
	u8 act_net[12] = { 0 };
	int ret;

	if (priv->hw_up)
		return 0;

	ret = mt6765_consys_power_on(priv);
	if (ret)
		return ret;
	ret = mt6765_wpdma_init(priv);
	if (ret)
		return ret;
	ret = mt6765_download_mcu_patch(priv);
	if (ret)
		return ret;
	ret = mt6765_download_wifi_fw(priv);
	if (ret)
		return ret;

	if (!priv->irq_requested) {
		ret = request_threaded_irq(priv->irq, mt6765_wifi_isr,
					   mt6765_wifi_irq_thread,
					   IRQF_ONESHOT, "mt6765-wifi", priv);
		if (ret) {
			dev_err(priv->dev, "request_threaded_irq(%d) failed: %d\n",
				priv->irq, ret);
			return ret;
		}
		priv->irq_requested = true;
	}

	/* Enable WPDMA RX0/RX1 interrupts */
	writel(0xffffffffU, priv->connac + WPDMA_INT_STA);
	writel(WPDMA_INT_MASK_VAL, priv->connac + WPDMA_INT_MASK);
	dsb(sy);

	/* Query NIC capabilities, enable basic config, activate AIS BSS 0 */
	mt6765_mcu_cmd(priv, CMD_ID_GET_NIC_CAPABILITY, 0, cap_req,
		       sizeof(cap_req), true);

	basic_cfg[1] = 1; /* fw_enable */
	mt6765_mcu_cmd(priv, CMD_ID_BASIC_CONFIG, 1, basic_cfg,
		       sizeof(basic_cfg), false);
	msleep(10);

	act_net[0] = 0; /* bss_idx */
	act_net[1] = 1; /* active */
	act_net[2] = 0; /* NETWORK_TYPE_AIS (INFRA STA) */
	act_net[3] = 0; /* own_mac_idx */
	memcpy(&act_net[4], priv->ndev->dev_addr, ETH_ALEN);
	act_net[10] = BMC_WLAN_IDX;
	mt6765_mcu_cmd(priv, CMD_ID_ACTIVATE_NETWORK, 1, act_net,
		       sizeof(act_net), false);
	msleep(10);

	priv->hw_up = true;
	dev_info(priv->dev, "WiFi interface ready (MAC=%pM)\n",
		 priv->ndev->dev_addr);
	return 0;
}

/* ---------------- net_device ops ---------------- */

static int mt6765_net_open(struct net_device *ndev)
{
	struct mt6765_wifi_priv *priv = wiphy_priv(ndev->ieee80211_ptr->wiphy);
	int ret;

	mutex_lock(&priv->state_lock);
	ret = mt6765_wifi_hw_up(priv);
	mutex_unlock(&priv->state_lock);
	if (ret)
		return ret;

	netif_start_queue(ndev);
	return 0;
}

static int mt6765_net_stop(struct net_device *ndev)
{
	struct mt6765_wifi_priv *priv = wiphy_priv(ndev->ieee80211_ptr->wiphy);

	netif_stop_queue(ndev);
	skb_queue_purge(&priv->tx_q);
	return 0;
}

static netdev_tx_t mt6765_net_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct mt6765_wifi_priv *priv = wiphy_priv(ndev->ieee80211_ptr->wiphy);
	__be16 eth_type;
	bool protect;

	if (!priv->hw_up || !priv->connected ||
	    skb->len < ETH_HLEN || skb->len > 1600) {
		dev_kfree_skb_any(skb);
		ndev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}

	eth_type = ((const struct ethhdr *)skb->data)->h_proto;
	protect = priv->ptk_installed && (eth_type != htons(ETH_P_PAE));
	skb->cb[0] = protect ? 1 : 0;

	ndev->stats.tx_packets++;
	ndev->stats.tx_bytes += skb->len;
	skb_queue_tail(&priv->tx_q, skb);
	if (skb_queue_len(&priv->tx_q) >= TX_QUEUE_STOP_THRESH)
		netif_stop_queue(ndev);
	schedule_work(&priv->tx_work);
	return NETDEV_TX_OK;
}

static const struct net_device_ops mt6765_netdev_ops = {
	.ndo_open = mt6765_net_open,
	.ndo_stop = mt6765_net_stop,
	.ndo_start_xmit = mt6765_net_xmit,
	.ndo_set_mac_address = eth_mac_addr,
};

/* ---------------- cfg80211 ops ---------------- */

static void mt6765_scan_timeout_work(struct work_struct *work)
{
	struct mt6765_wifi_priv *priv =
		container_of(work, struct mt6765_wifi_priv,
			     scan_timeout_work.work);

	mutex_lock(&priv->state_lock);
	if (priv->scan_req) {
		struct cfg80211_scan_info info = { .aborted = false };

		cfg80211_scan_done(priv->scan_req, &info);
		priv->scan_req = NULL;
	}
	mutex_unlock(&priv->state_lock);
}

static int mt6765_cfg_scan(struct wiphy *wiphy,
			   struct cfg80211_scan_request *request)
{
	struct mt6765_wifi_priv *priv = wiphy_priv(wiphy);
	u8 *req;
	int i, nch = 0, nssid = 0, ret;

	mutex_lock(&priv->state_lock);
	if (!priv->hw_up) {
		mutex_unlock(&priv->state_lock);
		return -ENETDOWN;
	}
	if (priv->scan_req) {
		mutex_unlock(&priv->state_lock);
		return -EBUSY;
	}

	req = kzalloc(0x4a4, GFP_KERNEL);
	if (!req) {
		mutex_unlock(&priv->state_lock);
		return -ENOMEM;
	}

	req[0] = ++priv->scan_seq;
	req[1] = 0; /* bss_idx */
	req[2] = 1; /* ACTIVE */
	req[3] = 1; /* WILDCARD */
	req[5] = 2; /* num_probe_req */
	req[7] = 1; /* version */

	for (i = 0; i < request->n_ssids && nssid < 4; i++) {
		if (request->ssids[i].ssid_len > 0) {
			u8 *slot = req + 8 + nssid * 36;
			u32 slen = min_t(u32, request->ssids[i].ssid_len, 32);

			put_unaligned_le32(slen, slot);
			memcpy(slot + 4, request->ssids[i].ssid, slen);
			nssid++;
		}
	}
	if (nssid > 0) {
		req[3] |= BIT(2); /* SPECIFIED */
		req[4] = nssid;
	}

	req[158] = 4; /* CHANNEL_TYPE_SPECIFIED */
	for (i = 0; i < request->n_channels && nch < 32; i++) {
		struct ieee80211_channel *c = request->channels[i];

		if (c->band != NL80211_BAND_2GHZ)
			continue;
		req[160 + nch * 2] = 1; /* BAND_2G4 */
		req[160 + nch * 2 + 1] = c->hw_value;
		nch++;
	}
	if (!nch) {
		for (i = 0; i < 13; i++) {
			req[160 + i * 2] = 1;
			req[160 + i * 2 + 1] = i + 1;
		}
		nch = 13;
	}
	req[159] = nch;
	memset(&req[1112], 0xff, ETH_ALEN);

	priv->scan_req = request;
	schedule_delayed_work(&priv->scan_timeout_work, msecs_to_jiffies(4000));
	mutex_unlock(&priv->state_lock);

	ret = mt6765_mcu_cmd(priv, CMD_ID_SCAN_REQ_V2, 1, req, 0x4a4, false);
	kfree(req);
	if (ret) {
		mutex_lock(&priv->state_lock);
		cancel_delayed_work(&priv->scan_timeout_work);
		priv->scan_req = NULL;
		mutex_unlock(&priv->state_lock);
	}
	return ret;
}

static int mt6765_send_auth_and_wait(struct mt6765_wifi_priv *priv)
{
	u8 frame[30];
	int attempt;

	for (attempt = 0; attempt < 3; attempt++) {
		memset(frame, 0, sizeof(frame));
		put_unaligned_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH,
				   &frame[0]);
		memcpy(&frame[4], priv->bssid, ETH_ALEN);
		memcpy(&frame[10], priv->ndev->dev_addr, ETH_ALEN);
		memcpy(&frame[16], priv->bssid, ETH_ALEN);
		put_unaligned_le16((++priv->tx_seq) << 4, &frame[22]);
		put_unaligned_le16(WLAN_AUTH_OPEN, &frame[24]);
		put_unaligned_le16(1, &frame[26]);
		put_unaligned_le16(0, &frame[28]);

		reinit_completion(&priv->mgmt_done);
		priv->mgmt_wait_stype = IEEE80211_STYPE_AUTH;
		priv->mgmt_waiting = true;

		mt6765_tx_mgmt_frame(priv, frame, sizeof(frame), AP_WLAN_IDX);

		if (wait_for_completion_timeout(&priv->mgmt_done,
						msecs_to_jiffies(400))) {
			u16 status = (priv->mgmt_rx_len >= 30) ?
				     get_unaligned_le16(&priv->mgmt_rx[28]) : 0xffff;
			dev_info(priv->dev, "Auth resp status=%u\n", status);
			return status == 0 ? 0 : -EACCES;
		}
		priv->mgmt_waiting = false;
	}
	dev_err(priv->dev, "Auth timeout to %pM on ch %u\n",
		priv->bssid, priv->cur_ch);
	return -ETIMEDOUT;
}

static int mt6765_send_assoc_and_wait(struct mt6765_wifi_priv *priv,
				      const u8 *ie, size_t ie_len,
				      u8 *resp_ies, size_t *resp_ies_len)
{
	static const u8 supp_rates[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };
	static const u8 ext_rates[] = { 0x30, 0x48, 0x60, 0x6c };
	static const u8 wmm_info[] = { 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00 };
	u8 frame[512];
	size_t pos;
	int attempt;

	for (attempt = 0; attempt < 3; attempt++) {
		pos = 0;
		memset(frame, 0, sizeof(frame));
		put_unaligned_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_REQ,
				   &frame[pos]);
		pos += 4;
		memcpy(&frame[pos], priv->bssid, ETH_ALEN); pos += 6;
		memcpy(&frame[pos], priv->ndev->dev_addr, ETH_ALEN); pos += 6;
		memcpy(&frame[pos], priv->bssid, ETH_ALEN); pos += 6;
		put_unaligned_le16((++priv->tx_seq) << 4, &frame[pos]); pos += 2;
		put_unaligned_le16(0x0431, &frame[pos]); pos += 2;
		put_unaligned_le16(10, &frame[pos]); pos += 2;

		frame[pos++] = WLAN_EID_SSID;
		frame[pos++] = priv->ssid_len;
		memcpy(&frame[pos], priv->ssid, priv->ssid_len);
		pos += priv->ssid_len;

		frame[pos++] = WLAN_EID_SUPP_RATES;
		frame[pos++] = sizeof(supp_rates);
		memcpy(&frame[pos], supp_rates, sizeof(supp_rates));
		pos += sizeof(supp_rates);

		frame[pos++] = WLAN_EID_EXT_SUPP_RATES;
		frame[pos++] = sizeof(ext_rates);
		memcpy(&frame[pos], ext_rates, sizeof(ext_rates));
		pos += sizeof(ext_rates);

		if (priv->ap_ht) {
			u8 ht[26] = { 0 };

			put_unaligned_le16(0x002c, &ht[0]);
			ht[2] = 0x1b;
			ht[3] = 0xff;
			frame[pos++] = WLAN_EID_HT_CAPABILITY;
			frame[pos++] = sizeof(ht);
			memcpy(&frame[pos], ht, sizeof(ht));
			pos += sizeof(ht);
		}

		if (priv->ap_wmm) {
			frame[pos++] = WLAN_EID_VENDOR_SPECIFIC;
			frame[pos++] = sizeof(wmm_info);
			memcpy(&frame[pos], wmm_info, sizeof(wmm_info));
			pos += sizeof(wmm_info);
		}

		if (ie && ie_len && pos + ie_len <= sizeof(frame)) {
			memcpy(&frame[pos], ie, ie_len);
			pos += ie_len;
		}

		reinit_completion(&priv->mgmt_done);
		priv->mgmt_wait_stype = IEEE80211_STYPE_ASSOC_RESP;
		priv->mgmt_waiting = true;

		mt6765_tx_mgmt_frame(priv, frame, pos, AP_WLAN_IDX);

		if (wait_for_completion_timeout(&priv->mgmt_done,
						msecs_to_jiffies(400))) {
			u16 status = (priv->mgmt_rx_len >= 30) ?
				     get_unaligned_le16(&priv->mgmt_rx[26]) : 0xffff;
			u16 aid = (priv->mgmt_rx_len >= 30) ?
				  (get_unaligned_le16(&priv->mgmt_rx[28]) & 0x3fff) : 0;

			dev_info(priv->dev, "Assoc resp status=%u aid=%u\n",
				 status, aid);
			if (status != 0)
				return -EACCES;
			priv->aid = aid;
			if (priv->mgmt_rx_len > 30) {
				size_t rlen = min_t(size_t,
						    priv->mgmt_rx_len - 30, 256);

				memcpy(resp_ies, priv->mgmt_rx + 30, rlen);
				*resp_ies_len = rlen;
			} else {
				*resp_ies_len = 0;
			}
			return 0;
		}
		priv->mgmt_waiting = false;
	}
	dev_err(priv->dev, "Assoc timeout to %pM\n", priv->bssid);
	return -ETIMEDOUT;
}

static int mt6765_cfg_connect(struct wiphy *wiphy, struct net_device *ndev,
			      struct cfg80211_connect_params *sme)
{
	struct mt6765_wifi_priv *priv = wiphy_priv(wiphy);
	struct cfg80211_bss *bss;
	u8 resp_ies[256];
	size_t resp_ies_len = 0;
	int ret;

	mutex_lock(&priv->state_lock);
	if (!priv->hw_up) {
		mutex_unlock(&priv->state_lock);
		return -ENETDOWN;
	}

	bss = cfg80211_get_bss(wiphy, sme->channel, sme->bssid,
			       sme->ssid, sme->ssid_len,
			       IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ANY);
	if (!bss) {
		dev_err(priv->dev, "connect: BSS not found in scan cache\n");
		mutex_unlock(&priv->state_lock);
		return -ENOENT;
	}

	memcpy(priv->bssid, bss->bssid, ETH_ALEN);
	priv->ssid_len = min_t(size_t, sme->ssid_len, IEEE80211_MAX_SSID_LEN);
	memcpy(priv->ssid, sme->ssid, priv->ssid_len);
	priv->cur_ch = bss->channel->hw_value;
	priv->beacon_int = bss->beacon_interval;
	priv->aid = 0;
	priv->ptk_installed = false;
	priv->ap_ht = false;
	priv->ap_wmm = false;
	if (sme->crypto.n_ciphers_pairwise &&
	    sme->crypto.ciphers_pairwise[0] == WLAN_CIPHER_SUITE_CCMP) {
		priv->auth_mode = 7;   /* WPA2_PSK */
		priv->enc_status = 6;  /* ENUM_ENCRYPTION3_ENABLED (CCMP) */
	} else if (sme->crypto.n_ciphers_pairwise &&
		   sme->crypto.ciphers_pairwise[0] == WLAN_CIPHER_SUITE_TKIP) {
		priv->auth_mode = 4;   /* WPA_PSK */
		priv->enc_status = 4;  /* TKIP */
	} else {
		priv->auth_mode = 0;   /* OPEN */
		priv->enc_status = 1;  /* ENUM_ENCRYPTION_DISABLED */
	}

	rcu_read_lock();
	{
		const struct cfg80211_bss_ies *ies = rcu_dereference(bss->ies);

		if (ies) {
			if (cfg80211_find_ie(WLAN_EID_HT_CAPABILITY,
					     ies->data, ies->len))
				priv->ap_ht = true;
			if (cfg80211_find_vendor_ie(WLAN_OUI_MICROSOFT,
						    WLAN_OUI_TYPE_MICROSOFT_WMM,
						    ies->data, ies->len))
				priv->ap_wmm = true;
		}
	}
	rcu_read_unlock();
	cfg80211_put_bss(wiphy, bss);

	dev_info(priv->dev, "Connecting to '%.*s' BSSID=%pM ch=%u\n",
		 priv->ssid_len, priv->ssid, priv->bssid, priv->cur_ch);

	mt6765_send_sta_rec(priv, 1, false, 0);
	mt6765_send_bss_info(priv, 0);
	mt6765_send_ch_priv(priv, 0, priv->cur_ch, 3000);

	ret = mt6765_send_auth_and_wait(priv);
	if (ret)
		goto fail;
	ret = mt6765_send_assoc_and_wait(priv, sme->ie, sme->ie_len,
					 resp_ies, &resp_ies_len);
	if (ret)
		goto fail;

	mt6765_send_ch_priv(priv, 1, priv->cur_ch, 0);
	mt6765_send_bss_info(priv, 1);
	mt6765_send_sta_rec(priv, 3, false, priv->aid);

	priv->connected = true;
	netif_carrier_on(ndev);
	cfg80211_connect_result(ndev, priv->bssid, sme->ie, sme->ie_len,
				resp_ies, resp_ies_len, WLAN_STATUS_SUCCESS,
				GFP_KERNEL);
	mutex_unlock(&priv->state_lock);
	return 0;

fail:
	mt6765_send_ch_priv(priv, 1, priv->cur_ch, 0);
	cfg80211_connect_result(ndev, priv->bssid, NULL, 0, NULL, 0,
				WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
	mutex_unlock(&priv->state_lock);
	return 0;
}

static int mt6765_cfg_disconnect(struct wiphy *wiphy, struct net_device *ndev,
				 u16 reason_code)
{
	struct mt6765_wifi_priv *priv = wiphy_priv(wiphy);
	u8 frame[26] = { 0 };

	mutex_lock(&priv->state_lock);
	if (priv->connected) {
		put_unaligned_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_DEAUTH,
				   &frame[0]);
		memcpy(&frame[4], priv->bssid, ETH_ALEN);
		memcpy(&frame[10], priv->ndev->dev_addr, ETH_ALEN);
		memcpy(&frame[16], priv->bssid, ETH_ALEN);
		put_unaligned_le16((++priv->tx_seq) << 4, &frame[22]);
		put_unaligned_le16(reason_code, &frame[24]);
		mt6765_tx_mgmt_frame(priv, frame, sizeof(frame), AP_WLAN_IDX);

		mt6765_send_bss_info(priv, 0);
		mt6765_send_sta_rec(priv, 1, true, 0);
		priv->connected = false;
		priv->ptk_installed = false;
		netif_carrier_off(ndev);
		cfg80211_disconnected(ndev, reason_code, NULL, 0, true,
				      GFP_KERNEL);
	}
	mutex_unlock(&priv->state_lock);
	return 0;
}

static int mt6765_cfg_add_key(struct wiphy *wiphy, struct net_device *ndev,
			      int link_id, u8 key_index, bool pairwise,
			      const u8 *mac_addr, struct key_params *params)
{
	struct mt6765_wifi_priv *priv = wiphy_priv(wiphy);
	u8 req[64] = { 0 };
	u8 cipher;
	int ret;

	switch (params->cipher) {
	case WLAN_CIPHER_SUITE_CCMP:
		cipher = 4;
		break;
	case WLAN_CIPHER_SUITE_TKIP:
		cipher = 2;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
		cipher = 6;
		break;
	case WLAN_CIPHER_SUITE_WEP40:
		cipher = 1;
		break;
	case WLAN_CIPHER_SUITE_WEP104:
		cipher = 5;
		break;
	default:
		dev_warn(priv->dev, "unsupported cipher 0x%08x\n",
			 params->cipher);
		return -EOPNOTSUPP;
	}

	if (params->key_len > 32)
		return -EINVAL;

	req[0] = 1;                /* ADD */
	req[1] = pairwise ? 1 : 0; /* tx_key */
	req[2] = pairwise ? 1 : 0; /* 1=PAIRWISE, 0=GROUP */
	req[3] = 0;                /* is_authenticator */
	memcpy(&req[4], mac_addr ? mac_addr : priv->bssid, ETH_ALEN);
	req[10] = 0;               /* bss_idx */
	req[11] = cipher;
	req[12] = key_index;
	req[13] = params->key_len;
	req[14] = pairwise ? AP_WLAN_IDX : BMC_WLAN_IDX;
	memcpy(&req[16], params->key, params->key_len);

	ret = mt6765_mcu_cmd(priv, CMD_ID_ADD_REMOVE_KEY, 1, req,
			     sizeof(req), false);
	if (!ret && pairwise)
		priv->ptk_installed = true;

	return ret;
}

static int mt6765_cfg_del_key(struct wiphy *wiphy, struct net_device *ndev,
			      int link_id, u8 key_index, bool pairwise,
			      const u8 *mac_addr)
{
	struct mt6765_wifi_priv *priv = wiphy_priv(wiphy);
	u8 req[64] = { 0 };

	if (!priv->hw_up)
		return 0;

	req[0] = 0; /* REMOVE */
	req[2] = pairwise ? 1 : 0;
	memcpy(&req[4], mac_addr ? mac_addr : priv->bssid, ETH_ALEN);
	req[10] = 0;
	req[12] = key_index;
	req[14] = pairwise ? AP_WLAN_IDX : BMC_WLAN_IDX;
	if (pairwise)
		priv->ptk_installed = false;
	return mt6765_mcu_cmd(priv, CMD_ID_ADD_REMOVE_KEY, 1, req,
			      sizeof(req), false);
}

static int mt6765_cfg_set_default_key(struct wiphy *wiphy,
				      struct net_device *ndev, int link_id,
				      u8 key_index, bool unicast,
				      bool multicast)
{
	return 0;
}

#ifdef CONFIG_PM
static const struct wiphy_wowlan_support mt6765_wowlan_support = {
	.flags = WIPHY_WOWLAN_ANY,
};

static int mt6765_cfg_suspend(struct wiphy *wiphy,
			      struct cfg80211_wowlan *wowlan)
{
	return 0;
}

static int mt6765_cfg_resume(struct wiphy *wiphy)
{
	return 0;
}
#endif

static const struct cfg80211_ops mt6765_cfg_ops = {
	.scan = mt6765_cfg_scan,
	.connect = mt6765_cfg_connect,
	.disconnect = mt6765_cfg_disconnect,
	.add_key = mt6765_cfg_add_key,
	.del_key = mt6765_cfg_del_key,
	.set_default_key = mt6765_cfg_set_default_key,
#ifdef CONFIG_PM
	.suspend = mt6765_cfg_suspend,
	.resume = mt6765_cfg_resume,
#endif
};

/* ---------------- Suspend / Resume (Wake-on-WiFi-packet) ---------------- */

static int mt6765_wifi_suspend(struct device *dev)
{
	struct mt6765_wifi_priv *priv = dev_get_drvdata(dev);

	if (priv->hw_up && priv->irq_requested && device_may_wakeup(dev)) {
		priv->suspended = true;
		priv->wake_rx_pkts = 0;
		/* Wake only on incoming data frames (RX0), not beacons/mgmt (RX1) */
		writel(WPDMA_INT_RX0, priv->connac + WPDMA_INT_MASK);
		dsb(sy);
		enable_irq_wake(priv->irq);
		dev_info(dev, "WiFi suspend: armed RX0 wakeup on IRQ %d\n",
			 priv->irq);
	}
	return 0;
}

static int mt6765_wifi_resume(struct device *dev)
{
	struct mt6765_wifi_priv *priv = dev_get_drvdata(dev);

	if (priv->hw_up && priv->irq_requested && priv->suspended) {
		disable_irq_wake(priv->irq);
		priv->suspended = false;
		writel(WPDMA_INT_MASK_VAL, priv->connac + WPDMA_INT_MASK);
		dsb(sy);
		dev_info(dev, "WiFi resume: INT_STA=0x%08x wake_rx=%u\n",
			 readl(priv->connac + WPDMA_INT_STA),
			 priv->wake_rx_pkts);
	}
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mt6765_wifi_pm_ops,
				mt6765_wifi_suspend, mt6765_wifi_resume);

/* ---------------- Platform Probe / Remove ---------------- */

static void __iomem *mt6765_ioremap_shared(struct platform_device *pdev,
					   const char *name)
{
	struct resource *res;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res)
		return ERR_PTR(-EINVAL);
	return devm_ioremap(&pdev->dev, res->start, resource_size(res));
}

static int mt6765_wifi_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct wiphy *wiphy;
	struct net_device *ndev;
	struct mt6765_wifi_priv *priv;
	struct device_node *mem_np;
	struct resource r;
	u8 mac[ETH_ALEN] = { 0x02, 0x67, 0x65, 0xda, 0x09, 0xa1 };
	int ret;

	wiphy = wiphy_new_nm(&mt6765_cfg_ops, sizeof(*priv), "mt6765");
	if (!wiphy)
		return -ENOMEM;

	priv = wiphy_priv(wiphy);
	priv->dev = dev;
	priv->wiphy = wiphy;
	platform_set_drvdata(pdev, priv);

	mutex_init(&priv->state_lock);
	mutex_init(&priv->cmd_lock);
	mutex_init(&priv->tx_cmd_lock);
	init_completion(&priv->cmd_done);
	init_completion(&priv->ch_done);
	init_completion(&priv->mgmt_done);
	INIT_DELAYED_WORK(&priv->scan_timeout_work, mt6765_scan_timeout_work);
	skb_queue_head_init(&priv->tx_q);
	INIT_WORK(&priv->tx_work, mt6765_tx_work);

	priv->connac = devm_platform_ioremap_resource_byname(pdev, "connac");
	if (IS_ERR(priv->connac)) {
		ret = PTR_ERR(priv->connac);
		goto err_wiphy;
	}
	priv->infracfg = mt6765_ioremap_shared(pdev, "infracfg");
	if (IS_ERR_OR_NULL(priv->infracfg)) {
		ret = priv->infracfg ? PTR_ERR(priv->infracfg) : -ENOMEM;
		goto err_wiphy;
	}
	priv->gpio = mt6765_ioremap_shared(pdev, "gpio");
	if (IS_ERR_OR_NULL(priv->gpio)) {
		ret = priv->gpio ? PTR_ERR(priv->gpio) : -ENOMEM;
		goto err_wiphy;
	}
	priv->toprgu = mt6765_ioremap_shared(pdev, "toprgu");
	if (IS_ERR_OR_NULL(priv->toprgu)) {
		ret = priv->toprgu ? PTR_ERR(priv->toprgu) : -ENOMEM;
		goto err_wiphy;
	}

	mem_np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!mem_np) {
		ret = -ENODEV;
		goto err_wiphy;
	}
	ret = of_address_to_resource(mem_np, 0, &r);
	of_node_put(mem_np);
	if (ret)
		goto err_wiphy;
	priv->emi_phys = r.start;
	priv->emi_size = resource_size(&r);
	priv->emi = devm_ioremap_wc(dev, priv->emi_phys, priv->emi_size);
	if (!priv->emi) {
		ret = -ENOMEM;
		goto err_wiphy;
	}

	mem_np = of_parse_phandle(dev->of_node, "memory-region", 1);
	if (!mem_np) {
		ret = -ENODEV;
		goto err_wiphy;
	}
	ret = of_address_to_resource(mem_np, 0, &r);
	of_node_put(mem_np);
	if (ret)
		goto err_wiphy;
	priv->rsv_phys = r.start;
	priv->rsv_size = resource_size(&r);
	priv->rsv = devm_ioremap_wc(dev, priv->rsv_phys, priv->rsv_size);
	if (!priv->rsv) {
		ret = -ENOMEM;
		goto err_wiphy;
	}

	priv->vcn18 = devm_regulator_get_optional(dev, "vcn18");
	if (IS_ERR(priv->vcn18))
		priv->vcn18 = NULL;
	priv->vcn28 = devm_regulator_get_optional(dev, "vcn28");
	if (IS_ERR(priv->vcn28))
		priv->vcn28 = NULL;
	priv->vcn33 = devm_regulator_get_optional(dev, "vcn33");
	if (IS_ERR(priv->vcn33))
		priv->vcn33 = NULL;

	priv->irq = platform_get_irq(pdev, 0);
	if (priv->irq < 0) {
		ret = priv->irq;
		goto err_wiphy;
	}

	set_wiphy_dev(wiphy, dev);
	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION);
	wiphy->bands[NL80211_BAND_2GHZ] = &mt6765_band_2ghz;
	wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
	wiphy->max_scan_ssids = 4;
	wiphy->max_scan_ie_len = 512;
	wiphy->cipher_suites = mt6765_cipher_suites;
	wiphy->n_cipher_suites = ARRAY_SIZE(mt6765_cipher_suites);
	wiphy->flags |= WIPHY_FLAG_NETNS_OK;
#ifdef CONFIG_PM
	wiphy->wowlan = &mt6765_wowlan_support;
#endif

	ret = wiphy_register(wiphy);
	if (ret)
		goto err_wiphy;

	ndev = alloc_netdev(sizeof(struct mt6765_wifi_priv *), "wlan%d",
			    NET_NAME_ENUM, ether_setup);
	if (!ndev) {
		ret = -ENOMEM;
		goto err_wiphy_reg;
	}
	*(struct mt6765_wifi_priv **)netdev_priv(ndev) = priv;
	priv->ndev = ndev;
	priv->wdev.wiphy = wiphy;
	priv->wdev.iftype = NL80211_IFTYPE_STATION;
	priv->wdev.netdev = ndev;
	ndev->ieee80211_ptr = &priv->wdev;
	ndev->netdev_ops = &mt6765_netdev_ops;
	SET_NETDEV_DEV(ndev, dev);
	eth_hw_addr_set(ndev, mac);

	ret = register_netdev(ndev);
	if (ret)
		goto err_ndev;

	netif_carrier_off(ndev);
	pm_runtime_enable(dev);
	device_init_wakeup(dev, true);

	dev_info(dev, "registered %s (irq=%d, EMI=%pa, RSV=%pa)\n",
		 ndev->name, priv->irq, &priv->emi_phys, &priv->rsv_phys);
	return 0;

err_ndev:
	free_netdev(ndev);
err_wiphy_reg:
	wiphy_unregister(wiphy);
err_wiphy:
	wiphy_free(wiphy);
	return ret;
}

static void mt6765_wifi_remove(struct platform_device *pdev)
{
	struct mt6765_wifi_priv *priv = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&priv->scan_timeout_work);
	cancel_work_sync(&priv->tx_work);
	skb_queue_purge(&priv->tx_q);
	if (priv->irq_requested) {
		writel(0, priv->connac + WPDMA_INT_MASK);
		free_irq(priv->irq, priv);
	}
	unregister_netdev(priv->ndev);
	free_netdev(priv->ndev);
	wiphy_unregister(priv->wiphy);
	if (priv->powered)
		pm_runtime_put_sync(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	wiphy_free(priv->wiphy);
}

static const struct of_device_id mt6765_wifi_of_match[] = {
	{ .compatible = "mediatek,mt6765-wifi" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6765_wifi_of_match);

static struct platform_driver mt6765_wifi_driver = {
	.probe = mt6765_wifi_probe,
	.remove = mt6765_wifi_remove,
	.driver = {
		.name = "mt6765-wifi",
		.of_match_table = mt6765_wifi_of_match,
		.pm = pm_sleep_ptr(&mt6765_wifi_pm_ops),
	},
};
module_platform_driver(mt6765_wifi_driver);

MODULE_DESCRIPTION("MediaTek MT6765 CONNSYS/CONNAC1 WiFi driver");
MODULE_LICENSE("GPL");

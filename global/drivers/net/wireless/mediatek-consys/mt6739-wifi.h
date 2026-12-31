// SPDX-License-Identifier: GPL-2.0-only
/*
 * MediaTek MT6739 Gen2 AHB Wi-Fi driver (0x180f0000).
 *
 * Powers on Wi-Fi via mt6739-consys (WMT FUNC_CTRL subsys=3), takes
 * HIF ownership, downloads WIFI_RAM_CODE_6755 ("MTKW" 4-section image)
 * over WTDR0/WRDR0 PIO, starts Wi-Fi firmware at 0x0006a000, waits for
 * WCIR WLAN_READY (BIT(21)), queries NIC capability & MAC address,
 * and registers a cfg80211 wlan0 interface with:
 *   - Interrupt-driven RX and TX credit release (GIC SPI 234)
 *   - TC1/TC4 hardware credit tracking + netdev queue backpressure
 *   - 802.11a/b/g/n HT (MCS 0-7, 20 MHz, SGI) & WMM/QoS
 *   - Active/targeted/multi-channel scan + scan abort
 *   - WPA2-PSK (CCMP/TKIP) + 802.11w PMF (BIP AES-CMAC)
 *   - Live link quality (RSSI, bitrate, TX/RX counters) via .get_station
 *   - Power management, MAC randomization, RX multicast/promisc filter,
 *     and beacon-timeout / deauth link-loss recovery
 */

#include <linux/atomic.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/crc32.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/file.h>
#include <linux/firmware.h>
#include <linux/fs.h>
#include <linux/ieee80211.h>
#include <linux/inetdevice.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <net/cfg80211.h>

extern int __weak mt6739_consys_wifi_power(bool on);
extern int __weak mt8163_consys_wifi_power(bool on);

#ifndef _MT6739_WIFI_H_
#define _MT6739_WIFI_H_

struct mt6739_wifi_soc {
	const char *name;
	u32 chip_id;
	const char *fw_name;
	const char *nvram_name;
	int (*consys_power)(bool on);
};

/* MT6739/MT8163 Gen2 AHB HIF registers (0x180f0000) */
#define HIF_WCIR		0x00
#define   WCIR_CHIP_ID_MASK	0x0000ffff
#define   WCIR_CHIP_ID_MT6739	0x0699
#define   WCIR_CHIP_ID_MT8163	0x8163
#define   WCIR_POR_INDICATOR	BIT(20)
#define   WCIR_WLAN_READY	BIT(21)
#define HIF_WHLPCR		0x04
#define   WHLPCR_INT_EN_SET	BIT(0)
#define   WHLPCR_INT_EN_CLR	BIT(1)
#define   WHLPCR_FW_OWN_REQ_SET	BIT(8)	/* Read: 1 = DRV_OWN */
#define   WHLPCR_FW_OWN_REQ_CLR	BIT(9)	/* Write 1 to request DRV_OWN */
#define HIF_WHCR		0x0c
#define HIF_WHISR		0x10
#define   WHISR_TX_DONE_INT	BIT(0)
#define   WHISR_RX0_DONE_INT	BIT(1)
#define   WHISR_RX1_DONE_INT	BIT(2)
#define   WHISR_ABNORMAL_INT	BIT(6)
#define   WHISR_FW_OWN_BACK_INT	BIT(7)
#define HIF_WHIER		0x14
#define HIF_WASR		0x18
#define HIF_WTSR0		0x20	/* TC0..TC3 released credit counts */
#define HIF_WTSR1		0x24	/* TC4..TC5 released credit counts */
#define HIF_WTDR0		0x28	/* TX data port (TC0..TC3) */
#define HIF_WTDR1		0x2c	/* TX cmd/mgmt port (TC4) */
#define HIF_WRDR0		0x30	/* RX0 port (events / mgmt) */
#define HIF_WRDR1		0x34	/* RX1 port (data) */
#define HIF_H2DSM0R		0x38
#define HIF_D2HRM0R		0x40
#define HIF_WRPLR		0x50	/* [15:0]=RX0 len, [31:16]=RX1 len */
#define HIF_WDMACR		0x58	/* BIT(24) | (port<<20) | ALIGN(len,4) */

/* AP_DMA_HIF_0 (GDMA) channel registers (0x11000080) */
#define APDMA_INT_FLAG		0x00
#define APDMA_INT_EN		0x04
#define APDMA_EN		0x08
#define APDMA_RST		0x0c
#define APDMA_STOP		0x10
#define APDMA_FLUSH		0x14
#define APDMA_CON		0x18
#define APDMA_SRC		0x1c
#define APDMA_DST		0x20
#define APDMA_LEN		0x24
#define APDMA_SRC2		0x54
#define APDMA_DST2		0x58
#define MT6739_DMA_BUF_SIZE	4096
#define MT6739_DMA_MIN_BYTES	64

/* INIT command IDs (firmware download phase, port WTDR0) */
#define INIT_CMD_ID_DOWNLOAD	0x01
#define INIT_CMD_ID_WIFI_START	0x02

/* Runtime Wi-Fi command IDs (TC4 -> PQ_ID=0x50, port WTDR1) */
#define WIFI_CMD_PQ_ID_TC4	0x50
#define CMD_ID_POWER_SAVE_MODE	0x06
#define CMD_ID_ADD_REMOVE_KEY	0x08
#define CMD_ID_SET_RX_FILTER	0x0b
#define CMD_ID_SET_DOMAIN_INFO	0x13
#define CMD_ID_SET_IP_ADDRESS	0x14
#define CMD_ID_BSS_ACTIVATE_CTRL 0x15
#define CMD_ID_SET_BSS_INFO	0x16
#define CMD_ID_UPDATE_STA_REC	0x17
#define CMD_ID_PM_BSS_CREATED	0x19
#define CMD_ID_SET_BSS_PM_INFO	0x1a
#define CMD_ID_UPDATE_BEACON	0x1c
#define CMD_ID_SCAN_REQ_V2	0x1e
#define CMD_ID_SCAN_CANCEL	0x1f
#define CMD_ID_CH_PRIVILEGE	0x20
#define CMD_ID_UPDATE_WMM_PARAMS 0x21
#define CMD_ID_SET_TX_AMPDU	0x23
#define CMD_ID_SET_TX_POWER	0x28
#define CMD_ID_SWITCH_OP_MODE	0x2b
#define CMD_ID_SET_WOWLAN	0x41
#define CMD_ID_PSCN_ACTION	0x43
#define CMD_ID_PSCN_SET_PARAM	0x44
#define CMD_ID_PSCN_SET_MAC_ADDR 0x47
#define CMD_ID_SET_SYSTEM_SUSPEND 0x60
#define CMD_ID_SET_RX_BA_SIZE	0x74
#define CMD_ID_GET_NIC_CAP	0x80
#define CMD_ID_GET_LINK_QUALITY	0x81
#define CMD_ID_QUERY_STATISTICS	0x82
#define CMD_ID_QUERY_STA_STATS	0x85
#define CMD_ID_PACKET_KEEP_ALIVE 0xa0
#define CMD_ID_RSSI_MONITOR	0xa1
#define CMD_ID_BASIC_CONFIG	0xc1
#define CMD_ID_SET_MCAST_LIST	0xc3
#define CMD_ID_ACCESS_NVRAM	0xef
#define CMD_ID_SET_BT_COEX	0xf1

/* Runtime Wi-Fi event IDs */
#define EVENT_ID_CMD_RESULT	0x01
#define EVENT_ID_SCAN_DONE_V1	0x03
#define EVENT_ID_SCAN_DONE_V2	0x04
#define EVENT_ID_RX_ADDBA	0x0e
#define EVENT_ID_SCAN_DONE	0x15
#define EVENT_ID_BSS_BEACON_TIMEOUT 0x1b

/* Power save profiles (CMD_ID_POWER_SAVE_MODE) */
#define PS_PROFILE_CAM		0	/* Continuous Active Mode */
#define PS_PROFILE_MAX_PS	1	/* Max Power Saving */
#define PS_PROFILE_FAST_PS	2	/* Fast Switch PSP */

/* RX packet filter bits (CMD_ID_SET_RX_FILTER) */
#define RX_FILTER_DIRECTED	BIT(0)
#define RX_FILTER_MULTICAST	BIT(1)
#define RX_FILTER_BROADCAST	BIT(3)
#define RX_FILTER_PROMISCUOUS	BIT(5)
#define RX_FILTER_ALL_MULTICAST	BIT(6)

/* HIF RX packet types (u2PacketType & 0x3; bit 2 = HW decrypted) */
#define HIF_RX_PKT_TYPE_DATA	0
#define HIF_RX_PKT_TYPE_EVENT	1
#define HIF_RX_PKT_TYPE_TX_LOOP	2
#define HIF_RX_PKT_TYPE_MGMT	3

/* Firmware key algorithm IDs (CMD_ID_ADD_REMOVE_KEY) */
#define CIPHER_SUITE_TKIP	2
#define CIPHER_SUITE_CCMP	4
#define CIPHER_SUITE_BIP	6

/* Buffer & queue sizing */
#define MT6739_RX_BUF_SIZE	4096
#define MT6739_TX_BUF_SIZE	2048
#define MT6739_TX_Q_HIGH_WATER	64
#define MT6739_TX_Q_LOW_WATER	32
#define MT6739_TC1_INIT_CREDITS	8
#define MT6739_TC1_MAX_CREDITS	32
#define MT6739_TC4_INIT_CREDITS	4
#define MT6739_TC4_MAX_CREDITS	8

struct mtkw_hdr {
	char magic[4];		/* "MTKW" */
	__le32 crc;
	__le32 num_sections;
	__le32 version;
} __packed;

struct mtkw_section {
	__le32 file_off;
	__le32 reserved;
	__le32 length;
	__le32 dest_addr;
} __packed;

struct cmd_scan_req_v2 {
	u8 seq_num;
	u8 network_type;	/* 0 = AIS/STA */
	u8 scan_type;		/* 0 = passive, 1 = active */
	u8 ssid_type;		/* 1 = wildcard, 2 = specified, 3 = both */
	u8 ssid_len;
	u8 reserved0;
	__le16 min_dwell;
	u8 ssid[32];
	__le16 dwell_time;
	u8 channel_type;	/* 1 = FULL, 2 = 2.4GHz, 4 = list */
	u8 channel_list_num;
	struct {
		u8 band;
		u8 ch;
	} channels[32];
	u8 reserved1[6];
	__le16 ie_len;
} __packed;

struct cmd_ch_privilege {
	u8 net_type_idx;	/* 0 = AIS */
	u8 token_id;
	u8 action;		/* 0 = REQ, 1 = ABORT */
	u8 primary_ch;
	u8 rf_sco;		/* 0 = 20MHz */
	u8 rf_band;		/* 1 = 2.4GHz */
	u8 req_type;		/* 0 = JOIN */
	u8 reserved;
	__le32 max_interval;	/* ms */
	u8 bssid[ETH_ALEN];
	u8 pad[2];
} __packed;

struct cmd_update_sta_rec {
	u8 index;		/* 0 */
	u8 sta_type;		/* 0x41 = STA_TYPE_LEGACY_AP (0x40 | 0x01) */
	u8 mac_addr[ETH_ALEN];
	__le16 assoc_id;
	__le16 listen_interval;
	u8 net_type_idx;	/* 0 = AIS */
	u8 desired_phy_type_set;/* 0x03 = 11b/g, 0x07 = 11b/g/n */
	__le16 desired_non_ht_rates; /* 0x0fff */
	__le16 bss_basic_rates;	/* 0x000f */
	u8 is_qos;
	u8 is_uapsd;
	u8 sta_state;		/* 1=UNAUTH, 2=AUTH, 3=ASSOC */
	u8 mcs_set;		/* 0xff = MCS 0..7 */
	u8 sup_mcs32;
	u8 ampdu_param;
	__le16 ht_cap_info;
	__le16 ht_ext_cap;
	__le32 tx_bf_cap;
	u8 asel_cap;
	u8 rcpi;
	u8 need_resp;
	u8 reserved[5];
} __packed;

struct cmd_set_bss_info {
	u8 net_type_idx;	/* 0 = AIS */
	u8 conn_state;		/* 0 = CONNECTED, 1 = DISCONNECTED (NDIS) */
	u8 op_mode;		/* 0 = INFRA */
	u8 ssid_len;
	u8 ssid[32];
	u8 bssid[ETH_ALEN];
	u8 is_qbss;
	u8 reserved1;
	__le16 op_rate_set;
	__le16 basic_rate_set;
	u8 ap_sta_rec_idx;
	__le16 default_fixed_rate;
	u8 non_ht_basic_phy;
	u8 auth_mode;		/* 0=OPEN, 7=WPA2_PSK (8-1) */
	u8 enc_status;		/* 0=NONE, 6=ENCRYPTION3_ENABLED (AES) */
	u8 phy_type_set;	/* 0x03 = 11b/g, 0x07 = 11b/g/n */
	u8 own_mac[ETH_ALEN];
	u8 wapi_mode;
	u8 is_ap_mode;
	u8 is_net_absent;
	/* rlmFillSyncCmdParam [64..79] */
	u8 active;
	u8 rf_band;		/* 1 = 2.4GHz */
	u8 primary_ch;
	u8 rf_sco;
	u8 ht_op_info1;
	u8 rlm_pad1[3];
	__le16 bcn_interval;
	__le16 atim_window;
	u8 dtim_period;
	u8 rlm_pad2[2];
	u8 sync_magic;		/* 0x72 */
} __packed;

struct cmd_add_remove_key {
	u8 add_remove;		/* 1 = add, 0 = remove */
	u8 tx_key;		/* 1 = PTK, 0 = GTK/IGTK */
	u8 key_type;		/* 1 = pairwise, 0 = group */
	u8 is_authenticator;	/* 0 = STA */
	u8 peer_addr[ETH_ALEN];
	u8 net_type_idx;	/* 0 = AIS */
	u8 algo_id;		/* 2=TKIP, 4=CCMP, 6=BIP */
	u8 key_id;
	u8 key_len;
	u8 reserved[2];
	u8 key_material[32];
	u8 pad[16];
} __packed;

struct cmd_csum_offload {
	u8 mac_addr[ETH_ALEN];	/* ff:ff:ff:ff:ff:ff = leave MAC unchanged */
	u8 reserved[2];
	__le16 rx_csum;		/* offset 8: 0x0007 = IP+TCP+UDP */
	__le16 tx_csum;		/* offset 10: 0x0007 = IP+TCP+UDP */
} __packed;

struct wmm_ac_param {
	__le16 cw_min;
	__le16 cw_max;
	__le16 txop_limit;
	__le16 aifs;
	u8 is_no_ack;
	u8 is_acm;
} __packed;

struct cmd_update_wmm_params {
	struct wmm_ac_param ac[4];
	u8 net_type_idx;
	u8 wmm_param_set;
	u8 pad[2];
} __packed;

struct cmd_query_sta_stats {
	u8 sta_rec_idx;
	u8 reserved0;
	u8 is_reset;
	u8 reserved1;
	u8 mac_addr[ETH_ALEN];
	u8 pad[18];
} __packed;

#define MT6739_MAX_MCAST_ADDRS	32

struct cmd_set_mcast_list {
	__le32 num_addr;
	u8 net_type_idx;
	u8 pad[3];
	u8 addrs[MT6739_MAX_MCAST_ADDRS][ETH_ALEN];
} __packed;

struct cmd_rssi_monitor {
	u8 enable;
	s8 max_rssi;
	s8 min_rssi;
	u8 pad;
} __packed;

struct cmd_packet_keep_alive {
	u8 enable;
	u8 index;
	__le16 pkt_len;
	u8 pkt_data[256];
	u8 src_mac[ETH_ALEN];
	u8 dst_mac[ETH_ALEN];
	__le32 period_msec;
} __packed;

#define MT6739_PSCN_PARAM_SIZE	1376
#define MT6739_MAX_SCHED_SSIDS	7
#define MT6739_MAX_PMKSA	8

struct mt6739_pmksa_entry {
	bool valid;
	u8 bssid[ETH_ALEN];
	u8 pmkid[WLAN_PMKID_LEN];
};



struct mt6739_wifi {
	struct device *dev;
	const struct mt6739_wifi_soc *soc;
	void __iomem *base;
	resource_size_t hif_phys;
	void __iomem *dma_base;
	struct clk *dma_clk;
	struct regulator *vcn33;
	bool vcn33_enabled;
	u8 *dma_buf;
	dma_addr_t dma_addr;
	u64 dma_tx_bytes;
	u64 dma_rx_bytes;
	u64 pio_tx_bytes;
	u64 pio_rx_bytes;
	u64 dma_timeouts;
	int irq;
	bool irq_enabled;
	struct wiphy *wiphy;
	struct net_device *ndev;
	struct wireless_dev wdev;
	struct task_struct *rx_thread;	/* fallback only if no IRQ in DT */
	u8 *rx_buf;

	struct mutex hif_lock;
	struct mutex cmd_lock;
	struct completion cmd_done;
	bool cmd_waiting;
	u8 cmd_wait_seq;
	u8 cmd_rx[512];
	int cmd_rx_len;

	/* TX credit flow control */
	spinlock_t credit_lock;
	int tc1_credits;
	int tc4_credits;
	wait_queue_head_t tx_credit_wq;

	/* Scan state */
	struct cfg80211_scan_request *scan_req;
	struct delayed_work scan_timeout_work;
	u8 scan_seq;
	u32 bss_found;

	/* STA connection state */
	bool connected;
	u8 bssid[ETH_ALEN];
	u8 ssid[32];
	u8 ssid_len;
	u8 channel;
	u16 aid;
	u16 bcn_interval;
	bool ht_enabled;
	bool wmm_enabled;
	u16 ap_ht_cap;
	u8 ap_ampdu_param;
	u8 ap_mcs_set;
	u16 mgmt_seq;
	u8 ch_token;
	struct completion auth_done;
	bool auth_waiting;
	u16 auth_status;
	struct completion assoc_done;
	bool assoc_waiting;
	u16 assoc_status;
	u16 assoc_aid;
	u8 assoc_resp_ie[512];
	int assoc_resp_ie_len;

	/* Live link quality cache */
	s8 last_rssi_dbm;
	u16 last_link_speed_500k;	/* units of 0.5 Mbps */
	u32 last_tx_total;
	u32 last_tx_fail;
	u32 last_tx_retries;
	unsigned long last_lq_jiffies;

	/* Power save & RX filter */
	u8 ps_profile;
	u32 rx_filter;
	spinlock_t mcast_lock;
	u8 mcast_addrs[MT6739_MAX_MCAST_ADDRS][ETH_ALEN];
	u32 mcast_count;
	bool mcast_dirty;
	struct cmd_rssi_monitor rssi_mon;
	struct work_struct rx_mode_work;
	struct work_struct bcn_timeout_work;

	/* Userspace mgmt RX/TX, remain-on-channel, PMKSA cache */
	u32 mgmt_reg_mask;
	atomic64_t cookie_seq;
	bool roc_active;
	u64 roc_cookie;
	struct ieee80211_channel *roc_chan;
	struct delayed_work roc_work;
	struct mt6739_pmksa_entry pmksa[MT6739_MAX_PMKSA];

	/* SoftAP state (net_type_idx = 1) */
	bool ap_active;
	bool ap_encrypted;
	bool ap_client_connected;
	u8 ap_channel;
	u8 ap_ssid[32];
	u8 ap_ssid_len;
	u8 ap_client_mac[ETH_ALEN];
	u16 ap_client_aid;
	u8 ap_client_state;
	struct work_struct ap_sta_work;

	/* TX/RX workqueues (ndo_start_xmit & IRQ run in atomic context; HIF uses mutex) */
	struct sk_buff_head tx_q;
	struct work_struct tx_work;
	struct work_struct rx_work;

	bool fw_ready;
	bool wowlan_enabled;
	bool irq_wake_enabled;
	bool fw_owned;
	bool ps_forced;
	bool enable_5ghz;
	atomic_t seq;
	u8 mac_addr[ETH_ALEN];
};

static inline u8 wifi_next_seq(struct mt6739_wifi *w)
{
	return (u8)atomic_inc_return(&w->seq);
}


/* Module parameters (defined in mt6739-wifi-main.c) */
extern bool mt6739_wifi_force_5ghz;
extern bool mt6739_wifi_use_dma;
extern u32 mt6739_wifi_dma_con_tx;
extern u32 mt6739_wifi_dma_con_rx;

/* HIF / transport / firmware (mt6739-wifi-hif.c) */
int wifi_drv_own(struct mt6739_wifi *w);
void wifi_fw_own(struct mt6739_wifi *w);
int wifi_send_cmd(struct mt6739_wifi *w, u8 cid, u8 set_query,
		  const void *payload, u16 pay_len,
		  void *resp, int resp_max, int timeout_ms);
int wifi_tx_mgmt(struct mt6739_wifi *w, const void *frame, u16 flen);
int wifi_tx_mgmt_net(struct mt6739_wifi *w, const void *frame, u16 flen,
		     u8 net_type, u8 sta_rec_idx);
void wifi_ap_sta_work_fn(struct work_struct *work);
void wifi_rx_work_fn(struct work_struct *work);
void wifi_finish_scan(struct mt6739_wifi *w, bool aborted);
void wifi_update_bss_info(struct mt6739_wifi *w, bool connected,
			  bool ht_en, bool wmm_en);
void wifi_update_sta_rec(struct mt6739_wifi *w, const u8 *bssid,
			 u8 sta_type, u16 sta_state);
void wifi_ch_privilege(struct mt6739_wifi *w, bool acquire,
		       u8 channel, const u8 *bssid);
void wifi_apply_ps_profile(struct mt6739_wifi *w, u8 profile);
void wifi_set_rx_filter(struct mt6739_wifi *w, u32 filter);
void wifi_update_wmm_params(struct mt6739_wifi *w, const u8 *ie, int ie_len);
void wifi_set_ampdu_ba(struct mt6739_wifi *w, bool tx_ampdu, u16 rx_ba_size);
int wifi_set_rssi_monitor(struct mt6739_wifi *w, bool enable,
			  s8 max_rssi, s8 min_rssi);
int wifi_set_bt_coex(struct mt6739_wifi *w, const u8 *ipc, size_t len);
int wifi_set_keep_alive(struct mt6739_wifi *w, bool enable, u8 index,
			const u8 *pkt, u16 pkt_len, u32 period_ms);
int wifi_pscn_action(struct mt6739_wifi *w, bool start);
int wifi_pscn_set_param(struct mt6739_wifi *w,
			struct cfg80211_sched_scan_request *req);
int wifi_update_beacon(struct mt6739_wifi *w, u8 net_type, u16 cap_info,
		       const u8 *ies, u16 ie_len);
int wifi_start_softap(struct mt6739_wifi *w, u8 ch, const u8 *ssid,
		      u8 ssid_len, u16 bcn_int, u8 dtim, u16 cap_info,
		      const u8 *ies, u16 ie_len, bool encrypted);
int wifi_stop_softap(struct mt6739_wifi *w);
void wifi_tx_work_fn(struct work_struct *work);
void wifi_rx_mode_work_fn(struct work_struct *work);
void wifi_bcn_timeout_fn(struct work_struct *work);
void wifi_scan_timeout_fn(struct work_struct *work);
void wifi_roc_timeout_fn(struct work_struct *work);
int wifi_boot(struct mt6739_wifi *w);

/* cfg80211 / bands / WoWLAN (mt6739-wifi-cfg80211.c) */
extern struct ieee80211_supported_band mt6739_band_2ghz;
extern struct ieee80211_supported_band mt6739_band_5ghz;
extern const u32 mt6739_cipher_suites[];
extern const unsigned int mt6739_num_cipher_suites;
extern const struct cfg80211_ops mt6739_cfg80211_ops;
#ifdef CONFIG_PM
extern const struct wiphy_wowlan_support mt6739_wifi_wowlan;
#endif
void mt6739_wifi_abort_scan(struct wiphy *wiphy, struct wireless_dev *wdev);
int wifi_register_cfg80211(struct mt6739_wifi *w);

/* netdev (mt6739-wifi-main.c) */
extern const struct net_device_ops mt6739_netdev_ops;

#endif /* _MT6739_WIFI_H_ */

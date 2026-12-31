// SPDX-License-Identifier: GPL-2.0-only
/* MT6739 Gen2 AHB Wi-Fi: cfg80211 ops, 2.4/5 GHz bands, WoWLAN. */

#include "mt6739-wifi.h"

const u32 mt6739_cipher_suites[] = {
	WLAN_CIPHER_SUITE_TKIP,
	WLAN_CIPHER_SUITE_CCMP,
	WLAN_CIPHER_SUITE_AES_CMAC,
};

const unsigned int mt6739_num_cipher_suites = ARRAY_SIZE(mt6739_cipher_suites);

static struct ieee80211_channel mt6739_2ghz_channels[] = {
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2412, .hw_value = 1, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2417, .hw_value = 2, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2422, .hw_value = 3, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2427, .hw_value = 4, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2432, .hw_value = 5, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2437, .hw_value = 6, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2442, .hw_value = 7, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2447, .hw_value = 8, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2452, .hw_value = 9, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2457, .hw_value = 10, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2462, .hw_value = 11, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2467, .hw_value = 12, .max_power = 20 },
	{ .band = NL80211_BAND_2GHZ, .center_freq = 2472, .hw_value = 13, .max_power = 20 },
};

static struct ieee80211_rate mt6739_2ghz_rates[] = {
	{ .bitrate = 10, .hw_value = 0 },
	{ .bitrate = 20, .hw_value = 1 },
	{ .bitrate = 55, .hw_value = 2 },
	{ .bitrate = 110, .hw_value = 3 },
	{ .bitrate = 60, .hw_value = 4 },
	{ .bitrate = 90, .hw_value = 5 },
	{ .bitrate = 120, .hw_value = 6 },
	{ .bitrate = 180, .hw_value = 7 },
	{ .bitrate = 240, .hw_value = 8 },
	{ .bitrate = 360, .hw_value = 9 },
	{ .bitrate = 480, .hw_value = 10 },
	{ .bitrate = 540, .hw_value = 11 },
};

struct ieee80211_supported_band mt6739_band_2ghz = {
	.band = NL80211_BAND_2GHZ,
	.channels = mt6739_2ghz_channels,
	.n_channels = ARRAY_SIZE(mt6739_2ghz_channels),
	.bitrates = mt6739_2ghz_rates,
	.n_bitrates = ARRAY_SIZE(mt6739_2ghz_rates),
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_SGI_20 |
		       (1 << IEEE80211_HT_CAP_RX_STBC_SHIFT),
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K,
		.ampdu_density = IEEE80211_HT_MPDU_DENSITY_4,
		.mcs = {
			.rx_mask = { 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
			.rx_highest = cpu_to_le16(72),
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
};

static struct ieee80211_channel mt6739_5ghz_channels[] = {
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5180, .hw_value = 36, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5200, .hw_value = 40, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5220, .hw_value = 44, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5240, .hw_value = 48, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5260, .hw_value = 52, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5280, .hw_value = 56, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5300, .hw_value = 60, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5320, .hw_value = 64, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5500, .hw_value = 100, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5520, .hw_value = 104, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5540, .hw_value = 108, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5560, .hw_value = 112, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5580, .hw_value = 116, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5600, .hw_value = 120, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5620, .hw_value = 124, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5640, .hw_value = 128, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5660, .hw_value = 132, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5680, .hw_value = 136, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5700, .hw_value = 140, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5745, .hw_value = 149, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5765, .hw_value = 153, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5785, .hw_value = 157, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5805, .hw_value = 161, .max_power = 20 },
	{ .band = NL80211_BAND_5GHZ, .center_freq = 5825, .hw_value = 165, .max_power = 20 },
};

struct ieee80211_supported_band mt6739_band_5ghz = {
	.band = NL80211_BAND_5GHZ,
	.channels = mt6739_5ghz_channels,
	.n_channels = ARRAY_SIZE(mt6739_5ghz_channels),
	.bitrates = mt6739_2ghz_rates + 4,
	.n_bitrates = ARRAY_SIZE(mt6739_2ghz_rates) - 4,
	.ht_cap = {
		.ht_supported = true,
		.cap = IEEE80211_HT_CAP_SGI_20 |
		       (1 << IEEE80211_HT_CAP_RX_STBC_SHIFT),
		.ampdu_factor = IEEE80211_HT_MAX_AMPDU_64K,
		.ampdu_density = IEEE80211_HT_MPDU_DENSITY_4,
		.mcs = {
			.rx_mask = { 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
			.rx_highest = cpu_to_le16(72),
			.tx_params = IEEE80211_HT_MCS_TX_DEFINED,
		},
	},
};

/* cfg80211 ops */
static int mt6739_wifi_scan(struct wiphy *wiphy,
			    struct cfg80211_scan_request *request)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	struct cmd_scan_req_v2 req;
	int ret, i, nch = 0;

	if (!w->fw_ready)
		return -ENETDOWN;
	if (w->scan_req)
		return -EBUSY;

	w->scan_req = request;
	w->bss_found = 0;

	memset(&req, 0, sizeof(req));
	req.seq_num = ++w->scan_seq;
	req.network_type = 0;	/* AIS / STA */
	req.scan_type = 1;	/* active scan */
	req.ssid_type = 1;	/* wildcard */
	req.min_dwell = cpu_to_le16(60);
	req.dwell_time = cpu_to_le16(120);
	req.channel_type = 4;	/* explicit channel list */

	/* Honor requested 2.4 GHz & 5 GHz channels */
	for (i = 0; i < request->n_channels && nch < ARRAY_SIZE(req.channels); i++) {
		struct ieee80211_channel *c = request->channels[i];

		if (c->band == NL80211_BAND_2GHZ && c->hw_value >= 1 && c->hw_value <= 13) {
			req.channels[nch].band = 1; /* BAND_2G4 */
			req.channels[nch].ch = c->hw_value;
			nch++;
		} else if (c->band == NL80211_BAND_5GHZ && c->hw_value >= 36) {
			req.channels[nch].band = 2; /* BAND_5G */
			req.channels[nch].ch = c->hw_value;
			nch++;
		}
	}
	if (!nch) {
		for (i = 0; i < 13; i++) {
			req.channels[i].band = 1;
			req.channels[i].ch = i + 1;
		}
		nch = 13;
	}
	req.channel_list_num = nch;

	if (request->n_ssids > 0 && request->ssids[0].ssid_len > 0) {
		req.ssid_type = (request->n_ssids == 1) ? 2 : 3;
		req.ssid_len = min_t(u8, request->ssids[0].ssid_len, 32);
		memcpy(req.ssid, request->ssids[0].ssid, req.ssid_len);
	}

	dev_dbg(w->dev, "starting Wi-Fi scan (seq=%u, nch=%d)\n",
		req.seq_num, nch);
	ret = wifi_send_cmd(w, CMD_ID_SCAN_REQ_V2, 1, &req, sizeof(req),
			    NULL, 0, 0);
	if (ret < 0) {
		w->scan_req = NULL;
		return ret;
	}
	schedule_delayed_work(&w->scan_timeout_work,
			      msecs_to_jiffies(max(1000, nch * 250 + 800)));
	return 0;
}

void mt6739_wifi_abort_scan(struct wiphy *wiphy,
				   struct wireless_dev *wdev)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	u8 cancel[4] = { w->scan_seq, 0, 0, 0 };

	if (!w->scan_req)
		return;
	if (w->fw_ready)
		wifi_send_cmd(w, CMD_ID_SCAN_CANCEL, 1, cancel, sizeof(cancel),
			      NULL, 0, 0);
	wifi_finish_scan(w, true);
}

static void wifi_do_disconnect(struct mt6739_wifi *w, u16 reason_code,
			       bool locally_generated)
{
	if (!READ_ONCE(w->connected))
		return;

	{
		u8 frame[32] = { 0 };
		struct ieee80211_mgmt *mgmt = (struct ieee80211_mgmt *)frame;

		mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
						  IEEE80211_STYPE_DEAUTH);
		ether_addr_copy(mgmt->da, w->bssid);
		ether_addr_copy(mgmt->sa, w->mac_addr);
		ether_addr_copy(mgmt->bssid, w->bssid);
		mgmt->seq_ctrl = cpu_to_le16((++w->mgmt_seq) << 4);
		mgmt->u.deauth.reason_code = cpu_to_le16(reason_code);
		wifi_tx_mgmt(w, frame, 26);
	}

	WRITE_ONCE(w->connected, false);
	wake_up_all(&w->tx_credit_wq);
	flush_work(&w->tx_work);
	skb_queue_purge(&w->tx_q);
	wifi_update_bss_info(w, false, false, false);
	netif_carrier_off(w->ndev);
	cfg80211_disconnected(w->ndev, reason_code, NULL, 0,
			      locally_generated, GFP_KERNEL);
}

static int mt6739_wifi_connect(struct wiphy *wiphy, struct net_device *ndev,
			       struct cfg80211_connect_params *sme)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	struct cfg80211_bss *bss = NULL;
	u8 bssid[ETH_ALEN];
	u8 ch = 1;
	u16 bcn_int = 100;
	bool ap_ht = false, ap_wmm = false;
	bool encrypted = (sme->crypto.n_ciphers_pairwise > 0 || sme->ie_len > 0);
	u8 frame[512];
	struct ieee80211_mgmt *mgmt = (struct ieee80211_mgmt *)frame;
	u8 *p;
	int flen;

	if (!w->fw_ready)
		return -ENETDOWN;

	/* Abort any in-progress scan & tear down prior connection cleanly */
	if (w->scan_req)
		mt6739_wifi_abort_scan(wiphy, &w->wdev);
	if (READ_ONCE(w->connected))
		wifi_do_disconnect(w, WLAN_REASON_DEAUTH_LEAVING, true);

	/* Resolve BSSID, channel, beacon interval, and HT/WMM caps from scan cache */
	bss = cfg80211_get_bss(wiphy, sme->channel, sme->bssid,
			       sme->ssid, sme->ssid_len,
			       IEEE80211_BSS_TYPE_ESS, IEEE80211_PRIVACY_ANY);
	if (bss) {
		const struct cfg80211_bss_ies *ies;

		ether_addr_copy(bssid, bss->bssid);
		ch = bss->channel->hw_value;
		if (bss->beacon_interval)
			bcn_int = bss->beacon_interval;
		rcu_read_lock();
		ies = rcu_dereference(bss->ies);
		if (ies && ies->len > 0) {
			if (cfg80211_find_ie(WLAN_EID_HT_CAPABILITY, ies->data, ies->len))
				ap_ht = true;
			if (cfg80211_find_vendor_ie(WLAN_OUI_MICROSOFT,
						    WLAN_OUI_TYPE_MICROSOFT_WMM,
						    ies->data, ies->len))
				ap_wmm = true;
		}
		rcu_read_unlock();
		cfg80211_put_bss(wiphy, bss);
	} else if (sme->bssid) {
		ether_addr_copy(bssid, sme->bssid);
		if (sme->channel)
			ch = sme->channel->hw_value;
	} else {
		dev_err(w->dev, "connect: BSS not found in scan cache\n");
		return -ENOENT;
	}

	ether_addr_copy(w->bssid, bssid);
	w->ssid_len = min_t(u8, sme->ssid_len, sizeof(w->ssid));
	memcpy(w->ssid, sme->ssid, w->ssid_len);
	w->channel = ch;
	w->bcn_interval = bcn_int;
	w->ht_enabled = false;
	w->wmm_enabled = ap_wmm;
	w->ap_ht_cap = 0;
	w->ap_ampdu_param = 0;
	w->ap_mcs_set = 0;

	dev_info(w->dev, "connecting to %pM ch=%u ssid='%.*s' enc=%d ht=%d wmm=%d\n",
		 bssid, ch, w->ssid_len, w->ssid, encrypted, ap_ht, ap_wmm);

	/* 1. Acquire channel privilege & create UNAUTH STA record */
	wifi_ch_privilege(w, true, ch, bssid);
	msleep(20);
	wifi_update_sta_rec(w, bssid, 1, 0);

	/* 2. Send 802.11 Open System Authentication (seq=1) */
	memset(frame, 0, sizeof(frame));
	mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH);
	ether_addr_copy(mgmt->da, bssid);
	ether_addr_copy(mgmt->sa, w->mac_addr);
	ether_addr_copy(mgmt->bssid, bssid);
	mgmt->seq_ctrl = cpu_to_le16((++w->mgmt_seq) << 4);
	mgmt->u.auth.auth_alg = cpu_to_le16(WLAN_AUTH_OPEN);
	mgmt->u.auth.auth_transaction = cpu_to_le16(1);
	mgmt->u.auth.status_code = cpu_to_le16(0);

	reinit_completion(&w->auth_done);
	w->auth_status = 0xffff;
	WRITE_ONCE(w->auth_waiting, true);
	wifi_tx_mgmt(w, frame, 30);

	if (!wait_for_completion_timeout(&w->auth_done, msecs_to_jiffies(1500)) ||
	    w->auth_status != 0) {
		WRITE_ONCE(w->auth_waiting, false);
		dev_err(w->dev, "802.11 Auth failed (status=%#x)\n", w->auth_status);
		wifi_ch_privilege(w, false, ch, bssid);
		cfg80211_connect_result(ndev, bssid, NULL, 0, NULL, 0,
					WLAN_STATUS_AUTH_TIMEOUT, GFP_KERNEL);
		return 0;
	}

	/* 3. Advance STA record to AUTH (state=2) and send 802.11 Assoc Req */
	wifi_update_sta_rec(w, bssid, 2, 0);

	memset(frame, 0, sizeof(frame));
	mgmt->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_REQ);
	ether_addr_copy(mgmt->da, bssid);
	ether_addr_copy(mgmt->sa, w->mac_addr);
	ether_addr_copy(mgmt->bssid, bssid);
	mgmt->seq_ctrl = cpu_to_le16((++w->mgmt_seq) << 4);
	mgmt->u.assoc_req.capab_info = cpu_to_le16(0x0421 | (encrypted ? 0x0010 : 0));
	mgmt->u.assoc_req.listen_interval = cpu_to_le16(10);

	p = mgmt->u.assoc_req.variable;
	/* SSID IE */
	*p++ = WLAN_EID_SSID;
	*p++ = w->ssid_len;
	memcpy(p, w->ssid, w->ssid_len);
	p += w->ssid_len;
	if (ch > 14) {
		/* 5 GHz OFDM Supported Rates IE (6*, 9, 12*, 18, 24*, 36, 48, 54 Mbps) */
		*p++ = WLAN_EID_SUPP_RATES;
		*p++ = 8;
		*p++ = 0x8c; *p++ = 0x12; *p++ = 0x98; *p++ = 0x24;
		*p++ = 0xb0; *p++ = 0x48; *p++ = 0x60; *p++ = 0x6c;
	} else {
		/* 2.4 GHz Supported Rates IE (1, 2, 5.5, 11, 6, 9, 12, 18 Mbps) */
		*p++ = WLAN_EID_SUPP_RATES;
		*p++ = 8;
		*p++ = 0x82; *p++ = 0x84; *p++ = 0x8b; *p++ = 0x96;
		*p++ = 0x0c; *p++ = 0x12; *p++ = 0x18; *p++ = 0x24;
		/* Extended Supported Rates IE (24, 36, 48, 54 Mbps) */
		*p++ = WLAN_EID_EXT_SUPP_RATES;
		*p++ = 4;
		*p++ = 0x30; *p++ = 0x48; *p++ = 0x60; *p++ = 0x6c;
	}
	/* HT Capabilities IE (802.11n MCS 0-7, 20 MHz, SGI) if AP supports HT */
	if (ap_ht && (p - frame) + 2 + sizeof(struct ieee80211_ht_cap) <= sizeof(frame)) {
		struct ieee80211_ht_cap ht;

		memset(&ht, 0, sizeof(ht));
		ht.cap_info = cpu_to_le16(mt6739_band_2ghz.ht_cap.cap);
		ht.ampdu_params_info =
			mt6739_band_2ghz.ht_cap.ampdu_factor |
			(mt6739_band_2ghz.ht_cap.ampdu_density <<
			 IEEE80211_HT_AMPDU_PARM_DENSITY_SHIFT);
		ht.mcs = mt6739_band_2ghz.ht_cap.mcs;
		*p++ = WLAN_EID_HT_CAPABILITY;
		*p++ = sizeof(ht);
		memcpy(p, &ht, sizeof(ht));
		p += sizeof(ht);
	}
	/* WMM Information Element if AP supports WMM */
	if (ap_wmm && (p - frame) + 9 <= sizeof(frame)) {
		static const u8 wmm_info_ie[] = {
			WLAN_EID_VENDOR_SPECIFIC, 7,
			0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00,
		};

		memcpy(p, wmm_info_ie, sizeof(wmm_info_ie));
		p += sizeof(wmm_info_ie);
	}
	/* Append RSN/WPA IEs from wpa_supplicant */
	if (sme->ie && sme->ie_len && (p - frame) + sme->ie_len <= sizeof(frame)) {
		memcpy(p, sme->ie, sme->ie_len);
		p += sme->ie_len;
	}
	flen = p - frame;

	reinit_completion(&w->assoc_done);
	w->assoc_status = 0xffff;
	w->assoc_aid = 0;
	w->assoc_resp_ie_len = 0;
	WRITE_ONCE(w->assoc_waiting, true);
	wifi_tx_mgmt(w, frame, flen);

	if (!wait_for_completion_timeout(&w->assoc_done, msecs_to_jiffies(1500)) ||
	    w->assoc_status != 0) {
		WRITE_ONCE(w->assoc_waiting, false);
		dev_err(w->dev, "802.11 Assoc failed (status=%#x)\n", w->assoc_status);
		wifi_ch_privilege(w, false, ch, bssid);
		cfg80211_connect_result(ndev, bssid, NULL, 0, NULL, 0,
					WLAN_STATUS_UNSPECIFIED_FAILURE, GFP_KERNEL);
		return 0;
	}

	/* Parse negotiated HT Capabilities from Assoc Response */
	if (ap_ht && w->assoc_resp_ie_len > 0) {
		const u8 *ht_ie = cfg80211_find_ie(WLAN_EID_HT_CAPABILITY,
						   w->assoc_resp_ie,
						   w->assoc_resp_ie_len);

		if (ht_ie && ht_ie[1] >= sizeof(struct ieee80211_ht_cap)) {
			const struct ieee80211_ht_cap *ht =
				(const struct ieee80211_ht_cap *)(ht_ie + 2);

			w->ht_enabled = true;
			w->ap_ht_cap = le16_to_cpu(ht->cap_info) &
				       mt6739_band_2ghz.ht_cap.cap;
			w->ap_ampdu_param = ht->ampdu_params_info;
			w->ap_mcs_set = ht->mcs.rx_mask[0] ? ht->mcs.rx_mask[0] : 0xff;
		}
	}

	/* 4. Activate BSS, advance STA record to ASSOC (state=3), notify PM, release join ch priv */
	w->aid = w->assoc_aid;
	wifi_update_bss_info(w, true, true, encrypted);
	wifi_update_sta_rec(w, bssid, 3, w->aid);
	if (w->wmm_enabled && w->assoc_resp_ie_len > 0)
		wifi_update_wmm_params(w, w->assoc_resp_ie, w->assoc_resp_ie_len);
	if (w->ht_enabled)
		wifi_set_ampdu_ba(w, true, 16);
	{
		u8 pm[12] = { 0 };

		pm[0] = 0;				/* ucNetTypeIndex = AIS */
		pm[1] = 1;				/* ucDtimPeriod */
		*(__le16 *)(pm + 2) = cpu_to_le16(w->aid);
		*(__le16 *)(pm + 4) = cpu_to_le16(w->bcn_interval);
		wifi_send_cmd(w, CMD_ID_SET_BSS_PM_INFO, 1, pm, sizeof(pm),
			      NULL, 0, 0);
	}
	if (w->ps_profile != PS_PROFILE_CAM)
		wifi_apply_ps_profile(w, w->ps_profile);
	wifi_ch_privilege(w, false, ch, bssid);

	WRITE_ONCE(w->connected, true);
	netif_carrier_on(ndev);
	dev_info(w->dev, "associated with %pM (ch=%u aid=%u mode=%s)\n",
		 bssid, ch, w->aid, w->ht_enabled ? "802.11n" : "802.11g");

	cfg80211_connect_result(ndev, bssid, sme->ie, sme->ie_len,
				w->assoc_resp_ie, w->assoc_resp_ie_len,
				WLAN_STATUS_SUCCESS, GFP_KERNEL);
	return 0;
}

static int mt6739_wifi_disconnect(struct wiphy *wiphy, struct net_device *ndev,
				  u16 reason_code)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	if (READ_ONCE(w->connected))
		wifi_do_disconnect(w, reason_code, true);
	else
		cfg80211_disconnected(ndev, reason_code, NULL, 0, true, GFP_KERNEL);
	return 0;
}

static int mt6739_wifi_add_key(struct wiphy *wiphy, struct net_device *ndev,
			       int link_id, u8 key_index, bool pairwise,
			       const u8 *mac_addr, struct key_params *params)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	struct cmd_add_remove_key cmd;
	u8 algo;

	if (!w->fw_ready || !params || !params->key || params->key_len > 32)
		return -EINVAL;

	switch (params->cipher) {
	case WLAN_CIPHER_SUITE_CCMP:
		algo = CIPHER_SUITE_CCMP;
		break;
	case WLAN_CIPHER_SUITE_TKIP:
		algo = CIPHER_SUITE_TKIP;
		break;
	case WLAN_CIPHER_SUITE_AES_CMAC:
		algo = CIPHER_SUITE_BIP;
		break;
	default:
		return -EOPNOTSUPP;
	}

	memset(&cmd, 0, sizeof(cmd));
	cmd.add_remove = 1;
	cmd.tx_key = (pairwise || w->ap_active) ? 1 : 0;
	cmd.key_type = pairwise ? 1 : 0;
	cmd.is_authenticator = w->ap_active ? 1 : 0;
	if (pairwise && mac_addr)
		ether_addr_copy(cmd.peer_addr, mac_addr);
	else
		eth_broadcast_addr(cmd.peer_addr);
	cmd.net_type_idx = w->ap_active ? 1 : 0;
	cmd.algo_id = algo;
	cmd.key_id = key_index;
	cmd.key_len = params->key_len;
	memcpy(cmd.key_material, params->key, params->key_len);

	/* Ensure queued EAPOL M4 is transmitted over the air before installing PTK */
	flush_work(&w->tx_work);
	if (pairwise)
		msleep(20);

	dev_dbg(w->dev, "ADD_KEY net=%u idx=%u pairwise=%d tx=%u auth=%u algo=%u len=%d peer=%pM\n",
		cmd.net_type_idx, key_index, pairwise, cmd.tx_key,
		cmd.is_authenticator, algo, params->key_len, cmd.peer_addr);
	return wifi_send_cmd(w, CMD_ID_ADD_REMOVE_KEY, 1, &cmd, sizeof(cmd),
			     NULL, 0, 0);
}

static int mt6739_wifi_del_key(struct wiphy *wiphy, struct net_device *ndev,
			       int link_id, u8 key_index, bool pairwise,
			       const u8 *mac_addr)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	struct cmd_add_remove_key cmd;

	if (!w->fw_ready)
		return 0;

	memset(&cmd, 0, sizeof(cmd));
	cmd.add_remove = 0;
	cmd.key_type = pairwise ? 1 : 0;
	cmd.is_authenticator = w->ap_active ? 1 : 0;
	if (pairwise && mac_addr)
		ether_addr_copy(cmd.peer_addr, mac_addr);
	else
		eth_broadcast_addr(cmd.peer_addr);
	cmd.net_type_idx = w->ap_active ? 1 : 0;
	cmd.key_id = key_index;
	return wifi_send_cmd(w, CMD_ID_ADD_REMOVE_KEY, 1, &cmd, sizeof(cmd),
			     NULL, 0, 0);
}

static int mt6739_wifi_set_default_key(struct wiphy *wiphy,
				       struct net_device *ndev, int link_id,
				       u8 key_index, bool unicast,
				       bool multicast)
{
	return 0;
}

static int mt6739_wifi_set_default_mgmt_key(struct wiphy *wiphy,
					    struct net_device *ndev,
					    int link_id, u8 key_index)
{
	return 0;
}

static int mt6739_wifi_get_station(struct wiphy *wiphy, struct net_device *ndev,
				   const u8 *mac, struct station_info *sinfo)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	if (!READ_ONCE(w->connected) || !ether_addr_equal(mac, w->bssid))
		return -ENOENT;

	/* Query firmware link quality & STA stats at most once per 500ms */
	if (time_after(jiffies, w->last_lq_jiffies + msecs_to_jiffies(500))) {
		struct cmd_query_sta_stats req;
		u8 resp[48] = { 0 };
		int ret = wifi_send_cmd(w, CMD_ID_GET_LINK_QUALITY, 0,
					NULL, 0, resp, sizeof(resp), 500);

		if (ret >= 12) {
			s8 rssi = (s8)resp[8];
			u16 speed = le16_to_cpup((const __le16 *)(resp + 10));

			if (rssi < 0 && rssi > -120)
				WRITE_ONCE(w->last_rssi_dbm, rssi);
			if (speed > 0 && speed <= 300)
				w->last_link_speed_500k = speed;
		}
		memset(&req, 0, sizeof(req));
		req.sta_rec_idx = 0;
		ether_addr_copy(req.mac_addr, w->bssid);
		memset(resp, 0, sizeof(resp));
		ret = wifi_send_cmd(w, CMD_ID_QUERY_STA_STATS, 0,
				    &req, sizeof(req), resp, sizeof(resp), 500);
		if (ret >= 8 + 40 && (resp[8 + 4] & 1)) {
			const u8 *ev = resp + 8;
			u16 speed = le16_to_cpup((const __le16 *)(ev + 24));

			if (ev[19] >= 20 && ev[19] <= 220)
				WRITE_ONCE(w->last_rssi_dbm, (s8)(ev[19] / 2 - 110));
			if (speed > 0 && speed <= 300)
				w->last_link_speed_500k = speed;
			w->last_tx_total = le32_to_cpup((const __le32 *)(ev + 28));
			w->last_tx_fail = le32_to_cpup((const __le32 *)(ev + 32));
			w->last_tx_retries = le32_to_cpup((const __le32 *)(ev + 36));
		}
		w->last_lq_jiffies = jiffies;
	}

	sinfo->filled = BIT_ULL(NL80211_STA_INFO_SIGNAL) |
			BIT_ULL(NL80211_STA_INFO_RX_BYTES) |
			BIT_ULL(NL80211_STA_INFO_TX_BYTES) |
			BIT_ULL(NL80211_STA_INFO_RX_PACKETS) |
			BIT_ULL(NL80211_STA_INFO_TX_PACKETS) |
			BIT_ULL(NL80211_STA_INFO_TX_FAILED) |
			BIT_ULL(NL80211_STA_INFO_TX_RETRIES);
	sinfo->signal = READ_ONCE(w->last_rssi_dbm);
	sinfo->rx_bytes = ndev->stats.rx_bytes;
	sinfo->tx_bytes = ndev->stats.tx_bytes;
	sinfo->rx_packets = ndev->stats.rx_packets;
	sinfo->tx_packets = ndev->stats.tx_packets;
	sinfo->tx_failed = w->last_tx_fail;
	sinfo->tx_retries = w->last_tx_retries;

	if (w->last_link_speed_500k) {
		sinfo->filled |= BIT_ULL(NL80211_STA_INFO_TX_BITRATE);
		sinfo->txrate.legacy = w->last_link_speed_500k * 5; /* 100 kbps */
	}
	return 0;
}

static int mt6739_wifi_get_channel(struct wiphy *wiphy,
				   struct wireless_dev *wdev,
				   unsigned int link_id,
				   struct cfg80211_chan_def *chandef)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	struct ieee80211_channel *chan;

	if (!READ_ONCE(w->connected) || !w->channel)
		return -ENODATA;

	chan = ieee80211_get_channel(wiphy,
				     ieee80211_channel_to_frequency(w->channel,
					w->channel > 14 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ));
	if (!chan)
		return -ENODATA;

	cfg80211_chandef_create(chandef, chan, NL80211_CHAN_NO_HT);
	if (w->ht_enabled)
		chandef->width = NL80211_CHAN_WIDTH_20;
	return 0;
}

static int mt6739_wifi_set_power_mgmt(struct wiphy *wiphy,
				      struct net_device *ndev,
				      bool enabled, int timeout)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	w->ps_profile = enabled ? PS_PROFILE_FAST_PS : PS_PROFILE_CAM;
	if (w->fw_ready && READ_ONCE(w->connected))
		wifi_apply_ps_profile(w, w->ps_profile);
	return 0;
}

static int mt6739_wifi_set_cqm_rssi_config(struct wiphy *wiphy,
					   struct net_device *ndev,
					   s32 rssi_thold, u32 rssi_hyst)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	if (!rssi_thold)
		return wifi_set_rssi_monitor(w, false, 0, 0);
	return wifi_set_rssi_monitor(w, true,
				     rssi_thold + (s32)rssi_hyst,
				     rssi_thold - (s32)rssi_hyst);
}

static int mt6739_wifi_sched_scan_start(struct wiphy *wiphy,
					struct net_device *ndev,
					struct cfg80211_sched_scan_request *req)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	int ret;

	ret = wifi_pscn_set_param(w, req);
	if (ret < 0)
		return ret;
	return wifi_pscn_action(w, true);
}

static int mt6739_wifi_sched_scan_stop(struct wiphy *wiphy,
				       struct net_device *ndev, u64 reqid)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	return wifi_pscn_action(w, false);
}

static void mt6739_wifi_update_mgmt_frame_regs(struct wiphy *wiphy,
					       struct wireless_dev *wdev,
					       struct mgmt_frame_regs *upd)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	WRITE_ONCE(w->mgmt_reg_mask, upd->interface_stypes);
}

static int mt6739_wifi_probe_client(struct wiphy *wiphy, struct net_device *dev,
				    const u8 *peer, u64 *cookie)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	u64 c = (u64)atomic64_inc_return(&w->cookie_seq);

	*cookie = c;
	cfg80211_probe_status(dev, peer, c, true, 0, false, GFP_KERNEL);
	return 0;
}

static int mt6739_wifi_mgmt_tx(struct wiphy *wiphy, struct wireless_dev *wdev,
			       struct cfg80211_mgmt_tx_params *params,
			       u64 *cookie)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	u64 c;
	int ret;

	if (!w->fw_ready)
		return -ENETDOWN;
	if (!params->buf || params->len < 24 || params->len > 1500)
		return -EINVAL;

	u8 net_idx = w->ap_active ? 1 : 0;
	u8 sta_idx = 0;

	if (w->ap_active) {
		const struct ieee80211_mgmt *m =
			(const struct ieee80211_mgmt *)params->buf;

		sta_idx = (READ_ONCE(w->ap_client_connected) &&
			   ether_addr_equal(m->da, w->ap_client_mac)) ?
			  1 : 0xff;
	}
	c = (u64)atomic64_inc_return(&w->cookie_seq);
	*cookie = c;
	ret = wifi_tx_mgmt_net(w, params->buf, params->len, net_idx, sta_idx);
	cfg80211_mgmt_tx_status(wdev, c, params->buf, params->len,
				ret == 0, GFP_KERNEL);
	return ret;
}

static int mt6739_wifi_remain_on_channel(struct wiphy *wiphy,
					 struct wireless_dev *wdev,
					 struct ieee80211_channel *chan,
					 unsigned int duration, u64 *cookie)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	u64 c;

	if (!w->fw_ready)
		return -ENETDOWN;
	if (w->roc_active)
		return -EBUSY;

	c = (u64)atomic64_inc_return(&w->cookie_seq);
	*cookie = c;
	w->roc_active = true;
	w->roc_cookie = c;
	w->roc_chan = chan;

	wifi_ch_privilege(w, true, chan->hw_value, w->mac_addr);
	cfg80211_ready_on_channel(wdev, c, chan, duration, GFP_KERNEL);
	schedule_delayed_work(&w->roc_work, msecs_to_jiffies(duration));
	return 0;
}

static int mt6739_wifi_cancel_remain_on_channel(struct wiphy *wiphy,
						struct wireless_dev *wdev,
						u64 cookie)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	struct ieee80211_channel *chan;

	if (!w->roc_active || w->roc_cookie != cookie)
		return -ENOENT;

	cancel_delayed_work_sync(&w->roc_work);
	chan = w->roc_chan;
	w->roc_active = false;
	w->roc_chan = NULL;
	if (chan && w->fw_ready)
		wifi_ch_privilege(w, false, chan->hw_value, w->mac_addr);
	if (chan)
		cfg80211_remain_on_channel_expired(wdev, cookie, chan,
						   GFP_KERNEL);
	return 0;
}

static int mt6739_wifi_set_pmksa(struct wiphy *wiphy, struct net_device *ndev,
				 struct cfg80211_pmksa *pmksa)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	int i, free_idx = -1;

	if (!pmksa->bssid || !pmksa->pmkid)
		return -EINVAL;
	for (i = 0; i < MT6739_MAX_PMKSA; i++) {
		if (w->pmksa[i].valid &&
		    ether_addr_equal(w->pmksa[i].bssid, pmksa->bssid)) {
			memcpy(w->pmksa[i].pmkid, pmksa->pmkid, WLAN_PMKID_LEN);
			return 0;
		}
		if (!w->pmksa[i].valid && free_idx < 0)
			free_idx = i;
	}
	if (free_idx < 0)
		free_idx = 0;
	w->pmksa[free_idx].valid = true;
	ether_addr_copy(w->pmksa[free_idx].bssid, pmksa->bssid);
	memcpy(w->pmksa[free_idx].pmkid, pmksa->pmkid, WLAN_PMKID_LEN);
	return 0;
}

static int mt6739_wifi_del_pmksa(struct wiphy *wiphy, struct net_device *ndev,
				 struct cfg80211_pmksa *pmksa)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	int i;

	if (!pmksa->bssid)
		return -EINVAL;
	for (i = 0; i < MT6739_MAX_PMKSA; i++) {
		if (w->pmksa[i].valid &&
		    ether_addr_equal(w->pmksa[i].bssid, pmksa->bssid)) {
			memset(&w->pmksa[i], 0, sizeof(w->pmksa[i]));
			return 0;
		}
	}
	return -ENOENT;
}

static int mt6739_wifi_flush_pmksa(struct wiphy *wiphy, struct net_device *ndev)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	memset(w->pmksa, 0, sizeof(w->pmksa));
	return 0;
}

static int mt6739_wifi_change_iface(struct wiphy *wiphy,
				    struct net_device *ndev,
				    enum nl80211_iftype type,
				    struct vif_params *params)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	if (type != NL80211_IFTYPE_STATION && type != NL80211_IFTYPE_AP)
		return -EOPNOTSUPP;
	if (w->ap_active && type != NL80211_IFTYPE_AP)
		wifi_stop_softap(w);
	ndev->ieee80211_ptr->iftype = type;
	return 0;
}

static int wifi_build_beacon_ies(const struct cfg80211_beacon_data *bcn,
				 u16 *cap_out, u8 *out, u16 max_len)
{
	u16 head_ie_len = 0, tail_len = 0, total;

	if (!bcn->head || bcn->head_len < 36)
		return 0;
	*cap_out = le16_to_cpup((const __le16 *)(bcn->head + 34));
	head_ie_len = bcn->head_len - 36;
	tail_len = bcn->tail ? bcn->tail_len : 0;
	total = min_t(u16, head_ie_len + tail_len, max_len);
	if (head_ie_len && total) {
		u16 n = min(head_ie_len, total);

		memcpy(out, bcn->head + 36, n);
		if (tail_len && n < total)
			memcpy(out + n, bcn->tail, total - n);
	}
	return total;
}

static int mt6739_wifi_start_ap(struct wiphy *wiphy, struct net_device *ndev,
				struct cfg80211_ap_settings *settings)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	u8 ch = settings->chandef.chan ? settings->chandef.chan->hw_value : 1;
	u16 cap = 0x0401;
	u8 *ies;
	int ie_len, ret;
	bool encrypted = settings->privacy ||
			 settings->crypto.n_ciphers_pairwise > 0 ||
			 settings->crypto.cipher_group != 0;

	ies = kmalloc(600, GFP_KERNEL);
	if (!ies)
		return -ENOMEM;
	ie_len = wifi_build_beacon_ies(&settings->beacon, &cap, ies, 600);
	ret = wifi_start_softap(w, ch, settings->ssid, settings->ssid_len,
				settings->beacon_interval,
				settings->dtim_period, cap, ies, ie_len,
				encrypted);
	kfree(ies);
	return ret;
}

static int mt6739_wifi_change_beacon(struct wiphy *wiphy,
				     struct net_device *ndev,
				     struct cfg80211_ap_update *info)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	u16 cap = 0x0401;
	u8 *ies;
	int ie_len, ret;

	ies = kmalloc(600, GFP_KERNEL);
	if (!ies)
		return -ENOMEM;
	ie_len = wifi_build_beacon_ies(&info->beacon, &cap, ies, 600);
	if (ie_len <= 0) {
		kfree(ies);
		return -EINVAL;
	}
	ret = wifi_update_beacon(w, 1, cap, ies, ie_len);
	kfree(ies);
	return ret;
}

static int mt6739_wifi_add_station(struct wiphy *wiphy, struct net_device *ndev,
				   const u8 *mac, struct station_parameters *params)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	if (!w->ap_active || !mac)
		return 0;
	ether_addr_copy(w->ap_client_mac, mac);
	w->ap_client_aid = params->aid ? params->aid : 1;
	w->ap_client_state = 3;
	WRITE_ONCE(w->ap_client_connected, true);
	netif_carrier_on(ndev);
	schedule_work(&w->ap_sta_work);
	flush_work(&w->ap_sta_work);
	return 0;
}

static int mt6739_wifi_change_station(struct wiphy *wiphy,
				      struct net_device *ndev, const u8 *mac,
				      struct station_parameters *params)
{
	return 0;
}

static int mt6739_wifi_del_station(struct wiphy *wiphy, struct net_device *ndev,
				   struct station_del_parameters *params)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	if (w->ap_active) {
		WRITE_ONCE(w->ap_client_connected, false);
		netif_carrier_off(ndev);
	}
	return 0;
}

static int mt6739_wifi_stop_ap(struct wiphy *wiphy, struct net_device *ndev,
			       unsigned int link_id)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);

	return wifi_stop_softap(w);
}

#ifdef CONFIG_PM
struct cmd_set_ip_addr {
	u8 net_type_idx;
	u8 addr_count;
	u8 reserved[2];
	__be32 ip_addr;
} __packed;

static int mt6739_wifi_set_ip_addr(struct mt6739_wifi *w, bool enable)
{
	struct cmd_set_ip_addr cmd = { .net_type_idx = 0 };
	struct in_device *in_dev;
	const struct in_ifaddr *ifa;
	u16 len;

	if (enable && w->ndev) {
		rcu_read_lock();
		in_dev = __in_dev_get_rcu(w->ndev);
		if (in_dev) {
			in_dev_for_each_ifa_rcu(ifa, in_dev) {
				if (ifa->ifa_local) {
					cmd.addr_count = 1;
					cmd.ip_addr = ifa->ifa_local;
					break;
				}
			}
		}
		rcu_read_unlock();
	}

	len = cmd.addr_count ? sizeof(cmd) : 4;
	return wifi_send_cmd(w, CMD_ID_SET_IP_ADDRESS, 1, &cmd, len,
			     NULL, 0, 1000);
}

const struct wiphy_wowlan_support mt6739_wifi_wowlan = {
	.flags = WIPHY_WOWLAN_DISCONNECT | WIPHY_WOWLAN_ANY,
};

static int mt6739_wifi_cfg_suspend(struct wiphy *wiphy,
				   struct cfg80211_wowlan *wow)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	__le32 filter = cpu_to_le32(RX_FILTER_DIRECTED);
	u8 suspend_flag = 1;
	int ret;

	if (!w->fw_ready || !wow)
		return 0;

	/* Ensure 802.11 power save is active while AP sleeps */
	if (READ_ONCE(w->connected) && w->ps_profile == PS_PROFILE_CAM) {
		wifi_apply_ps_profile(w, PS_PROFILE_FAST_PS);
		w->ps_forced = true;
	}

	/* Offload IPv4 ARP replies to firmware and drop broadcast/multicast */
	ret = mt6739_wifi_set_ip_addr(w, true);
	if (ret)
		dev_warn(w->dev, "SET_IP_ADDRESS(set) failed: %d\n", ret);

	ret = wifi_send_cmd(w, CMD_ID_SET_RX_FILTER, 1,
			    &filter, sizeof(filter), NULL, 0, 1000);
	if (ret)
		dev_warn(w->dev, "SET_RX_FILTER(directed) failed: %d\n", ret);

	ret = wifi_send_cmd(w, CMD_ID_SET_SYSTEM_SUSPEND, 1,
			    &suspend_flag, sizeof(suspend_flag), NULL, 0, 1000);
	if (ret)
		dev_warn(w->dev, "SET_SYSTEM_SUSPEND(1) failed: %d\n", ret);

	/*
	 * Quiesce TX/IRQ and hand HIF ownership to CONSYS firmware (FW_OWN)
	 * so CONSYS can enter low-power sleep between DTIM beacons while
	 * still asserting CONN2AP on directed wakeup packets.
	 */
	if (w->irq_enabled) {
		if (w->ndev)
			netif_device_detach(w->ndev);
		flush_work(&w->tx_work);
		disable_irq(w->irq);
		flush_work(&w->rx_work);
		WRITE_ONCE(w->fw_owned, true);
		wifi_fw_own(w);
	}

	w->wowlan_enabled = true;
	if (w->irq > 0 && !enable_irq_wake(w->irq))
		w->irq_wake_enabled = true;

	return 0;
}

static int mt6739_wifi_cfg_resume(struct wiphy *wiphy)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)wiphy_priv(wiphy);
	__le32 filter;
	u8 suspend_flag = 0;
	int ret;

	if (w->irq_wake_enabled) {
		disable_irq_wake(w->irq);
		w->irq_wake_enabled = false;
	}

	if (w->fw_owned) {
		ret = wifi_drv_own(w);
		if (ret)
			dev_warn(w->dev, "resume DRV_OWN failed: %d\n", ret);
		w->fw_owned = false;
		if (w->irq_enabled) {
			writel(WHLPCR_INT_EN_SET, w->base + HIF_WHLPCR);
			enable_irq(w->irq);
		}
		if (w->ndev)
			netif_device_attach(w->ndev);
	}

	if (!w->wowlan_enabled)
		return 0;

	w->wowlan_enabled = false;
	if (!w->fw_ready)
		return 0;

	ret = wifi_send_cmd(w, CMD_ID_SET_SYSTEM_SUSPEND, 1,
			    &suspend_flag, sizeof(suspend_flag), NULL, 0, 1000);
	if (ret)
		dev_warn(w->dev, "SET_SYSTEM_SUSPEND(0) failed: %d\n", ret);

	filter = cpu_to_le32(READ_ONCE(w->rx_filter));
	ret = wifi_send_cmd(w, CMD_ID_SET_RX_FILTER, 1,
			    &filter, sizeof(filter), NULL, 0, 1000);
	if (ret)
		dev_warn(w->dev, "SET_RX_FILTER(restore) failed: %d\n", ret);

	ret = mt6739_wifi_set_ip_addr(w, false);
	if (ret)
		dev_warn(w->dev, "SET_IP_ADDRESS(clear) failed: %d\n", ret);

	if (w->ps_forced) {
		w->ps_forced = false;
		if (READ_ONCE(w->connected))
			wifi_apply_ps_profile(w, w->ps_profile);
	}

	return 0;
}
#endif

const struct cfg80211_ops mt6739_cfg80211_ops = {
	.scan = mt6739_wifi_scan,
	.abort_scan = mt6739_wifi_abort_scan,
	.connect = mt6739_wifi_connect,
	.disconnect = mt6739_wifi_disconnect,
	.add_key = mt6739_wifi_add_key,
	.del_key = mt6739_wifi_del_key,
	.set_default_key = mt6739_wifi_set_default_key,
	.set_default_mgmt_key = mt6739_wifi_set_default_mgmt_key,
	.get_station = mt6739_wifi_get_station,
	.get_channel = mt6739_wifi_get_channel,
	.set_power_mgmt = mt6739_wifi_set_power_mgmt,
	.set_cqm_rssi_config = mt6739_wifi_set_cqm_rssi_config,
	.sched_scan_start = mt6739_wifi_sched_scan_start,
	.sched_scan_stop = mt6739_wifi_sched_scan_stop,
	.update_mgmt_frame_registrations = mt6739_wifi_update_mgmt_frame_regs,
	.mgmt_tx = mt6739_wifi_mgmt_tx,
	.remain_on_channel = mt6739_wifi_remain_on_channel,
	.cancel_remain_on_channel = mt6739_wifi_cancel_remain_on_channel,
	.set_pmksa = mt6739_wifi_set_pmksa,
	.del_pmksa = mt6739_wifi_del_pmksa,
	.flush_pmksa = mt6739_wifi_flush_pmksa,
	.change_virtual_intf = mt6739_wifi_change_iface,
	.start_ap = mt6739_wifi_start_ap,
	.change_beacon = mt6739_wifi_change_beacon,
	.stop_ap = mt6739_wifi_stop_ap,
	.add_station = mt6739_wifi_add_station,
	.change_station = mt6739_wifi_change_station,
	.del_station = mt6739_wifi_del_station,
	.probe_client = mt6739_wifi_probe_client,
#ifdef CONFIG_PM
	.suspend = mt6739_wifi_cfg_suspend,
	.resume = mt6739_wifi_cfg_resume,
#endif
};


static const struct ieee80211_txrx_stypes
mt6739_mgmt_stypes[NUM_NL80211_IFTYPES] = {
	[NL80211_IFTYPE_STATION] = {
		.tx = BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_RESP >> 4) |
		      BIT(IEEE80211_STYPE_AUTH >> 4),
		.rx = BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4) |
		      BIT(IEEE80211_STYPE_AUTH >> 4),
	},
	[NL80211_IFTYPE_AP] = {
		.tx = BIT(IEEE80211_STYPE_AUTH >> 4) |
		      BIT(IEEE80211_STYPE_ASSOC_RESP >> 4) |
		      BIT(IEEE80211_STYPE_REASSOC_RESP >> 4) |
		      BIT(IEEE80211_STYPE_DEAUTH >> 4) |
		      BIT(IEEE80211_STYPE_DISASSOC >> 4) |
		      BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_RESP >> 4),
		.rx = BIT(IEEE80211_STYPE_AUTH >> 4) |
		      BIT(IEEE80211_STYPE_ASSOC_REQ >> 4) |
		      BIT(IEEE80211_STYPE_REASSOC_REQ >> 4) |
		      BIT(IEEE80211_STYPE_DEAUTH >> 4) |
		      BIT(IEEE80211_STYPE_DISASSOC >> 4) |
		      BIT(IEEE80211_STYPE_ACTION >> 4) |
		      BIT(IEEE80211_STYPE_PROBE_REQ >> 4),
	},
};

int wifi_register_cfg80211(struct mt6739_wifi *w)
{
	struct wiphy *wiphy;
	struct net_device *ndev;
	int ret;

	if (w->wiphy)
		return 0;

	wiphy = wiphy_new(&mt6739_cfg80211_ops, sizeof(struct mt6739_wifi *));
	if (!wiphy)
		return -ENOMEM;
	*(struct mt6739_wifi **)wiphy_priv(wiphy) = w;
	set_wiphy_dev(wiphy, w->dev);
	wiphy->interface_modes = BIT(NL80211_IFTYPE_STATION) |
				 BIT(NL80211_IFTYPE_AP);
	wiphy->bands[NL80211_BAND_2GHZ] = &mt6739_band_2ghz;
	if (w->enable_5ghz)
		wiphy->bands[NL80211_BAND_5GHZ] = &mt6739_band_5ghz;
	wiphy->cipher_suites = mt6739_cipher_suites;
	wiphy->n_cipher_suites = mt6739_num_cipher_suites;
	wiphy->max_scan_ssids = 1;
	wiphy->max_scan_ie_len = 256;
	wiphy->max_sched_scan_reqs = 1;
	wiphy->max_sched_scan_ssids = MT6739_MAX_SCHED_SSIDS;
	wiphy->max_match_sets = MT6739_MAX_SCHED_SSIDS;
	wiphy->max_remain_on_channel_duration = 5000;
	wiphy->mgmt_stypes = mt6739_mgmt_stypes;
	wiphy->signal_type = CFG80211_SIGNAL_TYPE_MBM;
	wiphy->flags |= WIPHY_FLAG_PS_ON_BY_DEFAULT |
			WIPHY_FLAG_REPORTS_OBSS;
	wiphy->features |= NL80211_FEATURE_SK_TX_STATUS;
#ifdef CONFIG_PM
	wiphy->wowlan = &mt6739_wifi_wowlan;
#endif
	ether_addr_copy(wiphy->perm_addr, w->mac_addr);

	ret = wiphy_register(wiphy);
	if (ret) {
		wiphy_free(wiphy);
		return ret;
	}

	ndev = alloc_netdev(sizeof(struct mt6739_wifi *), "wlan%d",
			    NET_NAME_ENUM, ether_setup);
	if (!ndev) {
		wiphy_unregister(wiphy);
		wiphy_free(wiphy);
		return -ENOMEM;
	}
	*(struct mt6739_wifi **)netdev_priv(ndev) = w;
	ndev->netdev_ops = &mt6739_netdev_ops;
	ndev->features |= NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM;
	ndev->hw_features |= NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM;
	SET_NETDEV_DEV(ndev, w->dev);
	eth_hw_addr_set(ndev, w->mac_addr);

	w->wdev.wiphy = wiphy;
	w->wdev.iftype = NL80211_IFTYPE_STATION;
	w->wdev.netdev = ndev;
	ndev->ieee80211_ptr = &w->wdev;

	ret = register_netdev(ndev);
	if (ret) {
		free_netdev(ndev);
		wiphy_unregister(wiphy);
		wiphy_free(wiphy);
		return ret;
	}
	netif_carrier_off(ndev);

	w->wiphy = wiphy;
	w->ndev = ndev;
	dev_info(w->dev, "registered cfg80211 interface %s (%pM)\n",
		 ndev->name, w->mac_addr);
	return 0;
}

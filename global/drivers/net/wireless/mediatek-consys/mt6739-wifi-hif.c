// SPDX-License-Identifier: GPL-2.0-only
/* MT6739 Gen2 AHB Wi-Fi: HIF PIO transport, firmware download, TX/RX. */

#include "mt6739-wifi.h"

int wifi_drv_own(struct mt6739_wifi *w)
{
	int i;

	writel(WHLPCR_INT_EN_CLR, w->base + HIF_WHLPCR);
	writel(WHLPCR_FW_OWN_REQ_CLR, w->base + HIF_WHLPCR);
	for (i = 0; i < 200; i++) {
		if (readl(w->base + HIF_WHLPCR) & WHLPCR_FW_OWN_REQ_SET)
			return 0;
		usleep_range(500, 1000);
	}
	dev_err(w->dev, "DRV_OWN timeout (WHLPCR=%#x WCIR=%#x)\n",
		readl(w->base + HIF_WHLPCR), readl(w->base + HIF_WCIR));
	return -ETIMEDOUT;
}

void wifi_fw_own(struct mt6739_wifi *w)
{
	writel(WHLPCR_FW_OWN_REQ_SET, w->base + HIF_WHLPCR);
}

static int wifi_dma_xfer(struct mt6739_wifi *w, u32 port,
			 dma_addr_t mem_dma, u32 aligned, bool tx)
{
	u32 port_phys = (u32)w->hif_phys + port;
	u32 con = readl(w->dma_base + APDMA_CON);
	u32 override = tx ? mt6739_wifi_dma_con_tx : mt6739_wifi_dma_con_rx;
	int i;

	if (override) {
		con = override;
	} else {
		/* Match vendor HifPdmaOps (0x626c8): bits 17:16 = 3, bit 0 = dir */
		con = (con & 0x7ffcfffcu) | (3u << 16) | (tx ? 0u : 1u);
	}

	writel(readl(w->dma_base + APDMA_INT_FLAG) & ~1u,
	       w->dma_base + APDMA_INT_FLAG);
	writel(con, w->dma_base + APDMA_CON);
	wmb();
	writel(tx ? (u32)mem_dma : port_phys, w->dma_base + APDMA_SRC);
	writel(0, w->dma_base + APDMA_SRC2);
	writel(tx ? port_phys : (u32)mem_dma, w->dma_base + APDMA_DST);
	writel(0, w->dma_base + APDMA_DST2);
	writel(aligned & 0xfffffu, w->dma_base + APDMA_LEN);
	wmb();
	writel(readl(w->dma_base + APDMA_INT_EN) | 1u,
	       w->dma_base + APDMA_INT_EN);
	writel(readl(w->dma_base + APDMA_EN) | 1u,
	       w->dma_base + APDMA_EN);

	for (i = 0; i < 4000; i++) {
		if (!(readl(w->dma_base + APDMA_EN) & 1u)) {
			rmb();
			writel(readl(w->dma_base + APDMA_INT_FLAG) & ~1u,
			       w->dma_base + APDMA_INT_FLAG);
			writel(readl(w->dma_base + APDMA_INT_EN) & ~1u,
			       w->dma_base + APDMA_INT_EN);
			return 0;
		}
		if (i < 100)
			cpu_relax();
		else
			udelay(2);
	}

	w->dma_timeouts++;
	writel(readl(w->dma_base + APDMA_INT_EN) & ~1u,
	       w->dma_base + APDMA_INT_EN);
	writel(0, w->dma_base + APDMA_EN);
	writel(1, w->dma_base + APDMA_STOP);
	udelay(5);
	writel(1, w->dma_base + APDMA_RST);
	udelay(5);
	writel(0, w->dma_base + APDMA_RST);
	writel(0, w->dma_base + APDMA_STOP);
	return -ETIMEDOUT;
}

static void wifi_pio_write(struct mt6739_wifi *w, u32 port,
			   const void *buf, u32 len)
{
	const u32 *p = buf;
	u32 aligned = ALIGN(len, 4);
	u32 port_id = (port == HIF_WTDR1) ? 1 : 0;
	u32 words = aligned / 4;
	u32 i;

	mutex_lock(&w->hif_lock);
	writel(0x01000000u | (port_id << 20) | aligned, w->base + HIF_WDMACR);
	if (mt6739_wifi_use_dma && w->dma_base && w->dma_buf &&
	    aligned >= MT6739_DMA_MIN_BYTES && aligned <= MT6739_DMA_BUF_SIZE) {
		memcpy(w->dma_buf, buf, aligned);
		if (wifi_dma_xfer(w, port, w->dma_addr, aligned, true) == 0) {
			w->dma_tx_bytes += aligned;
			mutex_unlock(&w->hif_lock);
			return;
		}
	}
	for (i = 0; i < words; i++)
		writel(p[i], w->base + port);
	w->pio_tx_bytes += aligned;
	mutex_unlock(&w->hif_lock);
}

static int wifi_pio_read_port(struct mt6739_wifi *w, u32 port, u32 rlen,
			      void *buf, u32 max_len)
{
	u32 *p = buf;
	u32 aligned = ALIGN(rlen, 4);
	u32 port_id = (port == HIF_WRDR1) ? 3u : 2u;
	u32 words = aligned / 4;
	u32 i;

	mutex_lock(&w->hif_lock);
	writel(0x01000000u | (port_id << 20) | aligned, w->base + HIF_WDMACR);
	if (mt6739_wifi_use_dma && w->dma_base && w->dma_buf &&
	    aligned >= MT6739_DMA_MIN_BYTES && aligned <= MT6739_DMA_BUF_SIZE) {
		if (wifi_dma_xfer(w, port, w->dma_addr, aligned, false) == 0) {
			u32 copy = min_t(u32, aligned, max_len);

			memcpy(buf, w->dma_buf, copy);
			w->dma_rx_bytes += aligned;
			mutex_unlock(&w->hif_lock);
			return rlen;
		}
	}
	for (i = 0; i < words; i++) {
		u32 v = readl(w->base + port);

		if (i * 4 < max_len)
			p[i] = v;
	}
	w->pio_rx_bytes += aligned;
	mutex_unlock(&w->hif_lock);
	return rlen;
}

static int wifi_pio_read_rx0_poll(struct mt6739_wifi *w, void *buf, u32 max_len,
				  int timeout_ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);
	u32 rlen = 0;

	while (time_before(jiffies, deadline)) {
		rlen = readl(w->base + HIF_WRPLR) & 0xffff;
		if (rlen)
			break;
		usleep_range(50, 150);
	}
	if (!rlen)
		return -ETIMEDOUT;
	return wifi_pio_read_port(w, HIF_WRDR0, rlen, buf, max_len);
}

static void wifi_release_tx_credits(struct mt6739_wifi *w)
{
	unsigned long flags;
	u32 wtsr0, wtsr1, tc1_rel, tc4_rel;

	spin_lock_irqsave(&w->credit_lock, flags);
	wtsr0 = readl(w->base + HIF_WTSR0);
	wtsr1 = readl(w->base + HIF_WTSR1);
	tc1_rel = (wtsr0 >> 8) & 0xff;
	tc4_rel = wtsr1 & 0xff;
	if (tc1_rel)
		w->tc1_credits = min_t(int, w->tc1_credits + tc1_rel,
				       MT6739_TC1_MAX_CREDITS);
	if (tc4_rel)
		w->tc4_credits = min_t(int, w->tc4_credits + tc4_rel,
				       MT6739_TC4_MAX_CREDITS);
	spin_unlock_irqrestore(&w->credit_lock, flags);

	if (tc1_rel || tc4_rel)
		wake_up_all(&w->tx_credit_wq);
}

static int wifi_consume_credit(struct mt6739_wifi *w, bool is_tc4)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(is_tc4 ? 500 : 200);
	unsigned long flags;
	int *cred = is_tc4 ? &w->tc4_credits : &w->tc1_credits;

	for (;;) {
		spin_lock_irqsave(&w->credit_lock, flags);
		if (*cred > 0) {
			(*cred)--;
			spin_unlock_irqrestore(&w->credit_lock, flags);
			return 0;
		}
		spin_unlock_irqrestore(&w->credit_lock, flags);

		if (!is_tc4 && !READ_ONCE(w->connected))
			return -ENOTCONN;

		/* Poll WTSR0/1 in case an IRQ was coalesced or missed. */
		wifi_release_tx_credits(w);
		if (READ_ONCE(*cred) > 0)
			continue;

		if (time_after_eq(jiffies, deadline))
			return -EAGAIN;

		wait_event_timeout(w->tx_credit_wq,
				   READ_ONCE(*cred) > 0 ||
				   (!is_tc4 && !READ_ONCE(w->connected)),
				   msecs_to_jiffies(5));
	}
}

int wifi_send_cmd(struct mt6739_wifi *w, u8 cid, u8 set_query,
			 const void *payload, u16 payload_len,
			 void *resp, int resp_max, int timeout_ms)
{
	u32 total = ALIGN(8 + payload_len, 4);
	u8 *pkt;
	u8 seq;
	int ret = 0;

	pkt = kzalloc(total + 4, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	mutex_lock(&w->cmd_lock);
	ret = wifi_consume_credit(w, true);
	if (ret) {
		mutex_unlock(&w->cmd_lock);
		kfree(pkt);
		return ret;
	}
	seq = wifi_next_seq(w);
	*(__le16 *)(pkt + 0) = cpu_to_le16(total);
	pkt[2] = 0x00;
	pkt[3] = WIFI_CMD_PQ_ID_TC4;
	pkt[4] = cid;
	pkt[5] = set_query;
	pkt[6] = seq;
	pkt[7] = 0x00;
	if (payload && payload_len)
		memcpy(pkt + 8, payload, payload_len);

	if (resp && resp_max > 0) {
		reinit_completion(&w->cmd_done);
		w->cmd_wait_seq = seq;
		w->cmd_rx_len = 0;
		WRITE_ONCE(w->cmd_waiting, true);
	}

	wifi_pio_write(w, HIF_WTDR1, pkt, total);

	if (resp && resp_max > 0) {
		if (!wait_for_completion_timeout(&w->cmd_done,
						 msecs_to_jiffies(timeout_ms))) {
			WRITE_ONCE(w->cmd_waiting, false);
			ret = -ETIMEDOUT;
		} else {
			int copy = min(w->cmd_rx_len, resp_max);

			memcpy(resp, w->cmd_rx, copy);
			ret = w->cmd_rx_len;
		}
	} else {
		/* Brief pacing for fire-and-forget TC4 commands */
		usleep_range(2000, 4000);
	}

	mutex_unlock(&w->cmd_lock);
	kfree(pkt);
	return ret;
}

/* Transmit raw 802.11 management frame over TC4 (HIF_WTDR1) */
int wifi_tx_mgmt_net(struct mt6739_wifi *w, const void *frame, u16 flen,
		     u8 net_type, u8 sta_rec_idx)
{
	u32 total = ALIGN(16 + flen, 4);
	u8 *pkt;

	pkt = kzalloc(total + 4, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	if (wifi_consume_credit(w, true)) {
		kfree(pkt);
		return -EBUSY;
	}

	/* 16-byte HIF_TX_HEADER_T for 802.11 MGMT (matches nicTxCmd + authSendAuthFrame) */
	*(__le16 *)(pkt + 0) = cpu_to_le16(16 + flen);
	pkt[2] = (24 + 16) >> 1;	/* 20: (hdr_len + 16) / 2 */
	pkt[3] = (3 << 6) | (4 << 2);	/* 0xd0: MGMT(3)<<6 | TC4<<2 */
	pkt[4] = 24;			/* 802.11 MAC header len */
	pkt[5] = 0x80 | ((net_type & 0x3) << 4); /* fgIs802_11=1, net */
	pkt[10] = sta_rec_idx;		/* ucStaRecIndex */
	pkt[11] = 0x00;
	pkt[12] = wifi_next_seq(w);
	pkt[13] = 0x05;			/* bit0=TX_DONE req | bit2=mgmt */
	memcpy(pkt + 16, frame, flen);

	wifi_pio_write(w, HIF_WTDR1, pkt, total);
	kfree(pkt);
	return 0;
}

int wifi_tx_mgmt(struct mt6739_wifi *w, const void *frame, u16 flen)
{
	return wifi_tx_mgmt_net(w, frame, flen, 0, 0);
}

/* Transmit 802.3 Ethernet data frame over TC1 BE (HIF_WTDR0) */
void wifi_tx_work_fn(struct work_struct *work)
{
	struct mt6739_wifi *w = container_of(work, struct mt6739_wifi, tx_work);
	struct sk_buff *skb;
	u8 *pkt;

	pkt = kmalloc(MT6739_TX_BUF_SIZE, GFP_KERNEL);
	if (!pkt)
		return;

	while ((skb = skb_dequeue(&w->tx_q)) != NULL) {
		u16 flen = skb->len;
		u32 total = ALIGN(16 + flen, 4);
		bool is_1x = (skb->protocol == htons(ETH_P_PAE));

		bool link_up = READ_ONCE(w->connected) ||
			       READ_ONCE(w->ap_client_connected);
		bool is_ap = READ_ONCE(w->ap_active);

		if (total > MT6739_TX_BUF_SIZE - 4 || !link_up) {
			w->ndev->stats.tx_dropped++;
			dev_kfree_skb(skb);
			continue;
		}

		if (wifi_consume_credit(w, false)) {
			if (!READ_ONCE(w->connected) &&
			    !READ_ONCE(w->ap_client_connected)) {
				w->ndev->stats.tx_dropped++;
				dev_kfree_skb(skb);
				continue;
			}
			skb_queue_head(&w->tx_q, skb);
			netif_stop_queue(w->ndev);
			schedule_work(&w->tx_work);
			break;
		}

		memset(pkt, 0, 16);
		*(__le16 *)(pkt + 0) = cpu_to_le16(16 + flen);
		pkt[2] = 0x0e;			/* Ethernet header offset (14) */
		pkt[3] = (1 << 2) |
			 (skb->ip_summed == CHECKSUM_PARTIAL ? 0x03 : 0x00);
		pkt[4] = 14;			/* Ethernet header len */
		pkt[5] = (is_1x ? 0x40 : 0x00) | (is_ap ? 0x10 : 0x00);
		pkt[10] = is_ap ?
			  ((flen >= ETH_ALEN && is_multicast_ether_addr(skb->data)) ?
			   0xff : 1) : 0;	/* ucStaRecIndex: 0=AP, 1=SoftAP client, 0xff=bcast */
		pkt[11] = is_1x ? 0x20 : 0x00;	/* fgIs1x = bit 5 */

		/* Handle both linear and non-linear/paged SKBs safely */
		if (skb_copy_bits(skb, 0, pkt + 16, flen)) {
			w->ndev->stats.tx_dropped++;
			dev_kfree_skb(skb);
			continue;
		}
		if (total > 16 + flen)
			memset(pkt + 16 + flen, 0, total - (16 + flen));

		wifi_pio_write(w, HIF_WTDR0, pkt, total);
		w->ndev->stats.tx_packets++;
		w->ndev->stats.tx_bytes += flen;
		dev_kfree_skb(skb);

		if (netif_queue_stopped(w->ndev) &&
		    skb_queue_len(&w->tx_q) <= MT6739_TX_Q_LOW_WATER)
			netif_wake_queue(w->ndev);
	}

	if (netif_queue_stopped(w->ndev) &&
	    skb_queue_len(&w->tx_q) <= MT6739_TX_Q_LOW_WATER)
		netif_wake_queue(w->ndev);

	kfree(pkt);
}

void wifi_finish_scan(struct mt6739_wifi *w, bool aborted)
{
	struct cfg80211_scan_request *req;
	struct cfg80211_scan_info info = { .aborted = aborted };

	cancel_delayed_work(&w->scan_timeout_work);
	req = xchg(&w->scan_req, NULL);
	if (req) {
		dev_dbg(w->dev, "Wi-Fi scan complete (aborted=%d, bss_found=%u)\n",
			aborted, w->bss_found);
		cfg80211_scan_done(req, &info);
	}
}

void wifi_scan_timeout_fn(struct work_struct *work)
{
	struct mt6739_wifi *w = container_of(work, struct mt6739_wifi,
					     scan_timeout_work.work);
	wifi_finish_scan(w, false);
}

void wifi_roc_timeout_fn(struct work_struct *work)
{
	struct mt6739_wifi *w = container_of(work, struct mt6739_wifi,
					     roc_work.work);
	struct ieee80211_channel *chan = w->roc_chan;
	u64 cookie = w->roc_cookie;

	if (!w->roc_active)
		return;
	w->roc_active = false;
	w->roc_chan = NULL;
	if (chan && w->fw_ready)
		wifi_ch_privilege(w, false, chan->hw_value, w->mac_addr);
	if (chan && w->wiphy)
		cfg80211_remain_on_channel_expired(&w->wdev, cookie, chan,
						   GFP_KERNEL);
}

void wifi_update_bss_info(struct mt6739_wifi *w, bool active,
				 bool connected, bool encrypted);

void wifi_bcn_timeout_fn(struct work_struct *work)
{
	struct mt6739_wifi *w = container_of(work, struct mt6739_wifi,
					     bcn_timeout_work);

	if (!READ_ONCE(w->connected))
		return;

	dev_warn(w->dev, "beacon timeout from %pM, disconnecting\n", w->bssid);
	WRITE_ONCE(w->connected, false);
	wake_up_all(&w->tx_credit_wq);
	wifi_update_bss_info(w, false, false, false);
	netif_carrier_off(w->ndev);
	cfg80211_disconnected(w->ndev, WLAN_REASON_DISASSOC_DUE_TO_INACTIVITY,
			      NULL, 0, false, GFP_KERNEL);
}

void wifi_rx_mode_work_fn(struct work_struct *work)
{
	struct mt6739_wifi *w = container_of(work, struct mt6739_wifi,
					     rx_mode_work);
	struct cmd_set_mcast_list mc;
	unsigned long flags;
	bool send_mc;
	__le32 filter;

	if (!w->fw_ready)
		return;

	filter = cpu_to_le32(READ_ONCE(w->rx_filter));
	wifi_send_cmd(w, CMD_ID_SET_RX_FILTER, 1, &filter, sizeof(filter),
		      NULL, 0, 0);

	memset(&mc, 0, sizeof(mc));
	spin_lock_irqsave(&w->mcast_lock, flags);
	send_mc = w->mcast_dirty;
	if (send_mc) {
		u32 n = min_t(u32, w->mcast_count, MT6739_MAX_MCAST_ADDRS);

		mc.num_addr = cpu_to_le32(n);
		mc.net_type_idx = 0;
		if (n)
			memcpy(mc.addrs, w->mcast_addrs, n * ETH_ALEN);
		w->mcast_dirty = false;
	}
	spin_unlock_irqrestore(&w->mcast_lock, flags);

	if (send_mc)
		wifi_send_cmd(w, CMD_ID_SET_MCAST_LIST, 1, &mc, sizeof(mc),
			      NULL, 0, 0);
}

static void wifi_handle_mgmt(struct mt6739_wifi *w, const u8 *pkt, int len)
{
	const struct ieee80211_mgmt *mgmt;
	int mgmt_len;
	u16 fc, stype;
	u8 ch = 0;
	s32 signal = -6000;
	struct ieee80211_channel *chan;
	struct cfg80211_bss *bss;

	if (len < 12 + 24)
		return;
	mgmt = (const struct ieee80211_mgmt *)(pkt + 12);
	mgmt_len = len - 12;
	fc = le16_to_cpu(mgmt->frame_control);
	stype = fc & IEEE80211_FCTL_STYPE;

	/* Track live RSSI from connected AP beacons/mgmt */
	if (READ_ONCE(w->connected) && ether_addr_equal(mgmt->bssid, w->bssid) &&
	    pkt[9] >= 20 && pkt[9] <= 220)
		WRITE_ONCE(w->last_rssi_dbm, (s8)(pkt[9] / 2 - 110));

	/* Handle Auth / Assoc / Deauth for open SoftAP mode when userspace didn't register them */
	if (READ_ONCE(w->ap_active) && ether_addr_equal(mgmt->da, w->mac_addr)) {
		u32 reg = READ_ONCE(w->mgmt_reg_mask);

		if (stype == IEEE80211_STYPE_AUTH && mgmt_len >= 30 &&
		    !(reg & BIT(IEEE80211_STYPE_AUTH >> 4))) {
			u16 alg = le16_to_cpu(mgmt->u.auth.auth_alg);
			u16 txn = le16_to_cpu(mgmt->u.auth.auth_transaction);
			u8 resp[32] = { 0 };
			struct ieee80211_mgmt *r = (struct ieee80211_mgmt *)resp;

			dev_info(w->dev, "SoftAP RX AUTH from %pM alg=%u txn=%u\n",
				 mgmt->sa, alg, txn);
			if (alg == WLAN_AUTH_OPEN && txn == 1) {
				r->frame_control = cpu_to_le16(
					IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH);
				ether_addr_copy(r->da, mgmt->sa);
				ether_addr_copy(r->sa, w->mac_addr);
				ether_addr_copy(r->bssid, w->mac_addr);
				r->seq_ctrl = cpu_to_le16((++w->mgmt_seq) << 4);
				r->u.auth.auth_alg = cpu_to_le16(WLAN_AUTH_OPEN);
				r->u.auth.auth_transaction = cpu_to_le16(2);
				r->u.auth.status_code = cpu_to_le16(0);
				ether_addr_copy(w->ap_client_mac, mgmt->sa);
				w->ap_client_state = 2;
				w->ap_client_aid = 1;
				wifi_tx_mgmt_net(w, resp, 30, 1, 0xff);
				schedule_work(&w->ap_sta_work);
			}
			return;
		}
		if (stype == IEEE80211_STYPE_ASSOC_REQ && mgmt_len >= 28 &&
		    !(reg & BIT(IEEE80211_STYPE_ASSOC_REQ >> 4))) {
			u8 resp[64] = { 0 };
			struct ieee80211_mgmt *r = (struct ieee80211_mgmt *)resp;
			u8 *p = r->u.assoc_resp.variable;

			dev_info(w->dev, "SoftAP RX ASSOC_REQ from %pM\n", mgmt->sa);
			r->frame_control = cpu_to_le16(
				IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_RESP);
			ether_addr_copy(r->da, mgmt->sa);
			ether_addr_copy(r->sa, w->mac_addr);
			ether_addr_copy(r->bssid, w->mac_addr);
			r->seq_ctrl = cpu_to_le16((++w->mgmt_seq) << 4);
			r->u.assoc_resp.capab_info = cpu_to_le16(0x0401);
			r->u.assoc_resp.status_code = cpu_to_le16(0);
			r->u.assoc_resp.aid = cpu_to_le16(0xc001);
			*p++ = WLAN_EID_SUPP_RATES;
			*p++ = 8;
			*p++ = 0x82; *p++ = 0x84; *p++ = 0x8b; *p++ = 0x96;
			*p++ = 0x0c; *p++ = 0x12; *p++ = 0x18; *p++ = 0x24;
			*p++ = WLAN_EID_EXT_SUPP_RATES;
			*p++ = 4;
			*p++ = 0x30; *p++ = 0x48; *p++ = 0x60; *p++ = 0x6c;
			ether_addr_copy(w->ap_client_mac, mgmt->sa);
			w->ap_client_state = 3;
			w->ap_client_aid = 1;
			WRITE_ONCE(w->ap_client_connected, true);
			netif_carrier_on(w->ndev);
			wifi_tx_mgmt_net(w, resp, p - resp, 1, 1);
			schedule_work(&w->ap_sta_work);
			return;
		}
		if ((stype == IEEE80211_STYPE_DEAUTH ||
		     stype == IEEE80211_STYPE_DISASSOC) &&
		    !(reg & BIT(stype >> 4)) &&
		    READ_ONCE(w->ap_client_connected) &&
		    ether_addr_equal(mgmt->sa, w->ap_client_mac)) {
			dev_info(w->dev, "SoftAP client %pM disconnected\n",
				 mgmt->sa);
			WRITE_ONCE(w->ap_client_connected, false);
			netif_carrier_off(w->ndev);
			return;
		}
	}

	/* Handle Auth response */
	if (stype == IEEE80211_STYPE_AUTH && READ_ONCE(w->auth_waiting) &&
	    mgmt_len >= 30 && ether_addr_equal(mgmt->da, w->mac_addr)) {
		u16 status = le16_to_cpu(mgmt->u.auth.status_code);

		dev_dbg(w->dev, "RX AUTH from %pM status=%u\n", mgmt->sa, status);
		w->auth_status = status;
		WRITE_ONCE(w->auth_waiting, false);
		complete(&w->auth_done);
		return;
	}

	/* Handle Assoc response */
	if (stype == IEEE80211_STYPE_ASSOC_RESP && READ_ONCE(w->assoc_waiting) &&
	    mgmt_len >= 30 && ether_addr_equal(mgmt->da, w->mac_addr)) {
		u16 status = le16_to_cpu(mgmt->u.assoc_resp.status_code);
		u16 aid = le16_to_cpu(mgmt->u.assoc_resp.aid) & 0x3fff;
		int ie_off = offsetof(struct ieee80211_mgmt, u.assoc_resp.variable);
		int ie_len = max(0, mgmt_len - ie_off);

		dev_dbg(w->dev, "RX ASSOC_RESP from %pM status=%u aid=%u ie_len=%d\n",
			mgmt->sa, status, aid, ie_len);
		w->assoc_status = status;
		w->assoc_aid = aid;
		w->assoc_resp_ie_len = min_t(int, ie_len, sizeof(w->assoc_resp_ie));
		if (w->assoc_resp_ie_len > 0)
			memcpy(w->assoc_resp_ie, mgmt->u.assoc_resp.variable,
			       w->assoc_resp_ie_len);
		WRITE_ONCE(w->assoc_waiting, false);
		complete(&w->assoc_done);
		return;
	}

	/* Handle Deauth / Disassoc from connected AP */
	if ((stype == IEEE80211_STYPE_DEAUTH || stype == IEEE80211_STYPE_DISASSOC) &&
	    READ_ONCE(w->connected) && ether_addr_equal(mgmt->bssid, w->bssid)) {
		u16 reason = (mgmt_len >= 26) ?
			     le16_to_cpu(mgmt->u.deauth.reason_code) : 0;

		dev_info(w->dev, "RX %s from %pM reason=%u\n",
			 stype == IEEE80211_STYPE_DEAUTH ? "DEAUTH" : "DISASSOC",
			 mgmt->sa, reason);
		WRITE_ONCE(w->connected, false);
		wake_up_all(&w->tx_credit_wq);
		netif_carrier_off(w->ndev);
		cfg80211_disconnected(w->ndev, reason, NULL, 0, false, GFP_KERNEL);
		return;
	}

	/* Forward registered mgmt frames (e.g. Action / Probe Req / Auth) to userspace */
	if (w->ndev && (w->mgmt_reg_mask & BIT(stype >> 4))) {
		u8 rx_ch = pkt[10] ? pkt[10] :
			   (w->ap_active ? w->ap_channel : w->channel);
		int freq = rx_ch ?
			ieee80211_channel_to_frequency(rx_ch,
				rx_ch > 14 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ) :
			2412;
		struct cfg80211_rx_info info = {
			.freq = freq,
			.sig_dbm = (pkt[9] >= 20 && pkt[9] <= 220) ?
				   (pkt[9] / 2 - 110) : -60,
			.buf = (const u8 *)mgmt,
			.len = mgmt_len,
		};

		cfg80211_rx_mgmt_ext(&w->wdev, &info);
	}

	/* Handle Beacon / Probe Response for cfg80211 scan */
	if (stype != IEEE80211_STYPE_BEACON && stype != IEEE80211_STYPE_PROBE_RESP)
		return;
	if (mgmt_len < 36)
		return;

	/* Parse IEs for DS Parameter Set (ch) and trim any trailing RX status/pad */
	{
		const u8 *ie = mgmt->u.beacon.variable;
		int hdr_sz = offsetof(struct ieee80211_mgmt, u.beacon.variable);
		int ie_len = mgmt_len - hdr_sz;
		int p = 0;

		while (p + 2 <= ie_len) {
			u8 id = ie[p];
			u8 elen = ie[p + 1];

			if (p + 2 + elen > ie_len)
				break;
			if (id == WLAN_EID_DS_PARAMS && elen >= 1)
				ch = ie[p + 2];
			p += 2 + elen;
		}
		mgmt_len = hdr_sz + p;
	}
	if (!ch && pkt[10] >= 1)
		ch = pkt[10];
	if (!ch)
		ch = 1;

	/* Gen2 HIF_RX_HEADER_T byte 9 is RCPI: dBm = rcpi/2 - 110 */
	if (pkt[9] >= 20 && pkt[9] <= 220)
		signal = ((s32)pkt[9] / 2 - 110) * 100;

	chan = ieee80211_get_channel(w->wiphy,
				     ieee80211_channel_to_frequency(ch,
					ch > 14 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ));
	if (!chan)
		return;

	bss = cfg80211_inform_bss_frame(w->wiphy, chan,
					(struct ieee80211_mgmt *)mgmt,
					mgmt_len, signal, GFP_KERNEL);
	if (bss) {
		w->bss_found++;
		cfg80211_put_bss(w->wiphy, bss);
	}
}

static void wifi_handle_data(struct mt6739_wifi *w, const u8 *pkt, int len)
{
	int hdr_off;
	int eth_len;
	struct sk_buff *skb;

	if (!w->ndev || len < 12 + ETH_HLEN)
		return;

	/* Update live RSSI from data frame RCPI */
	if (pkt[9] >= 20 && pkt[9] <= 220)
		WRITE_ONCE(w->last_rssi_dbm, (s8)(pkt[9] / 2 - 110));

	/* HIF_RX_HEADER_T is 12 bytes + optional 2-byte pad indicated in byte 4 bits[1:0] */
	hdr_off = 12 + ((pkt[4] & 0x03) ? 2 : 0);
	if (len <= hdr_off + ETH_HLEN)
		return;
	eth_len = len - hdr_off;

	skb = netdev_alloc_skb_ip_align(w->ndev, eth_len);
	if (!skb) {
		w->ndev->stats.rx_dropped++;
		return;
	}
	skb_put_data(skb, pkt + hdr_off, eth_len);
	skb->protocol = eth_type_trans(skb, w->ndev);
	w->ndev->stats.rx_packets++;
	w->ndev->stats.rx_bytes += eth_len;
	netif_rx(skb);
}

static void wifi_handle_rx_pkt(struct mt6739_wifi *w, const u8 *pkt, int len)
{
	u16 pkt_len, pkt_type;
	u8 ptype;

	if (len < 8)
		return;
	pkt_len = le16_to_cpup((const __le16 *)(pkt + 0));
	pkt_type = le16_to_cpup((const __le16 *)(pkt + 2));
	ptype = pkt_type & 0x3; /* bits[1:0]: 0=DATA, 1=EVENT, 2=LOOPBACK, 3=MGMT; bit 2 = decrypted */

	if (ptype == HIF_RX_PKT_TYPE_EVENT) {
		u8 eid = pkt[4];
		u8 seq = pkt[5];

		if (READ_ONCE(w->cmd_waiting) && seq == w->cmd_wait_seq) {
			int copy = min_t(int, len, sizeof(w->cmd_rx));

			memcpy(w->cmd_rx, pkt, copy);
			w->cmd_rx_len = copy;
			WRITE_ONCE(w->cmd_waiting, false);
			complete(&w->cmd_done);
			return;
		}
		if (eid != EVENT_ID_RX_ADDBA)
			dev_dbg(w->dev, "RX EVENT eid=%#x seq=%u len=%d: %*ph\n",
				eid, seq, len, min(len, 24), pkt);
		if (eid == EVENT_ID_SCAN_DONE || eid == EVENT_ID_SCAN_DONE_V1 ||
		    eid == EVENT_ID_SCAN_DONE_V2)
			wifi_finish_scan(w, false);
		else if (eid == EVENT_ID_BSS_BEACON_TIMEOUT && len >= 9 &&
			 pkt[8] == 0 && READ_ONCE(w->connected))
			schedule_work(&w->bcn_timeout_work);
	} else if (ptype == HIF_RX_PKT_TYPE_MGMT) {
		wifi_handle_mgmt(w, pkt, min_t(int, len, pkt_len));
	} else if (ptype == HIF_RX_PKT_TYPE_DATA) {
		wifi_handle_data(w, pkt, min_t(int, len, pkt_len));
	}
}

static int wifi_drain_hif(struct mt6739_wifi *w)
{
	int work = 0;
	int budget = 64;

	while (budget-- > 0) {
		u32 whisr = readl(w->base + HIF_WHISR);
		u32 wrplr, len0, len1;

		if (whisr & WHISR_TX_DONE_INT) {
			wifi_release_tx_credits(w);
			work++;
		}

		wrplr = readl(w->base + HIF_WRPLR);
		len0 = wrplr & 0xffff;
		len1 = (wrplr >> 16) & 0xffff;

		if (len0 && len0 <= MT6739_RX_BUF_SIZE) {
			int n = wifi_pio_read_port(w, HIF_WRDR0, len0,
						   w->rx_buf, MT6739_RX_BUF_SIZE);

			wifi_handle_rx_pkt(w, w->rx_buf, n);
			work++;
		}
		if (len1 && len1 <= MT6739_RX_BUF_SIZE) {
			int n = wifi_pio_read_port(w, HIF_WRDR1, len1,
						   w->rx_buf, MT6739_RX_BUF_SIZE);

			wifi_handle_rx_pkt(w, w->rx_buf, n);
			work++;
		}

		if (!(whisr & WHISR_TX_DONE_INT) && !len0 && !len1)
			break;
	}
	return work;
}

void wifi_rx_work_fn(struct work_struct *work)
{
	struct mt6739_wifi *w = container_of(work, struct mt6739_wifi, rx_work);

	wifi_drain_hif(w);
	if (READ_ONCE(w->irq_enabled) && !READ_ONCE(w->fw_owned))
		writel(WHLPCR_INT_EN_SET, w->base + HIF_WHLPCR);
}

static irqreturn_t wifi_irq_handler(int irq, void *dev_id)
{
	struct mt6739_wifi *w = dev_id;

	/* Mask level-triggered HIF IRQ until rx_work drains the FIFO. */
	writel(WHLPCR_INT_EN_CLR, w->base + HIF_WHLPCR);
	schedule_work(&w->rx_work);
	return IRQ_HANDLED;
}

/* Polling fallback only used if DT provides no IRQ */
static int wifi_rx_thread_fn(void *arg)
{
	struct mt6739_wifi *w = arg;

	while (!kthread_should_stop()) {
		if (!wifi_drain_hif(w))
			usleep_range(200, 800);
	}
	return 0;
}

static int wifi_download_section(struct mt6739_wifi *w, u32 dest,
				 const u8 *data, u32 len)
{
	const u32 max_chunk = 2048;
	u8 *pkt;
	u8 rx[64];
	u32 off = 0;
	int ret = 0;

	pkt = kmalloc(24 + max_chunk + 8, GFP_KERNEL);
	if (!pkt)
		return -ENOMEM;

	while (off < len) {
		u32 n = min(max_chunk, len - off);
		u32 total = ALIGN(24 + n, 4);
		u32 crc = ~crc32_le(~0U, data + off, n);
		int rlen;

		memset(pkt, 0, 24);
		*(__le16 *)(pkt + 0) = cpu_to_le16(total);
		pkt[4] = INIT_CMD_ID_DOWNLOAD;
		pkt[5] = wifi_next_seq(w);
		*(__le32 *)(pkt + 8) = cpu_to_le32(dest + off);
		*(__le32 *)(pkt + 12) = cpu_to_le32(n);
		*(__le32 *)(pkt + 16) = cpu_to_le32(crc);
		*(__le32 *)(pkt + 20) = cpu_to_le32(0x80000001u); /* ACK required */
		memcpy(pkt + 24, data + off, n);
		if (total > 24 + n)
			memset(pkt + 24 + n, 0, total - (24 + n));

		wifi_pio_write(w, HIF_WTDR0, pkt, total);

		rlen = wifi_pio_read_rx0_poll(w, rx, sizeof(rx), 2000);
		if (rlen < 8 || rx[4] != 0) {
			dev_err(w->dev, "FW dl dest=%#x off=%#x failed: rlen=%d rx=%*ph\n",
				dest, off, rlen, max(0, min(rlen, 16)), rx);
			ret = -EIO;
			break;
		}
		off += n;
	}

	kfree(pkt);
	return ret;
}

static int wifi_load_firmware(struct mt6739_wifi *w)
{
	const char *fw_name = w->soc->fw_name;
	const struct firmware *fw;
	const u8 *buf;
	size_t size;
	const struct mtkw_hdr *hdr;
	u32 nsec, i, start_addr = 0x0006a000;
	u8 start_pkt[24];
	int ret;

	ret = request_firmware(&fw, fw_name, w->dev);
	if (ret) {
		dev_err(w->dev, "request_firmware %s failed: %d\n", fw_name, ret);
		return ret;
	}
	buf = fw->data;
	size = fw->size;
	if (size < sizeof(*hdr)) {
		release_firmware(fw);
		return -EINVAL;
	}

	hdr = (const struct mtkw_hdr *)buf;
	if (memcmp(hdr->magic, "MTKW", 4) != 0) {
		dev_err(w->dev, "bad FW magic: %4ph\n", hdr->magic);
		release_firmware(fw);
		return -EINVAL;
	}
	nsec = le32_to_cpu(hdr->num_sections);
	dev_info(w->dev, "loading %s: nsec=%u ver=%#x size=%zu\n",
		 fw_name, nsec, le32_to_cpu(hdr->version), size);

	for (i = 0; i < nsec; i++) {
		const struct mtkw_section *s =
			(const struct mtkw_section *)(buf + 16 + i * 16);
		u32 foff = le32_to_cpu(s->file_off);
		u32 slen = le32_to_cpu(s->length);
		u32 dest = le32_to_cpu(s->dest_addr);

		if (i == 0)
			start_addr = dest;
		if ((u64)foff + slen > (u64)size) {
			release_firmware(fw);
			return -EINVAL;
		}
		dev_info(w->dev, "FW sec %u/%u: dest=%#x len=%#x\n", i, nsec, dest, slen);
		ret = wifi_download_section(w, dest, buf + foff, slen);
		if (ret) {
			release_firmware(fw);
			return ret;
		}
	}
	release_firmware(fw);

	(void)readl(w->base + HIF_WHISR);
	msleep(5);

	/* Send INIT_CMD_ID_WIFI_START (override=1, addr=start_addr) */
	memset(start_pkt, 0, sizeof(start_pkt));
	*(__le16 *)(start_pkt + 0) = cpu_to_le16(16);
	start_pkt[4] = INIT_CMD_ID_WIFI_START;
	start_pkt[5] = wifi_next_seq(w);
	*(__le32 *)(start_pkt + 8) = cpu_to_le32(1);
	*(__le32 *)(start_pkt + 12) = cpu_to_le32(start_addr);
	wifi_pio_write(w, HIF_WTDR0, start_pkt, 16);

	/* Poll WCIR BIT(21) (WLAN_READY) */
	for (i = 0; i < 300; i++) {
		u32 wcir = readl(w->base + HIF_WCIR);

		if (wcir & WCIR_WLAN_READY) {
			dev_info(w->dev, "Wi-Fi FW READY after %ums! WCIR=%#x\n",
				 i * 10, wcir);
			return 0;
		}
		msleep(10);
	}
	dev_err(w->dev, "Wi-Fi WLAN_READY timeout (WCIR=%#x WHLPCR=%#x)\n",
		readl(w->base + HIF_WCIR), readl(w->base + HIF_WHLPCR));
	return -ETIMEDOUT;
}

void wifi_update_sta_rec(struct mt6739_wifi *w, const u8 *bssid,
				u8 state, u16 aid)
{
	struct cmd_update_sta_rec sta;
	u8 resp[32] = { 0 };
	int ret;

	memset(&sta, 0, sizeof(sta));
	sta.index = 0;
	sta.sta_type = 0x41; /* STA_TYPE_LEGACY_AP (0x40 | 0x01) */
	ether_addr_copy(sta.mac_addr, bssid);
	sta.assoc_id = cpu_to_le16(aid);
	sta.listen_interval = cpu_to_le16(10);
	sta.net_type_idx = 0;
	sta.desired_phy_type_set = w->ht_enabled ?
		(w->channel > 14 ? 0x05 : 0x07) :
		(w->channel > 14 ? 0x01 : 0x03);
	sta.desired_non_ht_rates = cpu_to_le16(w->channel > 14 ? 0x0ff0 : 0x0fff);
	sta.bss_basic_rates = cpu_to_le16(w->channel > 14 ? 0x0150 : 0x000f);
	sta.is_qos = w->wmm_enabled ? 1 : 0;
	sta.sta_state = state;
	if (w->ht_enabled && state == 3) {
		sta.mcs_set = w->ap_mcs_set ? w->ap_mcs_set : 0xff;
		sta.ht_cap_info = cpu_to_le16(w->ap_ht_cap);
		sta.ampdu_param = w->ap_ampdu_param;
	}
	if (w->last_rssi_dbm < 0 && w->last_rssi_dbm > -110)
		sta.rcpi = clamp_t(int, (w->last_rssi_dbm + 110) * 2, 20, 220);
	else
		sta.rcpi = 120;
	sta.need_resp = 1;
	ret = wifi_send_cmd(w, CMD_ID_UPDATE_STA_REC, 1, &sta, sizeof(sta),
			    resp, sizeof(resp), 1000);
	dev_info(w->dev,
		 "UPDATE_STA_REC(state=%u ht=%d qos=%d phy=%#x mcs=%#x htcap=%#x rcpi=%u) ret=%d\n",
		 state, w->ht_enabled, w->wmm_enabled, sta.desired_phy_type_set,
		 sta.mcs_set, le16_to_cpu(sta.ht_cap_info), sta.rcpi, ret);
}

void wifi_update_bss_info(struct mt6739_wifi *w, bool active,
				 bool connected, bool encrypted)
{
	struct cmd_set_bss_info bss;

	memset(&bss, 0, sizeof(bss));
	bss.net_type_idx = 0;
	bss.conn_state = connected ? 0 : 1; /* 0=CONNECTED, 1=DISCONNECTED (NDIS) */
	bss.op_mode = 0; /* INFRA */
	bss.ssid_len = w->ssid_len;
	memcpy(bss.ssid, w->ssid, w->ssid_len);
	ether_addr_copy(bss.bssid, w->bssid);
	bss.is_qbss = w->wmm_enabled ? 1 : 0;
	bss.op_rate_set = cpu_to_le16(w->channel > 14 ? 0x0ff0 : 0x0fff);
	bss.basic_rate_set = cpu_to_le16(w->channel > 14 ? 0x0150 : 0x000f);
	bss.ap_sta_rec_idx = 0;
	bss.non_ht_basic_phy = w->channel > 14 ? 0 : 1;
	bss.auth_mode = encrypted ? 7 : 0;	/* 7=WPA2_PSK (8-1), 0=OPEN */
	bss.enc_status = encrypted ? 6 : 0;	/* 6=ENCRYPTION3_ENABLED (AES), 0=NONE */
	bss.phy_type_set = w->ht_enabled ?
		(w->channel > 14 ? 0x05 : 0x07) :
		(w->channel > 14 ? 0x01 : 0x03);
	ether_addr_copy(bss.own_mac, w->mac_addr);
	bss.active = active ? 1 : 0;
	bss.rf_band = w->channel > 14 ? 2 : 1;	/* 2=BAND_5G, 1=BAND_2G4 */
	bss.primary_ch = w->channel ? w->channel : 1;
	bss.bcn_interval = cpu_to_le16(w->bcn_interval ? w->bcn_interval : 100);
	bss.dtim_period = 1;
	bss.sync_magic = 0x72;
	wifi_send_cmd(w, CMD_ID_SET_BSS_INFO, 1, &bss, sizeof(bss), NULL, 0, 0);
}

void wifi_ch_privilege(struct mt6739_wifi *w, bool acquire,
			      u8 ch, const u8 *bssid)
{
	struct cmd_ch_privilege req;

	memset(&req, 0, sizeof(req));
	req.net_type_idx = 0;
	req.token_id = acquire ? ++w->ch_token : w->ch_token;
	req.action = acquire ? 0 : 1; /* 0=REQ, 1=ABORT */
	req.primary_ch = ch;
	req.rf_sco = 0;
	req.rf_band = ch > 14 ? 2 : 1; /* 2=BAND_5G, 1=BAND_2G4 */
	req.req_type = 0; /* JOIN */
	req.max_interval = cpu_to_le32(2000);
	ether_addr_copy(req.bssid, bssid);
	wifi_send_cmd(w, CMD_ID_CH_PRIVILEGE, 1, &req, sizeof(req), NULL, 0, 0);
}

void wifi_apply_ps_profile(struct mt6739_wifi *w, u8 profile)
{
	u8 ps[4] = { 0, profile, 0, 0 }; /* net_type=0 (AIS), ps_profile */

	wifi_send_cmd(w, CMD_ID_POWER_SAVE_MODE, 1, ps, sizeof(ps), NULL, 0, 0);
}

void wifi_update_wmm_params(struct mt6739_wifi *w, const u8 *ie, int ie_len)
{
	const u8 *wmm;
	struct cmd_update_wmm_params cmd;
	int i;

	if (!ie || ie_len <= 0)
		return;
	wmm = cfg80211_find_vendor_ie(WLAN_OUI_MICROSOFT,
				      WLAN_OUI_TYPE_MICROSOFT_WMM,
				      ie, ie_len);
	/* WMM Parameter Element: id(1) len(1=24) OUI(3) type(1=2) subtype(1=1) ver(1) qos_info(1) rsv(1) ac[4](16) */
	if (!wmm || wmm[1] != 24 || wmm[6] != 0x01)
		return;

	memset(&cmd, 0, sizeof(cmd));
	cmd.net_type_idx = 0;
	cmd.wmm_param_set = wmm[8] & 0x0f;
	for (i = 0; i < 4; i++) {
		const u8 *ac = wmm + 10 + i * 4;
		u8 aci_aifsn = ac[0];
		u8 ecw = ac[1];
		u16 txop = ac[2] | ((u16)ac[3] << 8);

		cmd.ac[i].cw_min = cpu_to_le16((1u << (ecw & 0x0f)) - 1);
		cmd.ac[i].cw_max = cpu_to_le16((1u << (ecw >> 4)) - 1);
		cmd.ac[i].txop_limit = cpu_to_le16(txop);
		cmd.ac[i].aifs = cpu_to_le16(aci_aifsn & 0x0f);
		cmd.ac[i].is_no_ack = 0;
		cmd.ac[i].is_acm = (aci_aifsn >> 4) & 1;
	}
	wifi_send_cmd(w, CMD_ID_UPDATE_WMM_PARAMS, 1, &cmd, sizeof(cmd),
		      NULL, 0, 0);
	dev_info(w->dev, "WMM EDCA updated (param_set=%u BE_txop=%u)\n",
		 cmd.wmm_param_set, le16_to_cpu(cmd.ac[0].txop_limit));
}

void wifi_set_ampdu_ba(struct mt6739_wifi *w, bool tx_ampdu, u16 rx_ba_size)
{
	u8 ampdu[4] = { tx_ampdu ? 1 : 0, 0, 0, 0 };
	u8 rx_ba[4] = { 0, 0, rx_ba_size & 0xff, (rx_ba_size >> 8) & 0xff };

	wifi_send_cmd(w, CMD_ID_SET_TX_AMPDU, 1, ampdu, sizeof(ampdu),
		      NULL, 0, 0);
	wifi_send_cmd(w, CMD_ID_SET_RX_BA_SIZE, 1, rx_ba, sizeof(rx_ba),
		      NULL, 0, 0);
	dev_info(w->dev, "HT AMPDU/BA configured (tx_ampdu=%d rx_ba=%u)\n",
		 tx_ampdu, rx_ba_size);
}

int wifi_set_rssi_monitor(struct mt6739_wifi *w, bool enable,
			  s8 max_rssi, s8 min_rssi)
{
	struct cmd_rssi_monitor cmd = { 0 };

	if (!w->fw_ready)
		return -ENETDOWN;

	cmd.enable = enable ? 1 : 0;
	if (enable) {
		cmd.max_rssi = clamp_t(int, max_rssi, -120, -10);
		cmd.min_rssi = clamp_t(int, min_rssi, -120, -10);
	}
	w->rssi_mon = cmd;
	return wifi_send_cmd(w, CMD_ID_RSSI_MONITOR, 1, &cmd, sizeof(cmd),
			     NULL, 0, 0);
}

int wifi_set_bt_coex(struct mt6739_wifi *w, const u8 *ipc, size_t len)
{
	u8 buf[24] = { 0 };

	if (!w->fw_ready)
		return -ENETDOWN;
	if (!ipc || len > sizeof(buf))
		return -EINVAL;
	memcpy(buf, ipc, len);
	return wifi_send_cmd(w, CMD_ID_SET_BT_COEX, 1, buf, sizeof(buf),
			     NULL, 0, 0);
}

int wifi_set_keep_alive(struct mt6739_wifi *w, bool enable, u8 index,
			const u8 *pkt, u16 pkt_len, u32 period_ms)
{
	struct cmd_packet_keep_alive *cmd;
	int ret;

	if (!w->fw_ready)
		return -ENETDOWN;
	if (enable && (!pkt || pkt_len == 0 || pkt_len > sizeof(cmd->pkt_data)))
		return -EINVAL;

	cmd = kzalloc(sizeof(*cmd), GFP_KERNEL);
	if (!cmd)
		return -ENOMEM;

	cmd->enable = enable ? 1 : 0;
	cmd->index = index;
	if (enable) {
		cmd->pkt_len = cpu_to_le16(pkt_len);
		memcpy(cmd->pkt_data, pkt, pkt_len);
		ether_addr_copy(cmd->src_mac, w->mac_addr);
		if (READ_ONCE(w->connected))
			ether_addr_copy(cmd->dst_mac, w->bssid);
		cmd->period_msec = cpu_to_le32(period_ms);
	}
	ret = wifi_send_cmd(w, CMD_ID_PACKET_KEEP_ALIVE, 1, cmd, sizeof(*cmd),
			    NULL, 0, 0);
	kfree(cmd);
	return ret;
}

int wifi_pscn_action(struct mt6739_wifi *w, bool start)
{
	u8 cmd[4] = { start ? 0 : 1, 0, 0, 0 };

	if (!w->fw_ready)
		return -ENETDOWN;
	return wifi_send_cmd(w, CMD_ID_PSCN_ACTION, 1, cmd, sizeof(cmd),
			     NULL, 0, 0);
}

int wifi_pscn_set_param(struct mt6739_wifi *w,
			struct cfg80211_sched_scan_request *req)
{
	u8 *buf;
	u8 *nlo;
	int i, n, ret;
	u32 period_ms;

	if (!w->fw_ready)
		return -ENETDOWN;

	buf = kzalloc(MT6739_PSCN_PARAM_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	nlo = buf + 2;
	n = min_t(int, req->n_ssids, MT6739_MAX_SCHED_SSIDS);
	for (i = 0; i < n; i++) {
		u8 len = min_t(u8, req->ssids[i].ssid_len, 32);

		if (!len)
			continue;
		*(__le32 *)(nlo + 4 + i * 36) = cpu_to_le32(len);
		memcpy(nlo + 8 + i * 36, req->ssids[i].ssid, len);
	}
	n = min_t(int, req->n_match_sets, MT6739_MAX_SCHED_SSIDS);
	for (i = 0; i < n; i++) {
		u8 len = min_t(u8, req->match_sets[i].ssid.ssid_len, 32);

		if (!len)
			continue;
		*(__le32 *)(nlo + 260 + i * 36) = cpu_to_le32(len);
		memcpy(nlo + 264 + i * 36, req->match_sets[i].ssid.ssid, len);
	}

	buf[1368] = 1; /* nlo_en */
	period_ms = (req->n_scan_plans > 0 && req->scan_plans[0].interval) ?
		    req->scan_plans[0].interval * 1000u : 30000u;
	*(__le32 *)(buf + 1372) = cpu_to_le32(period_ms);

	if (!is_zero_ether_addr(req->mac_addr)) {
		u8 mac_cmd[16] = { 0 };

		ether_addr_copy(mac_cmd, req->mac_addr);
		wifi_send_cmd(w, CMD_ID_PSCN_SET_MAC_ADDR, 1,
			      mac_cmd, sizeof(mac_cmd), NULL, 0, 0);
	}

	ret = wifi_send_cmd(w, CMD_ID_PSCN_SET_PARAM, 1,
			    buf, MT6739_PSCN_PARAM_SIZE, NULL, 0, 0);
	kfree(buf);
	return ret;
}

int wifi_update_beacon(struct mt6739_wifi *w, u8 net_type, u16 cap_info,
		       const u8 *ies, u16 ie_len)
{
	u8 *buf;
	int ret;

	if (!w->fw_ready)
		return -ENETDOWN;
	if (ie_len > 600)
		return -EINVAL;

	buf = kzalloc(8 + ie_len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf[0] = 1;			/* type: beacon IE template */
	buf[1] = net_type;		/* 1 = P2P / AP */
	*(__le16 *)(buf + 4) = cpu_to_le16(cap_info);
	*(__le16 *)(buf + 6) = cpu_to_le16(ie_len);
	if (ies && ie_len)
		memcpy(buf + 8, ies, ie_len);

	ret = wifi_send_cmd(w, CMD_ID_UPDATE_BEACON, 1, buf, 8 + ie_len,
			    NULL, 0, 0);
	kfree(buf);
	return ret;
}

int wifi_start_softap(struct mt6739_wifi *w, u8 ch, const u8 *ssid,
		      u8 ssid_len, u16 bcn_int, u8 dtim, u16 cap_info,
		      const u8 *ies, u16 ie_len, bool encrypted)
{
	struct cmd_set_bss_info bss;
	u8 act[4] = { 1, 1, 0, 0 };	/* net_type=1 (P2P/AP), active=1 */
	u8 op_mode[4] = { 2, 0, 0, 0 };	/* OP_MODE_ACCESS_POINT = 2 */
	u8 pm[8] = { 0 };
	u8 default_ies[64];
	int ret;

	if (!w->fw_ready)
		return -ENETDOWN;
	if (ssid_len == 0 || ssid_len > 32)
		return -EINVAL;

	/* 1. Activate P2P/AP network & switch op mode to AP */
	wifi_send_cmd(w, CMD_ID_BSS_ACTIVATE_CTRL, 1, act, sizeof(act),
		      NULL, 0, 0);
	wifi_send_cmd(w, CMD_ID_SWITCH_OP_MODE, 1, op_mode, sizeof(op_mode),
		      NULL, 0, 0);

	/* 2. Configure BSS info for AP mode (net_type_idx = 1) */
	memset(&bss, 0, sizeof(bss));
	bss.net_type_idx = 1;
	bss.conn_state = 0;		/* CONNECTED / ACTIVE */
	bss.op_mode = 2;		/* AP */
	bss.ssid_len = ssid_len;
	memcpy(bss.ssid, ssid, ssid_len);
	ether_addr_copy(bss.bssid, w->mac_addr);
	bss.op_rate_set = cpu_to_le16(ch > 14 ? 0x0ff0 : 0x0fff);
	bss.basic_rate_set = cpu_to_le16(ch > 14 ? 0x0150 : 0x000f);
	bss.ap_sta_rec_idx = 0xff;	/* STA_REC_INDEX_NOT_FOUND for AP */
	bss.non_ht_basic_phy = ch > 14 ? 0 : 1;
	bss.auth_mode = encrypted ? 7 : 0;	/* 7=WPA2_PSK (8-1), 0=OPEN */
	bss.enc_status = encrypted ? 7 : 0;	/* 7=CCMP (matches nicUpdateBss P2P/AP), 0=NONE */
	bss.phy_type_set = ch > 14 ? 0x01 : 0x03;
	ether_addr_copy(bss.own_mac, w->mac_addr);
	bss.is_ap_mode = 1;		/* offset 62: p2pFuncIsAPMode() in nicUpdateBss */
	bss.is_net_absent = 0;		/* offset 63: fgIsNetAbsent */
	bss.active = 1;
	bss.rf_band = ch > 14 ? 2 : 1;
	bss.primary_ch = ch;
	bss.bcn_interval = cpu_to_le16(bcn_int ? bcn_int : 100);
	bss.dtim_period = dtim ? dtim : 1;
	bss.sync_magic = 0x72;
	wifi_send_cmd(w, CMD_ID_SET_BSS_INFO, 1, &bss, sizeof(bss),
		      NULL, 0, 0);

	/* 3. Upload beacon IEs BEFORE PM_BSS_CREATED (matches p2pFuncStartGO) */
	if (!ies || !ie_len) {
		u8 *p = default_ies;

		*p++ = WLAN_EID_SSID;
		*p++ = ssid_len;
		memcpy(p, ssid, ssid_len);
		p += ssid_len;
		*p++ = WLAN_EID_SUPP_RATES;
		*p++ = 8;
		*p++ = 0x82; *p++ = 0x84; *p++ = 0x8b; *p++ = 0x96;
		*p++ = 0x0c; *p++ = 0x12; *p++ = 0x18; *p++ = 0x24;
		*p++ = WLAN_EID_DS_PARAMS;
		*p++ = 1;
		*p++ = ch;
		*p++ = WLAN_EID_TIM;
		*p++ = 4;
		*p++ = 0; *p++ = bss.dtim_period; *p++ = 0; *p++ = 0;
		*p++ = WLAN_EID_EXT_SUPP_RATES;
		*p++ = 4;
		*p++ = 0x30; *p++ = 0x48; *p++ = 0x60; *p++ = 0x6c;
		ies = default_ies;
		ie_len = p - default_ies;
		cap_info = 0x0401; /* ESS | Short Slot */
	}

	ret = wifi_update_beacon(w, 1, cap_info, ies, ie_len);

	/* 4. Notify PM that AP BSS is created (starts hardware beacon TX) */
	pm[0] = 1;
	pm[1] = bss.dtim_period;
	*(__le16 *)(pm + 2) = bss.bcn_interval;
	wifi_send_cmd(w, CMD_ID_PM_BSS_CREATED, 1, pm, sizeof(pm),
		      NULL, 0, 0);
	w->ap_active = true;
	w->ap_encrypted = encrypted;
	w->ap_channel = ch;
	w->ap_ssid_len = ssid_len;
	memcpy(w->ap_ssid, ssid, ssid_len);
	dev_info(w->dev, "SoftAP started: ssid='%.*s' ch=%u bssid=%pM enc=%d ie_len=%u ret=%d\n",
		 ssid_len, ssid, ch, w->mac_addr, encrypted, ie_len, ret);
	return ret;
}

void wifi_ap_sta_work_fn(struct work_struct *work)
{
	struct mt6739_wifi *w = container_of(work, struct mt6739_wifi,
					     ap_sta_work);
	struct cmd_update_sta_rec sta;
	u8 resp[32] = { 0 };
	int ret;

	if (!w->fw_ready || !w->ap_active)
		return;

	memset(&sta, 0, sizeof(sta));
	sta.index = 1;
	sta.sta_type = 0x21;		/* STA_TYPE_LEGACY_CLIENT */
	ether_addr_copy(sta.mac_addr, w->ap_client_mac);
	sta.assoc_id = cpu_to_le16(w->ap_client_aid);
	sta.listen_interval = cpu_to_le16(10);
	sta.net_type_idx = 1;		/* P2P / AP */
	sta.desired_phy_type_set = w->ap_channel > 14 ? 0x01 : 0x03;
	sta.desired_non_ht_rates = cpu_to_le16(w->ap_channel > 14 ? 0x0ff0 : 0x0fff);
	sta.bss_basic_rates = cpu_to_le16(w->ap_channel > 14 ? 0x0150 : 0x000f);
	sta.rcpi = 120;
	if (w->ap_client_state == 3) {
		u8 s;

		for (s = 1; s <= 3; s++) {
			sta.sta_state = s;
			sta.need_resp = (s == 3) ? 1 : 0;
			ret = wifi_send_cmd(w, CMD_ID_UPDATE_STA_REC, 1,
					    &sta, sizeof(sta),
					    (s == 3) ? resp : NULL,
					    (s == 3) ? sizeof(resp) : 0,
					    (s == 3) ? 1000 : 0);
		}
	} else {
		sta.sta_state = w->ap_client_state;
		sta.need_resp = 1;
		ret = wifi_send_cmd(w, CMD_ID_UPDATE_STA_REC, 1, &sta, sizeof(sta),
				    resp, sizeof(resp), 1000);
	}
	dev_info(w->dev, "SoftAP STA_REC(%pM state=%u aid=%u) ret=%d\n",
		 w->ap_client_mac, w->ap_client_state, w->ap_client_aid, ret);
}

int wifi_stop_softap(struct mt6739_wifi *w)
{
	struct cmd_set_bss_info bss;
	u8 act[4] = { 1, 0, 0, 0 };	/* net_type=1, active=0 */

	if (!w->fw_ready || !w->ap_active)
		return 0;

	WRITE_ONCE(w->ap_client_connected, false);
	if (w->ndev)
		netif_carrier_off(w->ndev);

	memset(&bss, 0, sizeof(bss));
	bss.net_type_idx = 1;
	bss.conn_state = 1;		/* DISCONNECTED */
	bss.op_mode = 2;
	bss.is_ap_mode = 1;
	bss.is_net_absent = 0;
	bss.active = 0;
	bss.rf_band = w->ap_channel > 14 ? 2 : 1;
	bss.primary_ch = w->ap_channel ? w->ap_channel : 1;
	bss.bcn_interval = cpu_to_le16(100);
	bss.dtim_period = 1;
	bss.sync_magic = 0x72;
	wifi_send_cmd(w, CMD_ID_SET_BSS_INFO, 1, &bss, sizeof(bss),
		      NULL, 0, 0);
	wifi_send_cmd(w, CMD_ID_BSS_ACTIVATE_CTRL, 1, act, sizeof(act),
		      NULL, 0, 0);
	w->ap_active = false;
	dev_info(w->dev, "SoftAP stopped\n");
	return 0;
}


int wifi_boot(struct mt6739_wifi *w)
{
	u32 wcir;
	u8 resp[64];
	int ret;

	if (w->fw_ready)
		return 0;

	if (w->vcn33 && !w->vcn33_enabled) {
		ret = regulator_enable(w->vcn33);
		if (ret)
			dev_warn(w->dev, "vcn33 enable failed: %d\n", ret);
		else
			w->vcn33_enabled = true;
	}

	/*
	 * WMT FUNC_CTRL(subsys=3, on=0) does not clear WCIR_WLAN_READY on
	 * MT6739, so on warm reload the firmware is already running and calling
	 * consys power off/on leaves RX dead. Reuse the running firmware when
	 * WLAN_READY is already set.
	 */
	dev_info(w->dev, "wifi_hif_init: enter (dma=%d)\n", mt6739_wifi_use_dma && w->dma_base);
	if (w->soc->chip_id == WCIR_CHIP_ID_MT8163 ||
	    (readl(w->base + HIF_WCIR) &
	     (WCIR_CHIP_ID_MASK | WCIR_WLAN_READY)) !=
	    (w->soc->chip_id | WCIR_WLAN_READY)) {
		ret = w->soc->consys_power ? w->soc->consys_power(true) : -ENODEV;
		if (ret) {
			dev_err(w->dev, "consys wifi power on failed: %d\n", ret);
			return ret;
		}
		msleep(20);
	}

	ret = wifi_drv_own(w);
	if (ret)
		return ret;

	wcir = readl(w->base + HIF_WCIR);
	dev_info(w->dev, "Wi-Fi HIF alive: WCIR=%#x WHLPCR=%#x\n",
		 wcir, readl(w->base + HIF_WHLPCR));
	if ((wcir & WCIR_CHIP_ID_MASK) != w->soc->chip_id)
		return -ENODEV;

	/* Match wlan_drv_gen2.ko: WHIER = 0xffffff0f, nicSDIOInit WHCR &= 0xfffeff0f */
	writel(0xffffff0fu, w->base + HIF_WHIER);
	writel(readl(w->base + HIF_WHCR) & 0xfffeff0fu, w->base + HIF_WHCR);
	(void)readl(w->base + HIF_WHISR);
	(void)readl(w->base + HIF_WTSR0);
	(void)readl(w->base + HIF_WTSR1);

	if (wcir & WCIR_WLAN_READY) {
		dev_info(w->dev, "Wi-Fi FW already running (WCIR=%#x), skipping download\n",
			 wcir);
		ret = 0;
	} else {
		ret = wifi_load_firmware(w);
		if (ret)
			return ret;
	}

	/* Reset TX credit counters */
	w->tc1_credits = MT6739_TC1_INIT_CREDITS;
	w->tc4_credits = MT6739_TC4_INIT_CREDITS;
	w->last_rssi_dbm = -60;
	w->ps_profile = IS_ENABLED(CONFIG_CFG80211_DEFAULT_PS) ?
			PS_PROFILE_FAST_PS : PS_PROFILE_CAM;
	w->rx_filter = RX_FILTER_DIRECTED | RX_FILTER_MULTICAST | RX_FILTER_BROADCAST;

	/* Enable interrupt-driven RX/TX-done (fallback to kthread if no DT IRQ) */
	if (w->irq > 0 && !w->irq_enabled) {
		ret = devm_request_irq(w->dev, w->irq, wifi_irq_handler, 0,
				       "mt6739-wifi", w);
		if (ret) {
			dev_err(w->dev, "request_irq(%d) failed: %d\n",
				w->irq, ret);
			return ret;
		}
		WRITE_ONCE(w->irq_enabled, true);
		writel(WHLPCR_INT_EN_SET, w->base + HIF_WHLPCR);
		dev_info(w->dev, "Wi-Fi HIF IRQ %d enabled\n", w->irq);
	} else if (w->irq <= 0 && !w->rx_thread) {
		w->rx_thread = kthread_run(wifi_rx_thread_fn, w, "mt6739-wifi-rx");
		if (IS_ERR(w->rx_thread)) {
			ret = PTR_ERR(w->rx_thread);
			w->rx_thread = NULL;
			return ret;
		}
	}
	msleep(20);

	/* Query NIC capability (CMD 0x80, 32B payload) */
	{
		u8 cap_req[32] = { 0 };

		ret = wifi_send_cmd(w, CMD_ID_GET_NIC_CAP, 0,
				    cap_req, sizeof(cap_req),
				    resp, sizeof(resp), 2000);
		if (ret < 0 && (wcir & WCIR_WLAN_READY)) {
			dev_warn(w->dev,
				 "warm FW unresponsive (%d), resetting Wi-Fi subsystem\n",
				 ret);
			if (w->soc->consys_power)
				w->soc->consys_power(false);
			msleep(50);
			ret = w->soc->consys_power ? w->soc->consys_power(true) : -ENODEV;
			if (ret) {
				dev_err(w->dev, "consys wifi power on failed: %d\n", ret);
				return ret;
			}
			msleep(20);
			ret = wifi_drv_own(w);
			if (ret)
				return ret;
			writel(0xffffff0fu, w->base + HIF_WHIER);
			writel(readl(w->base + HIF_WHCR) & 0xfffeff0fu, w->base + HIF_WHCR);
			(void)readl(w->base + HIF_WHISR);
			(void)readl(w->base + HIF_WTSR0);
			(void)readl(w->base + HIF_WTSR1);
			ret = wifi_load_firmware(w);
			if (ret)
				return ret;
			w->tc1_credits = MT6739_TC1_INIT_CREDITS;
			w->tc4_credits = MT6739_TC4_INIT_CREDITS;
			if (w->irq_enabled)
				writel(WHLPCR_INT_EN_SET, w->base + HIF_WHLPCR);
			msleep(20);
			ret = wifi_send_cmd(w, CMD_ID_GET_NIC_CAP, 0,
					    cap_req, sizeof(cap_req),
					    resp, sizeof(resp), 2000);
		}
		if (ret >= 12)
			dev_info(w->dev, "NIC cap: product=%#06x fw_ver=%#06x\n",
				 le16_to_cpup((const __le16 *)(resp + 8)),
				 le16_to_cpup((const __le16 *)(resp + 10)));
	}

	/* 5 GHz override via module param / cmdline (mt6739_wifi.mt6739_wifi_force_5ghz=1) */
	w->enable_5ghz = mt6739_wifi_force_5ghz;

	/* Load factory WIFI NVRAM from /lib/firmware/<nvram_name> if present */
	{
		const struct firmware *nvfw;

		if (w->soc->nvram_name &&
		    !firmware_request_nowarn(&nvfw, w->soc->nvram_name, w->dev)) {
			u8 *nv = kzalloc(1024, GFP_KERNEL);

			if (nv && nvfw->size > 0) {
				size_t nr = min_t(size_t, nvfw->size, 1024);

				memcpy(nv, nvfw->data, nr);
				if (nv[0xd0]) {
					w->enable_5ghz = true;
				} else if (w->enable_5ghz) {
					memset(nv + 0x50, 0x20, 0x74);
					nv[0xd0] = 1;
				}
				wifi_send_cmd(w, CMD_ID_ACCESS_NVRAM, 1,
					      nv, 1024, NULL, 0, 0);
				dev_info(w->dev, "loaded WIFI NVRAM (%zu bytes, 5GHz=%s)\n",
					 nr, w->enable_5ghz ? "on" : "off");
			}
			kfree(nv);
			release_firmware(nvfw);
		}
	}

	/* Query permanent MAC address (CMD 0xc1, 12B payload) */
	eth_random_addr(w->mac_addr);
	{
		u8 addr_req[12] = { 0 };

		ret = wifi_send_cmd(w, CMD_ID_BASIC_CONFIG, 0,
				    addr_req, sizeof(addr_req),
				    resp, sizeof(resp), 2000);
		if (ret >= 14 && is_valid_ether_addr(resp + 8))
			ether_addr_copy(w->mac_addr, resp + 8);
	}

	/* Set basic config / native MAC address (CMD 0xc1, set=1, 12B) + enable HW TX CSUM offload */
	{
		struct cmd_csum_offload bcfg;

		memset(&bcfg, 0, sizeof(bcfg));
		ether_addr_copy(bcfg.mac_addr, w->mac_addr);
		bcfg.rx_csum = cpu_to_le16(0x0000);	/* keep SW RX check for now */
		bcfg.tx_csum = cpu_to_le16(0x0007);	/* IP + TCP + UDP */
		wifi_send_cmd(w, CMD_ID_BASIC_CONFIG, 1, &bcfg, sizeof(bcfg),
			      NULL, 0, 0);
	}

	/* Activate AIS STA network (CMD 0x15, 4B: net_type=0, active=1) */
	{
		u8 act[4] = { 0, 1, 0, 0 };

		wifi_send_cmd(w, CMD_ID_BSS_ACTIVATE_CTRL, 1, act, sizeof(act),
			      NULL, 0, 0);
	}

	/* Enable RX packet filter (CMD 0x0b, 4B: directed|mcast|bcast) */
	{
		__le32 rx_filter = cpu_to_le32(w->rx_filter);

		wifi_send_cmd(w, CMD_ID_SET_RX_FILTER, 1,
			      &rx_filter, sizeof(rx_filter), NULL, 0, 0);
	}

	/* Set regulatory domain (CMD 0x13, 56B): enable 2.4GHz (+ 5GHz if enabled) */
	{
		u8 dom[56] = { 0 };

		dom[0] = 'U'; dom[1] = 'E';	/* EU */
		/* Subband 0: 2.4GHz ch 1..13 */
		dom[4 + 0] = 0; dom[4 + 1] = 1; dom[4 + 2] = 1; dom[4 + 3] = 1; dom[4 + 4] = 13;
		if (w->enable_5ghz) {
			/* Subband 1: 5GHz UNII-1 ch 36,40,44,48 */
			dom[4 + 8] = 0; dom[4 + 9] = 2; dom[4 + 10] = 4; dom[4 + 11] = 36; dom[4 + 12] = 4;
			/* Subband 2: 5GHz UNII-2 ch 52,56,60,64 */
			dom[4 + 16] = 0; dom[4 + 17] = 2; dom[4 + 18] = 4; dom[4 + 19] = 52; dom[4 + 20] = 4;
			/* Subband 3: 5GHz UNII-2e ch 100..140 */
			dom[4 + 24] = 0; dom[4 + 25] = 2; dom[4 + 26] = 4; dom[4 + 27] = 100; dom[4 + 28] = 11;
			/* Subband 4: 5GHz UNII-3 ch 149..165 */
			dom[4 + 32] = 0; dom[4 + 33] = 2; dom[4 + 34] = 4; dom[4 + 35] = 149; dom[4 + 36] = 5;
		}
		wifi_send_cmd(w, CMD_ID_SET_DOMAIN_INFO, 1, dom, sizeof(dom),
			      NULL, 0, 0);
	}

	/* Set 2.4GHz TX power (CMD 0x28, 40B, units of 0.5 dBm -> 32 = 16 dBm) */
	{
		u8 pwr[40];

		memset(pwr, 32, sizeof(pwr));
		pwr[2] = 0;
		pwr[3] = 0;
		wifi_send_cmd(w, CMD_ID_SET_TX_POWER, 1, pwr, sizeof(pwr),
			      NULL, 0, 0);
	}

	w->fw_ready = true;
	return wifi_register_cfg80211(w);
}


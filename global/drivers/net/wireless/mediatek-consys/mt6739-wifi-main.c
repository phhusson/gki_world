// SPDX-License-Identifier: GPL-2.0-only
/* MT6739 Gen2 AHB Wi-Fi: netdev ops, module params, platform driver. */

#include "mt6739-wifi.h"

bool mt6739_wifi_force_5ghz;
module_param_named(force_5ghz, mt6739_wifi_force_5ghz, bool, 0644);
MODULE_PARM_DESC(force_5ghz,
		 "Force 5 GHz band even when disabled in factory NVRAM");

bool mt6739_wifi_use_dma = true;
module_param_named(dma, mt6739_wifi_use_dma, bool, 0644);
MODULE_PARM_DESC(dma,
		 "Use AP_DMA_HIF_0 (GDMA) for HIF transfers >= 64 bytes");

u32 mt6739_wifi_dma_con_tx;
module_param_named(dma_con_tx, mt6739_wifi_dma_con_tx, uint, 0644);
MODULE_PARM_DESC(dma_con_tx, "AP_DMA_HIF_0 CON value for TX transfers");

u32 mt6739_wifi_dma_con_rx;
module_param_named(dma_con_rx, mt6739_wifi_dma_con_rx, uint, 0644);
MODULE_PARM_DESC(dma_con_rx, "AP_DMA_HIF_0 CON value for RX transfers");

static int mt6739_net_open(struct net_device *ndev)
{
	netif_start_queue(ndev);
	return 0;
}

static int mt6739_net_stop(struct net_device *ndev)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)netdev_priv(ndev);

	netif_stop_queue(ndev);
	if (w->scan_req)
		mt6739_wifi_abort_scan(w->wiphy, &w->wdev);
	return 0;
}

static netdev_tx_t mt6739_net_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)netdev_priv(ndev);

	if (!READ_ONCE(w->connected) && !READ_ONCE(w->ap_client_connected)) {
		dev_kfree_skb(skb);
		ndev->stats.tx_dropped++;
		return NETDEV_TX_OK;
	}
	skb_queue_tail(&w->tx_q, skb);
	if (skb_queue_len(&w->tx_q) >= MT6739_TX_Q_HIGH_WATER)
		netif_stop_queue(ndev);
	schedule_work(&w->tx_work);
	return NETDEV_TX_OK;
}

static int mt6739_net_set_mac_address(struct net_device *ndev, void *addr)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)netdev_priv(ndev);
	struct sockaddr *sa = addr;
	u8 bcfg[12] = { 0 };

	if (READ_ONCE(w->connected))
		return -EBUSY;
	if (!is_valid_ether_addr(sa->sa_data))
		return -EADDRNOTAVAIL;

	eth_hw_addr_set(ndev, sa->sa_data);
	ether_addr_copy(w->mac_addr, sa->sa_data);
	if (w->fw_ready) {
		ether_addr_copy(bcfg, w->mac_addr);
		wifi_send_cmd(w, CMD_ID_BASIC_CONFIG, 1, bcfg, sizeof(bcfg),
			      NULL, 0, 0);
	}
	return 0;
}

static void mt6739_net_set_rx_mode(struct net_device *ndev)
{
	struct mt6739_wifi *w = *(struct mt6739_wifi **)netdev_priv(ndev);
	u32 filter = RX_FILTER_DIRECTED | RX_FILTER_MULTICAST | RX_FILTER_BROADCAST;
	struct netdev_hw_addr *ha;
	unsigned long flags;
	u32 count = 0;

	if (ndev->flags & IFF_PROMISC)
		filter |= RX_FILTER_PROMISCUOUS;
	if ((ndev->flags & IFF_ALLMULTI) ||
	    netdev_mc_count(ndev) > MT6739_MAX_MCAST_ADDRS)
		filter |= RX_FILTER_ALL_MULTICAST;

	spin_lock_irqsave(&w->mcast_lock, flags);
	if (netdev_mc_count(ndev) <= MT6739_MAX_MCAST_ADDRS) {
		netdev_for_each_mc_addr(ha, ndev) {
			if (count >= MT6739_MAX_MCAST_ADDRS)
				break;
			ether_addr_copy(w->mcast_addrs[count++], ha->addr);
		}
	}
	w->mcast_count = count;
	w->mcast_dirty = true;
	spin_unlock_irqrestore(&w->mcast_lock, flags);

	WRITE_ONCE(w->rx_filter, filter);
	if (w->fw_ready)
		schedule_work(&w->rx_mode_work);
}

const struct net_device_ops mt6739_netdev_ops = {
	.ndo_open = mt6739_net_open,
	.ndo_stop = mt6739_net_stop,
	.ndo_start_xmit = mt6739_net_xmit,
	.ndo_set_mac_address = mt6739_net_set_mac_address,
	.ndo_set_rx_mode = mt6739_net_set_rx_mode,
};

static ssize_t boot_store(struct device *dev, struct device_attribute *attr,
			  const char *buf, size_t count)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);
	int ret = wifi_boot(w);

	if (ret)
		dev_err(dev, "wifi_boot returned %d\n", ret);
	return count;
}
static DEVICE_ATTR_WO(boot);

static ssize_t dma_stats_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);

	return sysfs_emit(buf,
			  "enabled=%d dma_base=%d tx_dma=%llu rx_dma=%llu tx_pio=%llu rx_pio=%llu timeouts=%llu tc1=%d tc4=%d qlen=%u qstop=%d\n",
			  mt6739_wifi_use_dma, !!w->dma_base,
			  w->dma_tx_bytes, w->dma_rx_bytes,
			  w->pio_tx_bytes, w->pio_rx_bytes,
			  w->dma_timeouts,
			  READ_ONCE(w->tc1_credits), READ_ONCE(w->tc4_credits),
			  skb_queue_len(&w->tx_q),
			  w->ndev ? netif_queue_stopped(w->ndev) : -1);
}
static DEVICE_ATTR_RO(dma_stats);

static ssize_t link_quality_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);
	u8 resp[32] = { 0 };
	int ret;

	if (!w->fw_ready)
		return sysfs_emit(buf, "fw_not_ready\n");
	ret = wifi_send_cmd(w, CMD_ID_GET_LINK_QUALITY, 0,
			    NULL, 0, resp, sizeof(resp), 500);
	if (ret < 0)
		return sysfs_emit(buf, "err=%d\n", ret);
	return sysfs_emit(buf, "len=%d rssi=%d speed_500k=%u raw=%*ph\n",
			  ret, (s8)resp[8],
			  le16_to_cpup((const __le16 *)(resp + 10)),
			  min(ret, 24), resp);
}
static DEVICE_ATTR_RO(link_quality);

static ssize_t sta_stats_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);
	struct cmd_query_sta_stats req;
	u8 resp[48] = { 0 };
	int ret;

	if (!w->fw_ready || !READ_ONCE(w->connected))
		return sysfs_emit(buf, "disconnected\n");
	memset(&req, 0, sizeof(req));
	req.sta_rec_idx = 0;
	ether_addr_copy(req.mac_addr, w->bssid);
	ret = wifi_send_cmd(w, CMD_ID_QUERY_STA_STATS, 0,
			    &req, sizeof(req), resp, sizeof(resp), 500);
	if (ret < 0)
		return sysfs_emit(buf, "err=%d\n", ret);
	if (ret < 8 + 40)
		return sysfs_emit(buf, "short len=%d raw=%*ph\n",
				  ret, min(ret, 48), resp);
	return sysfs_emit(buf,
			  "len=%d valid=%u per=%u rcpi=%u speed_500k=%u tx_total=%u tx_fail=%u tx_retry=%u\n",
			  ret, resp[8 + 4] & 1, resp[8 + 18], resp[8 + 19],
			  le16_to_cpup((const __le16 *)(resp + 8 + 24)),
			  le32_to_cpup((const __le32 *)(resp + 8 + 28)),
			  le32_to_cpup((const __le32 *)(resp + 8 + 32)),
			  le32_to_cpup((const __le32 *)(resp + 8 + 36)));
}
static DEVICE_ATTR_RO(sta_stats);

static ssize_t rssi_monitor_show(struct device *dev,
				 struct device_attribute *attr, char *buf)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);

	return sysfs_emit(buf, "enable=%u max=%d min=%d\n",
			  w->rssi_mon.enable, w->rssi_mon.max_rssi,
			  w->rssi_mon.min_rssi);
}

static ssize_t rssi_monitor_store(struct device *dev,
				  struct device_attribute *attr,
				  const char *buf, size_t count)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);
	int en = 0, hi = -40, lo = -80;
	int n, ret;

	n = sscanf(buf, "%d %d %d", &en, &hi, &lo);
	if (n < 1)
		return -EINVAL;
	ret = wifi_set_rssi_monitor(w, en != 0, hi, lo);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_RW(rssi_monitor);

static ssize_t bt_coex_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);
	u8 ipc[24] = { 0 };
	size_t n = 0;
	int ret;

	while (n < sizeof(ipc) && *buf) {
		unsigned int byte;

		while (*buf == ' ' || *buf == '\t' || *buf == '\n')
			buf++;
		if (!*buf)
			break;
		if (sscanf(buf, "%2x", &byte) != 1)
			return -EINVAL;
		ipc[n++] = byte;
		while (*buf && *buf != ' ' && *buf != '\t' && *buf != '\n')
			buf++;
	}
	ret = wifi_set_bt_coex(w, ipc, n);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_WO(bt_coex);

static ssize_t keep_alive_store(struct device *dev,
				struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);
	int en = 0, idx = 0, consumed = 0;
	u32 period_ms = 0;
	u8 pkt[256];
	u16 plen = 0;
	int ret;

	if (sscanf(buf, "%d %d %n", &en, &idx, &consumed) < 2)
		return -EINVAL;
	if (!en) {
		ret = wifi_set_keep_alive(w, false, idx, NULL, 0, 0);
		return ret < 0 ? ret : count;
	}
	buf += consumed;
	if (sscanf(buf, "%u %n", &period_ms, &consumed) < 1)
		return -EINVAL;
	buf += consumed;
	while (plen < sizeof(pkt) && *buf) {
		unsigned int byte;

		while (*buf == ' ' || *buf == '\t' || *buf == '\n')
			buf++;
		if (!*buf)
			break;
		if (sscanf(buf, "%2x", &byte) != 1)
			return -EINVAL;
		pkt[plen++] = byte;
		while (*buf && *buf != ' ' && *buf != '\t' && *buf != '\n')
			buf++;
	}
	ret = wifi_set_keep_alive(w, true, idx, pkt, plen, period_ms);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_WO(keep_alive);

static ssize_t softap_show(struct device *dev,
			   struct device_attribute *attr, char *buf)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);

	return sysfs_emit(buf, "active=%d ch=%u ssid=%.*s\n",
			  w->ap_active, w->ap_channel,
			  w->ap_ssid_len, w->ap_ssid);
}

static ssize_t softap_store(struct device *dev,
			    struct device_attribute *attr,
			    const char *buf, size_t count)
{
	struct mt6739_wifi *w = dev_get_drvdata(dev);
	int en = 0, ch = 1;
	char ssid[33] = { 0 };
	int n, ret;

	n = sscanf(buf, "%d %d %32s", &en, &ch, ssid);
	if (n < 1)
		return -EINVAL;
	if (!en) {
		ret = wifi_stop_softap(w);
		return ret < 0 ? ret : count;
	}
	if (n < 3)
		return -EINVAL;
	ret = wifi_start_softap(w, ch, ssid, strlen(ssid), 100, 1, 0, NULL, 0,
				false);
	return ret < 0 ? ret : count;
}
static DEVICE_ATTR_RW(softap);

static struct attribute *mt6739_wifi_attrs[] = {
	&dev_attr_boot.attr,
	&dev_attr_dma_stats.attr,
	&dev_attr_link_quality.attr,
	&dev_attr_sta_stats.attr,
	&dev_attr_rssi_monitor.attr,
	&dev_attr_bt_coex.attr,
	&dev_attr_keep_alive.attr,
	&dev_attr_softap.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mt6739_wifi);

static const struct mt6739_wifi_soc mt6739_wifi_soc_data = {
	.name = "MT6739",
	.chip_id = WCIR_CHIP_ID_MT6739,
	.fw_name = "WIFI_RAM_CODE_6755",
	.nvram_name = "mt6739_wifi_nvram",
	.consys_power = mt6739_consys_wifi_power,
};

static const struct mt6739_wifi_soc mt8163_wifi_soc_data = {
	.name = "MT8163",
	.chip_id = WCIR_CHIP_ID_MT8163,
	.fw_name = "WIFI_RAM_CODE_8163",
	.nvram_name = "mt8163_wifi_nvram",
	.consys_power = mt8163_consys_wifi_power,
};

static int mt6739_wifi_probe(struct platform_device *pdev)
{
	struct mt6739_wifi *w;
	struct resource *res;

	w = devm_kzalloc(&pdev->dev, sizeof(*w), GFP_KERNEL);
	if (!w)
		return -ENOMEM;
	w->dev = &pdev->dev;
	w->rx_buf = devm_kmalloc(&pdev->dev, MT6739_RX_BUF_SIZE, GFP_KERNEL);
	if (!w->rx_buf)
		return -ENOMEM;

	mutex_init(&w->hif_lock);
	mutex_init(&w->cmd_lock);
	spin_lock_init(&w->credit_lock);
	spin_lock_init(&w->mcast_lock);
	init_waitqueue_head(&w->tx_credit_wq);
	init_completion(&w->cmd_done);
	init_completion(&w->auth_done);
	init_completion(&w->assoc_done);
	INIT_DELAYED_WORK(&w->scan_timeout_work, wifi_scan_timeout_fn);
	INIT_DELAYED_WORK(&w->roc_work, wifi_roc_timeout_fn);
	skb_queue_head_init(&w->tx_q);
	INIT_WORK(&w->tx_work, wifi_tx_work_fn);
	INIT_WORK(&w->rx_work, wifi_rx_work_fn);
	INIT_WORK(&w->rx_mode_work, wifi_rx_mode_work_fn);
	INIT_WORK(&w->bcn_timeout_work, wifi_bcn_timeout_fn);
	INIT_WORK(&w->ap_sta_work, wifi_ap_sta_work_fn);
	platform_set_drvdata(pdev, w);
	w->soc = of_device_get_match_data(&pdev->dev) ?: &mt6739_wifi_soc_data;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	w->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(w->base))
		return PTR_ERR(w->base);
	w->hif_phys = res->start;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 1);
	if (res) {
		w->dma_base = devm_ioremap_resource(&pdev->dev, res);
		if (IS_ERR(w->dma_base)) {
			dev_warn(&pdev->dev, "AP_DMA map failed: %ld\n",
				 PTR_ERR(w->dma_base));
			w->dma_base = NULL;
		} else {
			int ret;

			w->dma_clk = devm_clk_get_optional(&pdev->dev, "wifi-dma");
			if (IS_ERR(w->dma_clk))
				w->dma_clk = NULL;
			ret = clk_prepare_enable(w->dma_clk);
			if (ret)
				dev_warn(&pdev->dev, "wifi-dma clk enable failed: %d\n", ret);
			dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
			w->dma_buf = dmam_alloc_coherent(&pdev->dev,
							 MT6739_DMA_BUF_SIZE,
							 &w->dma_addr, GFP_KERNEL);
			if (!w->dma_buf)
				w->dma_base = NULL;
		}
	}

	w->vcn33 = regulator_get_optional(&pdev->dev, "vcn33");
	if (IS_ERR(w->vcn33)) {
		dev_warn(&pdev->dev, "vcn33 regulator get failed: %ld\n",
			 PTR_ERR(w->vcn33));
		w->vcn33 = NULL;
	}

	w->irq = platform_get_irq_optional(pdev, 0);
	dev_info(&pdev->dev, "%s Gen2 AHB Wi-Fi driver ready (irq=%d, dma=%d, fw=%s)\n",
		 w->soc->name, w->irq, !!w->dma_base, w->soc->fw_name);
	return 0;
}

static void mt6739_wifi_remove(struct platform_device *pdev)
{
	struct mt6739_wifi *w = platform_get_drvdata(pdev);

	if (w->fw_ready) {
		u8 act[4] = { 0, 0, 0, 0 };

		if (w->ap_active)
			wifi_stop_softap(w);
		if (READ_ONCE(w->connected)) {
			wifi_update_bss_info(w, false, false, false);
			wifi_ch_privilege(w, false, w->channel, w->bssid);
		}
		wifi_send_cmd(w, CMD_ID_BSS_ACTIVATE_CTRL, 1, act, sizeof(act),
			      NULL, 0, 0);
	}
	WRITE_ONCE(w->connected, false);
	w->fw_ready = false;
	wake_up_all(&w->tx_credit_wq);

	if (w->irq_enabled) {
		writel(WHLPCR_INT_EN_CLR, w->base + HIF_WHLPCR);
		disable_irq(w->irq);
		w->irq_enabled = false;
	}
	if (w->rx_thread) {
		kthread_stop(w->rx_thread);
		w->rx_thread = NULL;
	}

	cancel_delayed_work_sync(&w->scan_timeout_work);
	cancel_delayed_work_sync(&w->roc_work);
	cancel_work_sync(&w->tx_work);
	cancel_work_sync(&w->rx_work);
	cancel_work_sync(&w->rx_mode_work);
	cancel_work_sync(&w->bcn_timeout_work);
	cancel_work_sync(&w->ap_sta_work);
	skb_queue_purge(&w->tx_q);

	if (w->ndev) {
		unregister_netdev(w->ndev);
		free_netdev(w->ndev);
		w->ndev = NULL;
	}
	if (w->wiphy) {
		wiphy_unregister(w->wiphy);
		wiphy_free(w->wiphy);
		w->wiphy = NULL;
	}

	/*
	 * Do not send WMT FUNC_CTRL(subsys=3, on=0) here: on MT6739 it leaves
	 * WCIR_WLAN_READY set while tearing down the RX path, breaking warm
	 * rmmod/insmod reloads. Leave the firmware running for the next probe,
	 * and do not drop vcn33 underneath running firmware.
	 */
	if (w->vcn33_enabled && !(readl(w->base + HIF_WCIR) & WCIR_WLAN_READY)) {
		regulator_disable(w->vcn33);
		w->vcn33_enabled = false;
	}
	/*
	 * Only release the consumer handle when vcn33 is not held enabled;
	 * devm_regulator_put() warns on _regulator_put() if enable_count > 0.
	 */
	if (w->vcn33 && !w->vcn33_enabled) {
		regulator_put(w->vcn33);
		w->vcn33 = NULL;
	}
	clk_disable_unprepare(w->dma_clk);
}

static const struct of_device_id mt6739_wifi_of_match[] = {
	{ .compatible = "mediatek,wifi", .data = &mt6739_wifi_soc_data },
	{ .compatible = "mediatek,mt6739-wifi", .data = &mt6739_wifi_soc_data },
	{ .compatible = "mediatek,mt8163-wifi", .data = &mt8163_wifi_soc_data },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6739_wifi_of_match);

static struct platform_driver mt6739_wifi_driver = {
	.probe = mt6739_wifi_probe,
	.remove = mt6739_wifi_remove,
	.driver = {
		.name = "mt6739-wifi",
		.of_match_table = mt6739_wifi_of_match,
		.dev_groups = mt6739_wifi_groups,
	},
};
module_platform_driver(mt6739_wifi_driver);

MODULE_DESCRIPTION("MediaTek MT6739 Gen2 AHB Wi-Fi driver");
MODULE_LICENSE("GPL");

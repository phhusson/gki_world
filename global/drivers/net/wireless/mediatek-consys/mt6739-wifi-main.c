// SPDX-License-Identifier: GPL-2.0-only
/* MT6739 Gen2 AHB Wi-Fi: netdev ops, module params, platform driver. */

#include "mt6739-wifi.h"

bool mt6739_wifi_force_5ghz;
module_param_named(force_5ghz, mt6739_wifi_force_5ghz, bool, 0644);
MODULE_PARM_DESC(force_5ghz,
		 "Force 5 GHz band even when disabled in factory NVRAM");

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

	if (!READ_ONCE(w->connected)) {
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

	if (ndev->flags & IFF_PROMISC)
		filter |= RX_FILTER_PROMISCUOUS;
	if (ndev->flags & IFF_ALLMULTI)
		filter |= RX_FILTER_ALL_MULTICAST;

	if (filter != READ_ONCE(w->rx_filter)) {
		WRITE_ONCE(w->rx_filter, filter);
		if (w->fw_ready)
			schedule_work(&w->rx_mode_work);
	}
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

static struct attribute *mt6739_wifi_attrs[] = {
	&dev_attr_boot.attr,
	NULL,
};
ATTRIBUTE_GROUPS(mt6739_wifi);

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
	init_waitqueue_head(&w->tx_credit_wq);
	init_completion(&w->cmd_done);
	init_completion(&w->auth_done);
	init_completion(&w->assoc_done);
	INIT_DELAYED_WORK(&w->scan_timeout_work, wifi_scan_timeout_fn);
	skb_queue_head_init(&w->tx_q);
	INIT_WORK(&w->tx_work, wifi_tx_work_fn);
	INIT_WORK(&w->rx_mode_work, wifi_rx_mode_work_fn);
	INIT_WORK(&w->bcn_timeout_work, wifi_bcn_timeout_fn);
	platform_set_drvdata(pdev, w);

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	w->base = devm_ioremap_resource(&pdev->dev, res);
	if (IS_ERR(w->base))
		return PTR_ERR(w->base);

	w->irq = platform_get_irq_optional(pdev, 0);
	dev_info(&pdev->dev, "MT6739 Gen2 AHB Wi-Fi driver ready (irq=%d)\n",
		 w->irq);
	return 0;
}

static void mt6739_wifi_remove(struct platform_device *pdev)
{
	struct mt6739_wifi *w = platform_get_drvdata(pdev);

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
	cancel_work_sync(&w->tx_work);
	cancel_work_sync(&w->rx_mode_work);
	cancel_work_sync(&w->bcn_timeout_work);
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

	mt6739_consys_wifi_power(false);
}

static const struct of_device_id mt6739_wifi_of_match[] = {
	{ .compatible = "mediatek,wifi" },
	{ .compatible = "mediatek,mt6739-wifi" },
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

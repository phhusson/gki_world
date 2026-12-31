/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _BTCG2900_H
#define _BTCG2900_H

#include <linux/types.h>

struct btcg2900_dev;
struct device;
struct sk_buff;

int btcg2900_fm_acquire_v4l2(struct btcg2900_dev *bdev);
void btcg2900_fm_release_v4l2(struct btcg2900_dev *bdev);
bool btcg2900_is_powered(struct btcg2900_dev *bdev);
struct device *btcg2900_dev(struct btcg2900_dev *bdev);
int btcg2900_fm_send_pkt(struct btcg2900_dev *bdev, const u8 *data, size_t len);
int btcg2900_hci_vs_cmd(struct btcg2900_dev *bdev, u16 opcode,
			const u8 *params, u8 plen);

#if IS_ENABLED(CONFIG_VIDEO_DEV)
struct btcg2900_radio;

int btcg2900_radio_register(struct btcg2900_dev *bdev,
			    struct btcg2900_radio **out);
void btcg2900_radio_unregister(struct btcg2900_radio *radio);
void btcg2900_radio_rx_pkt(struct btcg2900_radio *radio, struct sk_buff *skb);
void btcg2900_radio_hci_down(struct btcg2900_radio *radio);
#else
struct btcg2900_radio;

static inline int btcg2900_radio_register(struct btcg2900_dev *bdev,
					  struct btcg2900_radio **out)
{
	*out = NULL;
	return 0;
}

static inline void btcg2900_radio_unregister(struct btcg2900_radio *radio) {}
static inline void btcg2900_radio_rx_pkt(struct btcg2900_radio *radio,
					 struct sk_buff *skb)
{
	kfree_skb(skb);
}
static inline void btcg2900_radio_hci_down(struct btcg2900_radio *radio) {}
#endif

#endif /* _BTCG2900_H */

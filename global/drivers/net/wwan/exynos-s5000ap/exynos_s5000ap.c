// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos9820 Shannon 5000 (s5000ap) integrated cellular modem driver
 *
 * Implements PMUCAL CP power/reset, EL3 SMC firmware authentication,
 * AP<->CP shared-memory mailbox (mcu_ipc), MIPI-LLI SBD ring buffers,
 * SIPC5 FMT/RFS character devices (/dev/umts_boot0, /dev/umts_ipc0,
 * /dev/umts_rfs0), and raw-IP WWAN netdev (rmnet0).
 */

#include <linux/arm-smccc.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/if_arp.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/skbuff.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

/* Exynos9820 EL3 SMC IDs */
#define EXYNOS_SMC_CP_CTRL		0x82000700UL
#define EXYNOS_SMC_SSS_CLK		0x82001011UL
#define SSS_CLK_ENABLE			0
#define SSS_CLK_DISABLE			1
#define PMUCAL_CP_READ_CTRL		3
#define PMUCAL_CP_WRITE_CTRL		4
#define PMUCAL_CP_CTRL_S		0
#define CP_CHECK_SIGN_NOT_FINISH	0x100
#define MODE_CP_CHECK_CONTINUE		0x8

/* PMU CP offsets (base 0x15860000) */
#define PMU_CP_CONFIGURATION		0x3000
#define PMU_CP_STATUS			0x3004
#define PMU_CP_OUT			0x3020
#define PMU_CP_IN			0x3024

/* MCU_IPC mailbox offsets (base 0x15920000) */
#define MBOX_MCUCTLR			0x00
#define MBOX_INTGR0			0x08
#define MBOX_INTCR0			0x0c
#define MBOX_INTMR0			0x10
#define MBOX_INTSR0			0x14
#define MBOX_INTGR1			0x1c
#define MBOX_ISSR(n)			(0x80 + ((n) * 4))

#define MBX_AP2CP_MSG			0
#define MBX_CP2AP_MSG			1
#define MBX_AP2CP_STATUS		2
#define MBX_CP2AP_STATUS		3

/* Mailbox interrupt bitmasks (SIPC5 / SBD) */
#define MASK_INT_VALID			0x0080
#define MASK_CMD_VALID			0x0040
#define MASK_CMD_FIELD			0x003F
#define MASK_SEND_FMT			0x0002
#define MASK_SEND_DATA			0x0001

#define SIPC5_CH_BOOT_0			215
#define LEGACY_RAW_TX_HEAD		0x0018
#define LEGACY_RAW_TX_TAIL		0x001c
#define LEGACY_RAW_RX_HEAD		0x0020
#define LEGACY_RAW_RX_TAIL		0x0024
#define LEGACY_RAW_TX_BUFF		0x003000
#define LEGACY_RAW_RX_BUFF		0x200000
#define LEGACY_RAW_TX_BUFF_SZ		0x1fd000
#define LEGACY_RAW_RX_BUFF_SZ		0x200000

#define CMD_INIT_START			0x0001
#define CMD_INIT_END			0x0002
#define CMD_REQ_ACTIVE			0x0003
#define CMD_RES_ACTIVE			0x0004
#define CMD_REQ_TIME_SYNC		0x0005
#define CMD_CRASH_RESET			0x0007
#define CMD_PHONE_START			0x0008
#define CMD_CRASH_EXIT			0x0009
#define CMD_PIF_INIT_DONE		0x000D

/* SHMEM layout (within 0xf0000000, total 0x0b900000) */
#define SHM_CP_SIZE			0x07800000U
#define SHM_IPC_OFFSET			0x0b200000U
#define SHM_IPC_SIZE			0x00500000U

#define MEM_IPC_MAGIC			0x000000AAU
#define MEM_BOOT_MAGIC			0x424F4F54U
#define MEM_CRASH_MAGIC			0xDEADDEADU

/* SBD descriptor layout inside IPC region */
#define SBD_MAX_LINK_CHANNELS		32
#define SBD_DESC_RGN_OFFSET		0x00000800U
#define SBD_DESC_RGN_SIZE		0x0000F800U
#define SBD_BUFF_RGN_OFFSET		0x00010000U
#define SBD_UL				0
#define SBD_DL				1
#define SBD_ULDL			2

/* SIPC5 channels */
#define SIPC5_START_MASK		0xF8
#define SIPC5_CH_RMNET0			10
#define SIPC5_CH_RMNET1			11
#define SIPC5_CH_FMT_0			235
#define SIPC5_CH_RFS_0			245

/* Userspace ioctls on /dev/umts_boot0 */
struct s5000ap_sec_req {
	u32 mode;
	u32 param2;
	u32 param3;
};

struct s5000ap_load_req {
	u32 cp_offset;
	u32 size;
	u64 user_ptr;
};

#define S5000AP_IOC_MAGIC		'M'
#define S5000AP_IOC_LOAD		_IOW(S5000AP_IOC_MAGIC, 1, struct s5000ap_load_req)
#define S5000AP_IOC_SEC_REQ		_IOW(S5000AP_IOC_MAGIC, 2, struct s5000ap_sec_req)
#define S5000AP_IOC_BOOT_ON		_IO(S5000AP_IOC_MAGIC, 3)
#define S5000AP_IOC_WAIT_ONLINE		_IOW(S5000AP_IOC_MAGIC, 4, u32)
#define S5000AP_IOC_POWER_OFF		_IO(S5000AP_IOC_MAGIC, 5)
#define S5000AP_IOC_GET_STATE		_IOR(S5000AP_IOC_MAGIC, 6, u32)

enum s5000ap_state {
	S5000AP_OFFLINE = 0,
	S5000AP_BOOTING,
	S5000AP_ONLINE,
	S5000AP_CRASHED,
};

struct __packed sbd_rb_desc {
	u16 ch;
	u16 reserved;
	u16 direction;
	u16 signaling;
	u32 sig_mask;
	u16 length;
	u16 id;
	u16 buff_size;
	u16 payload_offset;
};

struct __packed sbd_rb_channel {
	u32 ul_rbd_offset;
	u32 ul_sbdv_offset;
	u32 dl_rbd_offset;
	u32 dl_sbdv_offset;
};

struct __packed sbd_global_desc {
	u32 version;
	u32 num_channels;
	u32 rbps_offset;
	struct sbd_rb_channel rb_ch[SBD_MAX_LINK_CHANNELS];
	struct sbd_rb_desc rb_desc[SBD_MAX_LINK_CHANNELS][SBD_ULDL];
};

struct s5000ap_rb {
	u16 id;
	u16 ch;
	u16 dir;
	u16 len;
	u16 buff_size;
	bool lnk_hdr;
	bool zerocopy;
	u16 zc_pre_rp;
	u16 __iomem *rp;
	u16 __iomem *wp;
	u32 __iomem *addr_v;
	u32 __iomem *size_v;
	void __iomem *buff_rgn;
	spinlock_t lock;
};

struct s5000ap_ch_cfg {
	u16 ch;
	u16 ul_len;
	u16 dl_len;
	u16 ul_buff_size;
	u16 dl_buff_size;
	bool lnk_hdr;
	bool dl_zerocopy;
};

static const struct s5000ap_ch_cfg s5000ap_channels[] = {
	{ SIPC5_CH_FMT_0,  32, 32, 2048, 2048, true,  false }, /* id 0: umts_ipc0 */
	{ SIPC5_CH_RFS_0,  32, 32, 2048, 2048, true,  false }, /* id 1: umts_rfs0 */
	{ SIPC5_CH_RMNET0, 64, 64, 2048, 2048, false, false }, /* id 2: multipdp_hiprio (ch 10) */
	{ SIPC5_CH_RMNET1, 64, 64, 2048,    8, false, true  }, /* id 3: multipdp normal (ch 11, ZC DL) */
};

#define NUM_SBD_CHANNELS	ARRAY_SIZE(s5000ap_channels)

struct s5000ap_dev {
	struct device *dev;
	void __iomem *mbox;
	void __iomem *ap2cp_cfg;
	void __iomem *pmu;
	int mbox_irq;

	phys_addr_t shm_phys;
	size_t shm_size;
	void __iomem *cp_base;
	void __iomem *ipc_base;

	bool cp_inited;
	atomic_t state;
	struct completion init_cmpl;

	struct s5000ap_rb rb[NUM_SBD_CHANNELS][SBD_ULDL];
	struct sk_buff_head fmt_rxq;
	struct sk_buff_head rfs_rxq;
	wait_queue_head_t fmt_wq;
	wait_queue_head_t rfs_wq;

	struct miscdevice boot_misc;
	struct miscdevice fmt_misc;
	struct miscdevice rfs_misc;
	struct net_device *rmnet0;

	spinlock_t mbox_lock;
};

struct s5000ap_net_priv {
	struct s5000ap_dev *mdev;
	int rb_id;
};

static struct s5000ap_dev *g_mdev;

static unsigned long exynos_smc_call(unsigned long cmd, unsigned long a1,
				     unsigned long a2, unsigned long a3)
{
	struct arm_smccc_res res;

	arm_smccc_smc(cmd, a1, a2, a3, 0, 0, 0, 0, &res);
	return res.a0;
}

static void mbox_send_int(struct s5000ap_dev *mdev, u16 val)
{
	unsigned long flags;

	spin_lock_irqsave(&mdev->mbox_lock, flags);
	writel(val, mdev->mbox + MBOX_ISSR(MBX_AP2CP_MSG));
	writel(BIT(0), mdev->mbox + MBOX_INTGR1);
	spin_unlock_irqrestore(&mdev->mbox_lock, flags);
}

static inline u16 cmd2int(u16 cmd)
{
	return MASK_INT_VALID | MASK_CMD_VALID | (cmd & MASK_CMD_FIELD);
}

static int pmucal_cp_status(struct s5000ap_dev *mdev)
{
	return (readl(mdev->pmu + PMU_CP_STATUS) & BIT(0)) ? 1 : 0;
}

static int pmucal_cp_init(struct s5000ap_dev *mdev)
{
	unsigned long lo, hi;
	u32 val;
	int i;

	lo = exynos_smc_call(EXYNOS_SMC_CP_CTRL, PMUCAL_CP_READ_CTRL,
			     0, PMUCAL_CP_CTRL_S);
	hi = exynos_smc_call(EXYNOS_SMC_CP_CTRL, PMUCAL_CP_READ_CTRL,
			     1, PMUCAL_CP_CTRL_S);
	if ((lo & 0xffff) || (hi & 0xffff)) {
		dev_err(mdev->dev, "CP_CTRL_S read failed: lo=0x%lx hi=0x%lx\n",
			lo, hi);
		return -EIO;
	}
	val = (((hi >> 16) & 0xffff) << 16) | ((lo >> 16) & 0xffff);
	val |= BIT(3);
	exynos_smc_call(EXYNOS_SMC_CP_CTRL, PMUCAL_CP_WRITE_CTRL,
			val, PMUCAL_CP_CTRL_S);

	val = readl(mdev->pmu + PMU_CP_CONFIGURATION);
	writel(val | BIT(0), mdev->pmu + PMU_CP_CONFIGURATION);

	for (i = 0; i < 1000; i++) {
		if (readl(mdev->pmu + PMU_CP_STATUS) & BIT(0))
			break;
		udelay(10);
	}
	if (!(readl(mdev->pmu + PMU_CP_STATUS) & BIT(0))) {
		dev_err(mdev->dev, "CP_STATUS timeout\n");
		return -ETIMEDOUT;
	}

	for (i = 0; i < 1000; i++) {
		if (readl(mdev->pmu + PMU_CP_IN) & BIT(4))
			break;
		udelay(10);
	}
	if (!(readl(mdev->pmu + PMU_CP_IN) & BIT(4))) {
		dev_err(mdev->dev, "CP_IN timeout (0x%08x)\n",
			readl(mdev->pmu + PMU_CP_IN));
		return -ETIMEDOUT;
	}

	dev_info(mdev->dev, "PMUCAL CP init OK (status=0x%08x in=0x%08x)\n",
		 readl(mdev->pmu + PMU_CP_STATUS),
		 readl(mdev->pmu + PMU_CP_IN));
	return 0;
}

static void pmucal_cp_reset_assert(struct s5000ap_dev *mdev)
{
	u32 val;
	int i;

	val = readl(mdev->pmu + PMU_CP_OUT);
	writel(val | BIT(16), mdev->pmu + PMU_CP_OUT);

	val = readl(mdev->pmu + PMU_CP_CONFIGURATION);
	writel(val & ~BIT(0), mdev->pmu + PMU_CP_CONFIGURATION);

	for (i = 0; i < 1000; i++) {
		if (!(readl(mdev->pmu + PMU_CP_STATUS) & BIT(0)))
			break;
		udelay(10);
	}
}

static void sbd_init_descriptors(struct s5000ap_dev *mdev)
{
	void __iomem *ipc = mdev->ipc_base;
	u32 desc_off = SBD_DESC_RGN_OFFSET;
	u32 buff_off = SBD_BUFF_RGN_OFFSET;
	struct sbd_global_desc __iomem *g_desc;
	u16 __iomem *rbps;
	u32 rbps_off;
	int i, dir;

	memset_io(ipc + SBD_DESC_RGN_OFFSET, 0, SBD_DESC_RGN_SIZE);

	g_desc = ipc + desc_off;
	desc_off += sizeof(struct sbd_global_desc);

	rbps_off = desc_off;
	rbps = ipc + rbps_off;
	desc_off += sizeof(u16) * SBD_ULDL * 2 * NUM_SBD_CHANNELS;

	writel(1, &g_desc->version);
	writel(NUM_SBD_CHANNELS, &g_desc->num_channels);
	writel(rbps_off, &g_desc->rbps_offset);

	for (i = 0; i < NUM_SBD_CHANNELS; i++) {
		const struct s5000ap_ch_cfg *cfg = &s5000ap_channels[i];
		struct sbd_rb_channel __iomem *rb_ch = &g_desc->rb_ch[i];

		for (dir = 0; dir < SBD_ULDL; dir++) {
			struct s5000ap_rb *rb = &mdev->rb[i][dir];
			struct sbd_rb_desc __iomem *rbd = &g_desc->rb_desc[i][dir];
			u16 len = (dir == SBD_UL) ? cfg->ul_len : cfg->dl_len;
			u16 bsz = (dir == SBD_UL) ? cfg->ul_buff_size : cfg->dl_buff_size;
			u32 sbdv_off = desc_off;
			u32 rbd_off = (u32)((u8 __iomem *)rbd - (u8 __iomem *)ipc);
			int j;

			rb->id = i;
			rb->ch = cfg->ch;
			rb->dir = dir;
			rb->len = len;
			rb->buff_size = bsz;
			rb->lnk_hdr = cfg->lnk_hdr;
			rb->zerocopy = (dir == SBD_DL) && cfg->dl_zerocopy;
			rb->zc_pre_rp = 0;
			rb->rp = rbps + (dir * 2 + 0) * NUM_SBD_CHANNELS + i;
			rb->wp = rbps + (dir * 2 + 1) * NUM_SBD_CHANNELS + i;
			writew(rb->zerocopy ? (len - 1) : 0, rb->rp);
			writew(0, rb->wp);

			rb->addr_v = ipc + desc_off;
			desc_off += len * sizeof(u32);
			rb->size_v = ipc + desc_off;
			desc_off += len * sizeof(u32);

			rb->buff_rgn = ipc + buff_off;
			for (j = 0; j < len; j++) {
				u32 slot_off = buff_off + j * bsz;

				writel(slot_off, &rb->addr_v[j]);
				writel(0, &rb->size_v[j]);
				if (rb->zerocopy) {
					/* Point CP to 2 KiB cell in 2 MiB ZMB region (ipc + 0x500000) */
					u64 zmb_off = (u64)SHM_IPC_SIZE + (u64)j * 2048ULL;
					writeq(zmb_off, ipc + slot_off);
				}
			}
			buff_off += len * bsz;

			writew(cfg->ch, &rbd->ch);
			writew(0, &rbd->reserved);
			writew(dir, &rbd->direction);
			writew(1, &rbd->signaling);
			writel(MASK_INT_VALID | MASK_SEND_DATA, &rbd->sig_mask);
			writew(len, &rbd->length);
			writew(i, &rbd->id);
			writew(bsz, &rbd->buff_size);
			writew(0, &rbd->payload_offset);

			if (dir == SBD_UL) {
				writel(rbd_off, &rb_ch->ul_rbd_offset);
				writel(sbdv_off, &rb_ch->ul_sbdv_offset);
			} else {
				writel(rbd_off, &rb_ch->dl_rbd_offset);
				writel(sbdv_off, &rb_ch->dl_sbdv_offset);
			}
		}
	}

	wmb();
	writel(MEM_IPC_MAGIC, ipc + 0x0);
	writel(1, ipc + 0x4);
	wmb();
}

static void sbd_reset_pointers(struct s5000ap_dev *mdev)
{
	int i, dir;

	for (i = 0; i < NUM_SBD_CHANNELS; i++) {
		for (dir = 0; dir < SBD_ULDL; dir++) {
			struct s5000ap_rb *rb = &mdev->rb[i][dir];

			if (rb->rp)
				writew(rb->zerocopy ? (rb->len - 1) : 0, rb->rp);
			if (rb->wp)
				writew(0, rb->wp);
			rb->zc_pre_rp = 0;
		}
	}
	wmb();
	writel(MEM_IPC_MAGIC, mdev->ipc_base + 0x0);
	writel(1, mdev->ipc_base + 0x4);
	wmb();
}

static int sbd_tx_frame(struct s5000ap_dev *mdev, int rb_id,
			const u8 *data, size_t len)
{
	struct s5000ap_rb *rb = &mdev->rb[rb_id][SBD_UL];
	unsigned long flags;
	u16 rp, wp, next_wp;
	size_t total = rb->lnk_hdr ? (len + 4) : len;
	void __iomem *dst;

	if (atomic_read(&mdev->state) != S5000AP_ONLINE)
		return -ENETDOWN;
	if (total > rb->buff_size)
		return -EMSGSIZE;

	spin_lock_irqsave(&rb->lock, flags);
	rp = readw(rb->rp);
	wp = readw(rb->wp);
	next_wp = (wp + 1) % rb->len;
	if (next_wp == rp) {
		spin_unlock_irqrestore(&rb->lock, flags);
		return -EBUSY;
	}

	dst = mdev->ipc_base + readl(&rb->addr_v[wp]);
	if (rb->lnk_hdr) {
		u8 hdr[4] = {
			SIPC5_START_MASK,
			(u8)rb->ch,
			(u8)(total & 0xff),
			(u8)((total >> 8) & 0xff),
		};
		memcpy_toio(dst, hdr, 4);
		memcpy_toio(dst + 4, data, len);
	} else {
		memcpy_toio(dst, data, len);
	}
	if (!rb->lnk_hdr)
		writel(((u32)SIPC5_CH_RMNET0 << 16) | (u32)total, &rb->size_v[wp]);
	else
		writel((u32)total, &rb->size_v[wp]);
	wmb();
	writew(next_wp, rb->wp);
	wmb();
	spin_unlock_irqrestore(&rb->lock, flags);

	mbox_send_int(mdev, MASK_INT_VALID | MASK_SEND_DATA);
	return 0;
}

static void sbd_rx_drain(struct s5000ap_dev *mdev)
{
	int i;

	for (i = 0; i < NUM_SBD_CHANNELS; i++) {
		struct s5000ap_rb *rb = &mdev->rb[i][SBD_DL];
		u16 rp, wp;

		if (!rb->rp || !rb->wp)
			continue;

		if (rb->zerocopy) {
			u16 out = rb->zc_pre_rp;

			wp = readw(rb->wp);
			rmb();

			while (out != wp && out < rb->len) {
				u32 raw_sz = readl(&rb->size_v[out]);
				u32 sz = raw_sz & 0xffff;
				u64 data_off = readq(mdev->ipc_base + readl(&rb->addr_v[out]));

				if (sz > 0 && sz <= 2048 &&
				    data_off >= SHM_IPC_SIZE &&
				    data_off + sz <= mdev->shm_size - SHM_IPC_OFFSET &&
				    mdev->rmnet0) {
					struct sk_buff *skb = netdev_alloc_skb(mdev->rmnet0, sz);

					if (skb) {
						u8 ver;

						memcpy_fromio(skb_put(skb, sz),
							      mdev->ipc_base + data_off, sz);
						ver = skb->data[0] >> 4;
						skb->dev = mdev->rmnet0;
						skb->protocol = (ver == 6) ?
							htons(ETH_P_IPV6) : htons(ETH_P_IP);
						skb_reset_mac_header(skb);
						skb_reset_network_header(skb);
						skb_reset_transport_header(skb);
						mdev->rmnet0->stats.rx_packets++;
						mdev->rmnet0->stats.rx_bytes += sz;
						netif_rx(skb);
					}
				}

				out = (out + 1) % rb->len;
				rb->zc_pre_rp = out;
				rp = (readw(rb->rp) + 1) % rb->len;
				writew(rp, rb->rp);
				wmb();
				wp = readw(rb->wp);
				rmb();
			}
			continue;
		}

		rp = readw(rb->rp);
		wp = readw(rb->wp);
		rmb();

		while (rp != wp && rp < rb->len) {
			u32 raw_sz = readl(&rb->size_v[rp]);
			u32 sz = raw_sz & 0xffff;
			void __iomem *src = mdev->ipc_base + readl(&rb->addr_v[rp]);

			if (sz > 0 && sz <= rb->buff_size) {
				if (rb->lnk_hdr) {
					if (sz > 4) {
						u32 pay_len = sz - 4;
						struct sk_buff *skb = alloc_skb(pay_len, GFP_ATOMIC);

						if (skb) {
							memcpy_fromio(skb_put(skb, pay_len),
								      src + 4, pay_len);
							if (rb->ch == SIPC5_CH_FMT_0) {
								skb_queue_tail(&mdev->fmt_rxq, skb);
								wake_up_interruptible(&mdev->fmt_wq);
							} else if (rb->ch == SIPC5_CH_RFS_0) {
								skb_queue_tail(&mdev->rfs_rxq, skb);
								wake_up_interruptible(&mdev->rfs_wq);
							} else {
								dev_kfree_skb_any(skb);
							}
						}
					}
				} else if (rb->ch == SIPC5_CH_RMNET0 && mdev->rmnet0) {
					struct sk_buff *skb = netdev_alloc_skb(mdev->rmnet0, sz);

					if (skb) {
						u8 ver;

						memcpy_fromio(skb_put(skb, sz), src, sz);
						ver = skb->data[0] >> 4;
						skb->dev = mdev->rmnet0;
						skb->protocol = (ver == 6) ?
							htons(ETH_P_IPV6) : htons(ETH_P_IP);
						skb_reset_mac_header(skb);
						skb_reset_network_header(skb);
						skb_reset_transport_header(skb);
						mdev->rmnet0->stats.rx_packets++;
						mdev->rmnet0->stats.rx_bytes += sz;
						netif_rx(skb);
					}
				}
			}

			rp = (rp + 1) % rb->len;
			writew(rp, rb->rp);
			wmb();
			wp = readw(rb->wp);
			rmb();
		}
	}
}

static irqreturn_t s5000ap_mbox_irq(int irq, void *data)
{
	struct s5000ap_dev *mdev = data;
	u32 status = readl(mdev->mbox + MBOX_INTSR0) & 0xffff0000;
	u32 msg = readl(mdev->mbox + MBOX_ISSR(MBX_CP2AP_MSG));

	if (status)
		writel(status, mdev->mbox + MBOX_INTCR0);

	/* Bit 16 (irq 0) is CP2AP_MSG */
	if (status & BIT(16)) {
		u16 m = msg & 0xffff;

		if ((m & MASK_INT_VALID) && (m & MASK_CMD_VALID)) {
			u16 cmd = m & MASK_CMD_FIELD;

			switch (cmd) {
			case CMD_INIT_START:
				dev_info(mdev->dev, "CP -> AP: CMD_INIT_START\n");
				sbd_init_descriptors(mdev);
				mbox_send_int(mdev, cmd2int(CMD_PIF_INIT_DONE));
				dev_info(mdev->dev, "AP -> CP: CMD_PIF_INIT_DONE\n");
				break;
			case CMD_PHONE_START:
				dev_info(mdev->dev, "CP -> AP: CMD_PHONE_START\n");
				if (atomic_read(&mdev->state) != S5000AP_ONLINE) {
					sbd_reset_pointers(mdev);
					atomic_set(&mdev->state, S5000AP_ONLINE);
					if (mdev->rmnet0)
						netif_carrier_on(mdev->rmnet0);
					complete_all(&mdev->init_cmpl);
				}
				mbox_send_int(mdev, cmd2int(CMD_INIT_END));
				dev_info(mdev->dev, "AP -> CP: CMD_INIT_END (ONLINE)\n");
				break;
			case CMD_REQ_ACTIVE:
				mbox_send_int(mdev, cmd2int(CMD_RES_ACTIVE));
				break;
			case CMD_CRASH_RESET:
			case CMD_CRASH_EXIT:
				dev_err(mdev->dev, "CP -> AP: CRASH cmd=0x%x\n", cmd);
				atomic_set(&mdev->state, S5000AP_CRASHED);
				if (mdev->rmnet0)
					netif_carrier_off(mdev->rmnet0);
				complete_all(&mdev->init_cmpl);
				break;
			default:
				dev_dbg(mdev->dev, "CP -> AP: cmd=0x%x\n", cmd);
				break;
			}
		} else if (m & MASK_INT_VALID) {
			sbd_rx_drain(mdev);
		}
	}

	return IRQ_HANDLED;
}

/* /dev/umts_boot0 file operations */
static long boot_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct s5000ap_dev *mdev = g_mdev;
	int ret = 0;

	switch (cmd) {
	case S5000AP_IOC_LOAD: {
		struct s5000ap_load_req req;
		void *kbuf;
		size_t chunk, done = 0;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if ((u64)req.cp_offset + req.size > mdev->shm_size)
			return -EINVAL;

		kbuf = kmalloc(SZ_64K, GFP_KERNEL);
		if (!kbuf)
			return -ENOMEM;

		while (done < req.size) {
			chunk = min_t(size_t, SZ_64K, req.size - done);
			if (copy_from_user(kbuf,
					   (const void __user *)(uintptr_t)(req.user_ptr + done),
					   chunk)) {
				kfree(kbuf);
				return -EFAULT;
			}
			memcpy_toio(mdev->cp_base + req.cp_offset + done, kbuf, chunk);
			done += chunk;
		}
		wmb();
		kfree(kbuf);
		return 0;
	}
	case S5000AP_IOC_SEC_REQ: {
		struct s5000ap_sec_req req;
		unsigned long mode, err;
		u32 tries = 0;

		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;

		if (!mdev->cp_inited) {
			if (pmucal_cp_status(mdev) == 0) {
				ret = pmucal_cp_init(mdev);
				if (ret)
					return ret;
			}
			mdev->cp_inited = true;
		}

		mode = req.mode;
		if (mode == 0)
			mode |= (u32)mdev->shm_phys;

		exynos_smc_call(EXYNOS_SMC_SSS_CLK, SSS_CLK_ENABLE, 0, 0);
		err = exynos_smc_call(EXYNOS_SMC_CP_CTRL, mode, req.param2, req.param3);
		while (err == CP_CHECK_SIGN_NOT_FINISH && tries < 0x1000) {
			tries++;
			err = exynos_smc_call(EXYNOS_SMC_CP_CTRL,
					      MODE_CP_CHECK_CONTINUE, 0, 0);
		}
		exynos_smc_call(EXYNOS_SMC_SSS_CLK, SSS_CLK_DISABLE, 0, 0);

		dev_info(mdev->dev,
			 "CP security_req mode=0x%lx p2=0x%x p3=0x%x -> 0x%lx (tries=%u)\n",
			 mode, req.param2, req.param3, err, tries);
		return err ? -EACCES : 0;
	}
	case S5000AP_IOC_BOOT_ON: {
		int i;
		u32 ap_status;

		reinit_completion(&mdev->init_cmpl);
		atomic_set(&mdev->state, S5000AP_BOOTING);

		for (i = 0; i < 64; i++)
			writel(0, mdev->mbox + MBOX_ISSR(i));

		/* pda_active=1 (bit 5), ds_det=0, hw_rev=25 (beyond0 rev) */
		ap_status = BIT(5) | (25 << 6);
		writel(ap_status, mdev->mbox + MBOX_ISSR(MBX_AP2CP_STATUS));

		/* Unmask CP->AP mailbox IRQs (INTMR0 bits 16..31 = 0) */
		writel(0, mdev->mbox + MBOX_INTMR0);

		/* Clear legacy boot circular buffer pointers */
		memset_io(mdev->ipc_base, 0, 0x40);
		writel(MEM_BOOT_MAGIC, mdev->ipc_base + 0x0);
		writel(0, mdev->ipc_base + 0x4);
		wmb();

		writel(1, mdev->ap2cp_cfg);
		dev_info(mdev->dev, "AP2CP_CFG=0x%08x, waiting for CP BL ready...\n",
			 readl(mdev->ap2cp_cfg));

		/* Wait for CP bootloader to set cp_status (ISSR3 bits [4:1]) != 0 */
		for (i = 0; i < 200; i++) {
			if ((readl(mdev->mbox + MBOX_ISSR(MBX_CP2AP_STATUS)) >> 1) & 0xf)
				break;
			usleep_range(5000, 10000);
		}
		dev_info(mdev->dev, "CP BL status ISSR3=0x%08x, sending boot_confirm (ap_status=1)\n",
			 readl(mdev->mbox + MBOX_ISSR(MBX_CP2AP_STATUS)));

		/* Confirm binaries ready: ap_status=1 (ISSR2 bit 1) */
		ap_status |= BIT(1);
		writel(ap_status, mdev->mbox + MBOX_ISSR(MBX_AP2CP_STATUS));
		wmb();

		/* STD_UDL finalize handshake with CP bootloader: 0x900d -> 0xa00d, 0x9f00 -> 0xaf00 */
		{
			static const u32 boot_cmds[2] = { 0x0000900d, 0x00009f00 };
			int c;

			for (c = 0; c < 2; c++) {
				u32 tx_h = readl(mdev->ipc_base + LEGACY_RAW_TX_HEAD);
				u8 frm[8] = {
					SIPC5_START_MASK, SIPC5_CH_BOOT_0, 8, 0,
					(u8)(boot_cmds[c] & 0xff),
					(u8)((boot_cmds[c] >> 8) & 0xff),
					(u8)((boot_cmds[c] >> 16) & 0xff),
					(u8)((boot_cmds[c] >> 24) & 0xff),
				};
				u32 rx_h = 0, rx_t = 0, resp = 0;
				int w;

				memcpy_toio(mdev->ipc_base + LEGACY_RAW_TX_BUFF + tx_h, frm, 8);
				wmb();
				writel((tx_h + 8) % LEGACY_RAW_TX_BUFF_SZ,
				       mdev->ipc_base + LEGACY_RAW_TX_HEAD);
				wmb();
				mbox_send_int(mdev, MASK_INT_VALID | MASK_SEND_DATA);

				for (w = 0; w < 200; w++) {
					rx_h = readl(mdev->ipc_base + LEGACY_RAW_RX_HEAD);
					rx_t = readl(mdev->ipc_base + LEGACY_RAW_RX_TAIL);
					if (rx_h != rx_t) {
						u8 rbuf[8];
						memcpy_fromio(rbuf,
							      mdev->ipc_base + LEGACY_RAW_RX_BUFF + rx_t,
							      8);
						resp = rbuf[4] | (rbuf[5] << 8) |
						       (rbuf[6] << 16) | (rbuf[7] << 24);
						writel(rx_h, mdev->ipc_base + LEGACY_RAW_RX_TAIL);
						wmb();
						break;
					}
					usleep_range(5000, 10000);
				}
				dev_info(mdev->dev, "CP BL cmd 0x%04x -> resp 0x%04x (rx_h=%u)\n",
					 boot_cmds[c], resp, rx_h);
			}
		}
		return 0;
	}
	case S5000AP_IOC_WAIT_ONLINE: {
		u32 ms = 15000;
		unsigned long rem;

		if (arg && copy_from_user(&ms, (void __user *)arg, sizeof(ms)))
			return -EFAULT;
		rem = wait_for_completion_timeout(&mdev->init_cmpl,
						  msecs_to_jiffies(ms));
		if (!rem) {
			dev_err(mdev->dev,
				"WAIT_ONLINE timeout: INTSR0=0x%08x ISSR0=0x%08x ISSR1=0x%08x ISSR2=0x%08x ISSR3=0x%08x magic=0x%08x cp_st=0x%08x\n",
				readl(mdev->mbox + MBOX_INTSR0),
				readl(mdev->mbox + MBOX_ISSR(0)),
				readl(mdev->mbox + MBOX_ISSR(1)),
				readl(mdev->mbox + MBOX_ISSR(2)),
				readl(mdev->mbox + MBOX_ISSR(3)),
				readl(mdev->ipc_base + 0x0),
				readl(mdev->pmu + PMU_CP_STATUS));
			return -ETIMEDOUT;
		}
		return (atomic_read(&mdev->state) == S5000AP_ONLINE) ? 0 : -EIO;
	}
	case S5000AP_IOC_POWER_OFF:
		atomic_set(&mdev->state, S5000AP_OFFLINE);
		if (mdev->rmnet0)
			netif_carrier_off(mdev->rmnet0);
		pmucal_cp_reset_assert(mdev);
		mdev->cp_inited = false;
		return 0;
	case S5000AP_IOC_GET_STATE: {
		u32 st = atomic_read(&mdev->state);

		if (copy_to_user((void __user *)arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations boot_fops = {
	.owner = THIS_MODULE,
	.unlocked_ioctl = boot_ioctl,
};

/* FMT (/dev/umts_ipc0) and RFS (/dev/umts_rfs0) char dev ops */
static ssize_t ch_read(struct sk_buff_head *q, wait_queue_head_t *wq,
		       struct file *file, char __user *buf, size_t count)
{
	struct sk_buff *skb;
	size_t n;

	while (!(skb = skb_dequeue(q))) {
		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;
		if (wait_event_interruptible(*wq, !skb_queue_empty(q)))
			return -ERESTARTSYS;
	}

	n = min_t(size_t, count, skb->len);
	if (copy_to_user(buf, skb->data, n)) {
		dev_kfree_skb_any(skb);
		return -EFAULT;
	}
	dev_kfree_skb_any(skb);
	return n;
}

static ssize_t ch_write(int rb_id, const char __user *buf, size_t count)
{
	u8 *kbuf;
	int ret;

	if (count == 0 || count > 2040)
		return -EINVAL;
	kbuf = memdup_user(buf, count);
	if (IS_ERR(kbuf))
		return PTR_ERR(kbuf);
	ret = sbd_tx_frame(g_mdev, rb_id, kbuf, count);
	kfree(kbuf);
	return ret ? ret : count;
}

static ssize_t fmt_read(struct file *f, char __user *b, size_t c, loff_t *p)
{
	return ch_read(&g_mdev->fmt_rxq, &g_mdev->fmt_wq, f, b, c);
}

static ssize_t fmt_write(struct file *f, const char __user *b, size_t c, loff_t *p)
{
	return ch_write(0, b, c);
}

static __poll_t fmt_poll(struct file *f, poll_table *wait)
{
	poll_wait(f, &g_mdev->fmt_wq, wait);
	return skb_queue_empty(&g_mdev->fmt_rxq) ? 0 : (EPOLLIN | EPOLLRDNORM);
}

static const struct file_operations fmt_fops = {
	.owner = THIS_MODULE,
	.read = fmt_read,
	.write = fmt_write,
	.poll = fmt_poll,
};

static ssize_t rfs_read(struct file *f, char __user *b, size_t c, loff_t *p)
{
	return ch_read(&g_mdev->rfs_rxq, &g_mdev->rfs_wq, f, b, c);
}

static ssize_t rfs_write(struct file *f, const char __user *b, size_t c, loff_t *p)
{
	return ch_write(1, b, c);
}

static __poll_t rfs_poll(struct file *f, poll_table *wait)
{
	poll_wait(f, &g_mdev->rfs_wq, wait);
	return skb_queue_empty(&g_mdev->rfs_rxq) ? 0 : (EPOLLIN | EPOLLRDNORM);
}

static const struct file_operations rfs_fops = {
	.owner = THIS_MODULE,
	.read = rfs_read,
	.write = rfs_write,
	.poll = rfs_poll,
};

/* rmnet0 raw-IP net_device */
static int rmnet_open(struct net_device *ndev)
{
	netif_start_queue(ndev);
	return 0;
}

static int rmnet_stop(struct net_device *ndev)
{
	netif_stop_queue(ndev);
	return 0;
}

static netdev_tx_t rmnet_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct s5000ap_net_priv *priv = netdev_priv(ndev);
	int ret;

	if (skb_linearize(skb)) {
		ndev->stats.tx_dropped++;
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	ret = sbd_tx_frame(priv->mdev, priv->rb_id, skb->data, skb->len);
	if (ret == -EBUSY)
		return NETDEV_TX_BUSY;
	if (ret) {
		ndev->stats.tx_errors++;
	} else {
		ndev->stats.tx_packets++;
		ndev->stats.tx_bytes += skb->len;
	}
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static const struct net_device_ops rmnet_netdev_ops = {
	.ndo_open = rmnet_open,
	.ndo_stop = rmnet_stop,
	.ndo_start_xmit = rmnet_xmit,
};

static void rmnet_setup(struct net_device *ndev)
{
	ndev->netdev_ops = &rmnet_netdev_ops;
	ndev->type = ARPHRD_RAWIP;
	ndev->flags = IFF_POINTOPOINT | IFF_NOARP;
	ndev->mtu = 1500;
	ndev->min_mtu = 68;
	ndev->max_mtu = 2000;
	ndev->addr_len = 0;
	ndev->tx_queue_len = 1000;
}

static int s5000ap_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *mem_np;
	struct resource mem_res;
	struct s5000ap_dev *mdev;
	struct s5000ap_net_priv *priv;
	int i, dir, ret;

	mdev = devm_kzalloc(dev, sizeof(*mdev), GFP_KERNEL);
	if (!mdev)
		return -ENOMEM;

	mdev->dev = dev;
	spin_lock_init(&mdev->mbox_lock);
	init_completion(&mdev->init_cmpl);
	atomic_set(&mdev->state, S5000AP_OFFLINE);
	skb_queue_head_init(&mdev->fmt_rxq);
	skb_queue_head_init(&mdev->rfs_rxq);
	init_waitqueue_head(&mdev->fmt_wq);
	init_waitqueue_head(&mdev->rfs_wq);

	for (i = 0; i < NUM_SBD_CHANNELS; i++)
		for (dir = 0; dir < SBD_ULDL; dir++)
			spin_lock_init(&mdev->rb[i][dir].lock);

	mdev->mbox = devm_platform_ioremap_resource_byname(pdev, "mbox");
	if (IS_ERR(mdev->mbox))
		return PTR_ERR(mdev->mbox);

	mdev->ap2cp_cfg = devm_platform_ioremap_resource_byname(pdev, "ap2cp_cfg");
	if (IS_ERR(mdev->ap2cp_cfg))
		return PTR_ERR(mdev->ap2cp_cfg);

	{
		struct resource *pmu_res = platform_get_resource_byname(pdev,
						IORESOURCE_MEM, "pmu");
		if (!pmu_res)
			return -ENODEV;
		mdev->pmu = devm_ioremap(dev, pmu_res->start, resource_size(pmu_res));
		if (!mdev->pmu)
			return -ENOMEM;
	}

	mem_np = of_parse_phandle(dev->of_node, "memory-region", 0);
	if (!mem_np)
		return dev_err_probe(dev, -ENODEV, "missing memory-region\n");

	ret = of_address_to_resource(mem_np, 0, &mem_res);
	of_node_put(mem_np);
	if (ret)
		return ret;

	mdev->shm_phys = mem_res.start;
	mdev->shm_size = resource_size(&mem_res);
	if (mdev->shm_size < SHM_IPC_OFFSET + SHM_IPC_SIZE)
		return dev_err_probe(dev, -EINVAL, "memory-region too small\n");

	mdev->cp_base = devm_ioremap_wc(dev, mdev->shm_phys, mdev->shm_size);
	if (!mdev->cp_base)
		return -ENOMEM;
	mdev->ipc_base = mdev->cp_base + SHM_IPC_OFFSET;

	mdev->mbox_irq = platform_get_irq(pdev, 0);
	if (mdev->mbox_irq < 0)
		return mdev->mbox_irq;

	ret = devm_request_irq(dev, mdev->mbox_irq, s5000ap_mbox_irq,
			       0, "s5000ap-mbox", mdev);
	if (ret)
		return ret;

	g_mdev = mdev;
	platform_set_drvdata(pdev, mdev);

	mdev->boot_misc.minor = MISC_DYNAMIC_MINOR;
	mdev->boot_misc.name = "umts_boot0";
	mdev->boot_misc.fops = &boot_fops;
	ret = misc_register(&mdev->boot_misc);
	if (ret)
		return ret;

	mdev->fmt_misc.minor = MISC_DYNAMIC_MINOR;
	mdev->fmt_misc.name = "umts_ipc0";
	mdev->fmt_misc.fops = &fmt_fops;
	ret = misc_register(&mdev->fmt_misc);
	if (ret)
		goto err_boot;

	mdev->rfs_misc.minor = MISC_DYNAMIC_MINOR;
	mdev->rfs_misc.name = "umts_rfs0";
	mdev->rfs_misc.fops = &rfs_fops;
	ret = misc_register(&mdev->rfs_misc);
	if (ret)
		goto err_fmt;

	mdev->rmnet0 = alloc_netdev(sizeof(*priv), "rmnet0", NET_NAME_ENUM,
				    rmnet_setup);
	if (!mdev->rmnet0) {
		ret = -ENOMEM;
		goto err_rfs;
	}
	priv = netdev_priv(mdev->rmnet0);
	priv->mdev = mdev;
	priv->rb_id = 3; /* QOS_NORMAL (ch 11) UL, tagging pkt with SIPC5_CH_RMNET0 (10) */
	netif_carrier_off(mdev->rmnet0);
	ret = register_netdev(mdev->rmnet0);
	if (ret)
		goto err_net;

	dev_info(dev, "Exynos9820 Shannon 5000 modem ready (shm=0x%pa+0x%zx, irq=%d)\n",
		 &mdev->shm_phys, mdev->shm_size, mdev->mbox_irq);
	return 0;

err_net:
	free_netdev(mdev->rmnet0);
err_rfs:
	misc_deregister(&mdev->rfs_misc);
err_fmt:
	misc_deregister(&mdev->fmt_misc);
err_boot:
	misc_deregister(&mdev->boot_misc);
	return ret;
}

static void s5000ap_remove(struct platform_device *pdev)
{
	struct s5000ap_dev *mdev = platform_get_drvdata(pdev);

	unregister_netdev(mdev->rmnet0);
	free_netdev(mdev->rmnet0);
	misc_deregister(&mdev->rfs_misc);
	misc_deregister(&mdev->fmt_misc);
	misc_deregister(&mdev->boot_misc);
	skb_queue_purge(&mdev->fmt_rxq);
	skb_queue_purge(&mdev->rfs_rxq);
}

static const struct of_device_id s5000ap_of_match[] = {
	{ .compatible = "samsung,exynos9820-s5000ap" },
	{ }
};
MODULE_DEVICE_TABLE(of, s5000ap_of_match);

static struct platform_driver s5000ap_driver = {
	.probe = s5000ap_probe,
	.remove = s5000ap_remove,
	.driver = {
		.name = "exynos-s5000ap",
		.of_match_table = s5000ap_of_match,
	},
};
module_platform_driver(s5000ap_driver);

MODULE_DESCRIPTION("Samsung Exynos9820 Shannon 5000 (s5000ap) Modem Driver");
MODULE_LICENSE("GPL");

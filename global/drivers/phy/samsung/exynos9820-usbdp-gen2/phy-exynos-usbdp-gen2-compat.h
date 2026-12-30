/* SPDX-License-Identifier: GPL-2.0 */
#ifndef __PHY_EXYNOS_USBDP_GEN2_COMPAT_H__
#define __PHY_EXYNOS_USBDP_GEN2_COMPAT_H__

#include <linux/device.h>
#include <linux/types.h>

struct exynos_usb_tune_param {
	char name[32];
	u32 value;
};

struct exynos_usbphy_info {
	struct device *dev;
	void __iomem *regs_base;
	void __iomem *regs_base_2nd;
	struct exynos_usb_tune_param *tune_param;
	int used_phy_port;
};

struct exynos_soc_info_compat {
	int sub_rev;
};

static const struct exynos_soc_info_compat exynos_soc_info = {
	.sub_rev = 1,
};

#define EXYNOS_USB_TUNE_LAST 0x4C415354

int phy_exynos_usbdp_g2_rx_cdr_pll_lock(struct exynos_usbphy_info *info);
int phy_exynos_usbdp_g2_check_pll_lock(struct exynos_usbphy_info *info);
void phy_exynos_usbdp_g2_tune_each(struct exynos_usbphy_info *info, char *name, u32 val);
void phy_exynos_g2_usbdp_tune(struct exynos_usbphy_info *info);
void phy_exynos_usbdp_g2_enable(struct exynos_usbphy_info *info);
void phy_exynos_usbdp_g2_run_lane(struct exynos_usbphy_info *info);
void phy_exynos_usbdp_g2_set_pcs(struct exynos_usbphy_info *info);
void phy_exynos_usbdp_g2_disable(struct exynos_usbphy_info *info);
void phy_exynos_usbdp_g2_set_dp_lane(struct exynos_usbphy_info *info);
void phy_exynos_usbdp_g2_set_dtb_mux(struct exynos_usbphy_info *info, int mux_val);

#endif

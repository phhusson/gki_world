// SPDX-License-Identifier: GPL-2.0+
/*
 * Maxim MAX77705 USB Type-C, PD, MUIC, and Alt Mode controller driver
 *
 * Supports automatic DRP host/peripheral role switching, OTG VBUS control,
 * CC orientation reporting (for SuperSpeed lane muxing), PD role swaps, and
 * DisplayPort Alt Mode VDM event hooks.
 */

#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>
#include <linux/usb/pd.h>
#include <linux/usb/role.h>
#include <linux/usb/typec.h>
#include <linux/usb/typec_dp.h>
#include <linux/usb/typec_mux.h>

/* MAX77705 USBC I2C registers (slave 0x25) */
#define MAX77705_USBC_REG_UIC_HW_REV		0x00
#define MAX77705_USBC_REG_UIC_FW_REV		0x01
#define MAX77705_USBC_REG_UIC_INT		0x02
#define MAX77705_USBC_REG_CC_INT		0x03
#define MAX77705_USBC_REG_PD_INT		0x04
#define MAX77705_USBC_REG_VDM_INT		0x05
#define MAX77705_USBC_REG_USBC_STATUS1		0x06
#define MAX77705_USBC_REG_USBC_STATUS2		0x07
#define MAX77705_USBC_REG_BC_STATUS		0x08
#define MAX77705_USBC_REG_UIC_FW_MINOR		0x09
#define MAX77705_USBC_REG_CC_STATUS0		0x0a
#define MAX77705_USBC_REG_CC_STATUS1		0x0b
#define MAX77705_USBC_REG_PD_STATUS0		0x0c
#define MAX77705_USBC_REG_PD_STATUS1		0x0d
#define MAX77705_USBC_REG_UIC_INT_M		0x0e
#define MAX77705_USBC_REG_CC_INT_M		0x0f
#define MAX77705_USBC_REG_PD_INT_M		0x10
#define MAX77705_USBC_REG_VDM_INT_M		0x11

#define MAX77705_USBC_REG_OPCODE_WRITE		0x21
#define MAX77705_USBC_REG_OPCODE_END		0x41
#define MAX77705_USBC_REG_OPCODE_READ		0x51
#define MAX77705_USBC_REG_MAX			0x71

/* Initial interrupt masks (0 = unmasked, 1 = masked) */
#define MAX77705_UIC_INT_M_INIT			0x04
#define MAX77705_CC_INT_M_INIT			0x20
#define MAX77705_PD_INT_M_INIT			0x00
#define MAX77705_VDM_INT_M_INIT			0x00

/* REG_UIC_INT */
#define MAX77705_UIC_INT_APCMDRES		BIT(7)
#define MAX77705_UIC_INT_SYSMSG			BIT(6)
#define MAX77705_UIC_INT_VBUSDET		BIT(5)
#define MAX77705_UIC_INT_CHGTYP			BIT(1)

/* REG_CC_INT */
#define MAX77705_CC_INT_VSAFE0V			BIT(6)
#define MAX77705_CC_INT_CCPINSTAT		BIT(3)
#define MAX77705_CC_INT_CCISTAT			BIT(2)
#define MAX77705_CC_INT_CCVCNSTAT		BIT(1)
#define MAX77705_CC_INT_CCSTAT			BIT(0)

/* REG_PD_INT */
#define MAX77705_PD_INT_PDMSG			BIT(7)
#define MAX77705_PD_INT_DATAROLE		BIT(5)

/* REG_BC_STATUS */
#define MAX77705_BC_VBUSDET			BIT(7)
#define MAX77705_BC_CHGTYP_MASK			GENMASK(1, 0)

/* REG_CC_STATUS0 */
#define MAX77705_CC_PINSTAT_MASK		GENMASK(7, 6)
#define MAX77705_CC_ISTAT_MASK			GENMASK(5, 4)
#define MAX77705_CC_VCNSTAT			BIT(3)
#define MAX77705_CC_STAT_MASK			GENMASK(2, 0)

#define MAX77705_CC_PIN_NONE			0
#define MAX77705_CC_PIN_CC1			1
#define MAX77705_CC_PIN_CC2			2

#define MAX77705_CCI_NOT_UFP			0
#define MAX77705_CCI_500MA			1
#define MAX77705_CCI_1_5A			2
#define MAX77705_CCI_3_0A			3

#define MAX77705_CC_STAT_NONE			0
#define MAX77705_CC_STAT_SINK			1
#define MAX77705_CC_STAT_SOURCE			2
#define MAX77705_CC_STAT_AUDIO			3
#define MAX77705_CC_STAT_DEBUG			4

/* REG_CC_STATUS1 */
#define MAX77705_CC1_VSAFE0V			BIT(3)
#define MAX77705_CC1_CONNSTAT_WATER		BIT(1)
#define MAX77705_CC1_ALTMODE			BIT(0)

/* REG_PD_STATUS1 */
#define MAX77705_PD_DATAROLE_DFP		BIT(7)
#define MAX77705_PD_PSRDY			BIT(4)

/* REG_PD_STATUS0 messages */
#define MAX77705_PDMSG_SNK_PSRDY		0x01
#define MAX77705_PDMSG_SRC_PSRDY		0x04
#define MAX77705_PDMSG_GET_VBUS_ON		0x17
#define MAX77705_PDMSG_GET_VBUS_OFF		0x18
#define MAX77705_PDMSG_PRSWAP_SWAPTOSNK		0x1b
#define MAX77705_PDMSG_PRSWAP_SWAPTOSRC		0x1d
#define MAX77705_PDMSG_DP_DISCOVER_ID		0x61
#define MAX77705_PDMSG_DP_DISCOVER_SVID		0x62
#define MAX77705_PDMSG_DP_DISCOVER_MODES	0x63
#define MAX77705_PDMSG_DP_ENTER_MODE		0x64
#define MAX77705_PDMSG_DP_EXIT_MODE		0x65
#define MAX77705_PDMSG_DP_STATUS		0x66
#define MAX77705_PDMSG_DP_CONFIGURE		0x67
#define MAX77705_PDMSG_DP_ATTENTION		0x68

/* USBC MCU opcodes */
#define MAX77705_OPCODE_CTRL1_R			0x05
#define MAX77705_OPCODE_CTRL1_W			0x06
#define MAX77705_OPCODE_CCCTRL1_R		0x0b
#define MAX77705_OPCODE_CCCTRL1_W		0x0c
#define MAX77705_OPCODE_CURRENT_SRCCAP		0x30
#define MAX77705_OPCODE_GET_SRCCAP		0x31
#define MAX77705_OPCODE_SRCCAP_REQUEST		0x32
#define MAX77705_OPCODE_SWAP_REQUEST		0x37
#define MAX77705_OPCODE_APDO_SRCCAP_REQUEST	0x3a
#define MAX77705_OPCODE_GET_PPS_STATUS		0x3b
#define MAX77705_OPCODE_SET_PPS			0x3c
#define MAX77705_OPCODE_VDM_SET_REQ		0x48
#define MAX77705_OPCODE_VDM_GET_RESP		0x4b
#define MAX77705_OPCODE_SET_ALTMODE		0x55

#define MAX77705_ALTMODE_ENABLE_SRC_VDM		0x03

#define MAX77705_VDM_ID_DISCOVER_IDENTITY	0x01
#define MAX77705_VDM_ID_DISCOVER_SVIDS		0x02
#define MAX77705_VDM_ID_DISCOVER_MODES		0x03
#define MAX77705_VDM_ID_ENTER_MODE		0x04
#define MAX77705_VDM_ID_EXIT_MODE		0x05
#define MAX77705_VDM_ID_ATTENTION		0x06
#define MAX77705_VDM_ID_DP_STATUS		0x10
#define MAX77705_VDM_ID_DP_CONFIGURE		0x11

#define MAX77705_MUIC_CTRL1_AP_USB		0x09

/* CCCTRL1 bits */
#define MAX77705_CCCTRL1_CCSRCSNK		BIT(4)
#define MAX77705_CCCTRL1_CCSNKSRC		BIT(3)
#define MAX77705_CCCTRL1_CCDETEN		BIT(0)

/* SWAP_REQUEST payload bits */
#define MAX77705_SWAP_DR_REQ			BIT(0)
#define MAX77705_SWAP_PR_REQ			BIT(1)

static unsigned int max_pd_mv = 9000;
module_param(max_pd_mv, uint, 0644);
MODULE_PARM_DESC(max_pd_mv, "Maximum fixed USB-PD voltage in mV to request (default 9000, 0 to disable)");

struct max77705_usbc {
	struct device *dev;
	struct regmap *regmap;
	struct regulator *vbus;
	struct usb_role_switch *role_sw;
	struct typec_port *port;
	struct typec_partner *partner;
	struct usb_power_delivery *partner_pd;
	struct usb_power_delivery_capabilities *partner_src_caps;
	u32 src_pdos[PDO_MAX_OBJECTS];
	u8 num_src_pdo;
	u8 selected_src_pdo;

	struct mutex lock;
	struct mutex op_lock;
	struct completion op_done;
	struct work_struct state_work;

	bool vbus_enabled;
	bool pd_active;
	bool dp_active;
	bool dp_vdm_sent;
	bool dp_configured;
	u8 dp_pin_assignment;
	u8 dp_selected_pin;
	bool attached;
	u8 last_cc_stat;
	bool last_hpd;
	spinlock_t pd_fifo_lock;
	u8 pd_fifo[8];
	u8 pd_fifo_head;
	u8 pd_fifo_tail;
	atomic_t pending_vdm_int;
	enum usb_role current_role;
	enum typec_orientation current_orient;
};

static const struct regmap_config max77705_usbc_regmap_config = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = MAX77705_USBC_REG_MAX,
	.cache_type = REGCACHE_NONE,
};

static int max77705_usbc_opcode_cmd(struct max77705_usbc *usbc, u8 opcode,
				    const u8 *wdata, size_t wlen,
				    u8 *rdata, size_t rlen)
{
	u8 buf[33];
	int ret;

	if (wlen > 31 || rlen > 32)
		return -EINVAL;

	guard(mutex)(&usbc->op_lock);

	reinit_completion(&usbc->op_done);

	buf[0] = opcode;
	if (wlen)
		memcpy(&buf[1], wdata, wlen);

	ret = regmap_bulk_write(usbc->regmap, MAX77705_USBC_REG_OPCODE_WRITE,
				buf, wlen + 1);
	if (ret)
		return ret;

	/* Writing 0x41 triggers the MCU to execute the opcode */
	ret = regmap_write(usbc->regmap, MAX77705_USBC_REG_OPCODE_END, 0x00);
	if (ret)
		return ret;

	if (!wait_for_completion_timeout(&usbc->op_done, msecs_to_jiffies(250)))
		dev_dbg(usbc->dev, "opcode 0x%02x completion timeout, reading directly\n",
			opcode);

	if (rdata && rlen) {
		ret = regmap_bulk_read(usbc->regmap,
				       MAX77705_USBC_REG_OPCODE_READ,
				       rdata, rlen);
		if (ret)
			return ret;
	}

	return 0;
}

static void max77705_usbc_set_muic_usb(struct max77705_usbc *usbc)
{
	u8 val = MAX77705_MUIC_CTRL1_AP_USB;
	int ret;

	ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_CTRL1_W,
				       &val, 1, NULL, 0);
	if (ret)
		dev_warn(usbc->dev, "failed to route MUIC to AP_USB: %d\n", ret);
}

static void max77705_usbc_set_vbus(struct max77705_usbc *usbc, bool enable)
{
	int ret;

	if (!usbc->vbus || usbc->vbus_enabled == enable)
		return;

	if (enable) {
		ret = regulator_enable(usbc->vbus);
		if (ret) {
			dev_err(usbc->dev, "failed to enable OTG VBUS: %d\n", ret);
			return;
		}
		usbc->vbus_enabled = true;
		dev_info(usbc->dev, "OTG 5V VBUS enabled\n");
	} else {
		ret = regulator_disable(usbc->vbus);
		if (ret) {
			dev_err(usbc->dev, "failed to disable OTG VBUS: %d\n", ret);
			return;
		}
		usbc->vbus_enabled = false;
		dev_info(usbc->dev, "OTG 5V VBUS disabled\n");
	}
}

static void max77705_usbc_set_role(struct max77705_usbc *usbc, enum usb_role role)
{
	int ret;

	if (!usbc->role_sw || usbc->current_role == role)
		return;

	ret = usb_role_switch_set_role(usbc->role_sw, role);
	if (ret) {
		dev_err(usbc->dev, "failed to set USB role %d: %d\n", role, ret);
		return;
	}
	usbc->current_role = role;
}

static void max77705_usbc_clear_partner_pd(struct max77705_usbc *usbc)
{
	if (usbc->partner_src_caps) {
		usb_power_delivery_unregister_capabilities(usbc->partner_src_caps);
		usbc->partner_src_caps = NULL;
	}
	if (usbc->partner_pd) {
		if (usbc->partner)
			typec_partner_set_usb_power_delivery(usbc->partner, NULL);
		usb_power_delivery_unregister(usbc->partner_pd);
		usbc->partner_pd = NULL;
	}
	memset(usbc->src_pdos, 0, sizeof(usbc->src_pdos));
	usbc->num_src_pdo = 0;
	usbc->selected_src_pdo = 0;
}

static void max77705_usbc_log_pdo(struct max77705_usbc *usbc, int idx,
				  u32 pdo, bool selected)
{
	const char *sel = selected ? " [selected]" : "";

	switch (pdo_type(pdo)) {
	case PDO_TYPE_FIXED:
		dev_info(usbc->dev, "PDO%d: fixed %u mV / %u mA%s\n",
			 idx + 1, pdo_fixed_voltage(pdo),
			 pdo_max_current(pdo), sel);
		break;
	case PDO_TYPE_APDO:
		if (pdo_apdo_type(pdo) == APDO_TYPE_PPS) {
			unsigned int min_mv = pdo_pps_apdo_min_voltage(pdo);
			unsigned int max_mv = pdo_pps_apdo_max_voltage(pdo);

			if (max_mv >= min_mv)
				dev_info(usbc->dev, "PDO%d: PPS %u-%u mV / %u mA%s\n",
					 idx + 1, min_mv, max_mv,
					 pdo_pps_apdo_max_current(pdo), sel);
			else
				dev_info(usbc->dev, "PDO%d: PPS (invalid range %u-%u mV) raw=0x%08x%s\n",
					 idx + 1, min_mv, max_mv, pdo, sel);
		} else {
			dev_info(usbc->dev, "PDO%d: APDO raw=0x%08x%s\n",
				 idx + 1, pdo, sel);
		}
		break;
	default:
		dev_info(usbc->dev, "PDO%d: type=%u raw=0x%08x%s\n",
			 idx + 1, pdo_type(pdo), pdo, sel);
		break;
	}
}

static int max77705_usbc_read_pd_caps(struct max77705_usbc *usbc)
{
	struct usb_power_delivery_capabilities_desc cap_desc = {
		.role = TYPEC_SOURCE,
	};
	struct usb_power_delivery_desc pd_desc = {
		.revision = 0x0300,
	};
	u8 buf[32] = {};
	u8 num_pdo, sel_pdo;
	int i, ret;

	ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_CURRENT_SRCCAP,
				       NULL, 0, buf, sizeof(buf));
	if (ret) {
		dev_warn(usbc->dev, "CURRENT_SRCCAP opcode failed: %d\n", ret);
		return ret;
	}

	if (buf[0] != MAX77705_OPCODE_CURRENT_SRCCAP) {
		dev_dbg(usbc->dev, "CURRENT_SRCCAP unexpected reply: 0x%02x 0x%02x\n",
			buf[0], buf[1]);
		return -EIO;
	}

	num_pdo = min_t(u8, buf[1] & 0x7, PDO_MAX_OBJECTS);
	sel_pdo = (buf[1] >> 3) & 0x7;
	if (!num_pdo) {
		dev_dbg(usbc->dev, "CURRENT_SRCCAP returned 0 PDOs (hdr=0x%02x)\n",
			buf[1]);
		return 0;
	}

	guard(mutex)(&usbc->lock);
	if (!usbc->partner)
		return 0;

	max77705_usbc_clear_partner_pd(usbc);
	usbc->num_src_pdo = num_pdo;
	usbc->selected_src_pdo = sel_pdo;

	for (i = 0; i < num_pdo; i++) {
		u32 pdo = get_unaligned_le32(&buf[2 + i * 4]);

		usbc->src_pdos[i] = pdo;
		cap_desc.pdo[i] = pdo;
		max77705_usbc_log_pdo(usbc, i, pdo, sel_pdo == i + 1);
	}

	usbc->partner_pd = typec_partner_usb_power_delivery_register(usbc->partner,
								     &pd_desc);
	if (IS_ERR(usbc->partner_pd)) {
		ret = PTR_ERR(usbc->partner_pd);
		dev_warn(usbc->dev, "failed to register partner PD: %d\n", ret);
		usbc->partner_pd = NULL;
		return ret;
	}

	usbc->partner_src_caps =
		usb_power_delivery_register_capabilities(usbc->partner_pd,
							 &cap_desc);
	if (IS_ERR(usbc->partner_src_caps)) {
		ret = PTR_ERR(usbc->partner_src_caps);
		dev_warn(usbc->dev, "failed to register partner source caps: %d\n",
			 ret);
		usbc->partner_src_caps = NULL;
		usb_power_delivery_unregister(usbc->partner_pd);
		usbc->partner_pd = NULL;
		return ret;
	}

	ret = typec_partner_set_usb_power_delivery(usbc->partner,
						   usbc->partner_pd);
	if (ret)
		dev_warn(usbc->dev, "failed to link partner PD: %d\n", ret);

	/* Request highest fixed PDO up to max_pd_mv when acting as sink */
	if (max_pd_mv && usbc->last_cc_stat == MAX77705_CC_STAT_SINK) {
		u8 best_pos = 0;
		unsigned int best_mv = 0, best_ma = 0;

		for (i = 0; i < num_pdo; i++) {
			u32 pdo = usbc->src_pdos[i];
			unsigned int mv, ma;

			if (pdo_type(pdo) != PDO_TYPE_FIXED)
				continue;
			mv = pdo_fixed_voltage(pdo);
			ma = pdo_max_current(pdo);
			if (mv > max_pd_mv)
				continue;
			if (mv > best_mv || (mv == best_mv && ma > best_ma)) {
				best_mv = mv;
				best_ma = ma;
				best_pos = i + 1;
			}
		}

		if (best_pos && best_pos != sel_pdo) {
			int req_ret;

			dev_info(usbc->dev, "requesting PDO%u (%u mV / %u mA)\n",
				 best_pos, best_mv, best_ma);
			req_ret = max77705_usbc_opcode_cmd(usbc,
							   MAX77705_OPCODE_SRCCAP_REQUEST,
							   &best_pos, 1, NULL, 0);
			if (req_ret)
				dev_warn(usbc->dev, "SRCCAP_REQUEST PDO%u failed: %d\n",
					 best_pos, req_ret);
		}
	}

	return ret;
}

static void max77705_usbc_update_partner(struct max77705_usbc *usbc, bool present,
					 enum typec_accessory acc)
{
	if (present && !usbc->partner) {
		struct typec_partner_desc desc = {
			.usb_pd = usbc->pd_active,
			.accessory = acc,
		};

		usbc->partner = typec_register_partner(usbc->port, &desc);
		if (IS_ERR(usbc->partner)) {
			dev_err(usbc->dev, "failed to register partner: %ld\n",
				PTR_ERR(usbc->partner));
			usbc->partner = NULL;
		}
	} else if (!present && usbc->partner) {
		max77705_usbc_clear_partner_pd(usbc);
		typec_unregister_partner(usbc->partner);
		usbc->partner = NULL;
	}
}

static enum typec_pwr_opmode max77705_cci_to_opmode(u8 cci)
{
	switch (cci) {
	case MAX77705_CCI_1_5A:
		return TYPEC_PWR_MODE_1_5A;
	case MAX77705_CCI_3_0A:
		return TYPEC_PWR_MODE_3_0A;
	default:
		return TYPEC_PWR_MODE_USB;
	}
}

#if IS_ENABLED(CONFIG_DRM_EXYNOS9820_DP)
extern void exynos9820_dp_hpd_notify(bool connected, unsigned int sbu_sel,
				     unsigned int lanes);
#else
static inline void exynos9820_dp_hpd_notify(bool connected,
					    unsigned int sbu_sel,
					    unsigned int lanes) {}
#endif

static void max77705_usbc_sync_state(struct max77705_usbc *usbc, bool from_probe)
{
	unsigned int cc_stat0 = 0, cc_stat1 = 0, pd_stat1 = 0, bc_stat = 0;
	enum typec_orientation orient;
	enum usb_role role;
	u8 cc_stat, cc_pin, cci;

	guard(mutex)(&usbc->lock);

	if (regmap_read(usbc->regmap, MAX77705_USBC_REG_CC_STATUS0, &cc_stat0) ||
	    regmap_read(usbc->regmap, MAX77705_USBC_REG_CC_STATUS1, &cc_stat1) ||
	    regmap_read(usbc->regmap, MAX77705_USBC_REG_PD_STATUS1, &pd_stat1) ||
	    regmap_read(usbc->regmap, MAX77705_USBC_REG_BC_STATUS, &bc_stat))
		return;

	cc_pin = FIELD_GET(MAX77705_CC_PINSTAT_MASK, cc_stat0);
	cci = FIELD_GET(MAX77705_CC_ISTAT_MASK, cc_stat0);
	cc_stat = FIELD_GET(MAX77705_CC_STAT_MASK, cc_stat0);

	if (cc_stat1 & MAX77705_CC1_CONNSTAT_WATER) {
		unsigned int recheck = 0;

		msleep(80);
		if (!regmap_read(usbc->regmap, MAX77705_USBC_REG_CC_STATUS1, &recheck) &&
		    (recheck & MAX77705_CC1_CONNSTAT_WATER)) {
			dev_warn(usbc->dev, "moisture detected on USB-C port, disabling VBUS\n");
			max77705_usbc_set_vbus(usbc, false);
			max77705_usbc_set_role(usbc, USB_ROLE_NONE);
			if (usbc->dp_active || usbc->dp_configured)
				exynos9820_dp_hpd_notify(false, 0, 4);
			usbc->attached = false;
			usbc->dp_vdm_sent = false;
			usbc->dp_configured = false;
			usbc->dp_pin_assignment = 0;
			usbc->dp_selected_pin = 0;
			usbc->dp_active = false;
			usbc->last_hpd = false;
			return;
		}
		dev_info(usbc->dev, "transient CC1 WATER flag cleared on debounce\n");
	}

	switch (cc_pin) {
	case MAX77705_CC_PIN_CC1:
		orient = TYPEC_ORIENTATION_NORMAL;
		break;
	case MAX77705_CC_PIN_CC2:
		orient = TYPEC_ORIENTATION_REVERSE;
		break;
	default:
		orient = TYPEC_ORIENTATION_NONE;
		break;
	}

	if (orient != usbc->current_orient) {
		typec_set_orientation(usbc->port, orient);
		usbc->current_orient = orient;
	}

	if (!from_probe && cc_stat == MAX77705_CC_STAT_NONE &&
	    (cc_pin == MAX77705_CC_PIN_CC1 || cc_pin == MAX77705_CC_PIN_CC2)) {
		/*
		 * MAX77705 firmware (hw=0x1a fw=0x1a.0) reports CC_PINSTAT=CC1/CC2
		 * with CC_STAT=0 when a UFP (Rd) is attached. Debounce briefly
		 * when VBUS is off so a newly attached PC/charger has time to
		 * assert VBUSDET/CC_STAT=SINK before we enable OTG 5V boost.
		 */
		if (!usbc->vbus_enabled && !(bc_stat & MAX77705_BC_VBUSDET)) {
			msleep(150);
			if (regmap_read(usbc->regmap, MAX77705_USBC_REG_CC_STATUS0, &cc_stat0) ||
			    regmap_read(usbc->regmap, MAX77705_USBC_REG_BC_STATUS, &bc_stat))
				return;
			cc_pin = FIELD_GET(MAX77705_CC_PINSTAT_MASK, cc_stat0);
			cci = FIELD_GET(MAX77705_CC_ISTAT_MASK, cc_stat0);
			cc_stat = FIELD_GET(MAX77705_CC_STAT_MASK, cc_stat0);
		}
		if (cc_stat == MAX77705_CC_STAT_NONE &&
		    (cc_pin == MAX77705_CC_PIN_CC1 || cc_pin == MAX77705_CC_PIN_CC2)) {
			if (usbc->vbus_enabled || !(bc_stat & MAX77705_BC_VBUSDET))
				cc_stat = MAX77705_CC_STAT_SOURCE;
			else
				cc_stat = MAX77705_CC_STAT_SINK;
		}
	}

	switch (cc_stat) {
	case MAX77705_CC_STAT_SOURCE:
		usbc->attached = true;
		max77705_usbc_set_muic_usb(usbc);
		max77705_usbc_set_vbus(usbc, true);

		typec_set_pwr_role(usbc->port, TYPEC_SOURCE);
		typec_set_vconn_role(usbc->port,
				     (cc_stat0 & MAX77705_CC_VCNSTAT) ?
				     TYPEC_SOURCE : TYPEC_SINK);
		typec_set_pwr_opmode(usbc->port,
				     usbc->pd_active ? TYPEC_PWR_MODE_PD :
						       TYPEC_PWR_MODE_USB);

		if (usbc->pd_active && !(pd_stat1 & MAX77705_PD_DATAROLE_DFP)) {
			typec_set_data_role(usbc->port, TYPEC_DEVICE);
			role = USB_ROLE_DEVICE;
		} else {
			typec_set_data_role(usbc->port, TYPEC_HOST);
			role = USB_ROLE_HOST;
		}
		max77705_usbc_update_partner(usbc, true, TYPEC_ACCESSORY_NONE);
		max77705_usbc_set_role(usbc, role);

		if (usbc->last_cc_stat != cc_stat)
			dev_info(usbc->dev, "attached as SOURCE/HOST (CC%u)\n",
				 cc_pin);
		break;

	case MAX77705_CC_STAT_SINK:
		usbc->attached = true;
		max77705_usbc_set_vbus(usbc, false);
		if (!from_probe)
			max77705_usbc_set_muic_usb(usbc);

		typec_set_pwr_role(usbc->port, TYPEC_SINK);
		typec_set_vconn_role(usbc->port,
				     (cc_stat0 & MAX77705_CC_VCNSTAT) ?
				     TYPEC_SOURCE : TYPEC_SINK);
		typec_set_pwr_opmode(usbc->port,
				     usbc->pd_active ? TYPEC_PWR_MODE_PD :
						       max77705_cci_to_opmode(cci));

		if (usbc->pd_active && (pd_stat1 & MAX77705_PD_DATAROLE_DFP)) {
			typec_set_data_role(usbc->port, TYPEC_HOST);
			role = USB_ROLE_HOST;
		} else {
			typec_set_data_role(usbc->port, TYPEC_DEVICE);
			role = USB_ROLE_DEVICE;
		}
		max77705_usbc_update_partner(usbc, true, TYPEC_ACCESSORY_NONE);
		max77705_usbc_set_role(usbc, role);

		if (usbc->last_cc_stat != cc_stat)
			dev_info(usbc->dev, "attached as SINK/DEVICE (CC%u, bc=0x%02x)\n",
				 cc_pin, bc_stat);
		break;

	case MAX77705_CC_STAT_AUDIO:
		usbc->attached = true;
		max77705_usbc_set_vbus(usbc, false);
		max77705_usbc_update_partner(usbc, true, TYPEC_ACCESSORY_AUDIO);
		max77705_usbc_set_role(usbc, USB_ROLE_NONE);
		break;

	case MAX77705_CC_STAT_DEBUG:
		usbc->attached = true;
		max77705_usbc_set_vbus(usbc, false);
		max77705_usbc_update_partner(usbc, true, TYPEC_ACCESSORY_DEBUG);
		max77705_usbc_set_role(usbc, USB_ROLE_DEVICE);
		break;

	default: /* CC_STAT_NONE */
		max77705_usbc_set_vbus(usbc, false);
		if (usbc->dp_active) {
			typec_set_mode(usbc->port, TYPEC_STATE_SAFE);
			usbc->dp_active = false;
		}
		usbc->pd_active = false;
		usbc->attached = false;
		max77705_usbc_update_partner(usbc, false, TYPEC_ACCESSORY_NONE);
		typec_set_pwr_role(usbc->port, TYPEC_SINK);
		typec_set_data_role(usbc->port, TYPEC_DEVICE);
		typec_set_pwr_opmode(usbc->port, TYPEC_PWR_MODE_USB);
		if (usbc->current_orient != TYPEC_ORIENTATION_NONE) {
			typec_set_orientation(usbc->port, TYPEC_ORIENTATION_NONE);
			usbc->current_orient = TYPEC_ORIENTATION_NONE;
		}
		/*
		 * On probe with an A-to-C legacy cable, VBUS may be present
		 * without CC determination; keep peripheral role if VBUS is up.
		 */
		if (from_probe && (bc_stat & MAX77705_BC_VBUSDET))
			max77705_usbc_set_role(usbc, USB_ROLE_DEVICE);
		else
			max77705_usbc_set_role(usbc, USB_ROLE_NONE);

		if (usbc->last_cc_stat != cc_stat && !from_probe)
			dev_info(usbc->dev, "detached\n");
		break;
	}

	usbc->last_cc_stat = cc_stat;
}

static void max77705_usbc_read_vdm_resp(struct max77705_usbc *usbc, u8 id,
					const char *name);

static bool max77705_usbc_handle_pd(struct max77705_usbc *usbc, u8 pd_msg)
{
	switch (pd_msg) {
	case MAX77705_PDMSG_SNK_PSRDY:
	case MAX77705_PDMSG_SRC_PSRDY:
		usbc->pd_active = true;
		typec_set_pwr_opmode(usbc->port, TYPEC_PWR_MODE_PD);
		if (usbc->partner)
			typec_partner_set_pd_revision(usbc->partner, 0x0300);
		dev_info(usbc->dev, "PD contract ready (msg=0x%02x)\n", pd_msg);
		return true;

	case MAX77705_PDMSG_GET_VBUS_ON:
	case MAX77705_PDMSG_PRSWAP_SWAPTOSRC:
		mutex_lock(&usbc->lock);
		max77705_usbc_set_vbus(usbc, true);
		mutex_unlock(&usbc->lock);
		break;

	case MAX77705_PDMSG_GET_VBUS_OFF:
	case MAX77705_PDMSG_PRSWAP_SWAPTOSNK:
		mutex_lock(&usbc->lock);
		max77705_usbc_set_vbus(usbc, false);
		mutex_unlock(&usbc->lock);
		break;

	case 0x42: /* VDM_ACK_Received */
	case MAX77705_PDMSG_DP_STATUS:
	case MAX77705_PDMSG_DP_ENTER_MODE:
	case MAX77705_PDMSG_DP_CONFIGURE:
	case MAX77705_PDMSG_DP_ATTENTION:
		usbc->dp_active = true;
		dev_info(usbc->dev, "DisplayPort Alt Mode event 0x%02x\n", pd_msg);
		if (pd_msg == MAX77705_PDMSG_DP_STATUS)
			max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_DP_STATUS, "DP_STATUS");
		else if (pd_msg == MAX77705_PDMSG_DP_CONFIGURE)
			max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_DP_CONFIGURE, "DP_CONFIGURE");
		else if (pd_msg == MAX77705_PDMSG_DP_ATTENTION)
			max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_ATTENTION, "DP_ATTENTION");
		break;

	case MAX77705_PDMSG_DP_EXIT_MODE:
		usbc->dp_active = false;
		typec_set_mode(usbc->port, TYPEC_STATE_USB);
		dev_info(usbc->dev, "DisplayPort Alt Mode exited\n");
		break;

	default:
		dev_info(usbc->dev, "PD msg 0x%02x\n", pd_msg);
		break;
	}

	return false;
}

static void max77705_usbc_send_dp_enter_mode(struct max77705_usbc *usbc)
{
	/* byte_data: Num_Of_VDO=1, Cmd_Type=ACK(1); vdm_header: 0xFF018104 */
	static const u8 req[] = { 0x09, 0x04, 0x81, 0x01, 0xff };
	int ret;

	ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_VDM_SET_REQ,
				       req, sizeof(req), NULL, 0);
	if (ret)
		dev_warn(usbc->dev, "failed to send DP ENTER_MODE: %d\n", ret);
	else
		dev_info(usbc->dev, "sent DP ENTER_MODE (0xFF01 obj1)\n");
}

static void max77705_usbc_send_dp_configure(struct max77705_usbc *usbc, u8 pin_mask)
{
	/* byte_data: Num_Of_VDO=2, Cmd_Type=ACK(1); vdm_header: 0xFF018111;
	 * config VDO: UFP_D(0x2) | DP_v1.3(0x4) = 0x06, DFP_D pin assignment in byte 1.
	 */
	u8 req[] = { 0x0a, 0x11, 0x81, 0x01, 0xff, 0x06, pin_mask, 0x00, 0x00 };
	int ret;

	ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_VDM_SET_REQ,
				       req, sizeof(req), NULL, 0);
	if (ret) {
		dev_warn(usbc->dev, "failed to send DP CONFIGURE (pin=0x%02x): %d\n",
			 pin_mask, ret);
		return;
	}

	dev_info(usbc->dev, "sent DP CONFIGURE (pin=0x%02x %s)\n",
		 pin_mask, pin_mask == 0x08 ? "D (2-lane+USB3)" :
		 pin_mask == 0x04 ? "C (4-lane)" : "other");

	msleep(150);
	exynos9820_dp_hpd_notify(true,
				 usbc->current_orient == TYPEC_ORIENTATION_REVERSE,
				 pin_mask == 0x08 ? 2 : 4);
}

static void max77705_usbc_parse_dp_status(struct max77705_usbc *usbc,
					  const u8 *buf, const char *name)
{
	u32 status = get_unaligned_le32(&buf[8]);
	bool connected = (status & 0x03) != 0;
	bool multi_func = !!(status & BIT(4));
	bool hpd = !!(status & BIT(7));
	bool hpd_irq = !!(status & BIT(8));

	dev_info(usbc->dev,
		 "%s: status=0x%08x conn=%d multi=%d hpd=%d irq=%d\n",
		 name, status, connected, multi_func, hpd, hpd_irq);

	if (connected && !usbc->dp_configured && usbc->dp_pin_assignment) {
		u8 pin = 0;

		if (multi_func && (usbc->dp_pin_assignment & 0x08))
			pin = 0x08; /* Pin D: 2-lane DP + USB3 */
		else if (usbc->dp_pin_assignment & 0x04)
			pin = 0x04; /* Pin C: 4-lane DP */
		else if (usbc->dp_pin_assignment & 0x08)
			pin = 0x08;

		if (pin) {
			usbc->dp_selected_pin = pin;
			usbc->dp_configured = true;
			max77705_usbc_send_dp_configure(usbc, pin);
		}
	} else if (usbc->dp_configured && (hpd != usbc->last_hpd || hpd_irq)) {
		usbc->last_hpd = hpd;
		exynos9820_dp_hpd_notify(hpd,
					 usbc->current_orient == TYPEC_ORIENTATION_REVERSE,
					 usbc->dp_selected_pin == 0x08 ? 2 : 4);
	}
}

static void max77705_usbc_read_vdm_resp(struct max77705_usbc *usbc, u8 id,
					const char *name)
{
	u8 buf[31] = {};
	u32 vdm_hdr;
	u16 svid;
	int ret;

	ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_VDM_GET_RESP,
				       &id, 1, buf, sizeof(buf));
	if (ret) {
		dev_warn(usbc->dev, "VDM %s (0x%02x) read failed: %d\n",
			 name, id, ret);
		return;
	}

	dev_info(usbc->dev, "VDM %s (0x%02x): %*ph\n", name, id, 24, buf);

	vdm_hdr = get_unaligned_le32(&buf[4]);
	svid = vdm_hdr >> 16;

	switch (id) {
	case MAX77705_VDM_ID_DISCOVER_MODES:
		if (svid == 0xff01) {
			u32 caps = get_unaligned_le32(&buf[8]);

			usbc->dp_pin_assignment = (caps >> 8) & 0xff;
			dev_info(usbc->dev,
				 "DP caps=0x%08x pins=0x%02x (C=%d D=%d)\n",
				 caps, usbc->dp_pin_assignment,
				 !!(usbc->dp_pin_assignment & 0x04),
				 !!(usbc->dp_pin_assignment & 0x08));
			if (usbc->dp_pin_assignment) {
				usbc->dp_configured = false;
				max77705_usbc_send_dp_enter_mode(usbc);
			}
		}
		break;
	case MAX77705_VDM_ID_ENTER_MODE:
		if (svid == 0xff01 && ((vdm_hdr >> 6) & 0x3) == 1) {
			dev_info(usbc->dev, "DisplayPort ENTER_MODE ACK\n");
			if (!usbc->dp_configured && usbc->dp_pin_assignment) {
				u8 pin = (usbc->dp_pin_assignment & 0x08) ? 0x08 :
					 (usbc->dp_pin_assignment & 0x04) ? 0x04 : 0;

				if (pin) {
					usbc->dp_selected_pin = pin;
					usbc->dp_configured = true;
					max77705_usbc_send_dp_configure(usbc, pin);
				}
			}
		}
		break;
	case MAX77705_VDM_ID_DP_STATUS:
		if (svid == 0xff01)
			max77705_usbc_parse_dp_status(usbc, buf, "DP_STATUS");
		break;
	case MAX77705_VDM_ID_ATTENTION:
		if (svid == 0xff01)
			max77705_usbc_parse_dp_status(usbc, buf, "DP_ATTENTION");
		break;
	case MAX77705_VDM_ID_DP_CONFIGURE:
		if (svid == 0xff01 && ((vdm_hdr >> 6) & 0x3) == 1) {
			usbc->dp_active = true;
			dev_info(usbc->dev,
				 "DisplayPort Alt Mode CONFIGURED (pin=0x%02x)\n",
				 usbc->dp_selected_pin);
		}
		break;
	default:
		break;
	}
}

static void max77705_usbc_handle_vdm(struct max77705_usbc *usbc, unsigned int vdm_int)
{
	if (vdm_int & BIT(0))
		max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_DISCOVER_IDENTITY, "DISCOVER_ID");
	if (vdm_int & BIT(1))
		max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_DISCOVER_SVIDS, "DISCOVER_SVIDS");
	if (vdm_int & BIT(2))
		max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_DISCOVER_MODES, "DISCOVER_MODES");
	if (vdm_int & BIT(3))
		max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_ENTER_MODE, "ENTER_MODE");
	if (vdm_int & BIT(4))
		max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_EXIT_MODE, "EXIT_MODE");
	if (vdm_int & BIT(5))
		max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_ATTENTION, "ATTENTION");
	if (vdm_int & BIT(6))
		max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_DP_STATUS, "DP_STATUS");
	if (vdm_int & BIT(7))
		max77705_usbc_read_vdm_resp(usbc, MAX77705_VDM_ID_DP_CONFIGURE, "DP_CONFIGURE");
}

static void max77705_usbc_send_discover_id(struct max77705_usbc *usbc)
{
	/* byte_data: Num_Of_VDO=1, Cmd_Type=ACK(1); vdm_header: 0xFF008001 */
	static const u8 req[] = { 0x09, 0x01, 0x80, 0x00, 0xff };
	int ret;

	ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_VDM_SET_REQ,
				       req, sizeof(req), NULL, 0);
	if (ret)
		dev_warn(usbc->dev, "failed to send VDM DISCOVER_IDENTITY: %d\n", ret);
	else
		dev_info(usbc->dev, "sent VDM DISCOVER_IDENTITY\n");
}

static void max77705_usbc_state_work(struct work_struct *work)
{
	struct max77705_usbc *usbc = container_of(work, struct max77705_usbc, state_work);
	int vdm_int = atomic_xchg(&usbc->pending_vdm_int, 0);
	bool refresh_pd_caps = false;
	unsigned long flags;
	u8 pd_msg;

	for (;;) {
		spin_lock_irqsave(&usbc->pd_fifo_lock, flags);
		if (usbc->pd_fifo_head == usbc->pd_fifo_tail) {
			spin_unlock_irqrestore(&usbc->pd_fifo_lock, flags);
			break;
		}
		pd_msg = usbc->pd_fifo[usbc->pd_fifo_tail];
		usbc->pd_fifo_tail = (usbc->pd_fifo_tail + 1) & 7;
		spin_unlock_irqrestore(&usbc->pd_fifo_lock, flags);

		if (max77705_usbc_handle_pd(usbc, pd_msg))
			refresh_pd_caps = true;
	}

	if (vdm_int)
		max77705_usbc_handle_vdm(usbc, vdm_int);

	max77705_usbc_sync_state(usbc, false);

	if (!usbc->attached) {
		if (usbc->dp_active || usbc->dp_configured)
			exynos9820_dp_hpd_notify(false, 0, 4);
		usbc->dp_vdm_sent = false;
		usbc->dp_configured = false;
		usbc->dp_pin_assignment = 0;
		usbc->dp_selected_pin = 0;
		usbc->dp_active = false;
		usbc->last_hpd = false;
	}

	if ((refresh_pd_caps || (usbc->pd_active && !usbc->partner_src_caps)) &&
	    usbc->partner)
		max77705_usbc_read_pd_caps(usbc);

	if (usbc->pd_active && usbc->current_role == USB_ROLE_HOST && !usbc->dp_vdm_sent) {
		usbc->dp_vdm_sent = true;
		max77705_usbc_send_discover_id(usbc);
	}
}

static irqreturn_t max77705_usbc_irq(int irq, void *data)
{
	struct max77705_usbc *usbc = data;
	unsigned int uic_int = 0, cc_int = 0, pd_int = 0, vdm_int = 0;

	regmap_read(usbc->regmap, MAX77705_USBC_REG_UIC_INT, &uic_int);
	regmap_read(usbc->regmap, MAX77705_USBC_REG_CC_INT, &cc_int);
	regmap_read(usbc->regmap, MAX77705_USBC_REG_PD_INT, &pd_int);
	regmap_read(usbc->regmap, MAX77705_USBC_REG_VDM_INT, &vdm_int);

	if (!(uic_int | cc_int | pd_int | vdm_int))
		return IRQ_HANDLED;

	dev_info(usbc->dev, "irq uic=0x%02x cc=0x%02x pd=0x%02x vdm=0x%02x\n",
		 uic_int, cc_int, pd_int, vdm_int);

	if (uic_int & MAX77705_UIC_INT_APCMDRES)
		complete(&usbc->op_done);

	if (pd_int & MAX77705_PD_INT_PDMSG) {
		unsigned int pd_msg = 0;

		if (!regmap_read(usbc->regmap, MAX77705_USBC_REG_PD_STATUS0, &pd_msg) &&
		    pd_msg) {
			unsigned long flags;
			u8 next;

			spin_lock_irqsave(&usbc->pd_fifo_lock, flags);
			next = (usbc->pd_fifo_head + 1) & 7;
			if (next != usbc->pd_fifo_tail) {
				usbc->pd_fifo[usbc->pd_fifo_head] = (u8)pd_msg;
				usbc->pd_fifo_head = next;
			}
			spin_unlock_irqrestore(&usbc->pd_fifo_lock, flags);
		}
	}

	if (vdm_int)
		atomic_or(vdm_int, &usbc->pending_vdm_int);

	if (cc_int || vdm_int || (pd_int & (MAX77705_PD_INT_PDMSG | MAX77705_PD_INT_DATAROLE)) ||
	    (uic_int & (MAX77705_UIC_INT_VBUSDET | MAX77705_UIC_INT_CHGTYP)))
		schedule_work(&usbc->state_work);

	return IRQ_HANDLED;
}

static int max77705_usbc_dr_set(struct typec_port *port, enum typec_data_role role)
{
	struct max77705_usbc *usbc = typec_get_drvdata(port);
	u8 req = MAX77705_SWAP_DR_REQ;

	if (!usbc->pd_active)
		return -EOPNOTSUPP;

	return max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_SWAP_REQUEST,
					&req, 1, NULL, 0);
}

static int max77705_usbc_pr_set(struct typec_port *port, enum typec_role role)
{
	struct max77705_usbc *usbc = typec_get_drvdata(port);
	u8 req = MAX77705_SWAP_PR_REQ;

	if (!usbc->pd_active)
		return -EOPNOTSUPP;

	return max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_SWAP_REQUEST,
					&req, 1, NULL, 0);
}

static int max77705_usbc_try_role(struct typec_port *port, int role)
{
	struct max77705_usbc *usbc = typec_get_drvdata(port);
	u8 ccctrl1 = MAX77705_CCCTRL1_CCDETEN;

	if (role == TYPEC_SOURCE)
		ccctrl1 |= MAX77705_CCCTRL1_CCSNKSRC;
	else if (role == TYPEC_SINK)
		ccctrl1 |= MAX77705_CCCTRL1_CCSRCSNK;
	else
		ccctrl1 |= MAX77705_CCCTRL1_CCSRCSNK | MAX77705_CCCTRL1_CCSNKSRC;

	return max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_CCCTRL1_W,
					&ccctrl1, 1, NULL, 0);
}

static const struct typec_operations max77705_usbc_ops = {
	.dr_set = max77705_usbc_dr_set,
	.pr_set = max77705_usbc_pr_set,
	.try_role = max77705_usbc_try_role,
};

static ssize_t pps_request_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct max77705_usbc *usbc = dev_get_drvdata(dev);
	unsigned int pdo = 0, mv = 0, ma = 0;
	u8 wdata[4], rdata[2] = {};
	int n, ret;

	n = sscanf(buf, "%u %u %u", &pdo, &mv, &ma);
	if (n == 1 && pdo == 0) {
		wdata[0] = 0;
		ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_SET_PPS,
					       wdata, 1, rdata, sizeof(rdata));
		dev_info(dev, "PPS disable: ret=%d resp=%*ph\n", ret, 2, rdata);
		return ret ? ret : count;
	}
	if (n != 3 || mv < 3300 || mv > 21000 || ma < 50 || ma > 5000)
		return -EINVAL;

	/* Enable PPS in USBC MCU first (OPCODE_SET_PPS 0x3c) */
	wdata[0] = 0x01;
	wdata[1] = (mv / 20) & 0xff;
	wdata[2] = ((mv / 20) >> 8) & 0xff;
	wdata[3] = (ma / 50) & 0x7f;
	ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_SET_PPS,
				       wdata, sizeof(wdata), rdata, sizeof(rdata));
	dev_info(dev, "PPS enable %umV/%umA: ret=%d resp=%*ph\n",
		 mv, ma, ret, 2, rdata);
	if (ret)
		return ret;

	wdata[0] = pdo & 0xff;
	ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_APDO_SRCCAP_REQUEST,
				       wdata, sizeof(wdata), rdata, sizeof(rdata));
	dev_info(dev, "PPS request PDO%u %umV/%umA: ret=%d resp=%*ph\n",
		 pdo, mv, ma, ret, 2, rdata);
	return ret ? ret : count;
}
static DEVICE_ATTR_WO(pps_request);

static ssize_t pps_status_show(struct device *dev,
			       struct device_attribute *attr, char *buf)
{
	struct max77705_usbc *usbc = dev_get_drvdata(dev);
	u8 rdata[8] = {};
	int ret;

	ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_GET_PPS_STATUS,
				       NULL, 0, rdata, sizeof(rdata));
	if (ret)
		return ret;

	return sysfs_emit(buf, "raw: %*ph\n", (int)sizeof(rdata), rdata);
}
static DEVICE_ATTR_RO(pps_status);

static ssize_t re_dp_store(struct device *dev,
			   struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct max77705_usbc *usbc = dev_get_drvdata(dev);
	unsigned int val = 0;

	if (kstrtouint(buf, 0, &val))
		return -EINVAL;

	if (val == 4 || val == 8) {
		usbc->dp_selected_pin = val;
		usbc->dp_configured = true;
		max77705_usbc_send_dp_configure(usbc, val);
	} else {
		usbc->dp_vdm_sent = false;
		usbc->dp_configured = false;
		usbc->dp_selected_pin = 0;
		max77705_usbc_send_discover_id(usbc);
	}
	return count;
}
static DEVICE_ATTR_WO(re_dp);

static int max77705_usbc_probe(struct i2c_client *i2c)
{
	struct device *dev = &i2c->dev;
	struct max77705_usbc *usbc;
	struct typec_capability cap = {};
	struct fwnode_handle *connector;
	unsigned int hw_rev = 0, fw_rev = 0, fw_minor = 0, dummy;
	int ret;

	usbc = devm_kzalloc(dev, sizeof(*usbc), GFP_KERNEL);
	if (!usbc)
		return -ENOMEM;

	usbc->dev = dev;
	usbc->current_role = USB_ROLE_NONE;
	usbc->current_orient = TYPEC_ORIENTATION_NONE;
	usbc->last_cc_stat = 0xff;
	mutex_init(&usbc->lock);
	mutex_init(&usbc->op_lock);
	spin_lock_init(&usbc->pd_fifo_lock);
	init_completion(&usbc->op_done);
	INIT_WORK(&usbc->state_work, max77705_usbc_state_work);
	i2c_set_clientdata(i2c, usbc);

	usbc->regmap = devm_regmap_init_i2c(i2c, &max77705_usbc_regmap_config);
	if (IS_ERR(usbc->regmap))
		return PTR_ERR(usbc->regmap);

	ret = regmap_read(usbc->regmap, MAX77705_USBC_REG_UIC_HW_REV, &hw_rev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to read USBC HW rev\n");
	regmap_read(usbc->regmap, MAX77705_USBC_REG_UIC_FW_REV, &fw_rev);
	regmap_read(usbc->regmap, MAX77705_USBC_REG_UIC_FW_MINOR, &fw_minor);

	usbc->vbus = devm_regulator_get_optional(dev, "vbus");
	if (IS_ERR(usbc->vbus)) {
		if (PTR_ERR(usbc->vbus) == -ENODEV)
			usbc->vbus = NULL;
		else
			return dev_err_probe(dev, PTR_ERR(usbc->vbus),
					     "failed to get vbus regulator\n");
	}

	connector = device_get_named_child_node(dev, "connector");
	if (!connector)
		return dev_err_probe(dev, -ENODEV, "missing connector child node\n");

	usbc->role_sw = fwnode_usb_role_switch_get(connector);
	if (IS_ERR(usbc->role_sw)) {
		fwnode_handle_put(connector);
		return dev_err_probe(dev, PTR_ERR(usbc->role_sw),
				     "failed to get usb role switch\n");
	}

	cap.type = TYPEC_PORT_DRP;
	cap.data = TYPEC_PORT_DRD;
	cap.prefer_role = TYPEC_SINK;
	cap.revision = USB_TYPEC_REV_1_2;
	cap.pd_revision = 0x0300;
	cap.orientation_aware = true;
	cap.fwnode = connector;
	cap.driver_data = usbc;
	cap.ops = &max77705_usbc_ops;

	usbc->port = typec_register_port(dev, &cap);
	fwnode_handle_put(connector);
	if (IS_ERR(usbc->port)) {
		usb_role_switch_put(usbc->role_sw);
		return dev_err_probe(dev, PTR_ERR(usbc->port),
				     "failed to register Type-C port\n");
	}

	/* Clear any stale pending interrupts before requesting IRQ */
	regmap_read(usbc->regmap, MAX77705_USBC_REG_UIC_INT, &dummy);
	regmap_read(usbc->regmap, MAX77705_USBC_REG_CC_INT, &dummy);
	regmap_read(usbc->regmap, MAX77705_USBC_REG_PD_INT, &dummy);
	regmap_read(usbc->regmap, MAX77705_USBC_REG_VDM_INT, &dummy);

	ret = devm_request_threaded_irq(dev, i2c->irq, NULL, max77705_usbc_irq,
					IRQF_ONESHOT, "max77705-usbc", usbc);
	if (ret) {
		typec_unregister_port(usbc->port);
		usb_role_switch_put(usbc->role_sw);
		return dev_err_probe(dev, ret, "failed to request USBC IRQ\n");
	}

	/* Unmask UIC, CC, PD, and VDM interrupts */
	regmap_write(usbc->regmap, MAX77705_USBC_REG_UIC_INT_M, MAX77705_UIC_INT_M_INIT);
	regmap_write(usbc->regmap, MAX77705_USBC_REG_CC_INT_M, MAX77705_CC_INT_M_INIT);
	regmap_write(usbc->regmap, MAX77705_USBC_REG_PD_INT_M, MAX77705_PD_INT_M_INIT);
	regmap_write(usbc->regmap, MAX77705_USBC_REG_VDM_INT_M, MAX77705_VDM_INT_M_INIT);

	/* Enable SRCCAP + VDM / DisplayPort Alt Mode in USBC MCU */
	{
		u8 mode = MAX77705_ALTMODE_ENABLE_SRC_VDM;
		int alt_ret = max77705_usbc_opcode_cmd(usbc, MAX77705_OPCODE_SET_ALTMODE,
						       &mode, 1, NULL, 0);
		if (alt_ret)
			dev_warn(dev, "failed to enable altmode (0x55=0x%02x): %d\n",
				 mode, alt_ret);
		else
			dev_info(dev, "enabled altmode (0x55=0x%02x)\n", mode);
	}

	/* Sync initial attachment state (e.g. USB cable already plugged at boot) */
	max77705_usbc_sync_state(usbc, true);

	dev_set_drvdata(dev, usbc);
	device_create_file(dev, &dev_attr_pps_request);
	device_create_file(dev, &dev_attr_pps_status);
	device_create_file(dev, &dev_attr_re_dp);

	dev_info(dev, "MAX77705 USBC ready (hw=0x%02x fw=0x%02x.%u vbus=%s)\n",
		 hw_rev, fw_rev, fw_minor & 0x7, usbc->vbus ? "yes" : "no");

	return 0;
}

static void max77705_usbc_remove(struct i2c_client *i2c)
{
	struct max77705_usbc *usbc = i2c_get_clientdata(i2c);

	cancel_work_sync(&usbc->state_work);
	max77705_usbc_set_vbus(usbc, false);
	max77705_usbc_update_partner(usbc, false, TYPEC_ACCESSORY_NONE);
	typec_unregister_port(usbc->port);
	usb_role_switch_put(usbc->role_sw);
}

static void max77705_usbc_shutdown(struct i2c_client *i2c)
{
	struct max77705_usbc *usbc = i2c_get_clientdata(i2c);

	max77705_usbc_set_vbus(usbc, false);
}

static const struct of_device_id max77705_usbc_of_match[] = {
	{ .compatible = "maxim,max77705-usbc" },
	{ }
};
MODULE_DEVICE_TABLE(of, max77705_usbc_of_match);

static struct i2c_driver max77705_usbc_driver = {
	.driver = {
		.name = "max77705-usbc",
		.of_match_table = max77705_usbc_of_match,
	},
	.probe = max77705_usbc_probe,
	.remove = max77705_usbc_remove,
	.shutdown = max77705_usbc_shutdown,
};
module_i2c_driver(max77705_usbc_driver);

MODULE_DESCRIPTION("Maxim MAX77705 USB Type-C/PD/MUIC controller driver");
MODULE_LICENSE("GPL");

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm Sensor Registry (SNS_REG2) QRTR server.
 *
 * Advertises QMI service 271 (SNS_REG2, instance 2) over QRTR and serves
 * GROUP_READ (msg 0x0004) / GROUP_WRITE (msg 0x0005) requests from the
 * ADSP/SLPI Sensor Island using the sns.reg firmware blob (loaded lazily
 * via request_firmware()).
 *
 * On MSM8998 (F(x)tec Pro1), applies the stock sensors.qti 99-group layout
 * and SLPI quirks:
 * - gid=10 returns NOT FOUND to avoid an err_qdi.c:435 user-PD crash in
 *   the Invensense ICM gyro driver.
 * - gid=2690 (0x0a82) serves the primary sensor table from offset 0x1700
 *   (gid=2680 in sensors.qti), filtered by slot_mask.
 * - gid=2800 (0x0af0) pads from 4 to 12 bytes with reset_pin=0xffff to
 *   avoid a TZ-XPU-locked AP GPIO 0 read that resets the SoC.
 * - gid=3329 (0x0d01) is masked to 0xff to avoid the same GPIO 0 read.
 */

#include <linux/firmware.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/net.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/qrtr.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/unaligned.h>
#include <net/sock.h>

#include "qcom_sns_reg_groups.h"

#define SNS_REG2_SVC_ID		271
#define SNS_REG2_INST_ID	2
#define SNS_REG2_MSG_GROUP_READ	0x0004
#define SNS_REG2_MSG_GROUP_WRITE 0x0005
#define SNS_REG2_FW_NAME	"sns.reg"

static char *fw_name = SNS_REG2_FW_NAME;
module_param(fw_name, charp, 0444);
MODULE_PARM_DESC(fw_name, "Sensor registry firmware filename (default: sns.reg)");

static unsigned int slot_mask = 0x1f;
module_param(slot_mask, uint, 0644);
MODULE_PARM_DESC(slot_mask, "MSM8998 sensor slot mask for gid 2690 (default: 0x1f)");

struct qcom_sns_reg {
	struct platform_device *pdev;
	struct socket *sock;
	struct sockaddr_qrtr local;
	struct task_struct *thread;
	const struct firmware *fw;
	const struct sns_reg_grp *groups;
	size_t num_groups;
	bool msm8998_quirks;
	bool fw_warned;
};

static struct qcom_sns_reg *g_sns_reg;

static const struct sns_reg_grp *sns_reg_find_group(struct qcom_sns_reg *reg,
						    u16 gid)
{
	size_t i;

	for (i = 0; i < reg->num_groups; i++) {
		if (reg->groups[i].group_id == gid)
			return &reg->groups[i];
	}
	return NULL;
}

static int sns_reg_send(struct qcom_sns_reg *reg,
			const struct sockaddr_qrtr *dst,
			const void *buf, size_t len)
{
	struct kvec iv = { .iov_base = (void *)buf, .iov_len = len };
	struct msghdr msg = {
		.msg_name = (void *)dst,
		.msg_namelen = sizeof(*dst),
	};

	return kernel_sendmsg(reg->sock, &msg, &iv, 1, len);
}

static int sns_reg_advertise(struct qcom_sns_reg *reg)
{
	struct qrtr_ctrl_pkt pkt = {};
	struct sockaddr_qrtr ctrl = {
		.sq_family = AF_QIPCRTR,
		.sq_node = reg->local.sq_node,
		.sq_port = QRTR_PORT_CTRL,
	};

	pkt.cmd = cpu_to_le32(QRTR_TYPE_NEW_SERVER);
	pkt.server.service = cpu_to_le32(SNS_REG2_SVC_ID);
	pkt.server.instance = cpu_to_le32(SNS_REG2_INST_ID);
	pkt.server.node = cpu_to_le32(reg->local.sq_node);
	pkt.server.port = cpu_to_le32(reg->local.sq_port);

	return sns_reg_send(reg, &ctrl, &pkt, sizeof(pkt));
}

static int sns_reg_ensure_fw(struct qcom_sns_reg *reg)
{
	const char *name = fw_name;
	int ret;

	if (reg->fw)
		return 0;

	ret = request_firmware(&reg->fw, name, &reg->pdev->dev);
	if (ret && reg->msm8998_quirks && !strcmp(name, SNS_REG2_FW_NAME)) {
		name = "qcom/msm8998/fxtec/sns.reg";
		ret = request_firmware(&reg->fw, name, &reg->pdev->dev);
	}
	if (ret) {
		if (!reg->fw_warned) {
			dev_warn(&reg->pdev->dev,
				 "failed to load %s: %d (will retry)\n",
				 fw_name, ret);
			reg->fw_warned = true;
		}
		return ret;
	}

	dev_info(&reg->pdev->dev, "loaded %s (%zu bytes)\n",
		 name, reg->fw->size);
	return 0;
}

static void sns_reg_handle_group_read(struct qcom_sns_reg *reg,
				      const struct sockaddr_qrtr *src,
				      u16 txn, const u8 *tlv, u16 mlen)
{
	const struct sns_reg_grp *g;
	u16 gid = 0, pos = 0, rpos = 7;
	bool got_gid = false;
	u8 resp[320];

	while (pos + 3 <= mlen) {
		u8 t = tlv[pos];
		u16 l = get_unaligned_le16(tlv + pos + 1);

		pos += 3;
		if (pos + l > mlen)
			break;
		if (t == 0x01 && l == 2) {
			gid = get_unaligned_le16(tlv + pos);
			got_gid = true;
		}
		pos += l;
	}
	if (!got_gid)
		return;

	if (reg->msm8998_quirks && gid == 10)
		g = NULL;
	else
		g = sns_reg_find_group(reg, gid);

	if (!g || sns_reg_ensure_fw(reg) ||
	    (size_t)(g->offset + g->size) > reg->fw->size) {
		/* TLV 0x02: sns_common_resp_s_v01 { result=1, err=3 } */
		resp[rpos++] = 0x02;
		put_unaligned_le16(2, resp + rpos);
		rpos += 2;
		resp[rpos++] = 1;
		resp[rpos++] = 0x03;
	} else {
		u8 tmp[256];
		u16 sz = g->size;

		if (sz > sizeof(tmp))
			sz = sizeof(tmp);

		if (reg->msm8998_quirks && gid == 2690 &&
		    (size_t)(0x1700 + sz) <= reg->fw->size) {
			int k;

			memcpy(tmp, reg->fw->data + 0x1700, sz);
			for (k = 0; k < 5; k++) {
				if (!(slot_mask & BIT(k)))
					memset(tmp + 0x10 + k * 0x30, 0, 0x30);
			}
		} else {
			memcpy(tmp, reg->fw->data + g->offset, sz);
		}

		if (reg->msm8998_quirks && gid == 2800 && sz < 12) {
			memset(tmp + sz, 0, 12 - sz);
			tmp[10] = 0xff;
			tmp[11] = 0xff;
			sz = 12;
		}
		if (reg->msm8998_quirks && gid == 3329)
			memset(tmp, 0xff, sz);

		/* TLV 0x02: sns_common_resp_s_v01 { result=0, err=0 } */
		resp[rpos++] = 0x02;
		put_unaligned_le16(2, resp + rpos);
		rpos += 2;
		resp[rpos++] = 0;
		resp[rpos++] = 0;

		/* TLV 0x03: group_id (u16) */
		resp[rpos++] = 0x03;
		put_unaligned_le16(2, resp + rpos);
		rpos += 2;
		put_unaligned_le16(gid, resp + rpos);
		rpos += 2;

		/* TLV 0x04: data (u16 len + bytes) */
		resp[rpos++] = 0x04;
		put_unaligned_le16(2 + sz, resp + rpos);
		rpos += 2;
		put_unaligned_le16(sz, resp + rpos);
		rpos += 2;
		memcpy(resp + rpos, tmp, sz);
		rpos += sz;
	}

	resp[0] = 0x02; /* QMI RESPONSE */
	put_unaligned_le16(txn, resp + 1);
	put_unaligned_le16(SNS_REG2_MSG_GROUP_READ, resp + 3);
	put_unaligned_le16(rpos - 7, resp + 5);

	sns_reg_send(reg, src, resp, rpos);
}

static void sns_reg_handle_group_write(struct qcom_sns_reg *reg,
				       const struct sockaddr_qrtr *src,
				       u16 txn)
{
	u8 resp[16];
	u16 rpos = 7;

	/* Acknowledge SNS_REG2_GROUP_WRITE_REQ without modifying sns.reg. */
	resp[rpos++] = 0x02;
	put_unaligned_le16(2, resp + rpos);
	rpos += 2;
	resp[rpos++] = 0;
	resp[rpos++] = 0;

	resp[0] = 0x02; /* QMI RESPONSE */
	put_unaligned_le16(txn, resp + 1);
	put_unaligned_le16(SNS_REG2_MSG_GROUP_WRITE, resp + 3);
	put_unaligned_le16(rpos - 7, resp + 5);

	sns_reg_send(reg, src, resp, rpos);
}

static int sns_reg_thread(void *data)
{
	struct qcom_sns_reg *reg = data;
	u8 *buf;
	int ret;

	buf = kmalloc(512, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = sock_create_kern(&init_net, AF_QIPCRTR, SOCK_DGRAM,
			       PF_QIPCRTR, &reg->sock);
	if (ret < 0) {
		dev_err(&reg->pdev->dev, "QRTR socket failed: %d\n", ret);
		kfree(buf);
		return ret;
	}

	reg->sock->sk->sk_rcvtimeo = HZ;

	ret = kernel_getsockname(reg->sock, (struct sockaddr *)&reg->local);
	if (ret < 0) {
		dev_err(&reg->pdev->dev, "getsockname failed: %d\n", ret);
		goto out;
	}

	/* Auto-bind by issuing an empty NEW_LOOKUP before advertising. */
	{
		struct qrtr_ctrl_pkt lkp = {
			.cmd = cpu_to_le32(QRTR_TYPE_NEW_LOOKUP),
		};
		struct sockaddr_qrtr ctrl = {
			.sq_family = AF_QIPCRTR,
			.sq_node = reg->local.sq_node,
			.sq_port = QRTR_PORT_CTRL,
		};

		sns_reg_send(reg, &ctrl, &lkp, sizeof(lkp));
		kernel_getsockname(reg->sock, (struct sockaddr *)&reg->local);
	}

	ret = sns_reg_advertise(reg);
	if (ret < 0) {
		dev_err(&reg->pdev->dev, "advertise SNS_REG2 failed: %d\n", ret);
		goto out;
	}

	dev_info(&reg->pdev->dev,
		 "SNS_REG2 server online at node=%u port=%u (%s profile)\n",
		 reg->local.sq_node, reg->local.sq_port,
		 reg->msm8998_quirks ? "msm8998" : "default");

	while (!kthread_should_stop()) {
		struct sockaddr_qrtr src = {};
		struct kvec iv = { .iov_base = buf, .iov_len = 512 };
		struct msghdr msg = {
			.msg_name = &src,
			.msg_namelen = sizeof(src),
		};
		u16 txn, msg_id, mlen;

		ret = kernel_recvmsg(reg->sock, &msg, &iv, 1, 512, 0);
		if (ret == -EAGAIN || ret == -EWOULDBLOCK || ret == -ERESTARTSYS)
			continue;
		if (ret < 0)
			break;
		if (src.sq_port == QRTR_PORT_CTRL || ret < 7)
			continue;

		txn = get_unaligned_le16(buf + 1);
		msg_id = get_unaligned_le16(buf + 3);
		mlen = get_unaligned_le16(buf + 5);

		if (buf[0] == 0x00 && 7 + mlen <= ret) {
			if (msg_id == SNS_REG2_MSG_GROUP_READ)
				sns_reg_handle_group_read(reg, &src, txn,
							  buf + 7, mlen);
			else if (msg_id == SNS_REG2_MSG_GROUP_WRITE)
				sns_reg_handle_group_write(reg, &src, txn);
		}
	}

out:
	sock_release(reg->sock);
	reg->sock = NULL;
	kfree(buf);
	return 0;
}

static int __init qcom_sns_reg_init(void)
{
	struct qcom_sns_reg *reg;

	reg = kzalloc(sizeof(*reg), GFP_KERNEL);
	if (!reg)
		return -ENOMEM;

	if (of_machine_is_compatible("qcom,msm8998")) {
		reg->groups = sns_reg_groups_msm8998;
		reg->num_groups = ARRAY_SIZE(sns_reg_groups_msm8998);
		reg->msm8998_quirks = true;
	} else {
		reg->groups = sns_reg_groups_default;
		reg->num_groups = ARRAY_SIZE(sns_reg_groups_default);
		reg->msm8998_quirks = false;
	}

	reg->pdev = platform_device_register_simple("qcom-sns-reg", -1, NULL, 0);
	if (IS_ERR(reg->pdev)) {
		int ret = PTR_ERR(reg->pdev);

		kfree(reg);
		return ret;
	}

	reg->thread = kthread_run(sns_reg_thread, reg, "qcom-sns-reg");
	if (IS_ERR(reg->thread)) {
		int ret = PTR_ERR(reg->thread);

		platform_device_unregister(reg->pdev);
		kfree(reg);
		return ret;
	}

	g_sns_reg = reg;
	return 0;
}

static void __exit qcom_sns_reg_exit(void)
{
	struct qcom_sns_reg *reg = g_sns_reg;

	if (!reg)
		return;
	if (reg->thread)
		kthread_stop(reg->thread);
	release_firmware(reg->fw);
	platform_device_unregister(reg->pdev);
	kfree(reg);
	g_sns_reg = NULL;
}

module_init(qcom_sns_reg_init);
module_exit(qcom_sns_reg_exit);

MODULE_DESCRIPTION("Qualcomm Sensor Registry (SNS_REG2) QRTR server");
MODULE_LICENSE("GPL");

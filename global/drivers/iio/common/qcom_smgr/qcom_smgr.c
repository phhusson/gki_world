// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm Sensor Manager (SNS_SMGR) IIO driver.
 *
 * Discovers SNS_SMGR (QMI service 256) over QRTR, enumerates available
 * physical sensors via ALL_SENSOR_INFO (0x0005), and registers standard
 * Linux IIO devices for accelerometer, gyroscope, magnetometer, proximity,
 * ambient light, hall effect, and temperature readings fetched on demand
 * via BUFFERING_REQ (0x0021) / BUFFERING_IND (0x0022).
 */

#include <linux/completion.h>
#include <linux/iio/iio.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/net.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/qrtr.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/unaligned.h>
#include <net/sock.h>

#define SNS_SMGR_SVC_ID		256
#define SNS_SMGR_MSG_ALL_INFO	0x0005
#define SNS_SMGR_MSG_SINGLE_INFO 0x0006
#define SNS_SMGR_MSG_BUF_REQ	0x0021
#define SNS_SMGR_MSG_BUF_IND	0x0022

#define SNS_SMGR_MAX_DEVS	16
#define SNS_SMGR_RX_BUF_SIZE	2048
#define SNS_SMGR_CACHE_MS	100

struct qcom_smgr;

struct qcom_smgr_dev {
	struct qcom_smgr *smgr;
	struct iio_dev *indio_dev;
	u8 sensor_id;
	u8 data_type;
	u8 report_id;
	u16 max_rate;
	struct iio_mount_matrix orientation;
	int val[3];
	unsigned long last_jiffies;
	bool registered;
};

struct qcom_smgr {
	struct platform_device *pdev;
	struct socket *sock;
	struct sockaddr_qrtr local;
	struct sockaddr_qrtr smgr_addr;
	struct task_struct *thread;
	struct mutex io_lock;
	struct completion resp_done;
	struct completion ind_done;

	bool online;
	bool pending_resp;
	u16 txn;
	u16 expect_resp_mid;
	u8 expect_ind_rid;
	int ind_skip;
	int ind_val[3];
	bool ind_ok;

	u8 resp_buf[SNS_SMGR_RX_BUF_SIZE];
	int resp_len;

	u8 probe_sids[SNS_SMGR_MAX_DEVS];
	int probe_count;
	int probe_idx;

	struct qcom_smgr_dev *devs[SNS_SMGR_MAX_DEVS];
	int num_devs;
};

static struct qcom_smgr *g_smgr;

static const struct iio_mount_matrix *
qcom_smgr_get_mount_matrix(const struct iio_dev *indio_dev,
			   const struct iio_chan_spec *chan)
{
	const struct qcom_smgr_dev *sdev = iio_priv(indio_dev);

	return &sdev->orientation;
}

static const struct iio_chan_spec_ext_info qcom_smgr_accel_ext_info[] = {
	IIO_MOUNT_MATRIX(IIO_SHARED_BY_TYPE, qcom_smgr_get_mount_matrix),
	{ }
};

static const struct iio_chan_spec qcom_smgr_accel_chans[] = {
	{
		.type = IIO_ACCEL,
		.modified = 1,
		.channel2 = IIO_MOD_X,
		.scan_index = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.ext_info = qcom_smgr_accel_ext_info,
	},
	{
		.type = IIO_ACCEL,
		.modified = 1,
		.channel2 = IIO_MOD_Y,
		.scan_index = 1,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.ext_info = qcom_smgr_accel_ext_info,
	},
	{
		.type = IIO_ACCEL,
		.modified = 1,
		.channel2 = IIO_MOD_Z,
		.scan_index = 2,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
		.ext_info = qcom_smgr_accel_ext_info,
	},
};

static const struct iio_chan_spec qcom_smgr_gyro_chans[] = {
	{
		.type = IIO_ANGL_VEL,
		.modified = 1,
		.channel2 = IIO_MOD_X,
		.scan_index = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
	},
	{
		.type = IIO_ANGL_VEL,
		.modified = 1,
		.channel2 = IIO_MOD_Y,
		.scan_index = 1,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
	},
	{
		.type = IIO_ANGL_VEL,
		.modified = 1,
		.channel2 = IIO_MOD_Z,
		.scan_index = 2,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
	},
};

static const struct iio_chan_spec qcom_smgr_mag_chans[] = {
	{
		.type = IIO_MAGN,
		.modified = 1,
		.channel2 = IIO_MOD_X,
		.scan_index = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
	},
	{
		.type = IIO_MAGN,
		.modified = 1,
		.channel2 = IIO_MOD_Y,
		.scan_index = 1,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
	},
	{
		.type = IIO_MAGN,
		.modified = 1,
		.channel2 = IIO_MOD_Z,
		.scan_index = 2,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
	},
};

static const struct iio_chan_spec qcom_smgr_prox_chans[] = {
	{
		.type = IIO_PROXIMITY,
		.scan_index = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

static const struct iio_chan_spec qcom_smgr_light_chans[] = {
	{
		.type = IIO_LIGHT,
		.scan_index = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
	},
};

static const struct iio_chan_spec qcom_smgr_temp_chans[] = {
	{
		.type = IIO_TEMP,
		.scan_index = 0,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
	},
};

static int smgr_send(struct qcom_smgr *smgr, const struct sockaddr_qrtr *dst,
		     const void *buf, size_t len)
{
	struct kvec iv = { .iov_base = (void *)buf, .iov_len = len };
	struct msghdr msg = {
		.msg_name = (void *)dst,
		.msg_namelen = sizeof(*dst),
	};

	return kernel_sendmsg(smgr->sock, &msg, &iv, 1, len);
}

static int smgr_send_qmi(struct qcom_smgr *smgr, u16 mid,
			 const u8 *payload, u16 plen)
{
	u8 pkt[128];

	if (7 + plen > sizeof(pkt))
		return -EINVAL;
	pkt[0] = 0x00; /* QMI REQUEST */
	put_unaligned_le16(++smgr->txn, pkt + 1);
	put_unaligned_le16(mid, pkt + 3);
	put_unaligned_le16(plen, pkt + 5);
	if (plen)
		memcpy(pkt + 7, payload, plen);

	return smgr_send(smgr, &smgr->smgr_addr, pkt, 7 + plen);
}

static int smgr_send_buf_cancel(struct qcom_smgr *smgr, u8 rid)
{
	u8 creq[32];
	u16 cp = 0;

	creq[cp++] = 0x01;
	put_unaligned_le16(1, creq + cp);
	cp += 2;
	creq[cp++] = rid;

	creq[cp++] = 0x02;
	put_unaligned_le16(1, creq + cp);
	cp += 2;
	creq[cp++] = 2; /* Action = DELETE */

	creq[cp++] = 0x03;
	put_unaligned_le16(4, creq + cp);
	cp += 2;
	put_unaligned_le32(0, creq + cp);
	cp += 4;

	creq[cp++] = 0x04;
	put_unaligned_le16(1, creq + cp);
	cp += 2;
	creq[cp++] = 0;

	return smgr_send_qmi(smgr, SNS_SMGR_MSG_BUF_REQ, creq, cp);
}

static int smgr_sample_once(struct qcom_smgr_dev *sdev)
{
	struct qcom_smgr *smgr = sdev->smgr;
	u16 rate = (sdev->max_rate && sdev->max_rate < 10) ? sdev->max_rate : 10;
	u8 rreq[64];
	u16 rp = 0;
	int ret;

	if (!smgr->online)
		return -ENODEV;

	mutex_lock(&smgr->io_lock);

	if (sdev->last_jiffies &&
	    time_before(jiffies, sdev->last_jiffies + msecs_to_jiffies(SNS_SMGR_CACHE_MS))) {
		mutex_unlock(&smgr->io_lock);
		return 0;
	}

	rreq[rp++] = 0x01;
	put_unaligned_le16(1, rreq + rp);
	rp += 2;
	rreq[rp++] = sdev->report_id;

	rreq[rp++] = 0x02;
	put_unaligned_le16(1, rreq + rp);
	rp += 2;
	rreq[rp++] = 1; /* Action = ADD */

	rreq[rp++] = 0x03;
	put_unaligned_le16(4, rreq + rp);
	rp += 2;
	put_unaligned_le32((u32)rate << 16, rreq + rp); /* Q16 */
	rp += 4;

	rreq[rp++] = 0x04;
	put_unaligned_le16(9, rreq + rp);
	rp += 2;
	rreq[rp++] = 1; /* count */
	rreq[rp++] = sdev->sensor_id;
	rreq[rp++] = sdev->data_type;
	rreq[rp++] = 0; /* Decimation = SAMPLE */
	rreq[rp++] = 0; /* Calibration = RAW */
	put_unaligned_le16(rate, rreq + rp); /* SamplingRate */
	rp += 2;
	put_unaligned_le16(0, rreq + rp); /* SampleQuality */
	rp += 2;

	/* NotifySuspend: proc_type=0 (APPS), send_indications_during_suspend=1 */
	rreq[rp++] = 0x10;
	put_unaligned_le16(5, rreq + rp);
	rp += 2;
	put_unaligned_le32(0, rreq + rp);
	rp += 4;
	rreq[rp++] = 1;

	reinit_completion(&smgr->ind_done);
	smgr->expect_ind_rid = sdev->report_id;
	smgr->ind_skip = (sdev->sensor_id == 20) ? 1 : 0;
	smgr->ind_ok = false;

	ret = smgr_send_qmi(smgr, SNS_SMGR_MSG_BUF_REQ, rreq, rp);
	if (ret < 0)
		goto out;

	if (!wait_for_completion_timeout(&smgr->ind_done, msecs_to_jiffies(2000))) {
		ret = -ETIMEDOUT;
		goto cancel;
	}

	if (!smgr->ind_ok) {
		ret = -EIO;
		goto cancel;
	}

	memcpy(sdev->val, smgr->ind_val, sizeof(sdev->val));
	sdev->last_jiffies = jiffies;
	ret = 0;

cancel:
	smgr->expect_ind_rid = 0;
	smgr_send_buf_cancel(smgr, sdev->report_id);
out:
	mutex_unlock(&smgr->io_lock);
	return ret;
}

static int qcom_smgr_read_raw(struct iio_dev *indio_dev,
			      struct iio_chan_spec const *chan,
			      int *val, int *val2, long mask)
{
	struct qcom_smgr_dev *sdev = iio_priv(indio_dev);
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		ret = smgr_sample_once(sdev);
		if (ret)
			return ret;
		*val = sdev->val[chan->scan_index];
		return IIO_VAL_INT;
	case IIO_CHAN_INFO_SCALE:
		*val = 1;
		*val2 = 65536;
		return IIO_VAL_FRACTIONAL;
	default:
		return -EINVAL;
	}
}

static const struct iio_info qcom_smgr_iio_info = {
	.read_raw = qcom_smgr_read_raw,
};

static void smgr_unregister_devs(struct qcom_smgr *smgr)
{
	int i;

	for (i = 0; i < smgr->num_devs; i++) {
		struct qcom_smgr_dev *sdev = smgr->devs[i];

		if (!sdev)
			continue;
		if (sdev->registered) {
			iio_device_unregister(sdev->indio_dev);
			sdev->registered = false;
		}
		if (sdev->indio_dev)
			iio_device_free(sdev->indio_dev);
		smgr->devs[i] = NULL;
	}
	smgr->num_devs = 0;
}

static int smgr_register_one(struct qcom_smgr *smgr, const char *name,
			     u8 sensor_id, u8 data_type, u16 max_rate,
			     const struct iio_chan_spec *chans, int nchans)
{
	struct qcom_smgr_dev *sdev;
	struct iio_dev *indio_dev;
	int ret;

	if (smgr->num_devs >= SNS_SMGR_MAX_DEVS)
		return -ENOSPC;

	indio_dev = iio_device_alloc(&smgr->pdev->dev, sizeof(*sdev));
	if (!indio_dev)
		return -ENOMEM;

	sdev = iio_priv(indio_dev);
	sdev->smgr = smgr;
	sdev->indio_dev = indio_dev;
	sdev->sensor_id = sensor_id;
	sdev->data_type = data_type;
	sdev->max_rate = max_rate;
	sdev->report_id = 20 + smgr->num_devs;
	sdev->orientation = (struct iio_mount_matrix){
		.rotation = {
			"1", "0", "0",
			"0", "1", "0",
			"0", "0", "1",
		},
	};
	if (sensor_id == 0 && data_type == 0) {
		struct device_node *smgr_np, *child;

		smgr_np = of_find_compatible_node(NULL, NULL, "qcom,smgr");
		if (smgr_np) {
			child = of_get_child_by_name(smgr_np, "accelerometer");
			if (child) {
				if (of_property_read_string_array(
					    child, "mount-matrix",
					    sdev->orientation.rotation,
					    9) != 9) {
					sdev->orientation = (struct iio_mount_matrix){
						.rotation = {
							"1", "0", "0",
							"0", "1", "0",
							"0", "0", "1",
						},
					};
				}
				of_node_put(child);
			}
			of_node_put(smgr_np);
		}
	}

	indio_dev->name = name;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = chans;
	indio_dev->num_channels = nchans;
	indio_dev->info = &qcom_smgr_iio_info;

	ret = iio_device_register(indio_dev);
	if (ret) {
		iio_device_free(indio_dev);
		return ret;
	}

	sdev->registered = true;
	smgr->devs[smgr->num_devs++] = sdev;

	dev_info(&smgr->pdev->dev, "registered IIO device '%s' (sid=%u dt=%u)\n",
		 name, sensor_id, data_type);
	return 0;
}

static void smgr_register_by_sid_dt(struct qcom_smgr *smgr, u8 sid, u8 dt,
				    u16 max_rate)
{
	switch (sid) {
	case 0:
		if (dt == 0)
			smgr_register_one(smgr, "qcom-smgr-accel", 0, 0,
					  max_rate,
					  qcom_smgr_accel_chans,
					  ARRAY_SIZE(qcom_smgr_accel_chans));
		else if (dt == 1)
			smgr_register_one(smgr, "qcom-smgr-temp", 0, 1,
					  max_rate,
					  qcom_smgr_temp_chans,
					  ARRAY_SIZE(qcom_smgr_temp_chans));
		break;
	case 10:
		if (dt == 0)
			smgr_register_one(smgr, "qcom-smgr-gyro", 10, 0,
					  max_rate,
					  qcom_smgr_gyro_chans,
					  ARRAY_SIZE(qcom_smgr_gyro_chans));
		break;
	case 20:
		if (dt == 0)
			smgr_register_one(smgr, "qcom-smgr-mag", 20, 0,
					  max_rate,
					  qcom_smgr_mag_chans,
					  ARRAY_SIZE(qcom_smgr_mag_chans));
		break;
	case 40:
		if (dt == 0)
			smgr_register_one(smgr, "qcom-smgr-prox", 40, 0,
					  max_rate,
					  qcom_smgr_prox_chans,
					  ARRAY_SIZE(qcom_smgr_prox_chans));
		else if (dt == 1)
			smgr_register_one(smgr, "qcom-smgr-light", 40, 1,
					  max_rate,
					  qcom_smgr_light_chans,
					  ARRAY_SIZE(qcom_smgr_light_chans));
		break;
	default:
		break;
	}
}

static void smgr_send_single_info(struct qcom_smgr *smgr, u8 sid)
{
	u8 req[11];

	req[0] = 0x00;
	put_unaligned_le16(++smgr->txn, req + 1);
	put_unaligned_le16(SNS_SMGR_MSG_SINGLE_INFO, req + 3);
	put_unaligned_le16(4, req + 5);
	req[7] = 0x01;
	put_unaligned_le16(1, req + 8);
	req[10] = sid;

	smgr->pending_resp = true;
	smgr->expect_resp_mid = SNS_SMGR_MSG_SINGLE_INFO;
	smgr_send(smgr, &smgr->smgr_addr, req, sizeof(req));
}

static void smgr_handle_buf_resp(struct qcom_smgr *smgr, const u8 *buf, int len)
{
	u16 p = 7, mlen, end;

	if (len < 7 || !smgr->expect_ind_rid)
		return;
	mlen = get_unaligned_le16(buf + 5);
	end = min_t(int, 7 + mlen, len);

	while (p + 3 <= end) {
		u8 t = buf[p];
		u16 l = get_unaligned_le16(buf + p + 1);

		p += 3;
		if (p + l > end)
			break;
		if (t == 0x02 && l >= 2 && (buf[p] != 0 || buf[p + 1] != 0)) {
			smgr->ind_ok = false;
			complete(&smgr->ind_done);
			return;
		}
		p += l;
	}
}

static void smgr_handle_ind(struct qcom_smgr *smgr, const u8 *buf, int len)
{
	u16 p = 7, mlen, end;
	u8 rid = 0;

	if (len < 7)
		return;
	mlen = get_unaligned_le16(buf + 5);
	end = min_t(int, 7 + mlen, len);

	while (p + 3 <= end) {
		u8 t = buf[p];
		u16 l = get_unaligned_le16(buf + p + 1);

		p += 3;
		if (p + l > end)
			break;
		if (t == 0x01 && l == 1) {
			rid = buf[p];
		} else if (t == 0x03 && l >= 1 + 12 &&
			   smgr->expect_ind_rid && rid == smgr->expect_ind_rid) {
			if (smgr->ind_skip > 0) {
				smgr->ind_skip--;
				return;
			}
			smgr->ind_val[0] = (s32)get_unaligned_le32(buf + p + 1);
			smgr->ind_val[1] = (s32)get_unaligned_le32(buf + p + 5);
			smgr->ind_val[2] = (s32)get_unaligned_le32(buf + p + 9);
			smgr->ind_ok = true;
			complete(&smgr->ind_done);
			return;
		}
		p += l;
	}
}

static int smgr_thread(void *data)
{
	struct qcom_smgr *smgr = data;
	u8 *buf;
	int ret;

	buf = kmalloc(SNS_SMGR_RX_BUF_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	ret = sock_create_kern(&init_net, AF_QIPCRTR, SOCK_DGRAM,
			       PF_QIPCRTR, &smgr->sock);
	if (ret < 0) {
		dev_err(&smgr->pdev->dev, "QRTR socket failed: %d\n", ret);
		kfree(buf);
		return ret;
	}

	smgr->sock->sk->sk_rcvtimeo = HZ;
	kernel_getsockname(smgr->sock, (struct sockaddr *)&smgr->local);

	/* Watch for SNS_SMGR (256) coming online or going away. */
	{
		struct qrtr_ctrl_pkt lkp = {
			.cmd = cpu_to_le32(QRTR_TYPE_NEW_LOOKUP),
		};
		struct sockaddr_qrtr ctrl = {
			.sq_family = AF_QIPCRTR,
			.sq_node = smgr->local.sq_node,
			.sq_port = QRTR_PORT_CTRL,
		};

		lkp.server.service = cpu_to_le32(SNS_SMGR_SVC_ID);
		smgr_send(smgr, &ctrl, &lkp, sizeof(lkp));
	}

	while (!kthread_should_stop()) {
		struct sockaddr_qrtr src = {};
		struct kvec iv = { .iov_base = buf, .iov_len = SNS_SMGR_RX_BUF_SIZE };
		struct msghdr msg = {
			.msg_name = &src,
			.msg_namelen = sizeof(src),
		};
		bool need_probe = false;

		ret = kernel_recvmsg(smgr->sock, &msg, &iv, 1,
				     SNS_SMGR_RX_BUF_SIZE, MSG_DONTWAIT);
		if (ret == -EAGAIN || ret == -EWOULDBLOCK) {
			wait_event_interruptible_timeout(
				*sk_sleep(smgr->sock->sk),
				!skb_queue_empty(&smgr->sock->sk->sk_receive_queue) ||
				kthread_should_stop(),
				msecs_to_jiffies(50));
			continue;
		}
		if (ret == -ERESTARTSYS)
			continue;
		if (ret < 0)
			break;

		if (src.sq_port == QRTR_PORT_CTRL &&
		    ret >= (int)sizeof(struct qrtr_ctrl_pkt)) {
			struct qrtr_ctrl_pkt *c = (struct qrtr_ctrl_pkt *)buf;
			u32 cmd = le32_to_cpu(c->cmd);
			u32 svc = le32_to_cpu(c->server.service);
			u32 node = le32_to_cpu(c->server.node);
			u32 port = le32_to_cpu(c->server.port);

			if (svc != SNS_SMGR_SVC_ID)
				continue;

			if (cmd == QRTR_TYPE_NEW_SERVER && !smgr->online) {
				smgr->smgr_addr.sq_family = AF_QIPCRTR;
				smgr->smgr_addr.sq_node = node;
				smgr->smgr_addr.sq_port = port;
				smgr->online = true;
				need_probe = true;
				dev_info(&smgr->pdev->dev,
					 "SNS_SMGR online at node=%u port=%u\n",
					 node, port);
			} else if (cmd == QRTR_TYPE_DEL_SERVER && smgr->online) {
				smgr->online = false;
				smgr_unregister_devs(smgr);
				dev_info(&smgr->pdev->dev, "SNS_SMGR offline\n");
			}
			if (need_probe) {
				struct kvec req_iv;
				struct msghdr req_msg;
				u8 req[7];

				req[0] = 0x00;
				put_unaligned_le16(++smgr->txn, req + 1);
				put_unaligned_le16(SNS_SMGR_MSG_ALL_INFO, req + 3);
				put_unaligned_le16(0, req + 5);
				req_iv.iov_base = req;
				req_iv.iov_len = sizeof(req);
				req_msg.msg_name = &smgr->smgr_addr;
				req_msg.msg_namelen = sizeof(smgr->smgr_addr);
				req_msg.msg_control = NULL;
				req_msg.msg_controllen = 0;
				req_msg.msg_flags = 0;
				smgr->pending_resp = true;
				smgr->expect_resp_mid = SNS_SMGR_MSG_ALL_INFO;
				kernel_sendmsg(smgr->sock, &req_msg, &req_iv, 1, sizeof(req));
			}
			continue;
		}

		if (ret < 7)
			continue;

		if (buf[0] == 0x02 && smgr->pending_resp &&
		    get_unaligned_le16(buf + 3) == smgr->expect_resp_mid) {
			u16 mid = get_unaligned_le16(buf + 3);

			smgr->resp_len = min_t(int, ret, sizeof(smgr->resp_buf));
			memcpy(smgr->resp_buf, buf, smgr->resp_len);
			smgr->pending_resp = false;
			if (mid == SNS_SMGR_MSG_ALL_INFO && !smgr->num_devs) {
				u16 pos = 7, mlen = get_unaligned_le16(buf + 5);
				u16 end = min_t(int, 7 + mlen, smgr->resp_len);

				smgr->probe_count = 0;
				smgr->probe_idx = 0;
				while (pos + 3 <= end) {
					u8 t = buf[pos];
					u16 l = get_unaligned_le16(buf + pos + 1);

					pos += 3;
					if (pos + l > end)
						break;
					if (t == 0x03 && l >= 1) {
						u8 cnt = buf[pos];
						u16 p = pos + 1;
						int i;

						for (i = 0; i < cnt && p + 2 <= pos + l; i++) {
							u8 sid = buf[p++];
							u8 slen = buf[p++];

							if (p + slen > pos + l)
								break;
							p += slen;
							if (smgr->probe_count < SNS_SMGR_MAX_DEVS)
								smgr->probe_sids[smgr->probe_count++] = sid;
						}
					}
					pos += l;
				}
				if (smgr->probe_count > 0)
					smgr_send_single_info(smgr, smgr->probe_sids[0]);
			} else if (mid == SNS_SMGR_MSG_SINGLE_INFO) {
				u16 pos = 7, mlen = get_unaligned_le16(buf + 5);
				u16 end = min_t(int, 7 + mlen, smgr->resp_len);

				while (pos + 3 <= end) {
					u8 t = buf[pos];
					u16 l = get_unaligned_le16(buf + pos + 1);

					pos += 3;
					if (pos + l > end)
						break;
					if (t == 0x03 && l >= 1) {
						u8 cnt = buf[pos];
						u16 p = pos + 1;
						int i;

						for (i = 0; i < cnt && p + 3 <= pos + l; i++) {
							u8 esid = buf[p++];
							u8 edt = buf[p++];
							u8 nlen = buf[p++];
							u8 vlen;

							if (p + nlen + 1 > pos + l)
								break;
							p += nlen;
							vlen = buf[p++];
							if (p + vlen + 18 > pos + l)
								break;
							{
								u16 max_rate = get_unaligned_le16(buf + p + vlen + 4);

								p += vlen + 18;
								smgr_register_by_sid_dt(smgr, esid, edt,
											max_rate);
							}
						}
					}
					pos += l;
				}
				if (++smgr->probe_idx < smgr->probe_count)
					smgr_send_single_info(smgr,
							      smgr->probe_sids[smgr->probe_idx]);
			} else {
				complete(&smgr->resp_done);
			}
		} else if (buf[0] == 0x02 &&
			   get_unaligned_le16(buf + 3) == SNS_SMGR_MSG_BUF_REQ) {
			smgr_handle_buf_resp(smgr, buf, ret);
		} else if (buf[0] == 0x04 &&
			   get_unaligned_le16(buf + 3) == SNS_SMGR_MSG_BUF_IND) {
			smgr_handle_ind(smgr, buf, ret);
		}
	}

	smgr_unregister_devs(smgr);
	sock_release(smgr->sock);
	smgr->sock = NULL;
	kfree(buf);
	return 0;
}

static int __init qcom_smgr_init(void)
{
	struct qcom_smgr *smgr;

	smgr = kzalloc(sizeof(*smgr), GFP_KERNEL);
	if (!smgr)
		return -ENOMEM;

	mutex_init(&smgr->io_lock);
	init_completion(&smgr->resp_done);
	init_completion(&smgr->ind_done);

	smgr->pdev = platform_device_register_simple("qcom-smgr", -1, NULL, 0);
	if (IS_ERR(smgr->pdev)) {
		int ret = PTR_ERR(smgr->pdev);

		kfree(smgr);
		return ret;
	}

	smgr->thread = kthread_run(smgr_thread, smgr, "qcom-smgr");
	if (IS_ERR(smgr->thread)) {
		int ret = PTR_ERR(smgr->thread);

		platform_device_unregister(smgr->pdev);
		kfree(smgr);
		return ret;
	}

	g_smgr = smgr;
	return 0;
}

static void __exit qcom_smgr_exit(void)
{
	struct qcom_smgr *smgr = g_smgr;

	if (!smgr)
		return;
	if (smgr->thread)
		kthread_stop(smgr->thread);
	platform_device_unregister(smgr->pdev);
	kfree(smgr);
	g_smgr = NULL;
}

module_init(qcom_smgr_init);
module_exit(qcom_smgr_exit);

MODULE_DESCRIPTION("Qualcomm Sensor Manager (SNS_SMGR) IIO driver");
MODULE_LICENSE("GPL");

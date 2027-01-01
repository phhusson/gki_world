// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm QMI Thermal Sensor (QMI_TS, service 0x0017) thermal zone driver.
 *
 * Discovers QMI_TS over QRTR, enumerates sensors via GET_SENSOR_LIST (0x0020),
 * and exposes each sensor (e.g. pa, pa_1, modem_bcl_warning) as a standard
 * Linux thermal zone fetched on demand via REGISTER_NOTIFICATION_TEMP (0x0021)
 * and TEMP_REPORT_IND (0x0022).
 */

#include <linux/completion.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/net.h>
#include <linux/platform_device.h>
#include <linux/qrtr.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/thermal.h>
#include <linux/unaligned.h>
#include <net/sock.h>

#define QMI_TS_SVC_ID		0x0017
#define QMI_TS_MSG_GET_SENSORS	0x0020
#define QMI_TS_MSG_REG_NOTIF	0x0021
#define QMI_TS_MSG_TEMP_IND	0x0022

#define QMI_TS_MAX_SENSORS	16
#define QMI_TS_NAME_LEN		32
#define QMI_TS_RX_BUF_SIZE	512
#define QMI_TS_CACHE_MS		1000

struct qcom_ts;

struct qcom_ts_sensor {
	struct qcom_ts *ts;
	struct thermal_zone_device *tzd;
	char name[QMI_TS_NAME_LEN];
	char tz_name[QMI_TS_NAME_LEN + 8];
	int temp_mc;
	unsigned long last_jiffies;
};

struct qcom_ts {
	struct platform_device *pdev;
	struct socket *sock;
	struct sockaddr_qrtr local;
	struct sockaddr_qrtr svc_addr;
	struct task_struct *thread;
	struct mutex io_lock;
	struct completion resp_done;
	struct completion ind_done;

	bool online;
	bool enumerated;
	u16 txn;
	struct work_struct enum_work;

	bool pending_resp;
	u16 expect_resp_mid;
	u8 resp_buf[QMI_TS_RX_BUF_SIZE];
	int resp_len;

	bool pending_ind;
	char expect_ind_name[QMI_TS_NAME_LEN];
	int ind_temp_mc;
	bool ind_ok;

	struct qcom_ts_sensor sensors[QMI_TS_MAX_SENSORS];
	int num_sensors;
};

static struct qcom_ts *g_ts;

/* Pure-integer IEEE-754 binary32 -> signed millidegrees C. */
static int f32_to_milli(u32 bits)
{
	int sign = (bits >> 31) & 1;
	int exp = ((bits >> 23) & 0xff) - 127;
	u32 frac = bits & 0x7fffff;
	u64 mant, num;
	int shift;
	s64 res;

	if (exp == 128)
		return 0;
	if (exp == -127) {
		if (!frac)
			return 0;
		exp = -126;
		mant = frac;
	} else {
		mant = (1u << 23) | frac;
	}

	shift = exp - 23;
	num = mant * 1000ULL;
	if (shift >= 0) {
		res = shift >= 31 ? INT_MAX : (s64)(num << shift);
	} else {
		int rshift = -shift;

		res = rshift >= 63 ? 0 :
			(s64)((num + (1ULL << (rshift - 1))) >> rshift);
	}
	if (res > INT_MAX)
		res = INT_MAX;
	return sign ? -(int)res : (int)res;
}

static int ts_send_raw(struct qcom_ts *ts, const struct sockaddr_qrtr *dst,
		       const void *buf, size_t len)
{
	struct msghdr msg = {
		.msg_name = (void *)dst,
		.msg_namelen = sizeof(*dst),
	};
	struct kvec iv = {
		.iov_base = (void *)buf,
		.iov_len = len,
	};

	return kernel_sendmsg(ts->sock, &msg, &iv, 1, len);
}

static int ts_send_qmi(struct qcom_ts *ts, u16 msg_id, const u8 *tlvs, u16 tlen)
{
	u8 pkt[128];
	u16 txn;

	if (7 + tlen > sizeof(pkt))
		return -EMSGSIZE;

	txn = ++ts->txn;
	pkt[0] = 0x00;
	put_unaligned_le16(txn, pkt + 1);
	put_unaligned_le16(msg_id, pkt + 3);
	put_unaligned_le16(tlen, pkt + 5);
	if (tlen)
		memcpy(pkt + 7, tlvs, tlen);

	return ts_send_raw(ts, &ts->svc_addr, pkt, 7 + tlen);
}

static int qcom_ts_get_temp(struct thermal_zone_device *tzd, int *temp)
{
	struct qcom_ts_sensor *s = thermal_zone_device_priv(tzd);
	struct qcom_ts *ts = s->ts;
	u8 tlvs[64];
	u8 slen = strlen(s->name);
	u16 off;
	unsigned long timeout;
	int ret;

	if (!ts->online)
		return -ENODEV;

	mutex_lock(&ts->io_lock);
	if (s->last_jiffies &&
	    time_before(jiffies, s->last_jiffies + msecs_to_jiffies(QMI_TS_CACHE_MS))) {
		*temp = s->temp_mc;
		mutex_unlock(&ts->io_lock);
		return 0;
	}

	/* TLV 0x01: sensor_id string; TLV 0x02: send_current_temp_report = 1 */
	tlvs[0] = 0x01;
	put_unaligned_le16(1 + slen, tlvs + 1);
	tlvs[3] = slen;
	memcpy(tlvs + 4, s->name, slen);
	off = 4 + slen;
	tlvs[off] = 0x02;
	put_unaligned_le16(1, tlvs + off + 1);
	tlvs[off + 3] = 1;
	off += 4;

	reinit_completion(&ts->resp_done);
	reinit_completion(&ts->ind_done);
	ts->pending_resp = true;
	ts->expect_resp_mid = QMI_TS_MSG_REG_NOTIF;
	ts->pending_ind = true;
	strscpy(ts->expect_ind_name, s->name, sizeof(ts->expect_ind_name));
	ts->ind_ok = false;

	ret = ts_send_qmi(ts, QMI_TS_MSG_REG_NOTIF, tlvs, off);
	if (ret < 0) {
		ts->pending_resp = false;
		ts->pending_ind = false;
		mutex_unlock(&ts->io_lock);
		return ret;
	}

	timeout = wait_for_completion_timeout(&ts->ind_done,
					      msecs_to_jiffies(500));
	ts->pending_resp = false;
	ts->pending_ind = false;

	if (!timeout || !ts->ind_ok) {
		mutex_unlock(&ts->io_lock);
		return -ETIMEDOUT;
	}

	s->temp_mc = ts->ind_temp_mc;
	s->last_jiffies = jiffies;
	*temp = s->temp_mc;
	mutex_unlock(&ts->io_lock);
	return 0;
}

static const struct thermal_zone_device_ops qcom_ts_ops = {
	.get_temp = qcom_ts_get_temp,
};

static void ts_enumerate_work_fn(struct work_struct *work)
{
	struct qcom_ts *ts = container_of(work, struct qcom_ts, enum_work);
	unsigned long timeout;
	int off, tlen, count, i, pos, nreg = 0;

	if (ts->enumerated)
		return;

	mutex_lock(&ts->io_lock);
	reinit_completion(&ts->resp_done);
	ts->pending_resp = true;
	ts->expect_resp_mid = QMI_TS_MSG_GET_SENSORS;
	if (ts_send_qmi(ts, QMI_TS_MSG_GET_SENSORS, NULL, 0) < 0) {
		ts->pending_resp = false;
		mutex_unlock(&ts->io_lock);
		return;
	}
	timeout = wait_for_completion_timeout(&ts->resp_done,
					      msecs_to_jiffies(1000));
	ts->pending_resp = false;
	if (!timeout || ts->resp_len < 7) {
		mutex_unlock(&ts->io_lock);
		return;
	}

	tlen = get_unaligned_le16(ts->resp_buf + 5);
	for (off = 7; off + 3 <= ts->resp_len && off + 3 <= 7 + tlen; ) {
		u8 t = ts->resp_buf[off];
		u16 l = get_unaligned_le16(ts->resp_buf + off + 1);

		off += 3;
		if (off + l > ts->resp_len)
			break;
		if (t == 0x10 && l >= 1) {
			count = ts->resp_buf[off];
			pos = off + 1;
			for (i = 0; i < count && i < QMI_TS_MAX_SENSORS && pos < off + l; i++) {
				u8 slen = ts->resp_buf[pos++];
				struct qcom_ts_sensor *s = &ts->sensors[nreg];
				char name_copy[QMI_TS_NAME_LEN];

				if (pos + slen > off + l)
					break;
				if (slen == 0 || slen >= QMI_TS_NAME_LEN) {
					pos += slen;
					continue;
				}
				memcpy(name_copy, ts->resp_buf + pos, slen);
				name_copy[slen] = '\0';
				strscpy(s->name, name_copy, sizeof(s->name));
				pos += slen;
				if (strlen("qcom-ts-") + slen < THERMAL_NAME_LENGTH)
					snprintf(s->tz_name, sizeof(s->tz_name),
						 "qcom-ts-%s", name_copy);
				else
					strscpy(s->tz_name, name_copy,
						THERMAL_NAME_LENGTH);
				s->ts = ts;
				nreg++;
			}
			ts->enumerated = true;
		}
		off += l;
	}
	ts->num_sensors = nreg;
	mutex_unlock(&ts->io_lock);

	/* Register thermal zones outside io_lock (enable triggers get_temp). */
	for (i = 0; i < nreg; i++) {
		struct qcom_ts_sensor *s = &ts->sensors[i];

		s->tzd = thermal_zone_device_register_with_trips(
				s->tz_name, NULL, 0, s,
				&qcom_ts_ops, NULL, 0, 0);
		if (IS_ERR(s->tzd)) {
			dev_warn(&ts->pdev->dev,
				 "failed to register tz '%s': %ld\n",
				 s->tz_name, PTR_ERR(s->tzd));
			s->tzd = NULL;
			continue;
		}
		thermal_zone_device_enable(s->tzd);
		dev_info(&ts->pdev->dev, "registered thermal zone '%s'\n",
			 s->tz_name);
	}
}

static void ts_handle_ind(struct qcom_ts *ts, const u8 *buf, int n)
{
	u16 mid = get_unaligned_le16(buf + 3);
	u16 tlen = get_unaligned_le16(buf + 5);
	char name[QMI_TS_NAME_LEN] = {0};
	bool have_temp = false;
	u32 temp_bits = 0;
	int off;

	if (!ts->pending_ind || mid != QMI_TS_MSG_TEMP_IND)
		return;

	for (off = 7; off + 3 <= n && off + 3 <= 7 + tlen; ) {
		u8 t = buf[off];
		u16 l = get_unaligned_le16(buf + off + 1);

		off += 3;
		if (off + l > n)
			break;
		if (t == 0x01 && l >= 1) {
			u8 slen = buf[off];

			if (1 + slen <= l && slen < sizeof(name)) {
				memcpy(name, buf + off + 1, slen);
				name[slen] = '\0';
			}
		} else if (t == 0x10 && l == 4) {
			temp_bits = get_unaligned_le32(buf + off);
			have_temp = true;
		}
		off += l;
	}

	if (have_temp && !strcmp(name, ts->expect_ind_name)) {
		ts->ind_temp_mc = f32_to_milli(temp_bits);
		ts->ind_ok = true;
		complete(&ts->ind_done);
	}
}

static int ts_rx_fn(void *arg)
{
	struct qcom_ts *ts = arg;
	struct sockaddr_qrtr ns = {0};
	struct qrtr_ctrl_pkt pkt = {0};
	u8 *buf;

	buf = kmalloc(QMI_TS_RX_BUF_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	kernel_getsockname(ts->sock, (struct sockaddr *)&ts->local);
	ns.sq_family = AF_QIPCRTR;
	ns.sq_node = ts->local.sq_node;
	ns.sq_port = QRTR_PORT_CTRL;
	pkt.cmd = cpu_to_le32(QRTR_TYPE_NEW_LOOKUP);
	pkt.server.service = cpu_to_le32(QMI_TS_SVC_ID);
	ts_send_raw(ts, &ns, &pkt, sizeof(pkt));

	while (!kthread_should_stop()) {
		struct sockaddr_qrtr src = {0};
		struct msghdr msg = {
			.msg_name = &src,
			.msg_namelen = sizeof(src),
		};
		struct kvec iv = {
			.iov_base = buf,
			.iov_len = QMI_TS_RX_BUF_SIZE,
		};
		int n;

		wait_event_interruptible(*sk_sleep(ts->sock->sk),
					 kthread_should_stop() ||
					 !skb_queue_empty_lockless(&ts->sock->sk->sk_receive_queue));
		if (kthread_should_stop())
			break;

		n = kernel_recvmsg(ts->sock, &msg, &iv, 1,
				   QMI_TS_RX_BUF_SIZE, MSG_DONTWAIT);
		if (n <= 0)
			continue;

		if (src.sq_port == QRTR_PORT_CTRL &&
		    n >= sizeof(struct qrtr_ctrl_pkt)) {
			const struct qrtr_ctrl_pkt *cp =
				(const struct qrtr_ctrl_pkt *)buf;
			u32 cmd = le32_to_cpu(cp->cmd);
			u32 svc = le32_to_cpu(cp->server.service);

			if (svc != QMI_TS_SVC_ID)
				continue;
			if (cmd == QRTR_TYPE_NEW_SERVER) {
				ts->svc_addr.sq_family = AF_QIPCRTR;
				ts->svc_addr.sq_node = le32_to_cpu(cp->server.node);
				ts->svc_addr.sq_port = le32_to_cpu(cp->server.port);
				ts->online = true;
				dev_info(&ts->pdev->dev,
					 "QMI_TS online at node=%u port=%u\n",
					 ts->svc_addr.sq_node,
					 ts->svc_addr.sq_port);
				schedule_work(&ts->enum_work);
			} else if (cmd == QRTR_TYPE_DEL_SERVER) {
				ts->online = false;
			}
			continue;
		}

		if (n < 7)
			continue;

		if (buf[0] == 0x02 && ts->pending_resp) {
			u16 mid = get_unaligned_le16(buf + 3);

			if (mid == ts->expect_resp_mid) {
				int cp = min(n, QMI_TS_RX_BUF_SIZE);

				memcpy(ts->resp_buf, buf, cp);
				ts->resp_len = cp;
				complete(&ts->resp_done);
			}
		} else if (buf[0] == 0x04) {
			ts_handle_ind(ts, buf, n);
		}
	}

	kfree(buf);
	return 0;
}

static int __init qcom_ts_init(void)
{
	struct qcom_ts *ts;
	int ret;

	ts = kzalloc(sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;

	mutex_init(&ts->io_lock);
	init_completion(&ts->resp_done);
	init_completion(&ts->ind_done);
	INIT_WORK(&ts->enum_work, ts_enumerate_work_fn);

	ts->pdev = platform_device_register_simple("qcom-ts", -1, NULL, 0);
	if (IS_ERR(ts->pdev)) {
		ret = PTR_ERR(ts->pdev);
		goto err_free;
	}

	ret = sock_create_kern(&init_net, AF_QIPCRTR, SOCK_DGRAM, 0, &ts->sock);
	if (ret < 0)
		goto err_pdev;

	ts->thread = kthread_run(ts_rx_fn, ts, "qcom_ts");
	if (IS_ERR(ts->thread)) {
		ret = PTR_ERR(ts->thread);
		goto err_sock;
	}

	g_ts = ts;
	return 0;

err_sock:
	sock_release(ts->sock);
err_pdev:
	platform_device_unregister(ts->pdev);
err_free:
	kfree(ts);
	return ret;
}

static void __exit qcom_ts_exit(void)
{
	struct qcom_ts *ts = g_ts;
	int i;

	if (!ts)
		return;

	kthread_stop(ts->thread);
	cancel_work_sync(&ts->enum_work);
	for (i = 0; i < ts->num_sensors; i++) {
		if (ts->sensors[i].tzd)
			thermal_zone_device_unregister(ts->sensors[i].tzd);
	}
	sock_release(ts->sock);
	platform_device_unregister(ts->pdev);
	kfree(ts);
	g_ts = NULL;
}

module_init(qcom_ts_init);
module_exit(qcom_ts_exit);

MODULE_DESCRIPTION("Qualcomm QMI_TS (0x0017) thermal zone driver over QRTR");
MODULE_LICENSE("GPL");

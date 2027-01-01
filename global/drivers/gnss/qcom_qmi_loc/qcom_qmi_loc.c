// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal in-kernel Qualcomm QMI_LOC (0x0010) GNSS driver over QRTR.
 *
 * Exposes /dev/gnssX (GNSS_TYPE_NMEA) with strictly on-demand tracking:
 *   - .open() registers QMI_LOC_EVENT_NMEA and sends QMI_LOC_START.
 *   - .close() sends QMI_LOC_STOP.
 *   - Incoming IND_NMEA (0x0026) payloads are passed to gnss_insert_raw().
 *
 * Userspace AGPS tools (NTP + XTRA3) continue to work concurrently on their
 * own separate AF_QIPCRTR socket.
 */

#include <linux/gnss.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/net.h>
#include <linux/platform_device.h>
#include <linux/qrtr.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/wait.h>
#include <net/sock.h>

#define QMI_LOC_SVC		0x0010
#define MSG_REG_EVENTS		0x0021
#define MSG_START		0x0022
#define MSG_STOP		0x0023
#define IND_NMEA		0x0026

#define QMI_LOC_EVENT_NMEA	0x04ULL
#define QMI_LOC_SESSION_ID	1

struct qcom_qmi_loc {
	struct platform_device *pdev;
	struct gnss_device *gdev;
	struct socket *sock;
	struct task_struct *rx_task;
	struct sockaddr_qrtr svc_addr;
	struct mutex lock;
	bool svc_ready;
	bool opened;
	bool started;
	u16 txn;
};

static struct qcom_qmi_loc *g_loc;

static void put_u16(u8 *p, u16 v)
{
	p[0] = v & 0xff;
	p[1] = v >> 8;
}

static void put_u32(u8 *p, u32 v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

static void put_u64(u8 *p, u64 v)
{
	put_u32(p, (u32)v);
	put_u32(p + 4, (u32)(v >> 32));
}

static int tlv_add(u8 *buf, int off, u8 type, const void *data, u16 len)
{
	buf[off] = type;
	put_u16(buf + off + 1, len);
	if (len)
		memcpy(buf + off + 3, data, len);
	return off + 3 + len;
}

static int loc_send_raw(struct qcom_qmi_loc *loc, const struct sockaddr_qrtr *dst,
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

	return kernel_sendmsg(loc->sock, &msg, &iv, 1, len);
}

static int loc_send_qmi(struct qcom_qmi_loc *loc, u16 msg_id,
			const u8 *tlvs, u16 tlv_len)
{
	u8 pkt[128];
	u16 txn;

	if (7 + tlv_len > sizeof(pkt))
		return -EMSGSIZE;

	txn = ++loc->txn;
	pkt[0] = 0x00; /* request */
	put_u16(pkt + 1, txn);
	put_u16(pkt + 3, msg_id);
	put_u16(pkt + 5, tlv_len);
	if (tlv_len)
		memcpy(pkt + 7, tlvs, tlv_len);

	return loc_send_raw(loc, &loc->svc_addr, pkt, 7 + tlv_len);
}

/* Caller must hold loc->lock. */
static int loc_start_locked(struct qcom_qmi_loc *loc)
{
	u8 tlvs[64], tmp[8];
	int tlen, ret;

	if (!loc->svc_ready || loc->started)
		return 0;

	put_u64(tmp, QMI_LOC_EVENT_NMEA);
	tlen = tlv_add(tlvs, 0, 0x01, tmp, 8);
	ret = loc_send_qmi(loc, MSG_REG_EVENTS, tlvs, tlen);
	if (ret < 0)
		return ret;

	tlen = 0;
	tmp[0] = QMI_LOC_SESSION_ID;
	tlen = tlv_add(tlvs, tlen, 0x01, tmp, 1);
	put_u32(tmp, 1); /* periodic fixes */
	tlen = tlv_add(tlvs, tlen, 0x10, tmp, 4);
	put_u32(tmp, 1); /* intermediate reports enabled */
	tlen = tlv_add(tlvs, tlen, 0x12, tmp, 4);
	put_u32(tmp, 1000); /* 1000 ms interval */
	tlen = tlv_add(tlvs, tlen, 0x13, tmp, 4);
	ret = loc_send_qmi(loc, MSG_START, tlvs, tlen);
	if (ret < 0)
		return ret;

	loc->started = true;
	pr_info("qcom_qmi_loc: started GNSS session on node=%u port=%u\n",
		loc->svc_addr.sq_node, loc->svc_addr.sq_port);
	return 0;
}

/* Caller must hold loc->lock. */
static void loc_stop_locked(struct qcom_qmi_loc *loc)
{
	u8 tlvs[16], tmp[1] = { QMI_LOC_SESSION_ID };
	int tlen;

	if (!loc->started)
		return;

	if (loc->svc_ready) {
		tlen = tlv_add(tlvs, 0, 0x01, tmp, 1);
		loc_send_qmi(loc, MSG_STOP, tlvs, tlen);
	}
	loc->started = false;
	pr_info("qcom_qmi_loc: stopped GNSS session\n");
}

static int qcom_qmi_loc_open(struct gnss_device *gdev)
{
	struct qcom_qmi_loc *loc = gnss_get_drvdata(gdev);
	int ret = 0;

	mutex_lock(&loc->lock);
	loc->opened = true;
	if (loc->svc_ready)
		ret = loc_start_locked(loc);
	mutex_unlock(&loc->lock);

	return ret;
}

static void qcom_qmi_loc_close(struct gnss_device *gdev)
{
	struct qcom_qmi_loc *loc = gnss_get_drvdata(gdev);

	mutex_lock(&loc->lock);
	loc->opened = false;
	loc_stop_locked(loc);
	mutex_unlock(&loc->lock);
}

static const struct gnss_operations qcom_qmi_loc_ops = {
	.open = qcom_qmi_loc_open,
	.close = qcom_qmi_loc_close,
};

static void loc_handle_nmea(struct qcom_qmi_loc *loc, const u8 *p, u16 len)
{
	u16 off = 0;

	while (off + 3 <= len) {
		u8 t = p[off];
		u16 l = p[off + 1] | (p[off + 2] << 8);

		off += 3;
		if (off + l > len)
			break;
		if (t == 0x01 && l > 0) {
			gnss_insert_raw(loc->gdev, p + off, l);
			if (p[off + l - 1] != '\n')
				gnss_insert_raw(loc->gdev, "\n", 1);
		}
		off += l;
	}
}

static int loc_rx_fn(void *data)
{
	struct qcom_qmi_loc *loc = data;
	struct sockaddr_qrtr me = {0}, ns = {0};
	struct qrtr_ctrl_pkt pkt = {0};
	u8 *buf;

	buf = kmalloc(2048, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	kernel_getsockname(loc->sock, (struct sockaddr *)&me);
	ns.sq_family = AF_QIPCRTR;
	ns.sq_node = me.sq_node;
	ns.sq_port = QRTR_PORT_CTRL;
	pkt.cmd = cpu_to_le32(QRTR_TYPE_NEW_LOOKUP);
	pkt.server.service = cpu_to_le32(QMI_LOC_SVC);
	loc_send_raw(loc, &ns, &pkt, sizeof(pkt));

	while (!kthread_should_stop()) {
		struct sockaddr_qrtr src = {0};
		struct msghdr msg = {
			.msg_name = &src,
			.msg_namelen = sizeof(src),
		};
		struct kvec iv = {
			.iov_base = buf,
			.iov_len = 2048,
		};
		int n;

		wait_event_interruptible(*sk_sleep(loc->sock->sk),
					 kthread_should_stop() ||
					 !skb_queue_empty_lockless(&loc->sock->sk->sk_receive_queue));
		if (kthread_should_stop())
			break;

		n = kernel_recvmsg(loc->sock, &msg, &iv, 1, 2048, MSG_DONTWAIT);
		if (n <= 0)
			continue;

		if (src.sq_port == QRTR_PORT_CTRL && n >= sizeof(struct qrtr_ctrl_pkt)) {
			struct qrtr_ctrl_pkt *cp = (struct qrtr_ctrl_pkt *)buf;
			u32 cmd = le32_to_cpu(cp->cmd);
			u32 svc = le32_to_cpu(cp->server.service);

			if (svc != QMI_LOC_SVC)
				continue;

			mutex_lock(&loc->lock);
			if (cmd == QRTR_TYPE_NEW_SERVER) {
				loc->svc_addr.sq_family = AF_QIPCRTR;
				loc->svc_addr.sq_node = le32_to_cpu(cp->server.node);
				loc->svc_addr.sq_port = le32_to_cpu(cp->server.port);
				loc->svc_ready = true;
				pr_info("qcom_qmi_loc: found QMI_LOC at node=%u port=%u\n",
					loc->svc_addr.sq_node, loc->svc_addr.sq_port);
				if (loc->opened)
					loc_start_locked(loc);
			} else if (cmd == QRTR_TYPE_DEL_SERVER) {
				loc->svc_ready = false;
				loc->started = false;
				pr_info("qcom_qmi_loc: QMI_LOC service went away\n");
			}
			mutex_unlock(&loc->lock);
			continue;
		}

		if (n >= 7 && buf[0] == 0x04) {
			u16 msg_id = buf[3] | (buf[4] << 8);
			u16 len = buf[5] | (buf[6] << 8);

			if (msg_id == IND_NMEA && 7 + len <= n)
				loc_handle_nmea(loc, buf + 7, len);
		}
	}

	kfree(buf);
	return 0;
}

static int __init qcom_qmi_loc_init(void)
{
	struct qcom_qmi_loc *loc;
	int ret;

	loc = kzalloc(sizeof(*loc), GFP_KERNEL);
	if (!loc)
		return -ENOMEM;

	mutex_init(&loc->lock);

	loc->pdev = platform_device_register_simple("qcom-qmi-loc", -1, NULL, 0);
	if (IS_ERR(loc->pdev)) {
		ret = PTR_ERR(loc->pdev);
		goto err_free;
	}

	ret = sock_create_kern(&init_net, AF_QIPCRTR, SOCK_DGRAM, 0, &loc->sock);
	if (ret < 0)
		goto err_pdev;

	loc->gdev = gnss_allocate_device(&loc->pdev->dev);
	if (!loc->gdev) {
		ret = -ENOMEM;
		goto err_sock;
	}
	loc->gdev->type = GNSS_TYPE_NMEA;
	loc->gdev->ops = &qcom_qmi_loc_ops;
	gnss_set_drvdata(loc->gdev, loc);

	ret = gnss_register_device(loc->gdev);
	if (ret < 0)
		goto err_gdev;

	loc->rx_task = kthread_run(loc_rx_fn, loc, "qcom_qmi_loc");
	if (IS_ERR(loc->rx_task)) {
		ret = PTR_ERR(loc->rx_task);
		goto err_unreg;
	}

	g_loc = loc;
	return 0;

err_unreg:
	gnss_deregister_device(loc->gdev);
err_gdev:
	gnss_put_device(loc->gdev);
err_sock:
	sock_release(loc->sock);
err_pdev:
	platform_device_unregister(loc->pdev);
err_free:
	kfree(loc);
	return ret;
}

static void __exit qcom_qmi_loc_exit(void)
{
	struct qcom_qmi_loc *loc = g_loc;

	if (!loc)
		return;

	kthread_stop(loc->rx_task);
	mutex_lock(&loc->lock);
	loc_stop_locked(loc);
	mutex_unlock(&loc->lock);
	gnss_deregister_device(loc->gdev);
	gnss_put_device(loc->gdev);
	sock_release(loc->sock);
	platform_device_unregister(loc->pdev);
	kfree(loc);
	g_loc = NULL;
}

module_init(qcom_qmi_loc_init);
module_exit(qcom_qmi_loc_exit);

MODULE_DESCRIPTION("Qualcomm QMI_LOC GNSS driver over QRTR");
MODULE_LICENSE("GPL");

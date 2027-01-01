// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal in-kernel Qualcomm SEE / SSC (SNS_CLIENT_SVC 400) IIO driver.
 * Talks protobuf-over-QRTR directly to ADSP/SLPI with zero userspace deps.
 */

#include <linux/completion.h>
#include <linux/iio/iio.h>
#include <linux/jiffies.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/net.h>
#include <linux/qrtr.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/string.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <net/sock.h>

#define SNS_CLIENT_SVC_ID		400
#define SNS_CLIENT_REQ_MSG_ID		0x0020
#define SNS_CLIENT_IND_MSG_ID		0x0021
#define SNS_CLIENT_DISABLE_REQ_MSG_ID	10
#define SNS_SUID_REQ_MSG_ID		512
#define SNS_STD_SENSOR_CONFIG_MSG_ID	513
#define SNS_STD_ON_CHANGE_CONFIG_MSG_ID	516
#define SNS_STD_SENSOR_EVENT_MSG_ID	1025
#define SNS_PROX_EVENT_MSG_ID		769
#define SNS_SIG_MOTION_EVENT_MSG_ID	772
#define SNS_SUID_LOOKUP_VAL		0xababababababababULL

#define SSC_NUM_SENSORS			11
#define SSC_MAX_CHANS			4
#define SSC_IDLE_TIMEOUT_MS		5000
#define SSC_SAMPLE_WAIT_MS		500

enum ssc_sensor_id {
	SSC_ACCEL = 0,
	SSC_GYRO,
	SSC_MAG,
	SSC_PRESSURE,
	SSC_LIGHT,
	SSC_PROX,
	SSC_GRAVITY,
	SSC_ROTV,
	SSC_TEMP,
	SSC_PEDOMETER,
	SSC_SIG_MOTION,
};

struct ssc_sensor_desc {
	const char *dtype;
	const char *iio_name;
	int num_chans;
	enum iio_chan_type chan_type;
	bool on_change;
};

static const struct ssc_sensor_desc ssc_descs[SSC_NUM_SENSORS] = {
	[SSC_ACCEL]      = { "accel",              "qcom-ssc-accel",      3, IIO_ACCEL,     false },
	[SSC_GYRO]       = { "gyro",               "qcom-ssc-gyro",       3, IIO_ANGL_VEL,  false },
	[SSC_MAG]        = { "mag",                "qcom-ssc-mag",        3, IIO_MAGN,      false },
	[SSC_PRESSURE]   = { "pressure",           "qcom-ssc-pressure",   1, IIO_PRESSURE,  false },
	[SSC_LIGHT]      = { "ambient_light",      "qcom-ssc-light",      1, IIO_LIGHT,     false },
	[SSC_PROX]       = { "proximity",          "qcom-ssc-prox",       1, IIO_PROXIMITY, false },
	[SSC_GRAVITY]    = { "gravity",            "qcom-ssc-gravity",    3, IIO_GRAVITY,   false },
	[SSC_ROTV]       = { "rotv",               "qcom-ssc-rotv",       4, IIO_ROT,       false },
	[SSC_TEMP]       = { "sensor_temperature", "qcom-ssc-temp",       1, IIO_TEMP,      false },
	[SSC_PEDOMETER]  = { "pedometer",          "qcom-ssc-pedometer",  1, IIO_STEPS,     true },
	[SSC_SIG_MOTION] = { "sig_motion",         "qcom-ssc-sig-motion", 1, IIO_ACTIVITY,  true },
};

struct ssc_sensor {
	struct qcom_ssc *ssc;
	int id;
	u64 suid_lo;
	u64 suid_hi;
	bool has_suid;
	bool subscribed;
	u32 raw_bits[SSC_MAX_CHANS];
	struct completion sample_done;
	struct delayed_work idle_work;
	struct iio_dev *indio_dev;
	struct iio_chan_spec chans[SSC_MAX_CHANS];
};

struct qcom_ssc {
	struct socket *sock;
	struct task_struct *rx_thread;
	struct sockaddr_qrtr svc_addr;
	bool svc_ready;
	u16 txn;
	struct mutex lock;
	struct ssc_sensor sensors[SSC_NUM_SENSORS];
};

static struct qcom_ssc *g_ssc;

/* Convert IEEE-754 binary32 bits to (integer, micro) without kernel FPU. */
static void f32_to_int_micro(u32 bits, int *val, int *val2)
{
	int sign = (bits >> 31) ? -1 : 1;
	int exp = ((bits >> 23) & 0xff) - 127;
	u64 mant = bits & 0x7fffff;
	u64 mag;

	if (exp == -127) {
		*val = 0;
		*val2 = 0;
		return;
	}
	mant |= 1ULL << 23;
	/* Scale by 1,000,000 in fixed-point integer math. */
	if (exp >= 23) {
		int shift = exp - 23;
		if (shift > 30) {
			*val = sign * INT_MAX;
			*val2 = 0;
			return;
		}
		mag = (mant << shift) * 1000000ULL;
	} else {
		int rshift = 23 - exp;
		if (rshift > 40) {
			*val = 0;
			*val2 = 0;
			return;
		}
		mag = (mant * 1000000ULL) >> rshift;
	}
	*val = sign * (int)(mag / 1000000ULL);
	*val2 = sign * (int)(mag % 1000000ULL);
}

static size_t pb_varint(u8 *b, u64 v)
{
	size_t n = 0;

	do {
		u8 c = v & 0x7f;

		v >>= 7;
		if (v)
			c |= 0x80;
		b[n++] = c;
	} while (v);
	return n;
}

static size_t pb_tag(u8 *b, u32 f, u32 wt)
{
	return pb_varint(b, ((u64)f << 3) | wt);
}

static size_t pb_fixed32(u8 *b, u32 f, u32 v)
{
	size_t n = pb_tag(b, f, 5);

	memcpy(b + n, &v, 4);
	return n + 4;
}

static size_t pb_fixed64(u8 *b, u32 f, u64 v)
{
	size_t n = pb_tag(b, f, 1);

	memcpy(b + n, &v, 8);
	return n + 8;
}

static size_t pb_uint32(u8 *b, u32 f, u32 v)
{
	size_t n = pb_tag(b, f, 0);

	return n + pb_varint(b + n, v);
}

static size_t pb_bytes(u8 *b, u32 f, const void *d, size_t l)
{
	size_t n = pb_tag(b, f, 2);

	n += pb_varint(b + n, l);
	if (l)
		memcpy(b + n, d, l);
	return n + l;
}

static int ssc_send_qmi(struct qcom_ssc *ssc, const struct sockaddr_qrtr *dst,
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

	return kernel_sendmsg(ssc->sock, &msg, &iv, 1, len);
}

static int ssc_send_req(struct qcom_ssc *ssc, u64 suid_lo, u64 suid_hi,
			u32 msg_id, const u8 *payload, size_t plen)
{
	u8 suid[32], susp[16], req[192], pb[320], pkt[384];
	size_t sl = 0, ul = 0, rl, pl = 0, tlv_len, pay_len;
	u16 txn;

	sl += pb_fixed64(suid + sl, 1, suid_lo);
	sl += pb_fixed64(suid + sl, 2, suid_hi);

	ul += pb_uint32(susp + ul, 1, 1); /* APSS */
	ul += pb_uint32(susp + ul, 2, 0); /* WAKEUP */

	rl = pb_bytes(req, 2, payload, plen);

	pl += pb_bytes(pb + pl, 1, suid, sl);
	pl += pb_fixed32(pb + pl, 2, msg_id);
	pl += pb_bytes(pb + pl, 3, susp, ul);
	pl += pb_bytes(pb + pl, 4, req, rl);

	txn = ++ssc->txn;
	tlv_len = pl + 2;
	pay_len = tlv_len + 3;
	pkt[0] = 0x00;
	pkt[1] = txn & 0xff;
	pkt[2] = txn >> 8;
	pkt[3] = SNS_CLIENT_REQ_MSG_ID & 0xff;
	pkt[4] = SNS_CLIENT_REQ_MSG_ID >> 8;
	pkt[5] = pay_len & 0xff;
	pkt[6] = pay_len >> 8;
	pkt[7] = 0x01;
	pkt[8] = tlv_len & 0xff;
	pkt[9] = tlv_len >> 8;
	pkt[10] = pl & 0xff;
	pkt[11] = pl >> 8;
	memcpy(pkt + 12, pb, pl);

	return ssc_send_qmi(ssc, &ssc->svc_addr, pkt, 12 + pl);
}

static void ssc_query_all_suids(struct qcom_ssc *ssc)
{
	int i;

	for (i = 0; i < SSC_NUM_SENSORS; i++) {
		const char *dt = ssc_descs[i].dtype;
		u8 sreq[64];
		size_t srl = pb_bytes(sreq, 1, dt, strlen(dt));

		srl += pb_uint32(sreq + srl, 2, 1); /* register_updates */
		srl += pb_uint32(sreq + srl, 3, 1); /* default_only */
		ssc_send_req(ssc, SNS_SUID_LOOKUP_VAL, SNS_SUID_LOOKUP_VAL,
			     SNS_SUID_REQ_MSG_ID, sreq, srl);
	}
	pr_info("qcom_ssc: queried %d sensor SUIDs at node=%u port=%u\n",
		SSC_NUM_SENSORS, ssc->svc_addr.sq_node, ssc->svc_addr.sq_port);
}

/* Caller must hold ssc->lock. */
static int ssc_subscribe_locked(struct qcom_ssc *ssc, struct ssc_sensor *s)
{
	const struct ssc_sensor_desc *d = &ssc_descs[s->id];
	int ret;

	if (s->subscribed || !ssc->svc_ready || !s->has_suid)
		return 0;

	if (d->on_change) {
		ret = ssc_send_req(ssc, s->suid_lo, s->suid_hi,
				   SNS_STD_ON_CHANGE_CONFIG_MSG_ID, NULL, 0);
	} else {
		u8 cfg[16];
		size_t cl = pb_tag(cfg, 1, 5);
		const u32 rate_10hz_f32 = 0x41200000U; /* 10.0f */

		memcpy(cfg + cl, &rate_10hz_f32, 4);
		cl += 4;
		ret = ssc_send_req(ssc, s->suid_lo, s->suid_hi,
				   SNS_STD_SENSOR_CONFIG_MSG_ID, cfg, cl);
	}
	if (ret >= 0) {
		s->subscribed = true;
		pr_debug("qcom_ssc: subscribed %s\n", d->iio_name);
	}
	return ret;
}

/* Caller must hold ssc->lock. */
static void ssc_unsubscribe_locked(struct qcom_ssc *ssc, struct ssc_sensor *s)
{
	if (!s->subscribed || !ssc->svc_ready || !s->has_suid)
		return;
	ssc_send_req(ssc, s->suid_lo, s->suid_hi,
		     SNS_CLIENT_DISABLE_REQ_MSG_ID, NULL, 0);
	s->subscribed = false;
	pr_debug("qcom_ssc: unsubscribed %s\n", ssc_descs[s->id].iio_name);
}

static void ssc_idle_work_fn(struct work_struct *work)
{
	struct ssc_sensor *s = container_of(work, struct ssc_sensor, idle_work.work);
	struct qcom_ssc *ssc = s->ssc;

	mutex_lock(&ssc->lock);
	ssc_unsubscribe_locked(ssc, s);
	mutex_unlock(&ssc->lock);
}

static int ssc_read_raw(struct iio_dev *indio_dev,
			struct iio_chan_spec const *chan,
			int *val, int *val2, long mask)
{
	struct ssc_sensor **priv = iio_priv(indio_dev);
	struct ssc_sensor *s = *priv;
	struct qcom_ssc *ssc = s->ssc;
	int idx = chan->scan_index;
	bool need_wait = false;

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;
	if (idx < 0 || idx >= SSC_MAX_CHANS)
		return -EINVAL;

	mutex_lock(&ssc->lock);
	if (!s->subscribed) {
		reinit_completion(&s->sample_done);
		if (ssc_subscribe_locked(ssc, s) >= 0)
			need_wait = true;
	}
	mutex_unlock(&ssc->lock);

	if (need_wait)
		wait_for_completion_interruptible_timeout(&s->sample_done,
							  msecs_to_jiffies(SSC_SAMPLE_WAIT_MS));

	mod_delayed_work(system_wq, &s->idle_work,
			 msecs_to_jiffies(SSC_IDLE_TIMEOUT_MS));

	mutex_lock(&ssc->lock);
	f32_to_int_micro(s->raw_bits[idx], val, val2);
	mutex_unlock(&ssc->lock);
	return IIO_VAL_INT_PLUS_MICRO;
}

static const struct iio_info ssc_iio_info = {
	.read_raw = ssc_read_raw,
};

static int ssc_register_iio(struct ssc_sensor *s)
{
	const struct ssc_sensor_desc *d = &ssc_descs[s->id];
	struct iio_dev *indio_dev;
	struct ssc_sensor **priv;
	int i, ret;

	if (s->indio_dev)
		return 0;

	indio_dev = iio_device_alloc(NULL, sizeof(*priv));
	if (!indio_dev)
		return -ENOMEM;

	priv = iio_priv(indio_dev);
	*priv = s;

	for (i = 0; i < d->num_chans; i++) {
		s->chans[i].type = d->chan_type;
		s->chans[i].scan_index = i;
		s->chans[i].info_mask_separate = BIT(IIO_CHAN_INFO_RAW);
		if (d->num_chans == 3) {
			s->chans[i].modified = 1;
			s->chans[i].channel2 = IIO_MOD_X + i;
		} else if (d->num_chans == 4) {
			static const int qmods[4] = {
				IIO_MOD_X, IIO_MOD_Y, IIO_MOD_Z, IIO_MOD_Q,
			};
			s->chans[i].modified = 1;
			s->chans[i].channel2 = qmods[i];
		}
	}

	indio_dev->name = d->iio_name;
	indio_dev->info = &ssc_iio_info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = s->chans;
	indio_dev->num_channels = d->num_chans;

	ret = iio_device_register(indio_dev);
	if (ret) {
		iio_device_free(indio_dev);
		return ret;
	}

	s->indio_dev = indio_dev;
	pr_info("qcom_ssc: registered IIO device %s\n", d->iio_name);
	return 0;
}

static void ssc_handle_ind(struct qcom_ssc *ssc, const u8 *buf, size_t len)
{
	size_t i;
	int sidx;

	/* Match any known sensor SUID present in the indication. */
	for (sidx = 0; sidx < SSC_NUM_SENSORS; sidx++) {
		struct ssc_sensor *s = &ssc->sensors[sidx];
		const struct ssc_sensor_desc *d = &ssc_descs[sidx];

		if (!s->has_suid) {
			/* Look for dtype string + 128-bit SUID (0x09 <lo> 0x11 <hi>). */
			if (strnstr((const char *)buf, d->dtype, len)) {
				for (i = 0; i + 18 <= len; i++) {
					u64 lo, hi;

					if (buf[i] != 0x09 || buf[i + 9] != 0x11)
						continue;
					memcpy(&lo, buf + i + 1, 8);
					memcpy(&hi, buf + i + 10, 8);
					if (lo && lo != SNS_SUID_LOOKUP_VAL) {
						s->suid_lo = lo;
						s->suid_hi = hi;
						s->has_suid = true;
						pr_info("qcom_ssc: found %s SUID %016llx:%016llx\n",
							d->dtype, lo, hi);
						ssc_register_iio(s);
						return;
					}
				}
			}
			continue;
		}

		/* Check if this indication carries data for this SUID. */
		for (i = 0; i + 18 <= len; i++) {
			u64 lo, hi;

			if (buf[i] != 0x09 || buf[i + 9] != 0x11)
				continue;
			memcpy(&lo, buf + i + 1, 8);
			memcpy(&hi, buf + i + 10, 8);
			if (lo == s->suid_lo && hi == s->suid_hi) {
				size_t j;
				bool is_meas = false;

				/* Match event msg_id 1025 (0x0401) or 769 (0x0301). */
				for (j = i + 18; j + 5 <= len; j++) {
					if (buf[j] == 0x0d) {
						u32 emid;

						memcpy(&emid, buf + j + 1, 4);
						if (emid == SNS_STD_SENSOR_EVENT_MSG_ID ||
						    emid == SNS_PROX_EVENT_MSG_ID ||
						    emid == SNS_SIG_MOTION_EVENT_MSG_ID) {
							is_meas = true;
							break;
						}
					}
				}
				if (!is_meas)
					return;

				if (d->num_chans == 4) {
					/* Quaternion: 4 unpacked floats 0x0d <f32> */
					for (j = j + 5; j + 20 <= len; j++) {
						if (buf[j] == 0x0d && buf[j + 5] == 0x0d &&
						    buf[j + 10] == 0x0d && buf[j + 15] == 0x0d) {
							mutex_lock(&ssc->lock);
							memcpy(&s->raw_bits[0], buf + j + 1, 4);
							memcpy(&s->raw_bits[1], buf + j + 6, 4);
							memcpy(&s->raw_bits[2], buf + j + 11, 4);
							memcpy(&s->raw_bits[3], buf + j + 16, 4);
							complete_all(&s->sample_done);
							mutex_unlock(&ssc->lock);
							return;
						}
					}
					/* Fallback: packed float32[4] 0x0a 0x10 <16 bytes> */
					for (j = i + 18; j + 18 <= len; j++) {
						if (buf[j] == 0x0a && buf[j + 1] == 16) {
							mutex_lock(&ssc->lock);
							memcpy(s->raw_bits, buf + j + 2, 16);
							complete_all(&s->sample_done);
							mutex_unlock(&ssc->lock);
							return;
						}
					}
				} else if (d->num_chans == 3) {
					/* Unpacked repeated float: 0x0d <f32> 0x0d <f32> 0x0d <f32> */
					for (j = j + 5; j + 15 <= len; j++) {
						if (buf[j] == 0x0d && buf[j + 5] == 0x0d &&
						    buf[j + 10] == 0x0d) {
							mutex_lock(&ssc->lock);
							memcpy(&s->raw_bits[0], buf + j + 1, 4);
							memcpy(&s->raw_bits[1], buf + j + 6, 4);
							memcpy(&s->raw_bits[2], buf + j + 11, 4);
							complete_all(&s->sample_done);
							mutex_unlock(&ssc->lock);
							return;
						}
					}
					/* Fallback: packed float32[3] 0x0a 0x0c <12 bytes> */
					for (j = i + 18; j + 14 <= len; j++) {
						if (buf[j] == 0x0a && buf[j + 1] == 12) {
							mutex_lock(&ssc->lock);
							memcpy(s->raw_bits, buf + j + 2, 12);
							complete_all(&s->sample_done);
							mutex_unlock(&ssc->lock);
							return;
						}
					}
				} else {
					/* Single-channel sensor: first 0x0d <f32> after 0x1a <len>. */
					for (j = j + 5; j + 7 <= len; j++) {
						if (buf[j] == 0x1a && buf[j + 2] == 0x0d) {
							mutex_lock(&ssc->lock);
							memcpy(&s->raw_bits[0], buf + j + 3, 4);
							complete_all(&s->sample_done);
							mutex_unlock(&ssc->lock);
							return;
						}
					}
				}
				return;
			}
		}
	}
}

static int ssc_rx_fn(void *data)
{
	struct qcom_ssc *ssc = data;
	struct sockaddr_qrtr me = {0}, ns = {0};
	struct qrtr_ctrl_pkt pkt = {0};
	u8 *buf;

	buf = kmalloc(4096, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	kernel_getsockname(ssc->sock, (struct sockaddr *)&me);
	ns.sq_family = AF_QIPCRTR;
	ns.sq_node = me.sq_node;
	ns.sq_port = QRTR_PORT_CTRL;
	pkt.cmd = cpu_to_le32(QRTR_TYPE_NEW_LOOKUP);
	pkt.server.service = cpu_to_le32(SNS_CLIENT_SVC_ID);
	ssc_send_qmi(ssc, &ns, &pkt, sizeof(pkt));

	while (!kthread_should_stop()) {
		struct sockaddr_qrtr src = {0};
		struct msghdr msg = {
			.msg_name = &src,
			.msg_namelen = sizeof(src),
		};
		struct kvec iv = {
			.iov_base = buf,
			.iov_len = 4096,
		};
		int n;

		/* Sleep without holding lock_sock() so callers can send on ssc->sock. */
		wait_event_interruptible(*sk_sleep(ssc->sock->sk),
					 kthread_should_stop() ||
					 !skb_queue_empty_lockless(&ssc->sock->sk->sk_receive_queue));
		if (kthread_should_stop())
			break;

		n = kernel_recvmsg(ssc->sock, &msg, &iv, 1, 4096, MSG_DONTWAIT);
		if (n <= 0)
			continue;

		if (src.sq_port == QRTR_PORT_CTRL && n >= sizeof(struct qrtr_ctrl_pkt)) {
			struct qrtr_ctrl_pkt *cp = (struct qrtr_ctrl_pkt *)buf;

			if (le32_to_cpu(cp->cmd) == QRTR_TYPE_NEW_SERVER &&
			    le32_to_cpu(cp->server.service) == SNS_CLIENT_SVC_ID &&
			    !ssc->svc_ready) {
				ssc->svc_addr.sq_family = AF_QIPCRTR;
				ssc->svc_addr.sq_node = le32_to_cpu(cp->server.node);
				ssc->svc_addr.sq_port = le32_to_cpu(cp->server.port);
				ssc->svc_ready = true;
				ssc_query_all_suids(ssc);
			}
			continue;
		}

		if (n >= 7 && buf[0] == 0x04) {
			u16 msg_id = buf[3] | (buf[4] << 8);

			if (msg_id == SNS_CLIENT_IND_MSG_ID)
				ssc_handle_ind(ssc, buf + 7, n - 7);
		}
	}

	kfree(buf);
	return 0;
}

static int __init qcom_ssc_init(void)
{
	struct qcom_ssc *ssc;
	int i, ret;

	ssc = kzalloc(sizeof(*ssc), GFP_KERNEL);
	if (!ssc)
		return -ENOMEM;

	mutex_init(&ssc->lock);
	for (i = 0; i < SSC_NUM_SENSORS; i++) {
		ssc->sensors[i].ssc = ssc;
		ssc->sensors[i].id = i;
		init_completion(&ssc->sensors[i].sample_done);
		INIT_DELAYED_WORK(&ssc->sensors[i].idle_work, ssc_idle_work_fn);
	}

	ret = sock_create_kern(&init_net, AF_QIPCRTR, SOCK_DGRAM, 0, &ssc->sock);
	if (ret) {
		kfree(ssc);
		return ret;
	}

	ssc->rx_thread = kthread_run(ssc_rx_fn, ssc, "qcom_ssc");
	if (IS_ERR(ssc->rx_thread)) {
		ret = PTR_ERR(ssc->rx_thread);
		sock_release(ssc->sock);
		kfree(ssc);
		return ret;
	}

	g_ssc = ssc;
	pr_info("qcom_ssc: in-kernel SEE/SSC IIO client started\n");
	return 0;
}

static void __exit qcom_ssc_exit(void)
{
	struct qcom_ssc *ssc = g_ssc;
	int i;

	if (!ssc)
		return;
	for (i = 0; i < SSC_NUM_SENSORS; i++) {
		cancel_delayed_work_sync(&ssc->sensors[i].idle_work);
		mutex_lock(&ssc->lock);
		ssc_unsubscribe_locked(ssc, &ssc->sensors[i]);
		mutex_unlock(&ssc->lock);
	}
	kthread_stop(ssc->rx_thread);
	sock_release(ssc->sock);
	for (i = 0; i < SSC_NUM_SENSORS; i++) {
		if (ssc->sensors[i].indio_dev) {
			iio_device_unregister(ssc->sensors[i].indio_dev);
			iio_device_free(ssc->sensors[i].indio_dev);
		}
	}
	kfree(ssc);
}

module_init(qcom_ssc_init);
module_exit(qcom_ssc_exit);

MODULE_DESCRIPTION("In-kernel Qualcomm SEE/SSC (SNS_CLIENT_SVC 400) IIO driver");
MODULE_LICENSE("GPL");

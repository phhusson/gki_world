// SPDX-License-Identifier: GPL-2.0-only
/*
 * Qualcomm Sensor Algorithm Manager (SNS_SAM) IIO driver.
 *
 * Discovers fused DSP algorithms over QRTR on the ADSP/SLPI Sensor Core and
 * exposes them as strictly on-demand Linux IIO devices:
 *   - 0x0111 (filtered/cal mag):       qcom-sam-mag
 *   - 0x0114 (gravity + linear accel): qcom-sam-gravity, qcom-sam-linaccel
 *   - 0x0112 (9-axis rotation vector): qcom-sam-rot
 *   - 0x012b (6-axis game rot vector): qcom-sam-gamerot
 *   - 0x0125 (step counter/pedometer): qcom-sam-steps (IIO_STEPS)
 *   - 0x012f (event-driven motion):    qcom-sam-motion-wake (KEY_WAKEUP)
 *
 * Each read_raw() uses a 100 ms cache; on miss it sends SAM ENABLE (0x0002),
 * waits for one REPORT_IND (0x0005), and immediately sends DISABLE (0x0003)
 * so the DSP does not stream at idle. Motion wakeup is opt-in via
 * /sys/devices/platform/qcom-sam/power/wakeup.
 */

#include <linux/completion.h>
#include <linux/iio/iio.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/net.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/qrtr.h>
#include <linux/slab.h>
#include <linux/socket.h>
#include <linux/unaligned.h>
#include <net/sock.h>

#define SNS_SAM_SVC_MAG			0x0111 /* 273: filtered/cal mag (3f+u8) */
#define SNS_SAM_SVC_ROT_VEC		0x0112 /* 274: 9-axis rot vec (4f+2u8) */
#define SNS_SAM_SVC_GRAVITY		0x0114 /* 276: grav + lin accel (6f+u8) */
#define SNS_SAM_SVC_PED			0x0125 /* 293: step counter/pedometer */
#define SNS_SAM_SVC_GAME_RV		0x012b /* 299: 6-axis game rv (4f+2u8) */
#define SNS_SAM_SVC_MOTION		0x012f /* 303: event-driven motion wake */

#define SNS_SAM_MSG_ENABLE		0x0002
#define SNS_SAM_MSG_DISABLE		0x0003
#define SNS_SAM_MSG_GET_REPORT		0x0004
#define SNS_SAM_MSG_REPORT_IND		0x0005

#define SNS_SAM_PERIOD_Q16		0x00000ccd /* ~0.05 s (20 Hz) */
#define SNS_SAM_CACHE_MS		100
#define SNS_SAM_RX_BUF_SIZE		512

#define SNS_SAM_SCALE_VEC		1000       /* milli m/s^2 (scale = 0.001) */
#define SNS_SAM_SCALE_QUAT		1000000    /* micro unit  (scale = 0.000001) */

enum qcom_sam_kind {
	SAM_KIND_GRAVITY = 0,
	SAM_KIND_LINACCEL,
	SAM_KIND_MAG,
	SAM_KIND_ROT_VEC,
	SAM_KIND_GAME_RV,
	SAM_KIND_STEPS,
	SAM_KIND_COUNT,
};

struct qcom_sam_svc {
	struct sockaddr_qrtr addr;
	bool online;
	bool registered;
	u32 svc_id;
};

struct qcom_sam {
	struct platform_device *pdev;
	struct socket *sock;
	struct sockaddr_qrtr local;
	struct task_struct *thread;
	struct mutex io_lock;
	struct completion resp_done;
	struct completion ind_done;

	u16 txn;
	bool pending_resp;
	u16 expect_resp_mid;
	u8 resp_buf[SNS_SAM_RX_BUF_SIZE];
	int resp_len;

	bool pending_ind;
	u8 expect_ind_inst;
	u32 expect_ind_port;
	u8 ind_data[64];
	int ind_len;

	struct qcom_sam_svc svc_grav;
	struct qcom_sam_svc svc_mag;
	struct qcom_sam_svc svc_rot;
	struct qcom_sam_svc svc_game;
	struct qcom_sam_svc svc_ped;
	struct qcom_sam_svc svc_motion;

	bool ped_enabled;
	u8 ped_inst;

	struct input_dev *wake_dev;
	bool motion_armed;
	u8 motion_inst;

	struct iio_dev *indio_devs[SAM_KIND_COUNT];
	int vals[SAM_KIND_COUNT][4];
	unsigned long last_jiffies[SAM_KIND_COUNT];
};

struct qcom_sam_dev {
	struct qcom_sam *sam;
	enum qcom_sam_kind kind;
};

static struct qcom_sam *g_sam;

/*
 * Pure-integer IEEE-754 binary32 -> fixed-point signed integer conversion.
 * Computes round(f * mul) without any kernel FPU usage.
 */
static int f32_to_scaled(u32 bits, u32 mul)
{
	int sign = (bits >> 31) & 1;
	int exp = ((bits >> 23) & 0xff) - 127;
	u32 frac = bits & 0x7fffff;
	u64 mant;
	u64 num;
	int shift;
	s64 res;

	if (exp == 128) /* NaN / Inf */
		return 0;
	if (exp == -127) {
		if (!frac)
			return 0;
		exp = -126;
		mant = frac;
	} else {
		mant = (1u << 23) | frac;
	}

	/* Value is mant * 2^(exp - 23). Multiply by mul before shifting. */
	shift = exp - 23;
	num = mant * mul;

	if (shift >= 0) {
		if (shift >= 31)
			res = INT_MAX;
		else
			res = (s64)(num << shift);
	} else {
		int rshift = -shift;

		if (rshift >= 63)
			res = 0;
		else
			res = (s64)((num + (1ULL << (rshift - 1))) >> rshift);
	}

	if (res > INT_MAX)
		res = INT_MAX;
	return sign ? -(int)res : (int)res;
}

static int sam_send_raw(struct qcom_sam *sam, const struct sockaddr_qrtr *dst,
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

	return kernel_sendmsg(sam->sock, &msg, &iv, 1, len);
}

static int sam_send_qmi(struct qcom_sam *sam, const struct sockaddr_qrtr *dst,
			u16 msg_id, const u8 *tlvs, u16 tlv_len)
{
	u8 pkt[64];
	u16 txn;

	if (7 + tlv_len > sizeof(pkt))
		return -EMSGSIZE;

	txn = ++sam->txn;
	pkt[0] = 0x00; /* request */
	put_unaligned_le16(txn, pkt + 1);
	put_unaligned_le16(msg_id, pkt + 3);
	put_unaligned_le16(tlv_len, pkt + 5);
	if (tlv_len)
		memcpy(pkt + 7, tlvs, tlv_len);

	return sam_send_raw(sam, dst, pkt, 7 + tlv_len);
}

static int sam_enable_once(struct qcom_sam *sam, struct qcom_sam_svc *svc,
			   u8 *out_data, int *out_len)
{
	u8 tlvs[16];
	u8 inst_id = 0xff;
	u8 res = 0xff;
	int off, tlen, ret;
	unsigned long timeout;

	if (!svc->online)
		return -ENODEV;

	/* TLV 0x01: report_period in Q16.16 seconds */
	tlvs[0] = 0x01;
	put_unaligned_le16(4, tlvs + 1);
	put_unaligned_le32(SNS_SAM_PERIOD_Q16, tlvs + 3);

	reinit_completion(&sam->resp_done);
	sam->pending_resp = true;
	sam->expect_resp_mid = SNS_SAM_MSG_ENABLE;

	ret = sam_send_qmi(sam, &svc->addr, SNS_SAM_MSG_ENABLE, tlvs, 7);
	if (ret < 0) {
		sam->pending_resp = false;
		return ret;
	}

	timeout = wait_for_completion_timeout(&sam->resp_done,
					      msecs_to_jiffies(500));
	sam->pending_resp = false;
	if (!timeout)
		return -ETIMEDOUT;

	if (sam->resp_len < 7)
		return -EIO;

	tlen = get_unaligned_le16(sam->resp_buf + 5);
	for (off = 7; off + 3 <= sam->resp_len && off + 3 <= 7 + tlen; ) {
		u8 t = sam->resp_buf[off];
		u16 l = get_unaligned_le16(sam->resp_buf + off + 1);

		off += 3;
		if (off + l > sam->resp_len)
			break;
		if (t == 0x02 && l >= 2)
			res = sam->resp_buf[off];
		else if (t == 0x10 && l >= 1)
			inst_id = sam->resp_buf[off];
		off += l;
	}
	if (res != 0 || inst_id == 0xff)
		return -EIO;

	/* Wait for one REPORT_IND (0x0005) matching this inst_id + port. */
	reinit_completion(&sam->ind_done);
	sam->pending_ind = true;
	sam->expect_ind_inst = inst_id;
	sam->expect_ind_port = svc->addr.sq_port;
	sam->ind_len = 0;

	timeout = wait_for_completion_timeout(&sam->ind_done,
					      msecs_to_jiffies(700));
	sam->pending_ind = false;

	/* Always disable immediately so the DSP sleeps at idle. */
	tlvs[0] = 0x01;
	put_unaligned_le16(1, tlvs + 1);
	tlvs[3] = inst_id;
	sam_send_qmi(sam, &svc->addr, SNS_SAM_MSG_DISABLE, tlvs, 4);

	if (!timeout || sam->ind_len <= 0)
		return -ETIMEDOUT;

	memcpy(out_data, sam->ind_data, sam->ind_len);
	*out_len = sam->ind_len;
	return 0;
}

static int sam_refresh_kind(struct qcom_sam *sam, enum qcom_sam_kind kind)
{
	u8 data[64];
	int len = 0, ret;

	if (sam->last_jiffies[kind] &&
	    time_before(jiffies, sam->last_jiffies[kind] +
				 msecs_to_jiffies(SNS_SAM_CACHE_MS)))
		return 0;

	switch (kind) {
	case SAM_KIND_GRAVITY:
	case SAM_KIND_LINACCEL:
		ret = sam_enable_once(sam, &sam->svc_grav, data, &len);
		if (ret < 0)
			return ret;
		if (len < 24)
			return -EIO;
		sam->vals[SAM_KIND_GRAVITY][0] =
			f32_to_scaled(get_unaligned_le32(data + 0), SNS_SAM_SCALE_VEC);
		sam->vals[SAM_KIND_GRAVITY][1] =
			f32_to_scaled(get_unaligned_le32(data + 4), SNS_SAM_SCALE_VEC);
		sam->vals[SAM_KIND_GRAVITY][2] =
			f32_to_scaled(get_unaligned_le32(data + 8), SNS_SAM_SCALE_VEC);
		sam->vals[SAM_KIND_LINACCEL][0] =
			f32_to_scaled(get_unaligned_le32(data + 12), SNS_SAM_SCALE_VEC);
		sam->vals[SAM_KIND_LINACCEL][1] =
			f32_to_scaled(get_unaligned_le32(data + 16), SNS_SAM_SCALE_VEC);
		sam->vals[SAM_KIND_LINACCEL][2] =
			f32_to_scaled(get_unaligned_le32(data + 20), SNS_SAM_SCALE_VEC);
		sam->last_jiffies[SAM_KIND_GRAVITY] = jiffies;
		sam->last_jiffies[SAM_KIND_LINACCEL] = jiffies;
		return 0;

	case SAM_KIND_MAG:
		ret = sam_enable_once(sam, &sam->svc_mag, data, &len);
		if (ret < 0)
			return ret;
		if (len < 12)
			return -EIO;
		for (int i = 0; i < 3; i++)
			sam->vals[SAM_KIND_MAG][i] =
				f32_to_scaled(get_unaligned_le32(data + i * 4),
					      SNS_SAM_SCALE_VEC);
		sam->last_jiffies[SAM_KIND_MAG] = jiffies;
		return 0;

	case SAM_KIND_ROT_VEC:
		ret = sam_enable_once(sam, &sam->svc_rot, data, &len);
		if (ret < 0)
			return ret;
		if (len < 16)
			return -EIO;
		for (int i = 0; i < 4; i++)
			sam->vals[SAM_KIND_ROT_VEC][i] =
				f32_to_scaled(get_unaligned_le32(data + i * 4),
					      SNS_SAM_SCALE_QUAT);
		sam->last_jiffies[SAM_KIND_ROT_VEC] = jiffies;
		return 0;

	case SAM_KIND_GAME_RV:
		ret = sam_enable_once(sam, &sam->svc_game, data, &len);
		if (ret < 0)
			return ret;
		if (len < 16)
			return -EIO;
		for (int i = 0; i < 4; i++)
			sam->vals[SAM_KIND_GAME_RV][i] =
				f32_to_scaled(get_unaligned_le32(data + i * 4),
					      SNS_SAM_SCALE_QUAT);
		sam->last_jiffies[SAM_KIND_GAME_RV] = jiffies;
		return 0;

	default:
		return -EINVAL;
	}
}

static int qcom_sam_read_raw(struct iio_dev *indio_dev,
			     struct iio_chan_spec const *chan,
			     int *val, int *val2, long mask)
{
	struct qcom_sam_dev *sdev = iio_priv(indio_dev);
	struct qcom_sam *sam = sdev->sam;
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_SCALE:
		if (sdev->kind == SAM_KIND_ROT_VEC ||
		    sdev->kind == SAM_KIND_GAME_RV) {
			*val = 0;
			*val2 = 1; /* 0.000001 */
		} else {
			*val = 0;
			*val2 = 1000; /* 0.001 m/s^2 */
		}
		return IIO_VAL_INT_PLUS_MICRO;

	case IIO_CHAN_INFO_RAW:
		if (chan->scan_index < 0 || chan->scan_index >= 3)
			return -EINVAL;
		mutex_lock(&sam->io_lock);
		ret = sam_refresh_kind(sam, sdev->kind);
		if (!ret)
			*val = sam->vals[sdev->kind][chan->scan_index];
		mutex_unlock(&sam->io_lock);
		return ret ? ret : IIO_VAL_INT;

	default:
		return -EINVAL;
	}
}

static int qcom_sam_read_raw_multi(struct iio_dev *indio_dev,
				   struct iio_chan_spec const *chan,
				   int max_len, int *vals, int *val_len,
				   long mask)
{
	struct qcom_sam_dev *sdev = iio_priv(indio_dev);
	struct qcom_sam *sam = sdev->sam;
	int ret;

	if (mask == IIO_CHAN_INFO_RAW &&
	    chan->type == IIO_ROT &&
	    chan->channel2 == IIO_MOD_QUATERNION) {
		if (max_len < 4)
			return -EINVAL;
		mutex_lock(&sam->io_lock);
		ret = sam_refresh_kind(sam, sdev->kind);
		if (!ret) {
			vals[0] = sam->vals[sdev->kind][0];
			vals[1] = sam->vals[sdev->kind][1];
			vals[2] = sam->vals[sdev->kind][2];
			vals[3] = sam->vals[sdev->kind][3];
			*val_len = 4;
		}
		mutex_unlock(&sam->io_lock);
		return ret ? ret : IIO_VAL_INT_MULTIPLE;
	}

	if (max_len < 2)
		return -EINVAL;
	ret = qcom_sam_read_raw(indio_dev, chan, &vals[0], &vals[1], mask);
	if (ret == IIO_VAL_INT)
		*val_len = 1;
	else if (ret == IIO_VAL_INT_PLUS_MICRO)
		*val_len = 2;
	return ret;
}

static int sam_ped_set_enable(struct qcom_sam *sam, bool enable)
{
	u8 tlvs[16];
	u8 res = 0xff, inst_id = 0xff;
	int off, tlen, ret;
	unsigned long timeout;

	if (!sam->svc_ped.online)
		return -ENODEV;

	if (!enable) {
		if (!sam->ped_enabled)
			return 0;
		if (sam->ped_inst != 0xff) {
			tlvs[0] = 0x01;
			put_unaligned_le16(1, tlvs + 1);
			tlvs[3] = sam->ped_inst;
			sam_send_qmi(sam, &sam->svc_ped.addr,
				     SNS_SAM_MSG_DISABLE, tlvs, 4);
		}
		sam->ped_enabled = false;
		sam->ped_inst = 0xff;
		return 0;
	}

	if (sam->ped_enabled)
		return 0;

	/* TLV 0x01: report_period = 0; TLV 0x11: step_count_threshold = 0 */
	tlvs[0] = 0x01;
	put_unaligned_le16(4, tlvs + 1);
	put_unaligned_le32(0, tlvs + 3);
	tlvs[7] = 0x11;
	put_unaligned_le16(4, tlvs + 8);
	put_unaligned_le32(0, tlvs + 10);

	reinit_completion(&sam->resp_done);
	sam->pending_resp = true;
	sam->expect_resp_mid = SNS_SAM_MSG_ENABLE;
	ret = sam_send_qmi(sam, &sam->svc_ped.addr, SNS_SAM_MSG_ENABLE,
			   tlvs, 14);
	if (ret < 0) {
		sam->pending_resp = false;
		return ret;
	}
	timeout = wait_for_completion_timeout(&sam->resp_done,
					      msecs_to_jiffies(500));
	sam->pending_resp = false;
	if (!timeout || sam->resp_len < 7)
		return -ETIMEDOUT;

	tlen = get_unaligned_le16(sam->resp_buf + 5);
	for (off = 7; off + 3 <= sam->resp_len && off + 3 <= 7 + tlen; ) {
		u8 t = sam->resp_buf[off];
		u16 l = get_unaligned_le16(sam->resp_buf + off + 1);

		off += 3;
		if (off + l > sam->resp_len)
			break;
		if (t == 0x02 && l >= 2)
			res = sam->resp_buf[off];
		else if (t == 0x10 && l >= 1)
			inst_id = sam->resp_buf[off];
		off += l;
	}
	if (res != 0 || inst_id == 0xff)
		return -EIO;

	sam->ped_inst = inst_id;
	sam->ped_enabled = true;
	return 0;
}

static int sam_ped_get_steps(struct qcom_sam *sam, int *steps)
{
	u8 tlvs[4];
	int off, tlen, ret;
	unsigned long timeout;

	if (!sam->ped_enabled || sam->ped_inst == 0xff) {
		*steps = 0;
		return 0;
	}
	if (!sam->svc_ped.online)
		return -ENODEV;

	tlvs[0] = 0x01;
	put_unaligned_le16(1, tlvs + 1);
	tlvs[3] = sam->ped_inst;

	reinit_completion(&sam->resp_done);
	sam->pending_resp = true;
	sam->expect_resp_mid = SNS_SAM_MSG_GET_REPORT;
	ret = sam_send_qmi(sam, &sam->svc_ped.addr, SNS_SAM_MSG_GET_REPORT,
			   tlvs, 4);
	if (ret < 0) {
		sam->pending_resp = false;
		return ret;
	}
	timeout = wait_for_completion_timeout(&sam->resp_done,
					      msecs_to_jiffies(500));
	sam->pending_resp = false;
	if (!timeout || sam->resp_len < 7)
		return -ETIMEDOUT;

	tlen = get_unaligned_le16(sam->resp_buf + 5);
	for (off = 7; off + 3 <= sam->resp_len && off + 3 <= 7 + tlen; ) {
		u8 t = sam->resp_buf[off];
		u16 l = get_unaligned_le16(sam->resp_buf + off + 1);

		off += 3;
		if (off + l > sam->resp_len)
			break;
		if (t == 0x12 && l >= 6) {
			/* QMI wire layout: u8 event, u8 conf, u32 step_count */
			*steps = (int)get_unaligned_le32(sam->resp_buf + off + 2);
			return 0;
		}
		off += l;
	}
	return -EIO;
}

static int qcom_sam_steps_read_raw(struct iio_dev *indio_dev,
				   struct iio_chan_spec const *chan,
				   int *val, int *val2, long mask)
{
	struct qcom_sam_dev *sdev = iio_priv(indio_dev);
	struct qcom_sam *sam = sdev->sam;
	int ret = 0;

	switch (mask) {
	case IIO_CHAN_INFO_ENABLE:
		mutex_lock(&sam->io_lock);
		*val = sam->ped_enabled ? 1 : 0;
		mutex_unlock(&sam->io_lock);
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_PROCESSED:
		mutex_lock(&sam->io_lock);
		ret = sam_ped_get_steps(sam, val);
		mutex_unlock(&sam->io_lock);
		return ret ? ret : IIO_VAL_INT;

	default:
		return -EINVAL;
	}
}

static int qcom_sam_steps_write_raw(struct iio_dev *indio_dev,
				    struct iio_chan_spec const *chan,
				    int val, int val2, long mask)
{
	struct qcom_sam_dev *sdev = iio_priv(indio_dev);
	struct qcom_sam *sam = sdev->sam;
	int ret;

	if (mask != IIO_CHAN_INFO_ENABLE)
		return -EINVAL;

	mutex_lock(&sam->io_lock);
	ret = sam_ped_set_enable(sam, !!val);
	mutex_unlock(&sam->io_lock);
	return ret;
}

static const struct iio_info qcom_sam_vec_info = {
	.read_raw = qcom_sam_read_raw,
};

static const struct iio_info qcom_sam_rot_info = {
	.read_raw_multi = qcom_sam_read_raw_multi,
};

static const struct iio_info qcom_sam_steps_info = {
	.read_raw = qcom_sam_steps_read_raw,
	.write_raw = qcom_sam_steps_write_raw,
};

#define SAM_VEC_CHAN(_type, _mod, _idx) {				\
	.type = (_type),						\
	.modified = 1,							\
	.channel2 = (_mod),						\
	.scan_index = (_idx),						\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),		\
}

static const struct iio_chan_spec qcom_sam_grav_chans[] = {
	SAM_VEC_CHAN(IIO_GRAVITY, IIO_MOD_X, 0),
	SAM_VEC_CHAN(IIO_GRAVITY, IIO_MOD_Y, 1),
	SAM_VEC_CHAN(IIO_GRAVITY, IIO_MOD_Z, 2),
};

static const struct iio_chan_spec qcom_sam_linaccel_chans[] = {
	SAM_VEC_CHAN(IIO_ACCEL, IIO_MOD_X, 0),
	SAM_VEC_CHAN(IIO_ACCEL, IIO_MOD_Y, 1),
	SAM_VEC_CHAN(IIO_ACCEL, IIO_MOD_Z, 2),
};

static const struct iio_chan_spec qcom_sam_mag_chans[] = {
	SAM_VEC_CHAN(IIO_MAGN, IIO_MOD_X, 0),
	SAM_VEC_CHAN(IIO_MAGN, IIO_MOD_Y, 1),
	SAM_VEC_CHAN(IIO_MAGN, IIO_MOD_Z, 2),
};

static const struct iio_chan_spec qcom_sam_rot_chans[] = {
	{
		.type = IIO_ROT,
		.modified = 1,
		.channel2 = IIO_MOD_QUATERNION,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),
	},
};

static const struct iio_chan_spec qcom_sam_steps_chans[] = {
	{
		.type = IIO_STEPS,
		.info_mask_separate = BIT(IIO_CHAN_INFO_PROCESSED) |
				      BIT(IIO_CHAN_INFO_ENABLE),
	},
};

static int qcom_sam_register_iio(struct qcom_sam *sam, enum qcom_sam_kind kind,
				 const char *name,
				 const struct iio_chan_spec *chans,
				 int num_chans,
				 const struct iio_info *info)
{
	struct iio_dev *indio_dev;
	struct qcom_sam_dev *sdev;
	int ret;

	if (sam->indio_devs[kind])
		return 0;

	indio_dev = iio_device_alloc(&sam->pdev->dev, sizeof(*sdev));
	if (!indio_dev)
		return -ENOMEM;

	sdev = iio_priv(indio_dev);
	sdev->sam = sam;
	sdev->kind = kind;

	indio_dev->name = name;
	indio_dev->info = info;
	indio_dev->modes = INDIO_DIRECT_MODE;
	indio_dev->channels = chans;
	indio_dev->num_channels = num_chans;

	ret = iio_device_register(indio_dev);
	if (ret < 0) {
		iio_device_free(indio_dev);
		return ret;
	}

	sam->indio_devs[kind] = indio_dev;
	dev_info(&sam->pdev->dev, "registered IIO device '%s'\n", name);
	return 0;
}

static void sam_handle_new_server(struct qcom_sam *sam,
				  const struct qrtr_ctrl_pkt *cp)
{
	u32 svc = le32_to_cpu(cp->server.service);
	u32 node = le32_to_cpu(cp->server.node);
	u32 port = le32_to_cpu(cp->server.port);

	if (svc == SNS_SAM_SVC_GRAVITY) {
		sam->svc_grav.addr.sq_family = AF_QIPCRTR;
		sam->svc_grav.addr.sq_node = node;
		sam->svc_grav.addr.sq_port = port;
		sam->svc_grav.online = true;
		dev_info(&sam->pdev->dev, "SNS_SAM_GRAVITY online at node=%u port=%u\n",
			 node, port);
		qcom_sam_register_iio(sam, SAM_KIND_GRAVITY, "qcom-sam-gravity",
				      qcom_sam_grav_chans,
				      ARRAY_SIZE(qcom_sam_grav_chans),
				      &qcom_sam_vec_info);
		qcom_sam_register_iio(sam, SAM_KIND_LINACCEL, "qcom-sam-linaccel",
				      qcom_sam_linaccel_chans,
				      ARRAY_SIZE(qcom_sam_linaccel_chans),
				      &qcom_sam_vec_info);
	} else if (svc == SNS_SAM_SVC_MAG) {
		sam->svc_mag.addr.sq_family = AF_QIPCRTR;
		sam->svc_mag.addr.sq_node = node;
		sam->svc_mag.addr.sq_port = port;
		sam->svc_mag.online = true;
		dev_info(&sam->pdev->dev, "SNS_SAM_MAG online at node=%u port=%u\n",
			 node, port);
		qcom_sam_register_iio(sam, SAM_KIND_MAG, "qcom-sam-mag",
				      qcom_sam_mag_chans,
				      ARRAY_SIZE(qcom_sam_mag_chans),
				      &qcom_sam_vec_info);
	} else if (svc == SNS_SAM_SVC_ROT_VEC) {
		sam->svc_rot.addr.sq_family = AF_QIPCRTR;
		sam->svc_rot.addr.sq_node = node;
		sam->svc_rot.addr.sq_port = port;
		sam->svc_rot.online = true;
		dev_info(&sam->pdev->dev, "SNS_SAM_ROT_VEC online at node=%u port=%u\n",
			 node, port);
		qcom_sam_register_iio(sam, SAM_KIND_ROT_VEC, "qcom-sam-rot",
				      qcom_sam_rot_chans,
				      ARRAY_SIZE(qcom_sam_rot_chans),
				      &qcom_sam_rot_info);
	} else if (svc == SNS_SAM_SVC_GAME_RV) {
		sam->svc_game.addr.sq_family = AF_QIPCRTR;
		sam->svc_game.addr.sq_node = node;
		sam->svc_game.addr.sq_port = port;
		sam->svc_game.online = true;
		dev_info(&sam->pdev->dev, "SNS_SAM_GAME_RV online at node=%u port=%u\n",
			 node, port);
		qcom_sam_register_iio(sam, SAM_KIND_GAME_RV, "qcom-sam-gamerot",
				      qcom_sam_rot_chans,
				      ARRAY_SIZE(qcom_sam_rot_chans),
				      &qcom_sam_rot_info);
	} else if (svc == SNS_SAM_SVC_PED) {
		sam->svc_ped.addr.sq_family = AF_QIPCRTR;
		sam->svc_ped.addr.sq_node = node;
		sam->svc_ped.addr.sq_port = port;
		sam->svc_ped.online = true;
		dev_info(&sam->pdev->dev, "SNS_SAM_PED online at node=%u port=%u\n",
			 node, port);
		qcom_sam_register_iio(sam, SAM_KIND_STEPS, "qcom-sam-steps",
				      qcom_sam_steps_chans,
				      ARRAY_SIZE(qcom_sam_steps_chans),
				      &qcom_sam_steps_info);
	} else if (svc == SNS_SAM_SVC_MOTION) {
		sam->svc_motion.addr.sq_family = AF_QIPCRTR;
		sam->svc_motion.addr.sq_node = node;
		sam->svc_motion.addr.sq_port = port;
		sam->svc_motion.online = true;
		dev_info(&sam->pdev->dev, "SNS_SAM_MOTION online at node=%u port=%u\n",
			 node, port);
		if (!sam->wake_dev) {
			struct input_dev *idev;
			int ret;

			idev = input_allocate_device();
			if (!idev)
				return;
			idev->name = "qcom-sam-motion-wake";
			idev->dev.parent = &sam->pdev->dev;
			input_set_capability(idev, EV_KEY, KEY_WAKEUP);
			ret = input_register_device(idev);
			if (ret < 0) {
				input_free_device(idev);
				dev_warn(&sam->pdev->dev,
					 "failed to register wake input dev: %d\n",
					 ret);
				return;
			}
			sam->wake_dev = idev;
			device_init_wakeup(&sam->pdev->dev, true);
			device_set_wakeup_enable(&sam->pdev->dev, false);
			dev_info(&sam->pdev->dev,
				 "registered opt-in wake input device 'qcom-sam-motion-wake'\n");
		}
	}
}

static void sam_handle_del_server(struct qcom_sam *sam,
				  const struct qrtr_ctrl_pkt *cp)
{
	u32 svc = le32_to_cpu(cp->server.service);

	if (svc == SNS_SAM_SVC_GRAVITY)
		sam->svc_grav.online = false;
	else if (svc == SNS_SAM_SVC_MAG)
		sam->svc_mag.online = false;
	else if (svc == SNS_SAM_SVC_ROT_VEC)
		sam->svc_rot.online = false;
	else if (svc == SNS_SAM_SVC_GAME_RV)
		sam->svc_game.online = false;
	else if (svc == SNS_SAM_SVC_PED) {
		sam->svc_ped.online = false;
		sam->ped_enabled = false;
		sam->ped_inst = 0xff;
	} else if (svc == SNS_SAM_SVC_MOTION) {
		sam->svc_motion.online = false;
		sam->motion_armed = false;
	}
}

static void sam_handle_ind(struct qcom_sam *sam, const struct sockaddr_qrtr *src,
			   const u8 *buf, int n)
{
	u16 mid = get_unaligned_le16(buf + 3);
	u16 tlen = get_unaligned_le16(buf + 5);
	u8 inst_id = 0xff;
	const u8 *data = NULL;
	int data_len = 0;
	int off;

	if (mid != SNS_SAM_MSG_REPORT_IND)
		return;

	if (sam->motion_armed && sam->svc_motion.online &&
	    src->sq_port == sam->svc_motion.addr.sq_port && sam->wake_dev) {
		dev_info(&sam->pdev->dev,
			 "motion wake event (port=%u len=%d)\n",
			 src->sq_port, n);
		pm_wakeup_event(&sam->pdev->dev, 0);
		input_report_key(sam->wake_dev, KEY_WAKEUP, 1);
		input_sync(sam->wake_dev);
		input_report_key(sam->wake_dev, KEY_WAKEUP, 0);
		input_sync(sam->wake_dev);
		return;
	}

	if (!sam->pending_ind || src->sq_port != sam->expect_ind_port)
		return;

	for (off = 7; off + 3 <= n && off + 3 <= 7 + tlen; ) {
		u8 t = buf[off];
		u16 l = get_unaligned_le16(buf + off + 1);

		off += 3;
		if (off + l > n)
			break;
		if (t == 0x01 && l >= 1)
			inst_id = buf[off];
		else if (t == 0x03 && l > 0) {
			data = buf + off;
			data_len = l;
		}
		off += l;
	}

	if (inst_id == sam->expect_ind_inst && data &&
	    data_len <= sizeof(sam->ind_data)) {
		memcpy(sam->ind_data, data, data_len);
		sam->ind_len = data_len;
		complete(&sam->ind_done);
	}
}

static void sam_send_lookup(struct qcom_sam *sam, u32 svc_id)
{
	struct sockaddr_qrtr ns = {
		.sq_family = AF_QIPCRTR,
		.sq_node = sam->local.sq_node,
		.sq_port = QRTR_PORT_CTRL,
	};
	struct qrtr_ctrl_pkt pkt = {0};

	pkt.cmd = cpu_to_le32(QRTR_TYPE_NEW_LOOKUP);
	pkt.server.service = cpu_to_le32(svc_id);
	sam_send_raw(sam, &ns, &pkt, sizeof(pkt));
}

static int sam_rx_fn(void *arg)
{
	struct qcom_sam *sam = arg;
	u8 *buf;

	buf = kmalloc(SNS_SAM_RX_BUF_SIZE, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	kernel_getsockname(sam->sock, (struct sockaddr *)&sam->local);
	sam_send_lookup(sam, SNS_SAM_SVC_GRAVITY);
	sam_send_lookup(sam, SNS_SAM_SVC_MAG);
	sam_send_lookup(sam, SNS_SAM_SVC_ROT_VEC);
	sam_send_lookup(sam, SNS_SAM_SVC_GAME_RV);
	sam_send_lookup(sam, SNS_SAM_SVC_PED);
	sam_send_lookup(sam, SNS_SAM_SVC_MOTION);

	while (!kthread_should_stop()) {
		struct sockaddr_qrtr src = {0};
		struct msghdr msg = {
			.msg_name = &src,
			.msg_namelen = sizeof(src),
		};
		struct kvec iv = {
			.iov_base = buf,
			.iov_len = SNS_SAM_RX_BUF_SIZE,
		};
		int n;

		wait_event_interruptible(*sk_sleep(sam->sock->sk),
					 kthread_should_stop() ||
					 !skb_queue_empty_lockless(&sam->sock->sk->sk_receive_queue));
		if (kthread_should_stop())
			break;

		n = kernel_recvmsg(sam->sock, &msg, &iv, 1,
				   SNS_SAM_RX_BUF_SIZE, MSG_DONTWAIT);
		if (n <= 0)
			continue;

		if (src.sq_port == QRTR_PORT_CTRL &&
		    n >= sizeof(struct qrtr_ctrl_pkt)) {
			const struct qrtr_ctrl_pkt *cp =
				(const struct qrtr_ctrl_pkt *)buf;
			u32 cmd = le32_to_cpu(cp->cmd);

			if (cmd == QRTR_TYPE_NEW_SERVER)
				sam_handle_new_server(sam, cp);
			else if (cmd == QRTR_TYPE_DEL_SERVER)
				sam_handle_del_server(sam, cp);
			continue;
		}

		if (n < 7)
			continue;

		if (buf[0] == 0x02 && sam->pending_resp) {
			u16 mid = get_unaligned_le16(buf + 3);

			if (mid == sam->expect_resp_mid) {
				int cp = min(n, SNS_SAM_RX_BUF_SIZE);

				memcpy(sam->resp_buf, buf, cp);
				sam->resp_len = cp;
				complete(&sam->resp_done);
			}
		} else if (buf[0] == 0x04) {
			sam_handle_ind(sam, &src, buf, n);
		}
	}

	kfree(buf);
	return 0;
}

static int qcom_sam_suspend(struct device *dev)
{
	struct qcom_sam *sam = g_sam;
	u8 res = 0xff, inst_id = 0xff;
	int off, tlen, ret;
	unsigned long timeout;

	if (!sam || !device_may_wakeup(dev) || !sam->svc_motion.online)
		return 0;

	mutex_lock(&sam->io_lock);
	reinit_completion(&sam->resp_done);
	sam->pending_resp = true;
	sam->expect_resp_mid = SNS_SAM_MSG_ENABLE;
	ret = sam_send_qmi(sam, &sam->svc_motion.addr, SNS_SAM_MSG_ENABLE,
			   NULL, 0);
	if (ret < 0) {
		sam->pending_resp = false;
		mutex_unlock(&sam->io_lock);
		return 0;
	}
	timeout = wait_for_completion_timeout(&sam->resp_done,
					      msecs_to_jiffies(400));
	sam->pending_resp = false;
	if (timeout && sam->resp_len >= 7) {
		tlen = get_unaligned_le16(sam->resp_buf + 5);
		for (off = 7; off + 3 <= sam->resp_len && off + 3 <= 7 + tlen; ) {
			u8 t = sam->resp_buf[off];
			u16 l = get_unaligned_le16(sam->resp_buf + off + 1);

			off += 3;
			if (off + l > sam->resp_len)
				break;
			if (t == 0x02 && l >= 2)
				res = sam->resp_buf[off];
			else if (t == 0x10 && l >= 1)
				inst_id = sam->resp_buf[off];
			off += l;
		}
	}
	sam->motion_inst = inst_id;
	sam->motion_armed = true;
	mutex_unlock(&sam->io_lock);
	dev_info(dev, "armed SNS_SAM_MOTION wake (res=%u inst=%u)\n",
		 res, inst_id);
	return 0;
}

static int qcom_sam_resume(struct device *dev)
{
	struct qcom_sam *sam = g_sam;

	if (!sam || !sam->motion_armed)
		return 0;

	mutex_lock(&sam->io_lock);
	sam->motion_armed = false;
	if (sam->svc_motion.online && sam->motion_inst != 0xff) {
		u8 tlvs[4];

		tlvs[0] = 0x01;
		put_unaligned_le16(1, tlvs + 1);
		tlvs[3] = sam->motion_inst;
		sam_send_qmi(sam, &sam->svc_motion.addr, SNS_SAM_MSG_DISABLE,
			     tlvs, 4);
	}
	sam->motion_inst = 0xff;
	mutex_unlock(&sam->io_lock);
	dev_info(dev, "disarmed SNS_SAM_MOTION wake\n");
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(qcom_sam_pm_ops, qcom_sam_suspend,
				qcom_sam_resume);

static struct platform_driver qcom_sam_driver = {
	.driver = {
		.name = "qcom-sam",
		.pm = pm_sleep_ptr(&qcom_sam_pm_ops),
	},
};

static int __init qcom_sam_init(void)
{
	struct qcom_sam *sam;
	int ret;

	sam = kzalloc(sizeof(*sam), GFP_KERNEL);
	if (!sam)
		return -ENOMEM;

	mutex_init(&sam->io_lock);
	init_completion(&sam->resp_done);
	init_completion(&sam->ind_done);
	sam->svc_grav.svc_id = SNS_SAM_SVC_GRAVITY;
	sam->svc_mag.svc_id = SNS_SAM_SVC_MAG;
	sam->svc_rot.svc_id = SNS_SAM_SVC_ROT_VEC;
	sam->svc_game.svc_id = SNS_SAM_SVC_GAME_RV;
	sam->svc_ped.svc_id = SNS_SAM_SVC_PED;
	sam->svc_motion.svc_id = SNS_SAM_SVC_MOTION;
	sam->ped_inst = 0xff;
	sam->motion_inst = 0xff;

	ret = platform_driver_register(&qcom_sam_driver);
	if (ret < 0)
		goto err_free;

	sam->pdev = platform_device_register_simple("qcom-sam", -1, NULL, 0);
	if (IS_ERR(sam->pdev)) {
		ret = PTR_ERR(sam->pdev);
		goto err_drv;
	}

	ret = sock_create_kern(&init_net, AF_QIPCRTR, SOCK_DGRAM, 0, &sam->sock);
	if (ret < 0)
		goto err_pdev;

	sam->thread = kthread_run(sam_rx_fn, sam, "qcom_sam");
	if (IS_ERR(sam->thread)) {
		ret = PTR_ERR(sam->thread);
		goto err_sock;
	}

	g_sam = sam;
	return 0;

err_sock:
	sock_release(sam->sock);
err_pdev:
	platform_device_unregister(sam->pdev);
err_drv:
	platform_driver_unregister(&qcom_sam_driver);
err_free:
	kfree(sam);
	return ret;
}

static void __exit qcom_sam_exit(void)
{
	struct qcom_sam *sam = g_sam;
	int i;

	if (!sam)
		return;

	if (sam->ped_enabled) {
		mutex_lock(&sam->io_lock);
		sam_ped_set_enable(sam, false);
		mutex_unlock(&sam->io_lock);
	}
	kthread_stop(sam->thread);
	if (sam->wake_dev)
		input_unregister_device(sam->wake_dev);
	for (i = 0; i < SAM_KIND_COUNT; i++) {
		if (sam->indio_devs[i]) {
			iio_device_unregister(sam->indio_devs[i]);
			iio_device_free(sam->indio_devs[i]);
		}
	}
	sock_release(sam->sock);
	platform_device_unregister(sam->pdev);
	platform_driver_unregister(&qcom_sam_driver);
	kfree(sam);
	g_sam = NULL;
}

module_init(qcom_sam_init);
module_exit(qcom_sam_exit);

MODULE_DESCRIPTION("Qualcomm Sensor Algorithm Manager (SNS_SAM) IIO driver");
MODULE_LICENSE("GPL");

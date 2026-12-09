// SPDX-License-Identifier: GPL-2.0-only
/*
 * BCM47752 Transport Layer: CRC/escaping, sequence numbers, the reliable
 * channel, remote sync and RPC encode/decode.
 *
 * tl_send(), tl_sync() and tl_tick() expect priv->lock to be held.  The byte
 * decoder runs on the SPI work item and takes priv->lock itself when a frame
 * is complete, so the upper layers are always serialized.
 */

#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "bcm47752.h"

#define TL_ESC		0xb0
#define TL_SOP		0x00
#define TL_EOP		0x01
#define TL_XON		0x11
#define TL_XOFF		0x13
#define TL_ESC_ESC	0x03
#define TL_ESC_XON	0x04
#define TL_ESC_XOFF	0x05

#define TL_RETRY_MS	500
#define TL_RETRY_MAX	10
#define TL_SYNC_MS	100
#define TL_SYNC_MAX	6

#define TL_FRAME_BUF	((BCM47752_TL_MAX_PAYLOAD + 32) * 2 + 8)

enum {
	TL_WAIT_ESC,
	TL_WAIT_SOP,
	TL_WAIT_BODY,
	TL_WAIT_EOP,
};

static u8 crc8(u8 crc, u8 data)
{
	int i;

	crc ^= data;
	for (i = 0; i < 8; i++)
		crc = (crc & 0x80) ? (u8)((crc << 1) ^ 0x4d) : (u8)(crc << 1);
	return crc;
}

static u8 crc8_buf(const u8 *data, size_t len)
{
	u8 crc = 0;

	while (len--)
		crc = crc8(crc, *data++);
	return crc;
}

/* ---- frame build ---- */

static int emit_byte(u8 **p, u8 *end, u8 b)
{
	if (b == TL_ESC || b == TL_XON || b == TL_XOFF) {
		if (*p + 2 > end)
			return -EMSGSIZE;
		*(*p)++ = TL_ESC;
		*(*p)++ = (b == TL_ESC) ? TL_ESC_ESC :
			  (b == TL_XON) ? TL_ESC_XON : TL_ESC_XOFF;
	} else {
		if (*p + 1 > end)
			return -EMSGSIZE;
		*(*p)++ = b;
	}
	return 0;
}

static int tl_build(struct bcm47752 *priv, u8 seq, u16 flags,
		    const u8 *details, const u8 *payload, size_t len,
		    u8 *out, size_t outsz)
{
	u8 *body = priv->tl.body;
	u8 *p = out, *end = out + outsz;
	size_t n = 0;
	int bit, ret;

	if (len > BCM47752_TL_MAX_PAYLOAD)
		return -EMSGSIZE;

	flags &= ~(BCM_TL_SIZE_EXT | BCM_TL_EXT);
	if (len > 0xff)
		flags |= BCM_TL_SIZE_EXT;
	if (flags > 0xff)
		flags |= BCM_TL_EXT;

	body[n++] = len & 0xff;
	body[n++] = flags & 0xff;
	for (bit = 0; bit < 16; bit++) {
		u16 mask = BIT(bit);

		if (!(flags & mask))
			continue;
		if (mask == BCM_TL_SIZE_EXT)
			body[n++] = (len >> 8) & 0xff;
		else if (mask == BCM_TL_EXT)
			body[n++] = (flags >> 8) & 0xff;
		else
			body[n++] = details ? details[bit] : 0;
	}
	if (n + len + 1 > BCM47752_TL_MAX_FRAME)
		return -EMSGSIZE;
	memcpy(body + n, payload, len);
	n += len;
	body[n] = crc8_buf(body, n);
	/* The TL inverts the nibbles of the CRC. */
	body[n] = ((body[n] & 0x0f) << 4) | (body[n] >> 4);
	n++;

	/* The ESC/SOP and ESC/EOP delimiters are emitted literally; only the
	 * seq/body stream is escaped.
	 */
	if (outsz < 5)
		return -EMSGSIZE;
	*p++ = TL_ESC;
	*p++ = TL_SOP;
	ret = emit_byte(&p, end, seq);
	for (size_t i = 0; !ret && i < n; i++)
		ret = emit_byte(&p, end, body[i]);
	if (ret)
		return ret;
	if (p + 2 > end)
		return -EMSGSIZE;
	*p++ = TL_ESC;
	*p++ = TL_EOP;

	return p - out;
}

static int __tl_send(struct bcm47752 *priv, const u8 *payload, size_t len,
		     bool reliable)
{
	struct bcm_tl *tl = &priv->tl;
	u8 details[16] = { 0 };
	u8 *frame;
	int flags = 0, flen;

	if (!reliable && tl->ack_pending && tl->have_rx) {
		flags |= BCM_TL_ACK;
		details[0] = tl->rx_seq;
		tl->ack_pending = false;
	}

	if (reliable) {
		flags = BCM_TL_RELIABLE;
		details[1] = tl->tx_rel;
	}

	frame = kmalloc(TL_FRAME_BUF, GFP_KERNEL);
	if (!frame) {
		dev_err(priv->dev, "tl frame alloc failed (len %zu)\n", len);
		return -ENOMEM;
	}

	flen = tl_build(priv, tl->tx_seq, flags, details, payload, len, frame,
			TL_FRAME_BUF);
	if (flen < 0) {
		dev_err(priv->dev, "tl_build failed %d (len %zu)\n", flen, len);
		kfree(frame);
		return flen;
	}

	if (reliable) {
		struct bcm_tl_inflight *msg;

		msg = kmalloc(sizeof(*msg) + len, GFP_KERNEL);
		if (!msg) {
			dev_err(priv->dev, "tl inflight alloc failed (len %zu)\n", len);
			kfree(frame);
			return -ENOMEM;
		}
		msg->priv = priv;
		msg->seq = tl->tx_rel;
		msg->len = len;
		msg->sent = jiffies;
		msg->retries = 0;
		memcpy(msg->data, payload, len);
		list_add_tail(&msg->list, &tl->inflight);
		tl->inflight_bytes += len;
		tl->inflight_count++;
		tl->tx_rel++;
	}

	tl->tx_seq++;
	bcm47752_tl_write(priv, frame, flen);
	kfree(frame);
	return 0;
}

int bcm47752_tl_send(struct bcm47752 *priv, const u8 *payload, size_t len,
		     bool reliable)
{
	return __tl_send(priv, payload, len, reliable);
}

static void tl_send_ack(struct bcm47752 *priv, u8 flags, const u8 *details)
{
	u8 frame[64];
	int n = tl_build(priv, priv->tl.tx_seq, flags, details, NULL, 0,
			 frame, sizeof(frame));

	if (n > 0) {
		priv->tl.tx_seq++;
		bcm47752_tl_write(priv, frame, n);
	}
}

static void tl_send_raw(struct bcm47752 *priv, u16 flags,
			const u8 *payload, size_t len)
{
	u8 frame[64];
	int n = tl_build(priv, priv->tl.tx_seq, flags, NULL, payload, len,
			 frame, sizeof(frame));

	if (n > 0) {
		priv->tl.tx_seq++;
		bcm47752_tl_write(priv, frame, n);
	}
}

static void tl_ack_up_to(struct bcm47752 *priv, u8 seq)
{
	struct bcm_tl *tl = &priv->tl;
	struct bcm_tl_inflight *msg, *tmp;

	list_for_each_entry_safe(msg, tmp, &tl->inflight, list) {
		bool hit = msg->seq == seq;

		list_del(&msg->list);
		tl->inflight_bytes -= msg->len;
		tl->inflight_count--;
		kfree(msg);
		if (hit)
			break;
	}
}

static void tl_resend_all(struct bcm47752 *priv)
{
	struct bcm_tl_inflight *msg;

	list_for_each_entry(msg, &priv->tl.inflight, list)
		msg->sent = jiffies - msecs_to_jiffies(TL_RETRY_MS);
}

/* ---- RPC ---- */

static int rpc_put(u8 *buf, size_t bufsz, size_t *off, u16 id,
		   const u8 *data, size_t len)
{
	if (id >= 0x8000 || len >= 0x8000)
		return -EINVAL;
	if (id < 0x80) {
		if (*off + 1 > bufsz)
			return -EMSGSIZE;
		buf[(*off)++] = id;
	} else {
		if (*off + 2 > bufsz)
			return -EMSGSIZE;
		buf[(*off)++] = 0x80 | (id >> 8);
		buf[(*off)++] = id & 0xff;
	}
	if (len < 0x80) {
		if (*off + 1 > bufsz)
			return -EMSGSIZE;
		buf[(*off)++] = len;
	} else {
		if (*off + 2 > bufsz)
			return -EMSGSIZE;
		buf[(*off)++] = 0x80 | (len >> 8);
		buf[(*off)++] = len & 0xff;
	}
	if (*off + len > bufsz)
		return -EMSGSIZE;
	memcpy(buf + *off, data, len);
	*off += len;
	return 0;
}

int bcm47752_rpc_encode(u8 *buf, size_t bufsz, u16 id, const u8 *data,
			size_t len)
{
	size_t off = 0;
	int ret = rpc_put(buf, bufsz, &off, id, data, len);

	return ret ? ret : (int)off;
}

static int rpc_next(const u8 *data, size_t len, size_t *off, u16 *id,
		    const u8 **payload, size_t *plen)
{
	u16 v;
	size_t o = *off;

	if (o >= len)
		return -ENODATA;

	v = data[o++];
	if (v & 0x80) {
		if (o >= len)
			return -EBADMSG;
		v = ((v & 0x7f) << 8) | data[o++];
	}
	*id = v;

	if (o >= len)
		return -EBADMSG;
	v = data[o++];
	if (v & 0x80) {
		if (o >= len)
			return -EBADMSG;
		v = ((v & 0x7f) << 8) | data[o++];
	}
	if (o + v > len)
		return -EBADMSG;

	*payload = data + o;
	*plen = v;
	*off = o + v;
	return 0;
}

/* ---- receive ---- */

static void tl_handle_internal(struct bcm47752 *priv, const u8 *d, size_t len)
{
	struct bcm_tl *tl = &priv->tl;

	if (len == 2 && d[0] == 0) {
		u8 reply[8] = {
			1, d[1], tl->tx_seq, 0,
			tl->have_rx_rel ? tl->rx_rel : 0xff,
			tl->tx_seq, tl->tx_rel, (u8)(tl->tx_rel - 1),
		};
		tl_send_raw(priv, BCM_TL_INTERNAL, reply, sizeof(reply));
		return;
	}

	if (len == 8 && d[0] == 1) {
		if (!tl->syncing || d[1] != tl->sync_counter)
			return;
		tl->tx_seq = d[2] + 1;
		tl->tx_rel = d[4] + 1;
		tl->rx_seq = d[5];
		tl->have_rx = true;
		tl->rx_rel = d[6] - 1;
		tl->have_rx_rel = true;
		tl->syncing = false;
		if (tl->sync_done)
			tl->sync_done(priv, true);
	}
}

static void tl_dispatch(struct bcm47752 *priv, const u8 *data, size_t len)
{
	size_t off = 0;
	u16 id;
	const u8 *payload;
	size_t plen;

	while (rpc_next(data, len, &off, &id, &payload, &plen) == 0) {
		if (id == BCM_RPC_SENSOR_RESP) {
			bcm47752_ssp_rpc(priv, payload, plen);
		} else {
			if (priv->dbg_ssp < 120)
				dev_info(priv->dev, "rpc 0x%02x len %zu: %*ph\n",
					 id, plen, (int)min_t(size_t, plen, 24),
					 payload);
			bcm47752_fw_rpc(priv, id, payload, plen);
		}
	}
}

static void tl_handle_frame(struct bcm47752 *priv, u8 seq, u16 flags,
			    const u8 *details, const u8 *payload, size_t len,
			    u8 crc)
{
	struct bcm_tl *tl = &priv->tl;
	u8 ack_details[16] = { 0 };
	bool new = len > 0;

	if (flags & BCM_TL_RELIABLE_ACK)
		tl_ack_up_to(priv, details[2]);
	if (flags & BCM_TL_RELIABLE_NACK) {
		tl_ack_up_to(priv, details[3]);
		tl_resend_all(priv);
	}

	if (flags & BCM_TL_RELIABLE) {
		u8 rel = details[1];
		u8 key[3] = { rel, crc, (u8)len };

		if (tl->have_rx_rel && !memcmp(tl->rx_rel_key, key, 3)) {
			new = false;
		} else {
			memcpy(tl->rx_rel_key, key, 3);
			tl->rx_rel = rel;
			tl->have_rx_rel = true;
		}
		ack_details[0] = seq;
		ack_details[2] = rel;
		tl_send_ack(priv, BCM_TL_ACK | BCM_TL_RELIABLE_ACK,
			    ack_details);
	} else if (new) {
		tl->ack_pending = true;
	}

	if (flags & BCM_TL_INTERNAL) {
		if (new)
			tl_handle_internal(priv, payload, len);
		return;
	}

	if (new)
		tl_dispatch(priv, payload, len);
}

void bcm47752_tl_init(struct bcm47752 *priv)
{
	struct bcm_tl *tl = &priv->tl;

	memset(tl, 0, sizeof(*tl));
	tl->priv = priv;
	INIT_LIST_HEAD(&tl->inflight);
	tl->state = TL_WAIT_ESC;
}

void bcm47752_tl_reset(struct bcm47752 *priv)
{
	struct bcm_tl *tl = &priv->tl;
	struct bcm_tl_inflight *msg, *tmp;

	list_for_each_entry_safe(msg, tmp, &tl->inflight, list) {
		list_del(&msg->list);
		kfree(msg);
	}
	tl->tx_seq = 0;
	tl->tx_rel = 0;
	tl->rx_seq = 0;
	tl->rx_rel = 0;
	tl->have_rx = false;
	tl->have_rx_rel = false;
	tl->ack_pending = false;
	tl->inflight_bytes = 0;
	tl->inflight_count = 0;
	tl->syncing = false;
	tl->rxlen = 0;
	tl->esclen = 0;
	tl->state = TL_WAIT_ESC;
}

void bcm47752_tl_rx_byte(struct bcm47752 *priv, u8 byte)
{
	struct bcm_tl *tl = &priv->tl;

	if (byte == TL_XON || byte == TL_XOFF)
		return;

	switch (tl->state) {
	case TL_WAIT_ESC:
		if (byte == TL_ESC)
			tl->state = TL_WAIT_SOP;
		break;
	case TL_WAIT_SOP:
		if (byte == TL_SOP) {
			tl->state = TL_WAIT_BODY;
			tl->rxlen = 0;
			tl->esclen = 0;
		} else if (byte != TL_ESC) {
			tl->state = TL_WAIT_ESC;
		}
		break;
	case TL_WAIT_BODY:
		if (byte == TL_ESC) {
			tl->state = TL_WAIT_EOP;
		} else if (tl->rxlen < sizeof(tl->rxbuf)) {
			tl->rxbuf[tl->rxlen++] = byte;
		} else {
			tl->state = TL_WAIT_ESC;
		}
		break;
	case TL_WAIT_EOP:
		if (byte == TL_EOP) {
			u8 *m = tl->rxbuf;
			size_t len = tl->rxlen;
			u8 seq, size, f8, crc;
			u16 flags, all_flags;
			u8 details[16] = { 0 };
			size_t i = 3, rem;
			bool ok = false;

			tl->state = TL_WAIT_ESC;
			if (len < 4)
				break;
			crc = m[len - 1];
			{
				u8 computed = crc8_buf(m + 1, len - 2);

				computed = ((computed & 0x0f) << 4) |
					   (computed >> 4);
				ok = computed == crc;
			}
			seq = m[0];
			size = m[1];
			f8 = m[2];
			rem = len - 4;
			flags = f8;
			all_flags = f8;
			for (int bit = 0; bit < 16 && flags && rem; bit++) {
				u16 mask = BIT(bit);

				if (!(flags & mask))
					continue;
				flags &= ~mask;
				{
					u8 d = m[i++];

					rem--;
					if (mask == BCM_TL_SIZE_EXT) {
						size |= d << 8;
					} else if (mask == BCM_TL_EXT) {
						flags |= d << 8;
						all_flags |= d << 8;
					} else if (mask & BCM_TL_KNOWN_FLAGS) {
						details[bit] = d;
					} else {
						ok = false;
						goto out;
					}
				}
			}
			if (!flags && size == rem && ok) {
				mutex_lock(&priv->lock);
				tl_handle_frame(priv, seq, all_flags, details,
						m + i, size, crc);
				mutex_unlock(&priv->lock);
			}
out:
			tl->rxlen = 0;
		} else if (byte == TL_ESC_ESC) {
			if (tl->rxlen < sizeof(tl->rxbuf))
				tl->rxbuf[tl->rxlen++] = TL_ESC;
			tl->state = TL_WAIT_BODY;
		} else if (byte == TL_ESC_XON) {
			if (tl->rxlen < sizeof(tl->rxbuf))
				tl->rxbuf[tl->rxlen++] = TL_XON;
			tl->state = TL_WAIT_BODY;
		} else if (byte == TL_ESC_XOFF) {
			if (tl->rxlen < sizeof(tl->rxbuf))
				tl->rxbuf[tl->rxlen++] = TL_XOFF;
			tl->state = TL_WAIT_BODY;
		} else if (byte == TL_SOP) {
			tl->rxlen = 0;
			tl->esclen = 0;
			tl->state = TL_WAIT_BODY;
		} else if (byte == TL_ESC) {
			tl->state = TL_WAIT_SOP;
		} else {
			tl->state = TL_WAIT_ESC;
		}
		break;
	}
}

void bcm47752_tl_sync(struct bcm47752 *priv,
		      void (*done)(struct bcm47752 *, bool))
{
	struct bcm_tl *tl = &priv->tl;
	u8 req[2];

	tl->sync_counter++;
	tl->syncing = true;
	tl->sync_tries = 0;
	tl->sync_deadline = jiffies + msecs_to_jiffies(TL_SYNC_MS);
	tl->sync_done = done;
	req[0] = 0;
	req[1] = tl->sync_counter;
	tl_send_raw(priv, BCM_TL_INTERNAL | BCM_TL_IGNORE_SEQID, req,
		    sizeof(req));
}

void bcm47752_tl_tick(struct bcm47752 *priv)
{
	struct bcm_tl *tl = &priv->tl;
	struct bcm_tl_inflight *msg, *tmp;
	unsigned long now = jiffies;

	if (tl->syncing && time_after(now, tl->sync_deadline)) {
		if (tl->sync_tries >= TL_SYNC_MAX) {
			tl->syncing = false;
			if (tl->sync_done)
				tl->sync_done(priv, false);
		} else {
			u8 req[2] = { 0, tl->sync_counter };

			tl->sync_tries++;
			tl->sync_deadline = now + msecs_to_jiffies(TL_SYNC_MS);
			tl_send_raw(priv, BCM_TL_INTERNAL | BCM_TL_IGNORE_SEQID,
				    req, sizeof(req));
		}
	}

	list_for_each_entry_safe(msg, tmp, &tl->inflight, list) {
		u8 details[16] = { 0 };
		u8 *frame;
		int n;

		if (!time_after(now, msg->sent + msecs_to_jiffies(TL_RETRY_MS)))
			continue;
		if (msg->retries >= TL_RETRY_MAX) {
			list_del(&msg->list);
			tl->inflight_bytes -= msg->len;
			tl->inflight_count--;
			kfree(msg);
			if (tl->link_error)
				tl->link_error(priv);
			continue;
		}
		msg->retries++;
		msg->sent = now;
		frame = kmalloc(TL_FRAME_BUF, GFP_KERNEL);
		if (!frame)
			continue;
		details[1] = msg->seq;
		n = tl_build(priv, tl->tx_seq, BCM_TL_RELIABLE, details,
			     msg->data, msg->len, frame, TL_FRAME_BUF);
		if (n > 0) {
			tl->tx_seq++;
			bcm47752_tl_write(priv, frame, n);
		}
		kfree(frame);
	}
}

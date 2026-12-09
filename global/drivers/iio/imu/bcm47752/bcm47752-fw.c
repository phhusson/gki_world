// SPDX-License-Identifier: GPL-2.0-only
/*
 * BCM47752 firmware upload.
 *
 * The hub boots from ROM, takes a patch over the BBD transport, then restarts
 * into the application.  The sequence and timings are the ones the vendor
 * loader used (nStdby reset, 36-byte autobaud, TL sync, GetVersion, patch as
 * reliable MemoryWrite RPCs, StartScratchApp, autobaud/sync again).
 *
 * The patch is a normal firmware file; there is no upload character device.
 */

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/regulator/consumer.h>
#include <linux/jiffies.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "bcm47752.h"

#define BCM47752_FW_MAGIC	0x424d4342	/* "BCMB" */
#define BCM47752_FW_VERSION	1

struct bcm47752_fw_hdr {
	__le32 magic;
	__le32 version;
	__le32 asic;
	__le32 blob_len;
	__le32 patch_addr;
	__le32 patch_level;
	__le32 post_patch_level;
	__le32 change_list;
	__le32 crc;
	u8 type;
	u8 reserved[3];
	u8 customer_version[32];
	u8 name[32];
	u8 blob[];
} __packed;

enum fw_state {
	FW_IDLE,
	FW_RESET_LOW,
	FW_POWER_ON,
	FW_AUTOBAUD,
	FW_SYNC,
	FW_WAIT_VERSION,
	FW_UPLOAD,
	FW_START_APP,
	FW_READY,
	FW_FAILED,
};

#define FW_RESET_MS	50
#define FW_POWER_MS	50
#define FW_AUTOBAUD_MS	10
#define FW_VERSION_MS	250
#define FW_START_MS	20
#define FW_VERSION_TRIES 5
#define FW_AUTOBAUD_TRIES 5
#define FW_MAX_RESETS	3
#define FW_WINDOW	0x1000

static const u8 fw_autobaud_seq[36] = {
	0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
	0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
	0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
	0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80,
};

static void fw_set_deadline(struct bcm_fw *fw, unsigned int ms)
{
	fw->deadline = jiffies + msecs_to_jiffies(ms);
}

static void fw_restart(struct bcm47752 *priv);

static void fw_autobaud(struct bcm47752 *priv)
{
	struct bcm_fw *fw = &priv->fw;

	fw->state = FW_AUTOBAUD;
	fw_set_deadline(fw, FW_AUTOBAUD_MS);
	dev_info(priv->dev, "autobaud (%s)\n", fw->cell_app ? "APP" : "ROM");
	bcm47752_tl_write(priv, fw_autobaud_seq, sizeof(fw_autobaud_seq));
}

static void fw_sync_done(struct bcm47752 *priv, bool ok)
{
	struct bcm_fw *fw = &priv->fw;
	u8 buf[8];
	int n;

	if (!ok) {
		if (++fw->tries >= FW_AUTOBAUD_TRIES) {
			dev_err(priv->dev, "hub %s sync failed\n",
				fw->cell_app ? "APP" : "ROM");
			fw_restart(priv);
			return;
		}
		fw_autobaud(priv);
		return;
	}

	fw->tries = 0;
	fw->state = FW_WAIT_VERSION;
	fw_set_deadline(fw, FW_VERSION_MS);
	n = bcm47752_rpc_encode(buf, sizeof(buf), BCM_RPC_GET_VERSION, NULL, 0);
	if (n > 0)
		bcm47752_tl_send(priv, buf, n, true);
}

static void fw_start_sync(struct bcm47752 *priv)
{
	priv->fw.state = FW_SYNC;
	dev_info(priv->dev, "sync start (%s)\n", priv->fw.cell_app ? "APP" : "ROM");
	bcm47752_tl_sync(priv, fw_sync_done);
}

/* Read one patch record and turn it into an RPC.  Returns the RPC length,
 * 0 when the blob is exhausted, or a negative errno.
 */
static int fw_build_rpc(struct bcm47752 *priv, u8 *buf, size_t bufsz)
{
	struct bcm_fw *fw = &priv->fw;
	const u8 *blob = fw->img.blob;
	u32 blob_len = fw->img.blob_len;
	u8 payload[0x3b7];
	u8 svc[20];
	u32 addr;
	u16 plen;

	while (fw->next_off < blob_len) {
		u32 off = fw->next_off;
		u8 code = blob[off];
		u16 n = get_unaligned_le16(blob + off + 1);
		const u8 *d = blob + off + 3;

		if (code < 0xf0 || code > 0xf5 || n >= 0x3b7 ||
		    off + 3 + n > blob_len)
			return -EINVAL;
		fw->next_off = off + 3 + n;

		switch (code) {
		case 0xf1:
			if (n < 4)
				return -EINVAL;
			addr = get_unaligned_le32(d);
			plen = n - 4;
			put_unaligned_le32(addr, payload);
			put_unaligned_le16(plen, payload + 4);
			memcpy(payload + 6, d + 4, plen);
			return bcm47752_rpc_encode(buf, bufsz,
						   BCM_RPC_MEMORY_WRITE,
						   payload, 6 + plen);
		case 0xf0:
			return bcm47752_rpc_encode(buf, bufsz,
						   BCM_RPC_MEMORY_MASKED,
						   d, min_t(u16, n, 12));
		case 0xf2:
			return bcm47752_rpc_encode(buf, bufsz,
						   BCM_RPC_MEMORY_CRC8,
						   d, min_t(u16, n, 8));
		case 0xf4:
			memset(svc, 0, sizeof(svc));
			memcpy(svc, d, min_t(u16, n, sizeof(svc)));
			return bcm47752_rpc_encode(buf, bufsz,
						   BCM_RPC_SERVICE_START,
						   svc, sizeof(svc));
		case 0xf5:
			continue;
		}
	}
	return 0;
}

static void fw_upload_pump(struct bcm47752 *priv)
{
	struct bcm_fw *fw = &priv->fw;
	struct bcm_tl *tl = &priv->tl;
	u8 *buf = kmalloc(FW_WINDOW, GFP_KERNEL);
	int sent = 0;

	if (!buf) {
		dev_err(priv->dev, "upload buffer allocation failed\n");
		return;
	}

	while (fw->next_off < fw->img.blob_len) {
		unsigned int save = fw->next_off;
		int n = fw_build_rpc(priv, buf, FW_WINDOW);

		if (n < 0) {
			dev_err(priv->dev, "bad firmware record at %u\n", save);
			fw->state = FW_FAILED;
			goto out;
		}
		if (n == 0)
			break;
		if (tl->inflight_count >= BCM47752_MAX_INFLIGHT ||
		    tl->inflight_bytes + n > FW_WINDOW) {
			fw->next_off = save;
			goto out;
		}
		{
			int ret = bcm47752_tl_send(priv, buf, n, true);

			if (ret) {
				dev_err(priv->dev, "upload send failed at %u: %d (rpc %d)\n",
					save, ret, n);
				fw->state = FW_FAILED;
				goto out;
			}
			/* Pace the upload: the hub's RX buffer is small and we
			 * do not implement the vendor PZC back-pressure.
			 */
			if (++sent >= 1)
				goto out;
		}
	}

	if (fw->next_off >= fw->img.blob_len && tl->inflight_count == 0) {
		u8 start[4];
		int n;

		put_unaligned_le32(fw->img.patch_addr, start);
		n = bcm47752_rpc_encode(buf, FW_WINDOW,
					fw->img.type == 'A' ?
					BCM_RPC_START_SCRATCH :
					BCM_RPC_SERVICE_START, start,
					sizeof(start));
		if (n > 0)
			bcm47752_tl_send(priv, buf, n, false);
		fw->cell_app = true;
		fw->state = FW_START_APP;
		fw_set_deadline(fw, FW_START_MS);
	}
out:
	kfree(buf);
}

static void fw_start_upload(struct bcm47752 *priv)
{
	struct bcm_fw *fw = &priv->fw;

	fw->next_off = 0;
	fw->state = FW_UPLOAD;
	dev_info(priv->dev, "starting firmware upload (%u bytes)\n",
		 fw->img.blob_len);
	fw_upload_pump(priv);
}

static void fw_reboot(struct bcm47752 *priv)
{
	struct bcm_fw *fw = &priv->fw;

	bcm47752_tl_reset(priv);
	gpiod_set_raw_value(priv->gps_pwr_en, 0);
	fw->cell_app = false;
	fw->tries = 0;
	fw->state = FW_RESET_LOW;
	fw_set_deadline(fw, FW_RESET_MS);
}

static void fw_restart(struct bcm47752 *priv)
{
	struct bcm_fw *fw = &priv->fw;

	if (++fw->resets > FW_MAX_RESETS) {
		dev_err(priv->dev, "firmware upload failed after %u resets\n",
			fw->resets - 1);
		fw->state = FW_FAILED;
		return;
	}
	fw_reboot(priv);
}

static bool fw_version_ok(struct bcm47752 *priv, u32 asic, u32 level,
			  const char **why)
{
	struct bcm_fw_image *img = &priv->fw.img;
	bool family = (asic & 0xffffff) == 0x4775b0;
	u8 rev = asic >> 24;

	if (!(asic == img->asic || (family && img->asic == 0x4775b0))) {
		*why = "asic";
		return false;
	}
	if (family && rev != 0 && rev != 3 && rev != 4 && rev != 5 && rev != 7) {
		*why = "rom revision";
		return false;
	}
	if (level != img->patch_level) {
		*why = "patch level";
		return false;
	}
	return true;
}

static void fw_version(struct bcm47752 *priv, const u8 *data, u16 len)
{
	struct bcm_fw *fw = &priv->fw;
	u32 asic, rom, level;
	const char *why = NULL;

	if (len < 12)
		return;
	if (fw->state != FW_WAIT_VERSION)
		return;

	asic = get_unaligned_le32(data);
	rom = get_unaligned_le32(data + 4);
	level = get_unaligned_le32(data + 8);
	dev_info(priv->dev, "%s: asic 0x%08x rom 0x%08x patch %u\n",
		 fw->cell_app ? "APP" : "ROM", asic, rom, level);

	if (fw->cell_app) {
		if ((asic & 0xffffff) != (fw->img.asic & 0xffffff)) {
			dev_err(priv->dev, "application reports asic 0x%08x\n",
				asic);
			fw->state = FW_FAILED;
			return;
		}
		fw->state = FW_READY;
		fw->ready = true;
		fw->resets = 0;
		fw_set_deadline(fw, 2000);
		dev_info(priv->dev, "hub ready, firmware %s\n",
			 fw->img.name);
		complete(&priv->fw_ready);
		return;
	}

	if (!fw_version_ok(priv, asic, level, &why) &&
	    level != fw->img.patch_level && !fw->reset_done) {
		fw->reset_done = true;
		dev_info(priv->dev, "hub not in ROM (%s), resetting\n", why);
		fw_reboot(priv);
		return;
	}
	if (!fw_version_ok(priv, asic, level, &why)) {
		dev_err(priv->dev, "patch mismatch: %s\n", why);
		fw->state = FW_FAILED;
		return;
	}

	fw_start_upload(priv);
}

void bcm47752_fw_rpc(struct bcm47752 *priv, u16 id, const u8 *data, u16 len)
{
	if (id == BCM_RPC_VERSION)
		fw_version(priv, data, len);
}

void bcm47752_fw_tick(struct bcm47752 *priv)
{
	struct bcm_fw *fw = &priv->fw;
	unsigned long now = jiffies;

	switch (fw->state) {
	case FW_RESET_LOW:
		if (time_after(now, fw->deadline)) {
			gpiod_set_raw_value(priv->gps_pwr_en, 1);
			fw->state = FW_POWER_ON;
			fw_set_deadline(fw, FW_POWER_MS);
		}
		break;
	case FW_POWER_ON:
		if (time_after(now, fw->deadline))
			fw_autobaud(priv);
		break;
	case FW_AUTOBAUD:
		if (time_after(now, fw->deadline))
			fw_start_sync(priv);
		break;
	case FW_WAIT_VERSION:
		if (time_after(now, fw->deadline)) {
			u8 buf[8];
			int n;

			if (++fw->tries >= FW_VERSION_TRIES) {
				dev_err(priv->dev, "%s: no version response\n",
					fw->cell_app ? "APP" : "ROM");
				fw_restart(priv);
				break;
			}
			fw_set_deadline(fw, FW_VERSION_MS);
			n = bcm47752_rpc_encode(buf, sizeof(buf),
						BCM_RPC_GET_VERSION, NULL, 0);
			if (n > 0)
				bcm47752_tl_send(priv, buf, n, true);
		}
		break;
	case FW_UPLOAD:
		fw_upload_pump(priv);
		break;
	case FW_START_APP:
		if (time_after(now, fw->deadline))
			fw_autobaud(priv);
		break;
	case FW_READY:
		if (!fw->ssp_started && time_after(now, fw->deadline)) {
			fw->ssp_started = true;
			bcm47752_ssp_start(priv);
		}
		bcm47752_ssp_tick(priv);
		break;
	default:
		break;
	}
}

int bcm47752_fw_load(struct bcm47752 *priv)
{
	struct bcm_fw *fw = &priv->fw;
	const struct bcm47752_fw_hdr *hdr;
	int ret;

	if (priv->vdd) {
		ret = regulator_enable(priv->vdd);
		if (ret)
			return ret;
	}

	ret = request_firmware(&fw->fw, BCM47752_FW_NAME, priv->dev);
	if (ret) {
		dev_err(priv->dev, "cannot load %s: %d\n",
			BCM47752_FW_NAME, ret);
		goto err_reg;
	}

	if (fw->fw->size < sizeof(*hdr)) {
		ret = -EINVAL;
		goto err_fw;
	}
	hdr = (const struct bcm47752_fw_hdr *)fw->fw->data;
	if (le32_to_cpu(hdr->magic) != BCM47752_FW_MAGIC ||
	    le32_to_cpu(hdr->version) != BCM47752_FW_VERSION) {
		ret = -EINVAL;
		goto err_fw;
	}
	if (fw->fw->size < sizeof(*hdr) + le32_to_cpu(hdr->blob_len)) {
		ret = -EINVAL;
		goto err_fw;
	}

	fw->img.asic = le32_to_cpu(hdr->asic);
	fw->img.blob_len = le32_to_cpu(hdr->blob_len);
	fw->img.patch_addr = le32_to_cpu(hdr->patch_addr);
	fw->img.patch_level = le32_to_cpu(hdr->patch_level);
	fw->img.post_patch_level = le32_to_cpu(hdr->post_patch_level);
	fw->img.change_list = le32_to_cpu(hdr->change_list);
	fw->img.crc = le32_to_cpu(hdr->crc);
	fw->img.type = hdr->type;
	memcpy(fw->img.customer_version, hdr->customer_version, 32);
	memcpy(fw->img.name, hdr->name, 32);
	fw->img.name[31] = 0;
	fw->img.blob = hdr->blob;

	dev_info(priv->dev, "firmware %s for asic 0x%08x, %u bytes\n",
		 fw->img.name, fw->img.asic, fw->img.blob_len);

	gpiod_set_raw_value(priv->gps_pwr_en, 0);
	fw->state = FW_RESET_LOW;
	fw_set_deadline(fw, FW_RESET_MS);
	return 0;

err_fw:
	release_firmware(fw->fw);
	fw->fw = NULL;
err_reg:
	if (priv->vdd)
		regulator_disable(priv->vdd);
	return ret;
}

void bcm47752_fw_stop(struct bcm47752 *priv)
{
	struct bcm_fw *fw = &priv->fw;

	fw->state = FW_IDLE;
	gpiod_set_raw_value(priv->gps_pwr_en, 0);
	if (fw->fw) {
		release_firmware(fw->fw);
		fw->fw = NULL;
	}
	if (priv->vdd)
		regulator_disable(priv->vdd);
}

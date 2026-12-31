// SPDX-License-Identifier: GPL-2.0-only
/*
 * Rockchip Crypto v2 accelerator & TRNG driver (PX30 / RK3326).
 *
 * Supports:
 *   - Hardware TRNG (/dev/hwrng, 256-bit oscillator ring @ +0x0400)
 *   - Block ciphers (skcipher): AES (ECB/CBC/CTR/XTS), DES (ECB/CBC),
 *     3DES-EDE (ECB/CBC)
 *   - Hashes (ahash): MD5, SHA-1, SHA-224, SHA-256, SHA-384, SHA-512
 *   - HMACs (ahash): HMAC-MD5, HMAC-SHA1, HMAC-SHA256, HMAC-SHA512
 *   - MACs (ahash): CMAC-AES (128/192/256)
 *   - AEAD (aead): GCM-AES (128/192/256, 12-byte IV, AAD=0 HW fast path)
 */

#include <crypto/aes.h>
#include <crypto/algapi.h>
#include <crypto/engine.h>
#include <crypto/gcm.h>
#include <crypto/internal/aead.h>
#include <crypto/internal/des.h>
#include <crypto/internal/hash.h>
#include <crypto/internal/skcipher.h>
#include <crypto/md5.h>
#include <crypto/scatterwalk.h>
#include <crypto/sha1.h>
#include <crypto/sha2.h>
#include <crypto/xts.h>
#include <linux/clk.h>
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/hw_random.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/reset.h>
#include <linux/unaligned.h>

/* Rockchip Crypto v2 registers (base 0xff0b0000 on PX30/RK3326) */
#define RK2_WMASK_SHIFT			16
#define RK2_WMASK_ALL			(0xffffu << RK2_WMASK_SHIFT)
#define RK2_WBIT(v)			(((v) << RK2_WMASK_SHIFT) | (v))

#define RK2_CLK_CTL			0x0000
#define RK2_AUTO_CLKGATE_EN		BIT(0)

#define RK2_RST_CTL			0x0004
#define RK2_SW_PKA_RESET		BIT(2)
#define RK2_SW_RNG_RESET		BIT(1)
#define RK2_SW_CC_RESET			BIT(0)

#define RK2_DMA_INT_EN			0x0008
#define RK2_DMA_INT_ALL			0x7f
#define RK2_DMA_INT_ST			0x000c
#define RK2_DMA_INT_ZERO_LEN		BIT(6)
#define RK2_DMA_INT_LIST_ERR		BIT(5)
#define RK2_DMA_INT_SRC_ERR		BIT(4)
#define RK2_DMA_INT_DST_ERR		BIT(3)
#define RK2_DMA_INT_SRC_DONE		BIT(2)
#define RK2_DMA_INT_DST_DONE		BIT(1)
#define RK2_DMA_INT_LIST_DONE		BIT(0)
#define RK2_DMA_INT_ERR_MASK		(RK2_DMA_INT_ZERO_LEN | \
					 RK2_DMA_INT_LIST_ERR | \
					 RK2_DMA_INT_SRC_ERR | \
					 RK2_DMA_INT_DST_ERR)

#define RK2_DMA_CTL			0x0010
#define RK2_DMA_RESTART			BIT(1)
#define RK2_DMA_START			BIT(0)

#define RK2_DMA_LLI_ADDR		0x0014
#define RK2_DMA_ST			0x0018

#define RK2_FIFO_CTL			0x0040
#define RK2_FIFO_BYTESWAP		0x00030003

#define RK2_BC_CTL			0x0044
#define RK2_BC_AES			(0x0 << 8)
#define RK2_BC_DES			(0x2 << 8)
#define RK2_BC_TDES			(0x3 << 8)
#define RK2_BC_ECB			(0x0 << 4)
#define RK2_BC_CBC			(0x1 << 4)
#define RK2_BC_CTR			(0x3 << 4)
#define RK2_BC_XTS			(0x6 << 4)
#define RK2_BC_CCM			(0x7 << 4)
#define RK2_BC_GCM			(0x8 << 4)
#define RK2_BC_CMAC			(0x9 << 4)
#define RK2_BC_CBC_MAC			(0xa << 4)
#define RK2_BC_KEY_128			(0x0 << 2)
#define RK2_BC_KEY_192			(0x1 << 2)
#define RK2_BC_KEY_256			(0x2 << 2)
#define RK2_BC_DECRYPT			BIT(1)
#define RK2_BC_ENABLE			BIT(0)

#define RK2_HASH_CTL			0x0048
#define RK2_HASH_SHA1			(0x0 << 4)
#define RK2_HASH_MD5			(0x1 << 4)
#define RK2_HASH_SHA256			(0x2 << 4)
#define RK2_HASH_SHA224			(0x3 << 4)
#define RK2_HASH_SHA512			(0x8 << 4)
#define RK2_HASH_SHA384			(0x9 << 4)
#define RK2_HASH_HW_PAD			BIT(2)
#define RK2_HASH_HMAC_ENABLE		BIT(3)
#define RK2_HASH_ENABLE			BIT(0)

#define RK2_CH0_IV_0			0x0100
#define RK2_CH0_KEY_0			0x0180
#define RK2_CH4_KEY_0			0x01c0
#define RK2_CH0_PC_LEN_0		0x0280
#define RK2_CH0_AAD_LEN_0		0x02c0
#define RK2_CH0_IV_LEN_0		0x0300
#define RK2_CH0_TAG_0			0x0320
#define RK2_HASH_DOUT_0			0x03a0
#define RK2_TAG_VALID			0x03e0
#define RK2_TAG_IS_VALID		BIT(0)
#define RK2_HASH_VALID			0x03e4
#define RK2_HASH_IS_VALID		BIT(0)

/* TRNG registers (+0x0400 inside Crypto v2 block) */
#define RK2_TRNG_CTL			0x0400
#define RK2_TRNG_CTL_LEN_256		(0x3 << 4)
#define RK2_TRNG_CTL_ENABLE		BIT(1)
#define RK2_TRNG_CTL_START		BIT(0)
#define RK2_TRNG_SAMPLE_CNT		0x0404
#define RK2_TRNG_DOUT_0			0x0410
#define RK2_TRNG_MAX_BYTES		32
#define RK2_TRNG_SAMPLE_VAL		1000

/* LLI descriptor flags */
#define RK2_LLI_DMA_LAST		BIT(0)
#define RK2_LLI_DMA_PAUSE		BIT(1)
#define RK2_LLI_DMA_LIST_DONE		BIT(8)
#define RK2_LLI_DMA_DST_DONE		BIT(9)
#define RK2_LLI_DMA_SRC_DONE		BIT(10)

#define RK2_LLI_USER_CIPHER_START	BIT(0)
#define RK2_LLI_USER_STRING_START	BIT(1)
#define RK2_LLI_USER_STRING_LAST	BIT(2)

#define RK2_DMA_BUF_SIZE		SZ_64K
#define RK2_DMA_TIMEOUT_MS		1000
#define RK2_AUTOSUSPEND_MS		200

struct rk2_lli_desc {
	__le32 src_addr;
	__le32 src_len;
	__le32 dst_addr;
	__le32 dst_len;
	__le32 user_define;
	__le32 reserved;
	__le32 dma_ctrl;
	__le32 next_addr;
} __packed __aligned(8);

struct rk2_crypto_dev {
	struct device *dev;
	void __iomem *base;
	struct clk_bulk_data *clks;
	int num_clks;
	struct reset_control *rst;
	int irq;

	struct mutex hw_lock;
	struct completion dma_done;
	u32 irq_status;

	struct crypto_engine *engine;
	struct hwrng rng;

	struct rk2_lli_desc *lli;
	dma_addr_t lli_dma;
	void *src_buf;
	dma_addr_t src_dma;
	void *dst_buf;
	dma_addr_t dst_dma;
};

static struct rk2_crypto_dev *g_rk2_dev;

struct rk2_cipher_alg {
	struct skcipher_engine_alg alg;
	u32 bc_algo;
	u32 bc_mode;
};

struct rk2_cipher_ctx {
	struct rk2_crypto_dev *dev;
	struct crypto_sync_skcipher *fallback;
	u8 key[AES_MAX_KEY_SIZE * 2];
	unsigned int keylen;
};

struct rk2_cipher_rctx {
	bool decrypt;
};

struct rk2_hash_alg {
	struct ahash_engine_alg alg;
	u32 hash_mode;
	bool is_hmac;
	const char *fallback_name;
	const char *base_hash_name;
};

struct rk2_hash_ctx {
	struct rk2_crypto_dev *dev;
	struct crypto_shash *fallback;
	struct crypto_shash *key_hash;
	u8 key[SHA512_BLOCK_SIZE];
	unsigned int keylen;
};

struct rk2_hash_rctx {
	bool hw_oneshot;
	struct shash_desc fallback_desc;
};

static inline void rk2_write_be_regs(struct rk2_crypto_dev *rdev, u32 off,
				     const u8 *data, size_t len)
{
	size_t i;
	u8 tail[4];

	for (i = 0; i < len / 4; i++, off += 4)
		writel_relaxed(get_unaligned_be32(data + i * 4), rdev->base + off);

	if (len % 4) {
		memset(tail, 0, sizeof(tail));
		memcpy(tail, data + (len / 4) * 4, len % 4);
		writel_relaxed(get_unaligned_be32(tail), rdev->base + off);
	}
}

static inline void rk2_read_be_regs(struct rk2_crypto_dev *rdev, u32 off,
				    u8 *data, size_t len)
{
	size_t i;
	u8 tail[4];

	for (i = 0; i < len / 4; i++, off += 4)
		put_unaligned_be32(readl_relaxed(rdev->base + off), data + i * 4);

	if (len % 4) {
		put_unaligned_be32(readl_relaxed(rdev->base + off), tail);
		memcpy(data + i * 4, tail, len % 4);
	}
}

static int rk2_sw_reset(struct rk2_crypto_dev *rdev, u32 bit)
{
	u32 val;

	writel(RK2_WBIT(bit), rdev->base + RK2_RST_CTL);
	return readl_poll_timeout_atomic(rdev->base + RK2_RST_CTL, val,
					 !(val & bit), 1, 50000);
}

static irqreturn_t rk2_crypto_irq(int irq, void *data)
{
	struct rk2_crypto_dev *rdev = data;
	u32 st;

	st = readl(rdev->base + RK2_DMA_INT_ST);
	if (!st)
		return IRQ_NONE;

	writel(st, rdev->base + RK2_DMA_INT_ST);
	rdev->irq_status |= st;
	complete(&rdev->dma_done);

	return IRQ_HANDLED;
}

static int rk2_dma_run_wait(struct rk2_crypto_dev *rdev, u32 dma_ctl)
{
	unsigned long left;

	reinit_completion(&rdev->dma_done);
	rdev->irq_status = 0;

	dma_wmb();
	writel(RK2_DMA_INT_ALL, rdev->base + RK2_DMA_INT_EN);
	writel(RK2_WBIT(dma_ctl), rdev->base + RK2_DMA_CTL);

	left = wait_for_completion_timeout(&rdev->dma_done,
					   msecs_to_jiffies(RK2_DMA_TIMEOUT_MS));
	if (!left) {
		dev_err(rdev->dev, "DMA timeout (st=0x%x int=0x%x)\n",
			readl(rdev->base + RK2_DMA_ST),
			readl(rdev->base + RK2_DMA_INT_ST));
		return -ETIMEDOUT;
	}

	if (rdev->irq_status & RK2_DMA_INT_ERR_MASK) {
		dev_err(rdev->dev, "DMA error status=0x%x\n", rdev->irq_status);
		return -EIO;
	}

	return 0;
}

/* ---------------- Hardware TRNG (/dev/hwrng) ---------------- */

static int rk2_trng_read(struct hwrng *rng, void *buf, size_t max, bool wait)
{
	struct rk2_crypto_dev *rdev = container_of(rng, struct rk2_crypto_dev, rng);
	size_t to_read = min_t(size_t, max, RK2_TRNG_MAX_BYTES);
	u32 val;
	int ret;

	if (!wait && !mutex_trylock(&rdev->hw_lock))
		return 0;
	if (wait)
		mutex_lock(&rdev->hw_lock);

	ret = pm_runtime_resume_and_get(rdev->dev);
	if (ret < 0)
		goto out_unlock;

	writel(RK2_TRNG_SAMPLE_VAL, rdev->base + RK2_TRNG_SAMPLE_CNT);
	val = RK2_WMASK_ALL | RK2_TRNG_CTL_LEN_256 |
	      RK2_TRNG_CTL_ENABLE | RK2_TRNG_CTL_START;
	writel(val, rdev->base + RK2_TRNG_CTL);

	ret = readl_poll_timeout_atomic(rdev->base + RK2_TRNG_CTL, val,
					!(val & RK2_TRNG_CTL_START), 50, 10000);
	if (ret == 0) {
		memcpy_fromio(buf, rdev->base + RK2_TRNG_DOUT_0, to_read);
		ret = to_read;
	}

	writel(RK2_WMASK_ALL, rdev->base + RK2_TRNG_CTL);

	pm_runtime_mark_last_busy(rdev->dev);
	pm_runtime_put_autosuspend(rdev->dev);
out_unlock:
	mutex_unlock(&rdev->hw_lock);
	return ret;
}

/* ---------------- Block Ciphers (skcipher) ---------------- */

static struct rk2_cipher_alg *rk2_get_cipher_alg(struct crypto_skcipher *tfm)
{
	struct skcipher_alg *alg = crypto_skcipher_alg(tfm);
	struct skcipher_engine_alg *ealg =
		container_of(alg, struct skcipher_engine_alg, base);

	return container_of(ealg, struct rk2_cipher_alg, alg);
}

static int rk2_cipher_init_tfm(struct crypto_skcipher *tfm)
{
	struct rk2_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	const char *name = crypto_tfm_alg_name(crypto_skcipher_tfm(tfm));

	ctx->dev = g_rk2_dev;
	ctx->fallback = crypto_alloc_sync_skcipher(name, 0,
						   CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(ctx->fallback))
		return PTR_ERR(ctx->fallback);

	crypto_skcipher_set_reqsize(tfm, sizeof(struct rk2_cipher_rctx));
	return 0;
}

static void rk2_cipher_exit_tfm(struct crypto_skcipher *tfm)
{
	struct rk2_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);

	crypto_free_sync_skcipher(ctx->fallback);
}

static int rk2_aes_setkey(struct crypto_skcipher *tfm, const u8 *key,
			  unsigned int keylen)
{
	struct rk2_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);

	if (keylen != AES_KEYSIZE_128 && keylen != AES_KEYSIZE_192 &&
	    keylen != AES_KEYSIZE_256)
		return -EINVAL;

	memcpy(ctx->key, key, keylen);
	ctx->keylen = keylen;
	return crypto_sync_skcipher_setkey(ctx->fallback, key, keylen);
}

static int rk2_aes_xts_setkey(struct crypto_skcipher *tfm, const u8 *key,
			      unsigned int keylen)
{
	struct rk2_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	int ret;

	ret = xts_verify_key(tfm, key, keylen);
	if (ret)
		return ret;

	if (keylen != AES_KEYSIZE_128 * 2 && keylen != AES_KEYSIZE_192 * 2 &&
	    keylen != AES_KEYSIZE_256 * 2)
		return -EINVAL;

	memcpy(ctx->key, key, keylen);
	ctx->keylen = keylen;
	return crypto_sync_skcipher_setkey(ctx->fallback, key, keylen);
}

static int rk2_des_setkey(struct crypto_skcipher *tfm, const u8 *key,
			  unsigned int keylen)
{
	struct rk2_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	int ret;

	ret = verify_skcipher_des_key(tfm, key);
	if (ret)
		return ret;

	memcpy(ctx->key, key, keylen);
	ctx->keylen = keylen;
	return crypto_sync_skcipher_setkey(ctx->fallback, key, keylen);
}

static int rk2_des3_setkey(struct crypto_skcipher *tfm, const u8 *key,
			   unsigned int keylen)
{
	struct rk2_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	int ret;

	ret = verify_skcipher_des3_key(tfm, key);
	if (ret)
		return ret;

	memcpy(ctx->key, key, keylen);
	ctx->keylen = keylen;
	return crypto_sync_skcipher_setkey(ctx->fallback, key, keylen);
}

static int rk2_cipher_fallback(struct skcipher_request *req, bool decrypt)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct rk2_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	SYNC_SKCIPHER_REQUEST_ON_STACK(subreq, ctx->fallback);
	int ret;

	skcipher_request_set_sync_tfm(subreq, ctx->fallback);
	skcipher_request_set_callback(subreq, req->base.flags, NULL, NULL);
	skcipher_request_set_crypt(subreq, req->src, req->dst,
				   req->cryptlen, req->iv);
	ret = decrypt ? crypto_skcipher_decrypt(subreq) :
			crypto_skcipher_encrypt(subreq);
	skcipher_request_zero(subreq);
	return ret;
}

static int rk2_cipher_do_one(struct crypto_engine *engine, void *areq)
{
	struct skcipher_request *req = skcipher_request_cast(areq);
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct rk2_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	struct rk2_cipher_rctx *rctx = skcipher_request_ctx(req);
	struct rk2_cipher_alg *calg = rk2_get_cipher_alg(tfm);
	struct rk2_crypto_dev *rdev = ctx->dev;
	unsigned int ivsize = crypto_skcipher_ivsize(tfm);
	unsigned int bsize = crypto_skcipher_chunksize(tfm);
	unsigned int rem = req->cryptlen;
	unsigned int off = 0;
	u32 bc_ctl;
	u8 next_iv[AES_BLOCK_SIZE];
	int ret;

	/* XTS-192 (unsupported in HW), CTS tails, and >64K sectors use sync fallback */
	if (calg->bc_mode == RK2_BC_XTS &&
	    (ctx->keylen == AES_KEYSIZE_192 * 2 || rem < AES_BLOCK_SIZE ||
	     (rem % AES_BLOCK_SIZE) || rem > RK2_DMA_BUF_SIZE)) {
		ret = rk2_cipher_fallback(req, rctx->decrypt);
		crypto_finalize_skcipher_request(engine, req, ret);
		return 0;
	}

	bc_ctl = calg->bc_algo | calg->bc_mode | RK2_BC_ENABLE;
	if (rctx->decrypt)
		bc_ctl |= RK2_BC_DECRYPT;

	if (calg->bc_algo == RK2_BC_AES) {
		unsigned int klen = (calg->bc_mode == RK2_BC_XTS) ?
				    ctx->keylen / 2 : ctx->keylen;

		if (klen == AES_KEYSIZE_128)
			bc_ctl |= RK2_BC_KEY_128;
		else if (klen == AES_KEYSIZE_192)
			bc_ctl |= RK2_BC_KEY_192;
		else
			bc_ctl |= RK2_BC_KEY_256;
	}

	mutex_lock(&rdev->hw_lock);
	ret = pm_runtime_resume_and_get(rdev->dev);
	if (ret < 0)
		goto out_unlock;

	while (rem > 0) {
		unsigned int chunk = min_t(unsigned int, rem, RK2_DMA_BUF_SIZE);
		unsigned int dma_len;

		if (calg->bc_mode == RK2_BC_CTR) {
			dma_len = round_up(chunk, AES_BLOCK_SIZE);
			if (dma_len > RK2_DMA_BUF_SIZE) {
				chunk = RK2_DMA_BUF_SIZE;
				dma_len = chunk;
			}
		} else {
			chunk = round_down(chunk, bsize);
			dma_len = chunk;
		}

		scatterwalk_map_and_copy(rdev->src_buf, req->src, off, chunk, 0);
		if (dma_len > chunk)
			memset((u8 *)rdev->src_buf + chunk, 0, dma_len - chunk);

		if (calg->bc_mode == RK2_BC_CBC && rctx->decrypt)
			memcpy(next_iv, (u8 *)rdev->src_buf + chunk - ivsize, ivsize);

		ret = rk2_sw_reset(rdev, RK2_SW_CC_RESET);
		if (ret)
			break;

		writel(RK2_WMASK_ALL, rdev->base + RK2_BC_CTL);

		if (calg->bc_mode == RK2_BC_XTS) {
			unsigned int half = ctx->keylen / 2;

			rk2_write_be_regs(rdev, RK2_CH0_KEY_0, ctx->key, half);
			rk2_write_be_regs(rdev, RK2_CH4_KEY_0, ctx->key + half, half);
		} else {
			rk2_write_be_regs(rdev, RK2_CH0_KEY_0, ctx->key, ctx->keylen);
		}

		if (ivsize) {
			rk2_write_be_regs(rdev, RK2_CH0_IV_0, req->iv, ivsize);
			writel(ivsize, rdev->base + RK2_CH0_IV_LEN_0);
		}

		writel(RK2_FIFO_BYTESWAP, rdev->base + RK2_FIFO_CTL);
		writel(RK2_WMASK_ALL | bc_ctl, rdev->base + RK2_BC_CTL);

		rdev->lli->src_addr = cpu_to_le32((u32)rdev->src_dma);
		rdev->lli->src_len = cpu_to_le32(dma_len);
		rdev->lli->dst_addr = cpu_to_le32((u32)rdev->dst_dma);
		rdev->lli->dst_len = cpu_to_le32(dma_len);
		rdev->lli->user_define = cpu_to_le32(RK2_LLI_USER_CIPHER_START |
						     RK2_LLI_USER_STRING_START |
						     RK2_LLI_USER_STRING_LAST);
		rdev->lli->reserved = 0;
		rdev->lli->dma_ctrl = cpu_to_le32(RK2_LLI_DMA_DST_DONE |
						  RK2_LLI_DMA_LAST);
		rdev->lli->next_addr = 0;

		writel((u32)rdev->lli_dma, rdev->base + RK2_DMA_LLI_ADDR);
		ret = rk2_dma_run_wait(rdev, RK2_DMA_START);
		writel(RK2_WMASK_ALL, rdev->base + RK2_BC_CTL);
		writel(0, rdev->base + RK2_DMA_INT_EN);
		if (ret)
			break;

		scatterwalk_map_and_copy(rdev->dst_buf, req->dst, off, chunk, 1);

		if (calg->bc_mode == RK2_BC_CBC) {
			if (rctx->decrypt)
				memcpy(req->iv, next_iv, ivsize);
			else
				memcpy(req->iv, (u8 *)rdev->dst_buf + chunk - ivsize, ivsize);
		} else if (calg->bc_mode == RK2_BC_CTR) {
			unsigned int nblocks = DIV_ROUND_UP(chunk, AES_BLOCK_SIZE);

			while (nblocks--)
				crypto_inc(req->iv, AES_BLOCK_SIZE);
		}

		off += chunk;
		rem -= chunk;
	}

	pm_runtime_mark_last_busy(rdev->dev);
	pm_runtime_put_autosuspend(rdev->dev);
out_unlock:
	mutex_unlock(&rdev->hw_lock);
	crypto_finalize_skcipher_request(engine, req, ret);
	return 0;
}

static int rk2_cipher_enqueue(struct skcipher_request *req, bool decrypt)
{
	struct crypto_skcipher *tfm = crypto_skcipher_reqtfm(req);
	struct rk2_cipher_ctx *ctx = crypto_skcipher_ctx(tfm);
	struct rk2_cipher_rctx *rctx = skcipher_request_ctx(req);
	struct rk2_cipher_alg *calg = rk2_get_cipher_alg(tfm);
	unsigned int bsize = crypto_skcipher_chunksize(tfm);

	if (calg->bc_mode == RK2_BC_XTS) {
		if (req->cryptlen < AES_BLOCK_SIZE)
			return -EINVAL;
	} else if (req->cryptlen == 0) {
		return 0;
	} else if (calg->bc_mode != RK2_BC_CTR && (req->cryptlen % bsize)) {
		return -EINVAL;
	}

	rctx->decrypt = decrypt;
	return crypto_transfer_skcipher_request_to_engine(ctx->dev->engine, req);
}

static int rk2_cipher_encrypt(struct skcipher_request *req)
{
	return rk2_cipher_enqueue(req, false);
}

static int rk2_cipher_decrypt(struct skcipher_request *req)
{
	return rk2_cipher_enqueue(req, true);
}

#define RK2_CIPHER_ALG(_name, _drv, _bsize, _mink, _maxk, _iv, _chunk, \
		       _setkey, _algo, _mode) \
{ \
	.alg = { \
		.base = { \
			.base = { \
				.cra_name = _name, \
				.cra_driver_name = _drv, \
				.cra_priority = 250, \
				.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK, \
				.cra_blocksize = _bsize, \
				.cra_ctxsize = sizeof(struct rk2_cipher_ctx), \
				.cra_module = THIS_MODULE, \
			}, \
			.min_keysize = _mink, \
			.max_keysize = _maxk, \
			.ivsize = _iv, \
			.chunksize = _chunk, \
			.setkey = _setkey, \
			.encrypt = rk2_cipher_encrypt, \
			.decrypt = rk2_cipher_decrypt, \
			.init = rk2_cipher_init_tfm, \
			.exit = rk2_cipher_exit_tfm, \
		}, \
		.op = { \
			.do_one_request = rk2_cipher_do_one, \
		}, \
	}, \
	.bc_algo = _algo, \
	.bc_mode = _mode, \
}

static struct rk2_cipher_alg rk2_cipher_algs[] = {
	RK2_CIPHER_ALG("ecb(aes)", "ecb-aes-px30", AES_BLOCK_SIZE,
		       AES_MIN_KEY_SIZE, AES_MAX_KEY_SIZE, 0, AES_BLOCK_SIZE,
		       rk2_aes_setkey, RK2_BC_AES, RK2_BC_ECB),
	RK2_CIPHER_ALG("cbc(aes)", "cbc-aes-px30", AES_BLOCK_SIZE,
		       AES_MIN_KEY_SIZE, AES_MAX_KEY_SIZE, AES_BLOCK_SIZE,
		       AES_BLOCK_SIZE, rk2_aes_setkey, RK2_BC_AES, RK2_BC_CBC),
	RK2_CIPHER_ALG("ctr(aes)", "ctr-aes-px30", 1,
		       AES_MIN_KEY_SIZE, AES_MAX_KEY_SIZE, AES_BLOCK_SIZE,
		       AES_BLOCK_SIZE, rk2_aes_setkey, RK2_BC_AES, RK2_BC_CTR),
	RK2_CIPHER_ALG("xts(aes)", "xts-aes-px30", AES_BLOCK_SIZE,
		       AES_MIN_KEY_SIZE * 2, AES_MAX_KEY_SIZE * 2,
		       AES_BLOCK_SIZE, AES_BLOCK_SIZE,
		       rk2_aes_xts_setkey, RK2_BC_AES, RK2_BC_XTS),
	RK2_CIPHER_ALG("ecb(des)", "ecb-des-px30", DES_BLOCK_SIZE,
		       DES_KEY_SIZE, DES_KEY_SIZE, 0, DES_BLOCK_SIZE,
		       rk2_des_setkey, RK2_BC_DES, RK2_BC_ECB),
	RK2_CIPHER_ALG("cbc(des)", "cbc-des-px30", DES_BLOCK_SIZE,
		       DES_KEY_SIZE, DES_KEY_SIZE, DES_BLOCK_SIZE,
		       DES_BLOCK_SIZE, rk2_des_setkey, RK2_BC_DES, RK2_BC_CBC),
	RK2_CIPHER_ALG("ecb(des3_ede)", "ecb-des3_ede-px30", DES3_EDE_BLOCK_SIZE,
		       DES3_EDE_KEY_SIZE, DES3_EDE_KEY_SIZE, 0,
		       DES3_EDE_BLOCK_SIZE, rk2_des3_setkey, RK2_BC_TDES, RK2_BC_ECB),
	RK2_CIPHER_ALG("cbc(des3_ede)", "cbc-des3_ede-px30", DES3_EDE_BLOCK_SIZE,
		       DES3_EDE_KEY_SIZE, DES3_EDE_KEY_SIZE, DES3_EDE_BLOCK_SIZE,
		       DES3_EDE_BLOCK_SIZE, rk2_des3_setkey, RK2_BC_TDES, RK2_BC_CBC),
};

/* ---------------- Hashes (ahash) ---------------- */

static struct rk2_hash_alg *rk2_get_hash_alg(struct crypto_ahash *tfm)
{
	struct ahash_alg *alg = crypto_ahash_alg(tfm);
	struct ahash_engine_alg *ealg =
		container_of(alg, struct ahash_engine_alg, base);

	return container_of(ealg, struct rk2_hash_alg, alg);
}

static int rk2_hash_init_tfm(struct crypto_ahash *tfm)
{
	struct rk2_hash_ctx *ctx = crypto_ahash_ctx(tfm);
	struct rk2_hash_alg *halg = rk2_get_hash_alg(tfm);

	ctx->dev = g_rk2_dev;
	ctx->fallback = crypto_alloc_shash(halg->fallback_name, 0,
					   CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(ctx->fallback))
		return PTR_ERR(ctx->fallback);

	if (halg->is_hmac) {
		ctx->key_hash = crypto_alloc_shash(halg->base_hash_name, 0, 0);
		if (IS_ERR(ctx->key_hash)) {
			int err = PTR_ERR(ctx->key_hash);

			ctx->key_hash = NULL;
			crypto_free_shash(ctx->fallback);
			return err;
		}
	}

	crypto_ahash_set_statesize(tfm, crypto_shash_statesize(ctx->fallback));
	crypto_ahash_set_reqsize(tfm, sizeof(struct rk2_hash_rctx) +
				 crypto_shash_descsize(ctx->fallback));
	return 0;
}

static void rk2_hash_exit_tfm(struct crypto_ahash *tfm)
{
	struct rk2_hash_ctx *ctx = crypto_ahash_ctx(tfm);

	if (ctx->key_hash)
		crypto_free_shash(ctx->key_hash);
	crypto_free_shash(ctx->fallback);
}

static int rk2_hmac_setkey(struct crypto_ahash *tfm, const u8 *key,
			   unsigned int keylen)
{
	struct rk2_hash_ctx *ctx = crypto_ahash_ctx(tfm);
	unsigned int blocksize = crypto_ahash_blocksize(tfm);
	int ret;

	ret = crypto_shash_setkey(ctx->fallback, key, keylen);
	if (ret)
		return ret;

	memset(ctx->key, 0, sizeof(ctx->key));
	if (keylen > blocksize) {
		ret = crypto_shash_tfm_digest(ctx->key_hash, key, keylen,
					      ctx->key);
		if (ret)
			return ret;
	} else if (keylen > 0) {
		memcpy(ctx->key, key, keylen);
	}
	ctx->keylen = blocksize;
	return 0;
}

static int rk2_hash_init(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct rk2_hash_ctx *ctx = crypto_ahash_ctx(tfm);
	struct rk2_hash_rctx *rctx = ahash_request_ctx(req);

	rctx->hw_oneshot = true;
	rctx->fallback_desc.tfm = ctx->fallback;
	return crypto_shash_init(&rctx->fallback_desc);
}

static int rk2_hash_update(struct ahash_request *req)
{
	struct rk2_hash_rctx *rctx = ahash_request_ctx(req);
	struct scatter_walk walk;
	unsigned int rem = req->nbytes;
	int ret = 0;

	if (!rem)
		return 0;

	rctx->hw_oneshot = false;
	scatterwalk_start(&walk, req->src);
	while (rem) {
		unsigned int n = scatterwalk_next(&walk, rem);

		ret = crypto_shash_update(&rctx->fallback_desc, walk.addr, n);
		scatterwalk_done_src(&walk, n);
		if (ret)
			break;
		rem -= n;
	}
	return ret;
}

static int rk2_hash_final(struct ahash_request *req)
{
	struct rk2_hash_rctx *rctx = ahash_request_ctx(req);

	return crypto_shash_final(&rctx->fallback_desc, req->result);
}

static int rk2_hash_export(struct ahash_request *req, void *out)
{
	struct rk2_hash_rctx *rctx = ahash_request_ctx(req);

	rctx->hw_oneshot = false;
	return crypto_shash_export(&rctx->fallback_desc, out);
}

static int rk2_hash_import(struct ahash_request *req, const void *in)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct rk2_hash_ctx *ctx = crypto_ahash_ctx(tfm);
	struct rk2_hash_rctx *rctx = ahash_request_ctx(req);

	rctx->hw_oneshot = false;
	rctx->fallback_desc.tfm = ctx->fallback;
	return crypto_shash_import(&rctx->fallback_desc, in);
}

static int rk2_hash_do_one(struct crypto_engine *engine, void *areq)
{
	struct ahash_request *req = ahash_request_cast(areq);
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct rk2_hash_ctx *ctx = crypto_ahash_ctx(tfm);
	struct rk2_hash_alg *halg = rk2_get_hash_alg(tfm);
	struct rk2_crypto_dev *rdev = ctx->dev;
	unsigned int digestsize = crypto_ahash_digestsize(tfm);
	unsigned int rem = req->nbytes;
	unsigned int off = 0;
	bool first = true;
	u32 val;
	int i, ret;

	mutex_lock(&rdev->hw_lock);
	ret = pm_runtime_resume_and_get(rdev->dev);
	if (ret < 0)
		goto out_unlock;

	ret = rk2_sw_reset(rdev, RK2_SW_CC_RESET);
	if (ret)
		goto out_pm;

	for (i = 0; i < 16; i++)
		writel_relaxed(0, rdev->base + RK2_HASH_DOUT_0 + i * 4);

	if (halg->is_hmac) {
		rk2_write_be_regs(rdev, RK2_CH0_KEY_0, ctx->key, ctx->keylen);
		writel(RK2_WMASK_ALL | halg->hash_mode |
		       RK2_HASH_HMAC_ENABLE | RK2_HASH_HW_PAD,
		       rdev->base + RK2_HASH_CTL);
	} else {
		writel(RK2_WMASK_ALL | halg->hash_mode | RK2_HASH_HW_PAD,
		       rdev->base + RK2_HASH_CTL);
	}
	writel(RK2_FIFO_BYTESWAP, rdev->base + RK2_FIFO_CTL);

	while (rem > 0) {
		unsigned int chunk = min_t(unsigned int, rem, RK2_DMA_BUF_SIZE);
		bool last = (chunk == rem);
		u32 user = 0;
		u32 dctrl = RK2_LLI_DMA_SRC_DONE;
		u32 dma_ctl;

		scatterwalk_map_and_copy(rdev->src_buf, req->src, off, chunk, 0);

		if (first) {
			user |= RK2_LLI_USER_CIPHER_START | RK2_LLI_USER_STRING_START;
			dma_ctl = RK2_DMA_START;
		} else {
			dma_ctl = RK2_DMA_RESTART;
		}
		if (last) {
			user |= RK2_LLI_USER_STRING_LAST;
			dctrl |= RK2_LLI_DMA_LAST;
		} else {
			dctrl |= RK2_LLI_DMA_PAUSE;
		}

		rdev->lli->src_addr = cpu_to_le32((u32)rdev->src_dma);
		rdev->lli->src_len = cpu_to_le32(chunk);
		rdev->lli->dst_addr = 0;
		rdev->lli->dst_len = 0;
		rdev->lli->user_define = cpu_to_le32(user);
		rdev->lli->reserved = 0;
		rdev->lli->dma_ctrl = cpu_to_le32(dctrl);
		rdev->lli->next_addr = cpu_to_le32((u32)rdev->lli_dma);

		if (first) {
			writel((u32)rdev->lli_dma, rdev->base + RK2_DMA_LLI_ADDR);
			writel(RK2_WBIT(RK2_HASH_ENABLE), rdev->base + RK2_HASH_CTL);
			first = false;
		}

		ret = rk2_dma_run_wait(rdev, dma_ctl);
		if (ret)
			goto out_clean;

		off += chunk;
		rem -= chunk;
	}

	ret = readl_poll_timeout_atomic(rdev->base + RK2_HASH_VALID, val,
					val & RK2_HASH_IS_VALID, 10, 50000);
	if (!ret) {
		rk2_read_be_regs(rdev, RK2_HASH_DOUT_0, req->result, digestsize);
		writel(RK2_HASH_IS_VALID, rdev->base + RK2_HASH_VALID);
	}

out_clean:
	writel(0, rdev->base + RK2_DMA_INT_EN);
	writel(RK2_WMASK_ALL, rdev->base + RK2_HASH_CTL);
out_pm:
	pm_runtime_mark_last_busy(rdev->dev);
	pm_runtime_put_autosuspend(rdev->dev);
out_unlock:
	mutex_unlock(&rdev->hw_lock);
	crypto_finalize_hash_request(engine, req, ret);
	return 0;
}

static int rk2_hash_digest(struct ahash_request *req)
{
	struct crypto_ahash *tfm = crypto_ahash_reqtfm(req);
	struct rk2_hash_ctx *ctx = crypto_ahash_ctx(tfm);
	struct rk2_hash_rctx *rctx = ahash_request_ctx(req);

	/* Hardware DMA rejects zero-length inputs */
	if (req->nbytes == 0) {
		rctx->fallback_desc.tfm = ctx->fallback;
		return crypto_shash_digest(&rctx->fallback_desc, NULL, 0,
					   req->result);
	}

	return crypto_transfer_hash_request_to_engine(ctx->dev->engine, req);
}

static int rk2_hash_finup(struct ahash_request *req)
{
	struct rk2_hash_rctx *rctx = ahash_request_ctx(req);
	int ret;

	if (rctx->hw_oneshot && req->nbytes > 0)
		return rk2_hash_digest(req);

	ret = rk2_hash_update(req);
	if (ret)
		return ret;
	return rk2_hash_final(req);
}

#define RK2_HASH_ALG(_name, _drv, _dsize, _bsize, _ssize, _mode) \
{ \
	.alg = { \
		.base = { \
			.init = rk2_hash_init, \
			.update = rk2_hash_update, \
			.final = rk2_hash_final, \
			.finup = rk2_hash_finup, \
			.digest = rk2_hash_digest, \
			.export = rk2_hash_export, \
			.import = rk2_hash_import, \
			.init_tfm = rk2_hash_init_tfm, \
			.exit_tfm = rk2_hash_exit_tfm, \
			.halg = { \
				.digestsize = _dsize, \
				.statesize = _ssize, \
				.base = { \
					.cra_name = _name, \
					.cra_driver_name = _drv, \
					.cra_priority = 250, \
					.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK, \
					.cra_blocksize = _bsize, \
					.cra_ctxsize = sizeof(struct rk2_hash_ctx), \
					.cra_module = THIS_MODULE, \
				}, \
			}, \
		}, \
		.op = { \
			.do_one_request = rk2_hash_do_one, \
		}, \
	}, \
	.hash_mode = _mode, \
	.is_hmac = false, \
	.fallback_name = _name, \
}

#define RK2_HMAC_ALG(_name, _base, _drv, _dsize, _bsize, _ssize, _mode) \
{ \
	.alg = { \
		.base = { \
			.init = rk2_hash_init, \
			.update = rk2_hash_update, \
			.final = rk2_hash_final, \
			.finup = rk2_hash_finup, \
			.digest = rk2_hash_digest, \
			.export = rk2_hash_export, \
			.import = rk2_hash_import, \
			.setkey = rk2_hmac_setkey, \
			.init_tfm = rk2_hash_init_tfm, \
			.exit_tfm = rk2_hash_exit_tfm, \
			.halg = { \
				.digestsize = _dsize, \
				.statesize = _ssize, \
				.base = { \
					.cra_name = _name, \
					.cra_driver_name = _drv, \
					.cra_priority = 250, \
					.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK, \
					.cra_blocksize = _bsize, \
					.cra_ctxsize = sizeof(struct rk2_hash_ctx), \
					.cra_module = THIS_MODULE, \
				}, \
			}, \
		}, \
		.op = { \
			.do_one_request = rk2_hash_do_one, \
		}, \
	}, \
	.hash_mode = _mode, \
	.is_hmac = true, \
	.fallback_name = _name, \
	.base_hash_name = _base, \
}

static struct rk2_hash_alg rk2_hash_algs[] = {
	RK2_HASH_ALG("md5", "md5-px30", MD5_DIGEST_SIZE, MD5_HMAC_BLOCK_SIZE,
		     sizeof(struct md5_state), RK2_HASH_MD5),
	RK2_HASH_ALG("sha1", "sha1-px30", SHA1_DIGEST_SIZE, SHA1_BLOCK_SIZE,
		     sizeof(struct sha1_state), RK2_HASH_SHA1),
	RK2_HASH_ALG("sha224", "sha224-px30", SHA224_DIGEST_SIZE,
		     SHA224_BLOCK_SIZE, sizeof(struct sha256_state), RK2_HASH_SHA224),
	RK2_HASH_ALG("sha256", "sha256-px30", SHA256_DIGEST_SIZE,
		     SHA256_BLOCK_SIZE, sizeof(struct sha256_state), RK2_HASH_SHA256),
	RK2_HASH_ALG("sha384", "sha384-px30", SHA384_DIGEST_SIZE,
		     SHA384_BLOCK_SIZE, sizeof(struct sha512_state), RK2_HASH_SHA384),
	RK2_HASH_ALG("sha512", "sha512-px30", SHA512_DIGEST_SIZE,
		     SHA512_BLOCK_SIZE, sizeof(struct sha512_state), RK2_HASH_SHA512),
	RK2_HMAC_ALG("hmac(md5)", "md5", "hmac-md5-px30", MD5_DIGEST_SIZE,
		     MD5_HMAC_BLOCK_SIZE, sizeof(struct md5_state), RK2_HASH_MD5),
	RK2_HMAC_ALG("hmac(sha1)", "sha1", "hmac-sha1-px30", SHA1_DIGEST_SIZE,
		     SHA1_BLOCK_SIZE, sizeof(struct sha1_state), RK2_HASH_SHA1),
	RK2_HMAC_ALG("hmac(sha256)", "sha256", "hmac-sha256-px30", SHA256_DIGEST_SIZE,
		     SHA256_BLOCK_SIZE, sizeof(struct sha256_state), RK2_HASH_SHA256),
	RK2_HMAC_ALG("hmac(sha512)", "sha512", "hmac-sha512-px30", SHA512_DIGEST_SIZE,
		     SHA512_BLOCK_SIZE, sizeof(struct sha512_state), RK2_HASH_SHA512),
};

/* ---------------- CMAC-AES (ahash) ---------------- */

struct rk2_cmac_ctx {
	struct rk2_crypto_dev *dev;
	struct crypto_shash *fallback;
	u8 key[AES_MAX_KEY_SIZE];
	unsigned int keylen;
};

struct rk2_cmac_rctx {
	bool hw_oneshot;
	struct shash_desc fallback_desc;
};

static int rk2_cmac_init_tfm(struct crypto_ahash *tfm)
{
	struct rk2_cmac_ctx *ctx = crypto_ahash_ctx(tfm);

	ctx->dev = g_rk2_dev;
	ctx->fallback = crypto_alloc_shash("cmac(aes)", 0,
					   CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(ctx->fallback))
		return PTR_ERR(ctx->fallback);

	crypto_ahash_set_statesize(tfm, crypto_shash_statesize(ctx->fallback));
	crypto_ahash_set_reqsize(tfm, sizeof(struct rk2_cmac_rctx) +
				 crypto_shash_descsize(ctx->fallback));
	return 0;
}

static void rk2_cmac_exit_tfm(struct crypto_ahash *tfm)
{
	struct rk2_cmac_ctx *ctx = crypto_ahash_ctx(tfm);

	crypto_free_shash(ctx->fallback);
}

static int rk2_cmac_setkey(struct crypto_ahash *tfm, const u8 *key,
			   unsigned int keylen)
{
	struct rk2_cmac_ctx *ctx = crypto_ahash_ctx(tfm);

	if (keylen != AES_KEYSIZE_128 && keylen != AES_KEYSIZE_192 &&
	    keylen != AES_KEYSIZE_256)
		return -EINVAL;

	memcpy(ctx->key, key, keylen);
	ctx->keylen = keylen;
	return crypto_shash_setkey(ctx->fallback, key, keylen);
}

static int rk2_cmac_init(struct ahash_request *req)
{
	struct rk2_cmac_ctx *ctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct rk2_cmac_rctx *rctx = ahash_request_ctx(req);

	rctx->hw_oneshot = true;
	rctx->fallback_desc.tfm = ctx->fallback;
	return crypto_shash_init(&rctx->fallback_desc);
}

static int rk2_cmac_update(struct ahash_request *req)
{
	struct rk2_cmac_rctx *rctx = ahash_request_ctx(req);
	struct scatter_walk walk;
	unsigned int rem = req->nbytes;
	int ret = 0;

	if (!rem)
		return 0;

	rctx->hw_oneshot = false;
	scatterwalk_start(&walk, req->src);
	while (rem) {
		unsigned int n = scatterwalk_next(&walk, rem);

		ret = crypto_shash_update(&rctx->fallback_desc, walk.addr, n);
		scatterwalk_done_src(&walk, n);
		if (ret)
			break;
		rem -= n;
	}
	return ret;
}

static int rk2_cmac_final(struct ahash_request *req)
{
	struct rk2_cmac_rctx *rctx = ahash_request_ctx(req);

	return crypto_shash_final(&rctx->fallback_desc, req->result);
}

static int rk2_cmac_export(struct ahash_request *req, void *out)
{
	struct rk2_cmac_rctx *rctx = ahash_request_ctx(req);

	rctx->hw_oneshot = false;
	return crypto_shash_export(&rctx->fallback_desc, out);
}

static int rk2_cmac_import(struct ahash_request *req, const void *in)
{
	struct rk2_cmac_ctx *ctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct rk2_cmac_rctx *rctx = ahash_request_ctx(req);

	rctx->hw_oneshot = false;
	rctx->fallback_desc.tfm = ctx->fallback;
	return crypto_shash_import(&rctx->fallback_desc, in);
}

static int rk2_cmac_do_one(struct crypto_engine *engine, void *areq)
{
	struct ahash_request *req = ahash_request_cast(areq);
	struct rk2_cmac_ctx *ctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct rk2_crypto_dev *rdev = ctx->dev;
	unsigned int rem = req->nbytes;
	unsigned int off = 0;
	bool first = true;
	u32 bc_ctl, val;
	int ret;

	bc_ctl = RK2_BC_AES | RK2_BC_CMAC | RK2_BC_ENABLE;
	if (ctx->keylen == AES_KEYSIZE_128)
		bc_ctl |= RK2_BC_KEY_128;
	else if (ctx->keylen == AES_KEYSIZE_192)
		bc_ctl |= RK2_BC_KEY_192;
	else
		bc_ctl |= RK2_BC_KEY_256;

	mutex_lock(&rdev->hw_lock);
	ret = pm_runtime_resume_and_get(rdev->dev);
	if (ret < 0)
		goto out_unlock;

	ret = rk2_sw_reset(rdev, RK2_SW_CC_RESET);
	if (ret)
		goto out_pm;

	writel(RK2_WMASK_ALL, rdev->base + RK2_BC_CTL);
	writel(RK2_TAG_IS_VALID, rdev->base + RK2_TAG_VALID);
	rk2_write_be_regs(rdev, RK2_CH0_KEY_0, ctx->key, ctx->keylen);
	writel(RK2_FIFO_BYTESWAP, rdev->base + RK2_FIFO_CTL);
	writel(RK2_WMASK_ALL | bc_ctl, rdev->base + RK2_BC_CTL);

	while (rem > 0) {
		unsigned int chunk = min_t(unsigned int, rem, RK2_DMA_BUF_SIZE);
		bool last = (chunk == rem);
		u32 user = 0;
		u32 dctrl = RK2_LLI_DMA_SRC_DONE;
		u32 dma_ctl;

		scatterwalk_map_and_copy(rdev->src_buf, req->src, off, chunk, 0);

		if (first) {
			user |= RK2_LLI_USER_CIPHER_START | RK2_LLI_USER_STRING_START;
			dma_ctl = RK2_DMA_START;
			first = false;
		} else {
			dma_ctl = RK2_DMA_RESTART;
		}
		if (last) {
			user |= RK2_LLI_USER_STRING_LAST;
			dctrl |= RK2_LLI_DMA_LAST;
		} else {
			dctrl |= RK2_LLI_DMA_PAUSE;
		}

		rdev->lli->src_addr = cpu_to_le32((u32)rdev->src_dma);
		rdev->lli->src_len = cpu_to_le32(chunk);
		rdev->lli->dst_addr = 0;
		rdev->lli->dst_len = 0;
		rdev->lli->user_define = cpu_to_le32(user);
		rdev->lli->reserved = 0;
		rdev->lli->dma_ctrl = cpu_to_le32(dctrl);
		rdev->lli->next_addr = cpu_to_le32((u32)rdev->lli_dma);

		writel((u32)rdev->lli_dma, rdev->base + RK2_DMA_LLI_ADDR);
		ret = rk2_dma_run_wait(rdev, dma_ctl);
		if (ret)
			goto out_clean;

		off += chunk;
		rem -= chunk;
	}

	ret = readl_poll_timeout_atomic(rdev->base + RK2_TAG_VALID, val,
					val & RK2_TAG_IS_VALID, 10, 50000);
	if (!ret) {
		rk2_read_be_regs(rdev, RK2_CH0_TAG_0, req->result, AES_BLOCK_SIZE);
		writel(RK2_TAG_IS_VALID, rdev->base + RK2_TAG_VALID);
	}

out_clean:
	writel(0, rdev->base + RK2_DMA_INT_EN);
	writel(RK2_WMASK_ALL, rdev->base + RK2_BC_CTL);
out_pm:
	pm_runtime_mark_last_busy(rdev->dev);
	pm_runtime_put_autosuspend(rdev->dev);
out_unlock:
	mutex_unlock(&rdev->hw_lock);
	crypto_finalize_hash_request(engine, req, ret);
	return 0;
}

static int rk2_cmac_digest(struct ahash_request *req)
{
	struct rk2_cmac_ctx *ctx = crypto_ahash_ctx(crypto_ahash_reqtfm(req));
	struct rk2_cmac_rctx *rctx = ahash_request_ctx(req);

	if (req->nbytes == 0) {
		rctx->fallback_desc.tfm = ctx->fallback;
		return crypto_shash_digest(&rctx->fallback_desc, NULL, 0,
					   req->result);
	}

	return crypto_transfer_hash_request_to_engine(ctx->dev->engine, req);
}

static int rk2_cmac_finup(struct ahash_request *req)
{
	struct rk2_cmac_rctx *rctx = ahash_request_ctx(req);
	int ret;

	if (rctx->hw_oneshot && req->nbytes > 0)
		return rk2_cmac_digest(req);

	ret = rk2_cmac_update(req);
	if (ret)
		return ret;
	return rk2_cmac_final(req);
}

static struct ahash_engine_alg rk2_cmac_alg = {
	.base = {
		.init = rk2_cmac_init,
		.update = rk2_cmac_update,
		.final = rk2_cmac_final,
		.finup = rk2_cmac_finup,
		.digest = rk2_cmac_digest,
		.export = rk2_cmac_export,
		.import = rk2_cmac_import,
		.setkey = rk2_cmac_setkey,
		.init_tfm = rk2_cmac_init_tfm,
		.exit_tfm = rk2_cmac_exit_tfm,
		.halg = {
			.digestsize = AES_BLOCK_SIZE,
			.statesize = AES_BLOCK_SIZE * 2,
			.base = {
				.cra_name = "cmac(aes)",
				.cra_driver_name = "cmac-aes-px30",
				.cra_priority = 250,
				.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
				.cra_blocksize = AES_BLOCK_SIZE,
				.cra_ctxsize = sizeof(struct rk2_cmac_ctx),
				.cra_module = THIS_MODULE,
			},
		},
	},
	.op = {
		.do_one_request = rk2_cmac_do_one,
	},
};

/* ---------------- AEAD: GCM-AES ---------------- */

struct rk2_aead_ctx {
	struct rk2_crypto_dev *dev;
	struct crypto_aead *fallback;
	u8 key[AES_MAX_KEY_SIZE];
	unsigned int keylen;
};

struct rk2_aead_rctx {
	bool decrypt;
};

static int rk2_gcm_init_tfm(struct crypto_aead *tfm)
{
	struct rk2_aead_ctx *ctx = crypto_aead_ctx(tfm);

	ctx->dev = g_rk2_dev;
	ctx->fallback = crypto_alloc_aead("gcm(aes)", 0,
					  CRYPTO_ALG_NEED_FALLBACK);
	if (IS_ERR(ctx->fallback))
		return PTR_ERR(ctx->fallback);

	crypto_aead_set_reqsize(tfm, max(sizeof(struct rk2_aead_rctx),
					 sizeof(struct aead_request) +
					 crypto_aead_reqsize(ctx->fallback)));
	return 0;
}

static void rk2_gcm_exit_tfm(struct crypto_aead *tfm)
{
	struct rk2_aead_ctx *ctx = crypto_aead_ctx(tfm);

	crypto_free_aead(ctx->fallback);
}

static int rk2_gcm_setkey(struct crypto_aead *tfm, const u8 *key,
			  unsigned int keylen)
{
	struct rk2_aead_ctx *ctx = crypto_aead_ctx(tfm);

	if (keylen != AES_KEYSIZE_128 && keylen != AES_KEYSIZE_192 &&
	    keylen != AES_KEYSIZE_256)
		return -EINVAL;

	memcpy(ctx->key, key, keylen);
	ctx->keylen = keylen;
	return crypto_aead_setkey(ctx->fallback, key, keylen);
}

static int rk2_gcm_setauthsize(struct crypto_aead *tfm, unsigned int authsize)
{
	struct rk2_aead_ctx *ctx = crypto_aead_ctx(tfm);
	int ret;

	ret = crypto_gcm_check_authsize(authsize);
	if (ret)
		return ret;
	return crypto_aead_setauthsize(ctx->fallback, authsize);
}

static int rk2_gcm_fallback(struct aead_request *req, bool decrypt)
{
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct rk2_aead_ctx *ctx = crypto_aead_ctx(tfm);
	struct aead_request *subreq = aead_request_ctx(req);

	aead_request_set_tfm(subreq, ctx->fallback);
	aead_request_set_callback(subreq, req->base.flags,
				  req->base.complete, req->base.data);
	aead_request_set_crypt(subreq, req->src, req->dst,
			       req->cryptlen, req->iv);
	aead_request_set_ad(subreq, req->assoclen);
	return decrypt ? crypto_aead_decrypt(subreq) :
			 crypto_aead_encrypt(subreq);
}

static int rk2_gcm_do_one(struct crypto_engine *engine, void *areq)
{
	struct aead_request *req = aead_request_cast(areq);
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct rk2_aead_ctx *ctx = crypto_aead_ctx(tfm);
	struct rk2_aead_rctx *rctx = aead_request_ctx(req);
	struct rk2_crypto_dev *rdev = ctx->dev;
	unsigned int authsize = crypto_aead_authsize(tfm);
	unsigned int textlen = rctx->decrypt ?
			       req->cryptlen - authsize : req->cryptlen;
	u8 tag[AES_BLOCK_SIZE], rx_tag[AES_BLOCK_SIZE];
	u32 bc_ctl, val;
	int ret;

	bc_ctl = RK2_BC_AES | RK2_BC_GCM | RK2_BC_ENABLE;
	if (rctx->decrypt)
		bc_ctl |= RK2_BC_DECRYPT;
	if (ctx->keylen == AES_KEYSIZE_128)
		bc_ctl |= RK2_BC_KEY_128;
	else if (ctx->keylen == AES_KEYSIZE_192)
		bc_ctl |= RK2_BC_KEY_192;
	else
		bc_ctl |= RK2_BC_KEY_256;

	scatterwalk_map_and_copy(rdev->src_buf, req->src, req->assoclen,
				 textlen, 0);
	if (rctx->decrypt)
		scatterwalk_map_and_copy(rx_tag, req->src,
					 req->assoclen + textlen, authsize, 0);

	mutex_lock(&rdev->hw_lock);
	ret = pm_runtime_resume_and_get(rdev->dev);
	if (ret < 0)
		goto out_unlock;

	ret = rk2_sw_reset(rdev, RK2_SW_CC_RESET);
	if (ret)
		goto out_pm;

	writel(RK2_WMASK_ALL, rdev->base + RK2_BC_CTL);
	writel(RK2_TAG_IS_VALID, rdev->base + RK2_TAG_VALID);
	rk2_write_be_regs(rdev, RK2_CH0_KEY_0, ctx->key, ctx->keylen);
	rk2_write_be_regs(rdev, RK2_CH0_IV_0, req->iv, GCM_AES_IV_SIZE);
	writel(0, rdev->base + RK2_CH0_IV_0 + 12);
	writel(textlen, rdev->base + RK2_CH0_PC_LEN_0);
	writel(0, rdev->base + RK2_CH0_PC_LEN_0 + 4);
	writel(0, rdev->base + RK2_CH0_AAD_LEN_0);
	writel(0, rdev->base + RK2_CH0_AAD_LEN_0 + 4);
	writel(GCM_AES_IV_SIZE, rdev->base + RK2_CH0_IV_LEN_0);
	writel(RK2_FIFO_BYTESWAP, rdev->base + RK2_FIFO_CTL);
	writel(RK2_WMASK_ALL | bc_ctl, rdev->base + RK2_BC_CTL);

	rdev->lli->src_addr = cpu_to_le32((u32)rdev->src_dma);
	rdev->lli->src_len = cpu_to_le32(textlen);
	rdev->lli->dst_addr = cpu_to_le32((u32)rdev->dst_dma);
	rdev->lli->dst_len = cpu_to_le32(textlen);
	rdev->lli->user_define = cpu_to_le32(RK2_LLI_USER_CIPHER_START |
					     RK2_LLI_USER_STRING_START |
					     RK2_LLI_USER_STRING_LAST);
	rdev->lli->reserved = 0;
	rdev->lli->dma_ctrl = cpu_to_le32(RK2_LLI_DMA_DST_DONE |
					  RK2_LLI_DMA_LAST);
	rdev->lli->next_addr = 0;

	writel((u32)rdev->lli_dma, rdev->base + RK2_DMA_LLI_ADDR);
	ret = rk2_dma_run_wait(rdev, RK2_DMA_START);
	if (!ret)
		ret = readl_poll_timeout_atomic(rdev->base + RK2_TAG_VALID, val,
						val & RK2_TAG_IS_VALID, 10, 50000);
	if (!ret) {
		rk2_read_be_regs(rdev, RK2_CH0_TAG_0, tag, AES_BLOCK_SIZE);
		writel(RK2_TAG_IS_VALID, rdev->base + RK2_TAG_VALID);
	}

	writel(0, rdev->base + RK2_DMA_INT_EN);
	writel(RK2_WMASK_ALL, rdev->base + RK2_BC_CTL);
out_pm:
	pm_runtime_mark_last_busy(rdev->dev);
	pm_runtime_put_autosuspend(rdev->dev);
out_unlock:
	mutex_unlock(&rdev->hw_lock);

	if (!ret) {
		if (rctx->decrypt && crypto_memneq(tag, rx_tag, authsize)) {
			ret = -EBADMSG;
		} else {
			scatterwalk_map_and_copy(rdev->dst_buf, req->dst,
						 req->assoclen, textlen, 1);
			if (!rctx->decrypt)
				scatterwalk_map_and_copy(tag, req->dst,
							 req->assoclen + textlen,
							 authsize, 1);
		}
	}

	crypto_finalize_aead_request(engine, req, ret);
	return 0;
}

static int rk2_gcm_enqueue(struct aead_request *req, bool decrypt)
{
	struct crypto_aead *tfm = crypto_aead_reqtfm(req);
	struct rk2_aead_ctx *ctx = crypto_aead_ctx(tfm);
	struct rk2_aead_rctx *rctx = aead_request_ctx(req);
	unsigned int authsize = crypto_aead_authsize(tfm);
	unsigned int textlen;

	if (decrypt && req->cryptlen < authsize)
		return -EINVAL;

	textlen = decrypt ? req->cryptlen - authsize : req->cryptlen;

	/* Hardware fast path: assoclen == 0, non-empty <= 64 KiB payload */
	if (req->assoclen != 0 || textlen == 0 || textlen > RK2_DMA_BUF_SIZE)
		return rk2_gcm_fallback(req, decrypt);

	rctx->decrypt = decrypt;
	return crypto_transfer_aead_request_to_engine(ctx->dev->engine, req);
}

static int rk2_gcm_encrypt(struct aead_request *req)
{
	return rk2_gcm_enqueue(req, false);
}

static int rk2_gcm_decrypt(struct aead_request *req)
{
	return rk2_gcm_enqueue(req, true);
}

static struct aead_engine_alg rk2_gcm_alg = {
	.base = {
		.setkey = rk2_gcm_setkey,
		.setauthsize = rk2_gcm_setauthsize,
		.encrypt = rk2_gcm_encrypt,
		.decrypt = rk2_gcm_decrypt,
		.init = rk2_gcm_init_tfm,
		.exit = rk2_gcm_exit_tfm,
		.ivsize = GCM_AES_IV_SIZE,
		.maxauthsize = AES_BLOCK_SIZE,
		.base = {
			.cra_name = "gcm(aes)",
			.cra_driver_name = "gcm-aes-px30",
			.cra_priority = 250,
			.cra_flags = CRYPTO_ALG_ASYNC | CRYPTO_ALG_NEED_FALLBACK,
			.cra_blocksize = 1,
			.cra_ctxsize = sizeof(struct rk2_aead_ctx),
			.cra_module = THIS_MODULE,
		},
	},
	.op = {
		.do_one_request = rk2_gcm_do_one,
	},
};

/* ---------------- Runtime PM & Platform Probe ---------------- */

static int rk2_crypto_runtime_suspend(struct device *dev)
{
	struct rk2_crypto_dev *rdev = dev_get_drvdata(dev);

	clk_bulk_disable_unprepare(rdev->num_clks, rdev->clks);
	return 0;
}

static int rk2_crypto_runtime_resume(struct device *dev)
{
	struct rk2_crypto_dev *rdev = dev_get_drvdata(dev);
	int ret;

	ret = clk_bulk_prepare_enable(rdev->num_clks, rdev->clks);
	if (ret)
		return ret;

	writel(RK2_WBIT(RK2_AUTO_CLKGATE_EN), rdev->base + RK2_CLK_CTL);
	return 0;
}

static const struct dev_pm_ops rk2_crypto_pm_ops = {
	SET_RUNTIME_PM_OPS(rk2_crypto_runtime_suspend,
			   rk2_crypto_runtime_resume, NULL)
	SET_SYSTEM_SLEEP_PM_OPS(pm_runtime_force_suspend,
				pm_runtime_force_resume)
};

static int rk2_crypto_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rk2_crypto_dev *rdev;
	int i, ret;

	rdev = devm_kzalloc(dev, sizeof(*rdev), GFP_KERNEL);
	if (!rdev)
		return -ENOMEM;

	rdev->dev = dev;
	mutex_init(&rdev->hw_lock);
	init_completion(&rdev->dma_done);

	rdev->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(rdev->base))
		return PTR_ERR(rdev->base);

	rdev->num_clks = devm_clk_bulk_get_all(dev, &rdev->clks);
	if (rdev->num_clks < 0)
		return dev_err_probe(dev, rdev->num_clks, "failed to get clocks\n");

	rdev->rst = devm_reset_control_get_optional_exclusive(dev, "crypto-rst");
	if (IS_ERR(rdev->rst))
		return dev_err_probe(dev, PTR_ERR(rdev->rst), "failed to get reset\n");

	rdev->irq = platform_get_irq(pdev, 0);
	if (rdev->irq < 0)
		return rdev->irq;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	rdev->lli = dmam_alloc_coherent(dev, sizeof(*rdev->lli),
					&rdev->lli_dma, GFP_KERNEL);
	rdev->src_buf = dmam_alloc_coherent(dev, RK2_DMA_BUF_SIZE,
					    &rdev->src_dma, GFP_KERNEL);
	rdev->dst_buf = dmam_alloc_coherent(dev, RK2_DMA_BUF_SIZE,
					    &rdev->dst_dma, GFP_KERNEL);
	if (!rdev->lli || !rdev->src_buf || !rdev->dst_buf)
		return -ENOMEM;

	platform_set_drvdata(pdev, rdev);

	ret = clk_bulk_prepare_enable(rdev->num_clks, rdev->clks);
	if (ret)
		return ret;

	if (rdev->rst) {
		reset_control_assert(rdev->rst);
		udelay(10);
		reset_control_deassert(rdev->rst);
	}

	writel(RK2_WBIT(RK2_AUTO_CLKGATE_EN), rdev->base + RK2_CLK_CTL);
	writel(0, rdev->base + RK2_DMA_INT_EN);
	writel(readl(rdev->base + RK2_DMA_INT_ST), rdev->base + RK2_DMA_INT_ST);

	ret = devm_request_irq(dev, rdev->irq, rk2_crypto_irq, 0,
			       dev_name(dev), rdev);
	if (ret) {
		clk_bulk_disable_unprepare(rdev->num_clks, rdev->clks);
		return ret;
	}

	pm_runtime_set_autosuspend_delay(dev, RK2_AUTOSUSPEND_MS);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_get_noresume(dev);
	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);

	rdev->engine = crypto_engine_alloc_init(dev, true);
	if (!rdev->engine) {
		ret = -ENOMEM;
		goto err_pm;
	}

	ret = crypto_engine_start(rdev->engine);
	if (ret)
		goto err_engine;

	g_rk2_dev = rdev;

	for (i = 0; i < ARRAY_SIZE(rk2_cipher_algs); i++) {
		ret = crypto_engine_register_skcipher(&rk2_cipher_algs[i].alg);
		if (ret) {
			dev_err(dev, "failed to register %s: %d\n",
				rk2_cipher_algs[i].alg.base.base.cra_name, ret);
			goto err_ciphers;
		}
	}

	for (i = 0; i < ARRAY_SIZE(rk2_hash_algs); i++) {
		ret = crypto_engine_register_ahash(&rk2_hash_algs[i].alg);
		if (ret) {
			dev_err(dev, "failed to register %s: %d\n",
				rk2_hash_algs[i].alg.base.halg.base.cra_name, ret);
			goto err_hashes;
		}
	}

	ret = crypto_engine_register_ahash(&rk2_cmac_alg);
	if (ret) {
		dev_err(dev, "failed to register cmac(aes): %d\n", ret);
		goto err_cmac;
	}

	ret = crypto_engine_register_aead(&rk2_gcm_alg);
	if (ret) {
		dev_err(dev, "failed to register gcm(aes): %d\n", ret);
		goto err_gcm;
	}

	rdev->rng.name = "px30-trng";
	rdev->rng.read = rk2_trng_read;
	rdev->rng.quality = 900;
	ret = devm_hwrng_register(dev, &rdev->rng);
	if (ret)
		dev_warn(dev, "failed to register hwrng: %d\n", ret);

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);

	dev_info(dev, "Rockchip Crypto v2 ready (%zu skciphers, %zu hashes, CMAC, GCM, TRNG)\n",
		 ARRAY_SIZE(rk2_cipher_algs), ARRAY_SIZE(rk2_hash_algs));
	return 0;

err_gcm:
	crypto_engine_unregister_ahash(&rk2_cmac_alg);
err_cmac:
	i = ARRAY_SIZE(rk2_hash_algs);
err_hashes:
	while (--i >= 0)
		crypto_engine_unregister_ahash(&rk2_hash_algs[i].alg);
	i = ARRAY_SIZE(rk2_cipher_algs);
err_ciphers:
	while (--i >= 0)
		crypto_engine_unregister_skcipher(&rk2_cipher_algs[i].alg);
	g_rk2_dev = NULL;
err_engine:
	crypto_engine_exit(rdev->engine);
err_pm:
	pm_runtime_disable(dev);
	pm_runtime_set_suspended(dev);
	clk_bulk_disable_unprepare(rdev->num_clks, rdev->clks);
	return ret;
}

static void rk2_crypto_remove(struct platform_device *pdev)
{
	struct rk2_crypto_dev *rdev = platform_get_drvdata(pdev);
	int i;

	crypto_engine_unregister_aead(&rk2_gcm_alg);
	crypto_engine_unregister_ahash(&rk2_cmac_alg);
	for (i = 0; i < ARRAY_SIZE(rk2_hash_algs); i++)
		crypto_engine_unregister_ahash(&rk2_hash_algs[i].alg);
	for (i = 0; i < ARRAY_SIZE(rk2_cipher_algs); i++)
		crypto_engine_unregister_skcipher(&rk2_cipher_algs[i].alg);
	g_rk2_dev = NULL;
	crypto_engine_exit(rdev->engine);
	pm_runtime_disable(&pdev->dev);
}

static const struct of_device_id rk2_crypto_of_match[] = {
	{ .compatible = "rockchip,px30-crypto" },
	{ }
};
MODULE_DEVICE_TABLE(of, rk2_crypto_of_match);

static struct platform_driver rk2_crypto_driver = {
	.probe = rk2_crypto_probe,
	.remove = rk2_crypto_remove,
	.driver = {
		.name = "rk-crypto-v2",
		.pm = &rk2_crypto_pm_ops,
		.of_match_table = rk2_crypto_of_match,
	},
};
module_platform_driver(rk2_crypto_driver);

MODULE_DESCRIPTION("Rockchip Crypto v2 Hardware Accelerator & TRNG");
MODULE_LICENSE("GPL");

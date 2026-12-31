// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal SDIO AHB/APB probe & unsigned STE0 firmware loader for ST-Ericsson CW1200.
 *
 * Exposes /sys/kernel/debug/cw1200_dump/:
 *   rom       (r)  : 128 KiB on-chip ARM9 ROM (0xFFF00000..0xFFF1FFFF)
 *   addr      (rw) : 32-bit target AHB/APB address
 *   words     (rw) : word count (1..1024) for block / apb_block reads
 *   ahb_val   (rw) : single 32-bit AHB read/write at addr
 *   apb_val   (rw) : single 32-bit APB (PAC Shared SRAM) read/write at addr
 *   block     (r)  : bulk AHB read (words * 4 bytes) starting at addr
 *   apb_block (r)  : bulk APB read (words * 4 bytes) starting at addr
 *   cfg       (rw) : ST90TDS_CONFIG_REG_ID (0x0000)
 *   load_ste0 (w)  : load STE0 image via request_firmware() (write "1" for cw1200_sweep.ste0
 *                    or a custom firmware filename), pulse ACCESS_MODE=0 for HIF boot handoff,
 *                    and restore ACCESS_MODE=1 for live SRAM telemetry access.
 *
 * Unloading (rmmod) cleanly holds CW1200 ARM9 in reset before disabling the SDIO function.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/debugfs.h>
#include <linux/firmware.h>
#include <linux/mmc/sdio_func.h>
#include <linux/mmc/sdio_ids.h>

#define ST90TDS_CONFIG_REG_ID          0x0000
#define ST90TDS_CONTROL_REG_ID         0x0001
#define ST90TDS_AHB_DPORT_REG_ID       0x0003
#define ST90TDS_SRAM_BASE_ADDR_REG_ID  0x0004
#define ST90TDS_SRAM_DPORT_REG_ID      0x0005
#define ST90TDS_TSET_GEN_R_W_REG_ID    0x0006

#define ST90TDS_CONT_WUP_BIT           BIT(12)
#define ST90TDS_CONT_RDY_BIT           BIT(13)
#define ST90TDS_CONFIG_ACCESS_MODE_BIT BIT(10)
#define ST90TDS_CONFIG_AHB_PRFETCH_BIT BIT(11)
#define ST90TDS_CONFIG_CPU_CLK_DIS_BIT BIT(12)
#define ST90TDS_CONFIG_PRFETCH_BIT     BIT(13)
#define ST90TDS_CONFIG_CPU_RESET_BIT   BIT(14)

#define CW1200_DPLL_26MHZ              0x0EC4F121
#define CW1200_ROM_BASE                0xFFF00000u
#define CW1200_ROM_SIZE                0x00020000u /* 128 KiB */

#define PAC_SHARED_MEM                 0x09000000u
#define DL_FIFO_OFFSET                 0x00004000u
#define DL_FIFO_SIZE                   0x00008000u
#define DL_BLOCK_SIZE                  1024u
#define DL_IMAGE_SIZE_REG              (PAC_SHARED_MEM + 0xFF80u)
#define DL_FLAGS_REG                   (PAC_SHARED_MEM + 0xFF84u)
#define DL_PUT_REG                     (PAC_SHARED_MEM + 0xFF88u)
#define DL_TRACE_PC_REG                (PAC_SHARED_MEM + 0xFF8Cu)
#define DL_GET_REG                     (PAC_SHARED_MEM + 0xFF90u)
#define DL_STATUS_REG                  (PAC_SHARED_MEM + 0xFF94u)
#define DL_ARE_YOU_HERE                0x87654321u
#define DL_I_AM_HERE                   0x12345678u
#define DL_PENDING                     0xFFFFFFFFu
#define DL_SUCCESS                     0u

struct cw_dump {
	struct sdio_func *func;
	struct dentry *dir;
	struct mutex lock;
	u8 *dma_buf; /* 512-byte kmalloc DMA-safe bounce buffer */
	u32 probe_addr;
	u32 block_words;
};

static inline u32 sdio_reg_addr(u16 reg_id)
{
	return (u32)(reg_id << 2) & 0x1F;
}

static int cw_reg_read32(struct cw_dump *d, u16 reg_id, u32 *val)
{
	int ret = sdio_memcpy_fromio(d->func, d->dma_buf, sdio_reg_addr(reg_id), 4);
	if (!ret)
		*val = le32_to_cpup((__le32 *)d->dma_buf);
	return ret;
}

static int cw_reg_write32(struct cw_dump *d, u16 reg_id, u32 val)
{
	*(__le32 *)d->dma_buf = cpu_to_le32(val);
	return sdio_memcpy_toio(d->func, sdio_reg_addr(reg_id), d->dma_buf, 4);
}

static int cw_ahb_read32_locked(struct cw_dump *d, u32 addr, __le32 *out)
{
	u32 cfg = 0;
	int i, ret;

	ret = cw_reg_write32(d, ST90TDS_SRAM_BASE_ADDR_REG_ID, addr);
	if (ret)
		return ret;
	ret = cw_reg_read32(d, ST90TDS_CONFIG_REG_ID, &cfg);
	if (ret)
		return ret;
	ret = cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, cfg | ST90TDS_CONFIG_AHB_PRFETCH_BIT);
	if (ret)
		return ret;
	for (i = 0; i < 40; i++) {
		ret = cw_reg_read32(d, ST90TDS_CONFIG_REG_ID, &cfg);
		if (ret)
			return ret;
		if (!(cfg & ST90TDS_CONFIG_AHB_PRFETCH_BIT))
			break;
		udelay(50);
	}
	if (cfg & ST90TDS_CONFIG_AHB_PRFETCH_BIT)
		return -ETIMEDOUT;
	ret = sdio_memcpy_fromio(d->func, d->dma_buf, sdio_reg_addr(ST90TDS_AHB_DPORT_REG_ID), 4);
	if (!ret)
		memcpy(out, d->dma_buf, 4);
	return ret;
}

static int cw_ahb_write32_locked(struct cw_dump *d, u32 addr, u32 val)
{
	int ret;

	ret = cw_reg_write32(d, ST90TDS_SRAM_BASE_ADDR_REG_ID, addr);
	if (ret)
		return ret;
	return cw_reg_write32(d, ST90TDS_AHB_DPORT_REG_ID, val);
}

static int cw_apb_read32_locked(struct cw_dump *d, u32 addr, u32 *val)
{
	u32 cfg = 0;
	int i, ret;

	ret = cw_reg_write32(d, ST90TDS_SRAM_BASE_ADDR_REG_ID, addr);
	if (ret)
		return ret;
	ret = cw_reg_read32(d, ST90TDS_CONFIG_REG_ID, &cfg);
	if (ret)
		return ret;
	ret = cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, cfg | ST90TDS_CONFIG_PRFETCH_BIT);
	if (ret)
		return ret;
	for (i = 0; i < 40; i++) {
		ret = cw_reg_read32(d, ST90TDS_CONFIG_REG_ID, &cfg);
		if (ret)
			return ret;
		if (!(cfg & ST90TDS_CONFIG_PRFETCH_BIT))
			break;
		udelay(50);
	}
	if (cfg & ST90TDS_CONFIG_PRFETCH_BIT)
		return -ETIMEDOUT;
	return cw_reg_read32(d, ST90TDS_SRAM_DPORT_REG_ID, val);
}

static int cw_apb_write32_locked(struct cw_dump *d, u32 addr, u32 val)
{
	int ret;

	ret = cw_reg_write32(d, ST90TDS_SRAM_BASE_ADDR_REG_ID, addr);
	if (ret)
		return ret;
	return cw_reg_write32(d, ST90TDS_SRAM_DPORT_REG_ID, val);
}

static ssize_t rom_read(struct file *f, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct cw_dump *d = f->private_data;
	u8 *tmp;
	size_t todo, done = 0;
	int ret = 0;

	if (*ppos >= CW1200_ROM_SIZE)
		return 0;
	todo = min_t(size_t, count, CW1200_ROM_SIZE - *ppos);
	tmp = kmalloc(4096, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	while (done < todo) {
		size_t ch = min_t(size_t, 4096, todo - done);
		size_t off;

		mutex_lock(&d->lock);
		sdio_claim_host(d->func);
		for (off = 0; off < ch; off += 4) {
			__le32 w = 0;
			u32 addr = CW1200_ROM_BASE + (u32)(*ppos + done + off);
			ret = cw_ahb_read32_locked(d, addr, &w);
			if (ret)
				break;
			memcpy(tmp + off, &w, min_t(size_t, 4, ch - off));
		}
		sdio_release_host(d->func);
		mutex_unlock(&d->lock);

		if (ret) {
			kfree(tmp);
			return done ? (ssize_t)done : ret;
		}
		if (copy_to_user(ubuf + done, tmp, ch)) {
			kfree(tmp);
			return -EFAULT;
		}
		done += ch;
	}
	kfree(tmp);
	*ppos += done;
	return done;
}

static const struct file_operations rom_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = rom_read,
	.llseek = default_llseek,
};

static ssize_t block_read(struct file *f, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct cw_dump *d = f->private_data;
	u32 words = clamp_t(u32, d->block_words, 1, 1024);
	size_t total = words * 4;
	u8 *tmp;
	u32 i;
	int ret = 0;

	if (*ppos >= total)
		return 0;
	tmp = kmalloc(total, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	mutex_lock(&d->lock);
	sdio_claim_host(d->func);
	for (i = 0; i < words; i++) {
		__le32 w = 0;
		ret = cw_ahb_read32_locked(d, d->probe_addr + i * 4, &w);
		if (ret)
			break;
		memcpy(tmp + i * 4, &w, 4);
	}
	sdio_release_host(d->func);
	mutex_unlock(&d->lock);

	if (ret) {
		kfree(tmp);
		return ret;
	}
	ret = simple_read_from_buffer(ubuf, count, ppos, tmp, total);
	kfree(tmp);
	return ret;
}

static const struct file_operations block_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = block_read,
	.llseek = default_llseek,
};

static ssize_t apb_block_read(struct file *f, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct cw_dump *d = f->private_data;
	u32 words = clamp_t(u32, d->block_words, 1, 1024);
	size_t total = words * 4;
	u8 *tmp;
	u32 i;
	int ret = 0;

	if (*ppos >= total)
		return 0;
	tmp = kmalloc(total, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;

	mutex_lock(&d->lock);
	sdio_claim_host(d->func);
	for (i = 0; i < words; i++) {
		u32 w = 0;
		__le32 lw;
		ret = cw_apb_read32_locked(d, d->probe_addr + i * 4, &w);
		if (ret)
			break;
		lw = cpu_to_le32(w);
		memcpy(tmp + i * 4, &lw, 4);
	}
	sdio_release_host(d->func);
	mutex_unlock(&d->lock);

	if (ret) {
		kfree(tmp);
		return ret;
	}
	ret = simple_read_from_buffer(ubuf, count, ppos, tmp, total);
	kfree(tmp);
	return ret;
}

static const struct file_operations apb_block_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = apb_block_read,
	.llseek = default_llseek,
};

static int cw_load_ste0_image(struct cw_dump *d, const char *fw_name)
{
	const struct firmware *fw = NULL;
	u8 *blk = NULL;
	u32 cfg = 0, val = 0, put = 0, get = 0, trace_pc = 0;
	int ret, block, num_blocks, i;

	ret = request_firmware(&fw, fw_name, &d->func->dev);
	if (ret) {
		pr_err("cw1200_dump: request_firmware(%s) failed: %d\n", fw_name, ret);
		return ret;
	}
	blk = kmalloc(DL_BLOCK_SIZE, GFP_KERNEL);
	if (!blk) {
		release_firmware(fw);
		return -ENOMEM;
	}

	pr_info("cw1200_dump: loading %s (%zu bytes)\n", fw_name, fw->size);
	mutex_lock(&d->lock);
	sdio_claim_host(d->func);

	/* Hold CPU in reset + clock disabled while preparing handshake */
	ret = cw_reg_read32(d, ST90TDS_CONFIG_REG_ID, &cfg);
	if (ret)
		goto out;
	cfg |= ST90TDS_CONFIG_ACCESS_MODE_BIT |
	       ST90TDS_CONFIG_CPU_RESET_BIT |
	       ST90TDS_CONFIG_CPU_CLK_DIS_BIT;
	ret = cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, cfg);
	if (ret)
		goto out;
	msleep(5);

	/* Initialize ROM bootloader handshake registers */
	ret = cw_apb_write32_locked(d, DL_IMAGE_SIZE_REG, DL_ARE_YOU_HERE);
	if (ret)
		goto out;
	ret = cw_apb_write32_locked(d, DL_PUT_REG, 0);
	if (ret)
		goto out;
	ret = cw_apb_write32_locked(d, DL_GET_REG, 0);
	if (ret)
		goto out;
	ret = cw_apb_write32_locked(d, DL_STATUS_REG, DL_PENDING);
	if (ret)
		goto out;
	ret = cw_apb_write32_locked(d, DL_FLAGS_REG, 0);
	if (ret)
		goto out;

	/* Write branch-to-self NOP at 0xFFF20000 */
	ret = cw_ahb_write32_locked(d, 0xFFF20000u, 0xEAFFFFFEu);
	if (ret)
		goto out;

	/* Release CPU reset, then enable CPU clock (keep ACCESS_MODE = 1) */
	cfg &= ~ST90TDS_CONFIG_CPU_RESET_BIT;
	ret = cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, cfg);
	if (ret)
		goto out;
	cfg &= ~ST90TDS_CONFIG_CPU_CLK_DIS_BIT;
	ret = cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, cfg);
	if (ret)
		goto out;

	/* Wait for ROM bootloader I_AM_HERE */
	val = 0;
	for (i = 0; i < 100; i += 1 + i / 2) {
		ret = cw_apb_read32_locked(d, DL_IMAGE_SIZE_REG, &val);
		if (ret)
			goto out;
		if (val == DL_I_AM_HERE)
			break;
		msleep(i ? i : 1);
	}
	if (val != DL_I_AM_HERE) {
		pr_err("cw1200_dump: bootloader not ready (got 0x%08x)\n", val);
		ret = -ETIMEDOUT;
		goto out;
	}
	pr_info("cw1200_dump: ROM bootloader ready (0x%08x)\n", val);

	/* Send image size */
	ret = cw_apb_write32_locked(d, DL_IMAGE_SIZE_REG, (u32)fw->size);
	if (ret)
		goto out;

	num_blocks = (fw->size - 1) / DL_BLOCK_SIZE + 1;
	for (block = 0; block < num_blocks; block++) {
		size_t block_size, off;

		ret = cw_apb_read32_locked(d, DL_STATUS_REG, &val);
		if (ret)
			goto out;
		if (val != DL_PENDING) {
			cw_apb_read32_locked(d, DL_TRACE_PC_REG, &trace_pc);
			pr_err("cw1200_dump: bootloader error status=%u trace_pc=0x%08x at block %d\n",
			       val, trace_pc, block);
			ret = -EIO;
			goto out;
		}

		for (i = 0; i < 100; i++) {
			ret = cw_apb_read32_locked(d, DL_GET_REG, &get);
			if (ret)
				goto out;
			if ((put - get) <= (DL_FIFO_SIZE - DL_BLOCK_SIZE))
				break;
			msleep(1);
		}
		if ((put - get) > (DL_FIFO_SIZE - DL_BLOCK_SIZE)) {
			pr_err("cw1200_dump: FIFO timeout put=%u get=%u\n", put, get);
			ret = -ETIMEDOUT;
			goto out;
		}

		block_size = min_t(size_t, fw->size - put, DL_BLOCK_SIZE);
		memcpy(blk, fw->data + put, block_size);
		if (block_size < DL_BLOCK_SIZE)
			memset(blk + block_size, 0, DL_BLOCK_SIZE - block_size);

		for (off = 0; off < DL_BLOCK_SIZE; off += 4) {
			u32 w = le32_to_cpup((__le32 *)(blk + off));
			u32 dst = PAC_SHARED_MEM + DL_FIFO_OFFSET +
				  ((put + off) & (DL_FIFO_SIZE - 1));
			ret = cw_apb_write32_locked(d, dst, w);
			if (ret)
				goto out;
		}

		put += block_size;
		ret = cw_apb_write32_locked(d, DL_PUT_REG, put);
		if (ret)
			goto out;
	}

	/* Wait for ROM bootloader completion */
	val = DL_PENDING;
	for (i = 0; i < 300; i += 1 + i / 2) {
		ret = cw_apb_read32_locked(d, DL_STATUS_REG, &val);
		if (ret)
			goto out;
		if (val != DL_PENDING)
			break;
		msleep(i ? i : 1);
	}
	cw_apb_read32_locked(d, DL_TRACE_PC_REG, &trace_pc);
	if (val != DL_SUCCESS) {
		pr_err("cw1200_dump: download failed status=0x%08x trace_pc=0x%08x\n",
		       val, trace_pc);
		ret = -EIO;
	} else {
		/*
		 * Briefly switch to Message Mode (ACCESS_MODE=0) so wsm_22.bin's early
		 * HIF init in 0xFFF23A88 completes and jumps to our trampoline, then
		 * re-enable Direct Access Mode (ACCESS_MODE=1) for live SRAM reads.
		 */
		cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, cfg & ~ST90TDS_CONFIG_ACCESS_MODE_BIT);
		msleep(200);
		cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, cfg | ST90TDS_CONFIG_ACCESS_MODE_BIT);
		pr_info("cw1200_dump: STE0 download SUCCESS! trace_pc=0x%08x\n", trace_pc);
		ret = 0;
	}

out:
	sdio_release_host(d->func);
	mutex_unlock(&d->lock);
	kfree(blk);
	release_firmware(fw);
	return ret;
}

static ssize_t load_ste0_write(struct file *f, const char __user *ubuf,
			       size_t count, loff_t *ppos)
{
	struct cw_dump *d = f->private_data;
	char name[64];
	size_t n = min_t(size_t, count, sizeof(name) - 1);
	int ret;

	if (copy_from_user(name, ubuf, n))
		return -EFAULT;
	name[n] = '\0';
	while (n > 0 && (name[n - 1] == '\n' || name[n - 1] == '\r' || name[n - 1] == ' '))
		name[--n] = '\0';
	if (n == 0 || (n == 1 && name[0] == '1'))
		strscpy(name, "cw1200_sweep.ste0", sizeof(name));

	ret = cw_load_ste0_image(d, name);
	return ret ? ret : count;
}

static const struct file_operations load_ste0_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = load_ste0_write,
};

static int cfg_get(void *data, u64 *val)
{
	struct cw_dump *d = data;
	u32 v = 0;
	int ret;

	mutex_lock(&d->lock);
	sdio_claim_host(d->func);
	ret = cw_reg_read32(d, ST90TDS_CONFIG_REG_ID, &v);
	sdio_release_host(d->func);
	mutex_unlock(&d->lock);
	if (!ret)
		*val = v;
	return ret;
}

static int cfg_set(void *data, u64 val)
{
	struct cw_dump *d = data;
	int ret;

	mutex_lock(&d->lock);
	sdio_claim_host(d->func);
	ret = cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, (u32)val);
	sdio_release_host(d->func);
	mutex_unlock(&d->lock);
	return ret;
}
DEFINE_DEBUGFS_ATTRIBUTE(cfg_fops, cfg_get, cfg_set, "0x%08llx\n");

static int ahb_val_get(void *data, u64 *val)
{
	struct cw_dump *d = data;
	__le32 v = 0;
	int ret;

	mutex_lock(&d->lock);
	sdio_claim_host(d->func);
	ret = cw_ahb_read32_locked(d, d->probe_addr, &v);
	sdio_release_host(d->func);
	mutex_unlock(&d->lock);
	if (!ret)
		*val = le32_to_cpu(v);
	return ret;
}

static int ahb_val_set(void *data, u64 val)
{
	struct cw_dump *d = data;
	int ret;

	mutex_lock(&d->lock);
	sdio_claim_host(d->func);
	ret = cw_ahb_write32_locked(d, d->probe_addr, (u32)val);
	sdio_release_host(d->func);
	mutex_unlock(&d->lock);
	return ret;
}
DEFINE_DEBUGFS_ATTRIBUTE(ahb_val_fops, ahb_val_get, ahb_val_set, "0x%08llx\n");

static int apb_val_get(void *data, u64 *val)
{
	struct cw_dump *d = data;
	u32 v = 0;
	int ret;

	mutex_lock(&d->lock);
	sdio_claim_host(d->func);
	ret = cw_apb_read32_locked(d, d->probe_addr, &v);
	sdio_release_host(d->func);
	mutex_unlock(&d->lock);
	if (!ret)
		*val = v;
	return ret;
}

static int apb_val_set(void *data, u64 val)
{
	struct cw_dump *d = data;
	int ret;

	mutex_lock(&d->lock);
	sdio_claim_host(d->func);
	ret = cw_apb_write32_locked(d, d->probe_addr, (u32)val);
	sdio_release_host(d->func);
	mutex_unlock(&d->lock);
	return ret;
}
DEFINE_DEBUGFS_ATTRIBUTE(apb_val_fops, apb_val_get, apb_val_set, "0x%08llx\n");

static int cw_dump_probe(struct sdio_func *func, const struct sdio_device_id *id)
{
	struct cw_dump *d;
	u32 cfg = 0, dpll = 0, ctrl = 0;
	__le32 id1 = 0, id2 = 0, id3 = 0;
	int i, ret;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->dma_buf = kmalloc(512, GFP_KERNEL | GFP_DMA);
	if (!d->dma_buf) {
		kfree(d);
		return -ENOMEM;
	}
	mutex_init(&d->lock);
	d->func = func;
	d->probe_addr = 0xFFF1FF90;
	d->block_words = 64;

	sdio_claim_host(func);
	ret = sdio_enable_func(func);
	if (ret) {
		sdio_release_host(func);
		kfree(d->dma_buf);
		kfree(d);
		return ret;
	}
	sdio_set_block_size(func, 512);
	cw_reg_read32(d, ST90TDS_CONFIG_REG_ID, &cfg);

	if (!(cfg & ST90TDS_CONFIG_ACCESS_MODE_BIT)) {
		cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, cfg | ST90TDS_CONFIG_ACCESS_MODE_BIT);
		cw_reg_read32(d, ST90TDS_CONFIG_REG_ID, &cfg);
	}

	cw_reg_read32(d, ST90TDS_TSET_GEN_R_W_REG_ID, &dpll);
	if (dpll != CW1200_DPLL_26MHZ) {
		cw_reg_write32(d, ST90TDS_TSET_GEN_R_W_REG_ID, CW1200_DPLL_26MHZ);
		msleep(20);
		cw_reg_read32(d, ST90TDS_TSET_GEN_R_W_REG_ID, &dpll);
	}

	cw_reg_read32(d, ST90TDS_CONTROL_REG_ID, &ctrl);
	cw_reg_write32(d, ST90TDS_CONTROL_REG_ID, ctrl | ST90TDS_CONT_WUP_BIT);
	for (i = 0; i < 30; i++) {
		cw_reg_read32(d, ST90TDS_CONTROL_REG_ID, &ctrl);
		if (ctrl & ST90TDS_CONT_RDY_BIT)
			break;
		msleep(5);
	}
	cw_ahb_read32_locked(d, 0xFFF1FF90, &id1);
	cw_ahb_read32_locked(d, 0xFFF1FF94, &id2);
	cw_ahb_read32_locked(d, 0xFFF1FF98, &id3);
	sdio_release_host(func);

	pr_info("cw1200_dump: cfg=0x%08x dpll=0x%08x ctrl=0x%08x cut2_id=%08x %08x %08x\n",
		cfg, dpll, ctrl, le32_to_cpu(id1), le32_to_cpu(id2), le32_to_cpu(id3));

	d->dir = debugfs_create_dir("cw1200_dump", NULL);
	debugfs_create_file("rom", 0444, d->dir, d, &rom_fops);
	debugfs_create_file("block", 0444, d->dir, d, &block_fops);
	debugfs_create_file("apb_block", 0444, d->dir, d, &apb_block_fops);
	debugfs_create_file("load_ste0", 0200, d->dir, d, &load_ste0_fops);
	debugfs_create_u32("words", 0644, d->dir, &d->block_words);
	debugfs_create_x32("addr", 0644, d->dir, &d->probe_addr);
	debugfs_create_file("cfg", 0644, d->dir, d, &cfg_fops);
	debugfs_create_file("ahb_val", 0644, d->dir, d, &ahb_val_fops);
	debugfs_create_file("apb_val", 0644, d->dir, d, &apb_val_fops);

	sdio_set_drvdata(func, d);
	return 0;
}

static void cw_dump_remove(struct sdio_func *func)
{
	struct cw_dump *d = sdio_get_drvdata(func);

	if (d) {
		u32 cfg = 0;

		debugfs_remove_recursive(d->dir);
		sdio_claim_host(func);
		if (!cw_reg_read32(d, ST90TDS_CONFIG_REG_ID, &cfg)) {
			cfg |= ST90TDS_CONFIG_ACCESS_MODE_BIT |
			       ST90TDS_CONFIG_CPU_RESET_BIT |
			       ST90TDS_CONFIG_CPU_CLK_DIS_BIT;
			cw_reg_write32(d, ST90TDS_CONFIG_REG_ID, cfg);
		}
		sdio_disable_func(func);
		sdio_release_host(func);
		kfree(d->dma_buf);
		kfree(d);
	}
}

static const struct sdio_device_id cw_dump_ids[] = {
	{ SDIO_DEVICE(0x0020, 0x2280) },
	{ }
};
MODULE_DEVICE_TABLE(sdio, cw_dump_ids);

static struct sdio_driver cw_dump_drv = {
	.name = "cw1200_dump",
	.id_table = cw_dump_ids,
	.probe = cw_dump_probe,
	.remove = cw_dump_remove,
};
module_sdio_driver(cw_dump_drv);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("CW1200 ROM, AHB/APB probe & unsigned STE0 firmware loader");

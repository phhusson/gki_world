// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bare-metal ST MMDSP+ (SIA @ 0xA0200000) 64-bit VLIW silicon lab & single-stepper.
 *
 * Powers on SIA MMDSP+ via the existing soc:db8500-cm "sia-mmdsp" regulator,
 * maps SIA (0xA0200000, 1 MiB) + 8 KiB DMA-coherent SDRAM code/data buffers,
 * and exposes /sys/kernel/debug/mmdsp_lab/{status,code,xram,ctrl}.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/mutex.h>
#include <linux/debugfs.h>
#include <linux/dma-mapping.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/ktime.h>

#define SIA_PHYS_BASE        0xA0200000u
#define SIA_MAP_SIZE         0x00100000u
#define SIA_STBUS_ID         0xB4ULL

/* Byte offsets inside t_mmdsp_hw_regs (16-bit host view at +0x60000, mem24 at +0x0) */
#define OFF_MEM24            0x00000u
#define OFF_DCACHE_MODE      0x5D80Au
#define OFF_DCACHE_CTRL      0x5D80Cu
#define OFF_DCACHE_CMD       0x5D812u
#define OFF_TIMER0_MSB       0x5E060u
#define OFF_TIMER0_LSB       0x5E064u
#define OFF_CFG_DATA_MEM     0x5EC10u

#define OFF_HOST             0x60000u
#define H_IDENT              (OFF_HOST + 0x00u)
#define H_IDENTX(n)          (OFF_HOST + 0x02u + (n) * 2u)
#define H_PWR                (OFF_HOST + 0x1Cu)
#define H_GATEDCLK           (OFF_HOST + 0x1Eu)
#define H_SOFTRESET          (OFF_HOST + 0x20u)
#define H_EMUL_UDATA(n)      (OFF_HOST + 0x40u + (n) * 2u)
#define H_EMUL_UADDRL        (OFF_HOST + 0x50u)
#define H_EMUL_UADDRM        (OFF_HOST + 0x52u)
#define H_EMUL_UCMD          (OFF_HOST + 0x54u)
#define H_EMUL_UBKCMD        (OFF_HOST + 0x56u)
#define H_EMUL_UADDRH        (OFF_HOST + 0x6Cu)
#define H_EMUL_CLOCKCMD      (OFF_HOST + 0x74u)
#define H_EMUL_STEPCMD       (OFF_HOST + 0x76u)
#define H_EMUL_SCANREG       (OFF_HOST + 0x78u)

/* Indirect host registers */
#define IHOST_ICACHE_FLUSH        0x00u
#define IHOST_ICACHE_MODE         0x02u
#define IHOST_CLEAR_PERFMETER     0x03u
#define IHOST_PERF_HIT            0x04u
#define IHOST_PERF_MISS           0x05u
#define IHOST_PRG_BASE_ADDR       0x07u
#define IHOST_STBUS_ID_CONF       0x08u
#define IHOST_DATA_EXT_BUS_BASE   0x0Au
#define IHOST_EXT_MMIO_BASE_TOP   0x0Bu
#define IHOST_DATA_EXT_BUS_BASE2  0x0Cu
#define IHOST_ICACHE_STATE        0x0Du
#define IHOST_EN_EXT_BUS_TIMEOUT  0x0Eu
#define IHOST_DATA2_1624_XA_BASE  0x0Fu
#define IHOST_PRG_BASE2_ACTIV     0x13u
#define IHOST_DATA_TOP_16_24      0x14u
#define IHOST_DATA_TOP2_16_24     0x15u
#define IHOST_DATA_TOP_CHK        0x16u
#define IHOST_DATA_BASE2_ACTIV    0x17u
#define IHOST_INST_BURST_SZ       0x18u
#define IHOST_PRG_BASE_34_ADDR    0x1Au
#define IHOST_DATA_EXT_BUS_BASE3  0x1Bu
#define IHOST_DATA_EXT_BUS_BASE4  0x1Cu
#define IHOST_DATA_TOP3_16_24     0x1Du
#define IHOST_DATA_TOP4_16_24     0x1Eu

#define CODE_BUF_SIZE  8192u
#define DATA_BUF_SIZE  8192u

struct mmdsp_lab {
	struct device *cm_dev;
	struct regulator *reg_mmdsp;
	void __iomem *base;
	void *code_virt;
	dma_addr_t code_phys;
	void *data_virt;
	dma_addr_t data_phys;
	struct dentry *dir;
	struct mutex lock;
	u64 last_run_ns;
};

static struct mmdsp_lab *g_lab;

static void ihost_write(struct mmdsp_lab *l, u16 addr, u64 val)
{
	int i;

	writew(addr, l->base + H_EMUL_UADDRL);
	writew(0, l->base + H_EMUL_UADDRM);
	writew(0, l->base + H_EMUL_UADDRH);
	for (i = 0; i < 8; i++)
		writew((val >> (i * 8)) & 0xFFu, l->base + H_EMUL_UDATA(i));
	writew(0x10u, l->base + H_EMUL_UCMD); /* CTRL_STATUS | WRITE */
	wmb();
}

static u64 ihost_read(struct mmdsp_lab *l, u16 addr)
{
	u64 val = 0;
	int i;

	for (i = 0; i < 8; i++)
		writew(0, l->base + H_EMUL_UDATA(i));
	writew(addr, l->base + H_EMUL_UADDRL);
	writew(0, l->base + H_EMUL_UADDRM);
	writew(0, l->base + H_EMUL_UADDRH);
	writew(0x14u, l->base + H_EMUL_UCMD); /* CTRL_STATUS | READ */
	rmb();
	for (i = 0; i < 8; i++)
		val |= ((u64)(readw(l->base + H_EMUL_UDATA(i)) & 0xFFu)) << (i * 8);
	return val;
}

static void mmdsp_stop(struct mmdsp_lab *l)
{
	writew(0, l->base + H_EMUL_UBKCMD);
	writew(1, l->base + H_EMUL_CLOCKCMD);
	udelay(20);
}

static void mmdsp_start(struct mmdsp_lab *l)
{
	u16 ubk = readw(l->base + H_EMUL_UBKCMD);

	writew(ubk | BIT(3), l->base + H_EMUL_UBKCMD);
	writew(0, l->base + H_EMUL_CLOCKCMD);
}

static void mmdsp_reset_and_cfg(struct mmdsp_lab *l)
{
	u64 v;

	/* Clock must be running (clockcmd=0) for synchronous softreset to reset PC=0 */
	writew(0, l->base + H_EMUL_UBKCMD);
	writew(0, l->base + H_EMUL_CLOCKCMD);
	udelay(10);
	writew(1, l->base + H_SOFTRESET);
	udelay(50);
	mmdsp_stop(l);

	ihost_write(l, IHOST_STBUS_ID_CONF, SIA_STBUS_ID);
	ihost_write(l, IHOST_EN_EXT_BUS_TIMEOUT, 1ULL);

	/* Map all 4 program segments to our code_phys buffer (matching dsp.c split) */
	v = ((u64)l->code_phys << 32) | (u64)l->code_phys;
	ihost_write(l, IHOST_PRG_BASE_ADDR, v);
	ihost_write(l, IHOST_PRG_BASE_34_ADDR, v);
	ihost_write(l, IHOST_PRG_BASE2_ACTIV,
		    (((u64)(0xE0800u >> 10)) << 48) |
		    (((u64)(0xE0000u >> 10)) << 32) |
		    (((u64)(0x01000u >> 10)) << 16) | 1ULL);

	/* Map external SDRAM data16/data24 to our data_phys buffer */
	v = ((u64)l->data_phys << 32) | (u64)l->data_phys;
	ihost_write(l, IHOST_DATA_EXT_BUS_BASE, v);
	ihost_write(l, IHOST_DATA_EXT_BUS_BASE2, v);
	ihost_write(l, IHOST_DATA_EXT_BUS_BASE3, v);
	ihost_write(l, IHOST_DATA_EXT_BUS_BASE4, v);

	v = ((u64)(l->data_phys + DATA_BUF_SIZE - 1) << 32) |
	    (u64)(l->data_phys + DATA_BUF_SIZE - 1);
	ihost_write(l, IHOST_DATA_TOP_16_24, v);
	ihost_write(l, IHOST_DATA_TOP2_16_24, v);
	ihost_write(l, IHOST_DATA_TOP3_16_24, v);
	ihost_write(l, IHOST_DATA_TOP4_16_24, v);
	ihost_write(l, IHOST_DATA_TOP_CHK, 1ULL);
	ihost_write(l, IHOST_DATA_BASE2_ACTIV, 1ULL);

	/* MMIO window */
	ihost_write(l, IHOST_EXT_MMIO_BASE_TOP, ((u64)0x80100000ULL << 32) | 0x801C0FFFULL);

	/* Enable L1+L2 I-cache + perfmeter, clear counters & flush caches */
	ihost_write(l, IHOST_INST_BURST_SZ, 2ULL);
	ihost_write(l, IHOST_ICACHE_MODE, 0x7ULL); /* PERFMETER | L2 | L1 */
	ihost_write(l, IHOST_CLEAR_PERFMETER, 1ULL);
	ihost_write(l, IHOST_CLEAR_PERFMETER, 0ULL);
	ihost_write(l, IHOST_ICACHE_FLUSH, 1ULL);
	udelay(50);
	writew(7, l->base + OFF_DCACHE_CMD); /* DCACHE_CMD_FLUSH */
	/* All 8 TCM RAM blocks as XRAM (0xFFFF) */
	writew(0xFFFF, l->base + OFF_CFG_DATA_MEM);
	udelay(50);
}

static ssize_t status_read(struct file *f, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct mmdsp_lab *l = f->private_data;
	char *buf;
	int len = 0, i;
	ssize_t ret;

	buf = kmalloc(2048, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	mutex_lock(&l->lock);
	len += scnprintf(buf + len, 2048 - len,
			 "SIA MMDSP+ @ 0x%08x (code_phys=%pad data_phys=%pad)\n",
			 SIA_PHYS_BASE, &l->code_phys, &l->data_phys);
	len += scnprintf(buf + len, 2048 - len,
			 "ident=0x%04x identx=%04x %04x %04x %04x pwr=0x%04x gatedclk=0x%04x\n",
			 readw(l->base + H_IDENT),
			 readw(l->base + H_IDENTX(0)), readw(l->base + H_IDENTX(1)),
			 readw(l->base + H_IDENTX(2)), readw(l->base + H_IDENTX(3)),
			 readw(l->base + H_PWR), readw(l->base + H_GATEDCLK));
	len += scnprintf(buf + len, 2048 - len,
			 "ubkcmd=0x%04x clockcmd=0x%04x softreset=0x%04x icache_mode=0x%llx state=0x%llx\n",
			 readw(l->base + H_EMUL_UBKCMD), readw(l->base + H_EMUL_CLOCKCMD),
			 readw(l->base + H_SOFTRESET),
			 ihost_read(l, IHOST_ICACHE_MODE),
			 ihost_read(l, IHOST_ICACHE_STATE));
	len += scnprintf(buf + len, 2048 - len,
			 "hits=0x%016llx misses=0x%016llx prg_base=0x%016llx prg_act=0x%016llx\n",
			 ihost_read(l, IHOST_PERF_HIT),
			 ihost_read(l, IHOST_PERF_MISS),
			 ihost_read(l, IHOST_PRG_BASE_ADDR),
			 ihost_read(l, IHOST_PRG_BASE2_ACTIV));
	len += scnprintf(buf + len, 2048 - len,
			 "timer0=0x%04x%04x stbus_id=0x%llx icache_flush=0x%llx last_run_ns=%llu\n",
			 readw(l->base + OFF_TIMER0_MSB), readw(l->base + OFF_TIMER0_LSB),
			 ihost_read(l, IHOST_STBUS_ID_CONF),
			 ihost_read(l, IHOST_ICACHE_FLUSH),
			 l->last_run_ns);
	len += scnprintf(buf + len, 2048 - len, "xram[0..15]:");
	for (i = 0; i < 16; i++)
		len += scnprintf(buf + len, 2048 - len, " %06x",
				 readl(l->base + OFF_MEM24 + i * 4) & 0xFFFFFFu);
	len += scnprintf(buf + len, 2048 - len, "\n");
	mutex_unlock(&l->lock);

	ret = simple_read_from_buffer(ubuf, count, ppos, buf, len);
	kfree(buf);
	return ret;
}

static const struct file_operations status_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = status_read,
	.llseek = default_llseek,
};

static ssize_t code_read(struct file *f, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct mmdsp_lab *l = f->private_data;

	return simple_read_from_buffer(ubuf, count, ppos, l->code_virt, CODE_BUF_SIZE);
}

static ssize_t code_write(struct file *f, const char __user *ubuf, size_t count, loff_t *ppos)
{
	struct mmdsp_lab *l = f->private_data;
	size_t n;

	if (*ppos >= CODE_BUF_SIZE)
		return -ENOSPC;
	n = min_t(size_t, count, CODE_BUF_SIZE - *ppos);
	mutex_lock(&l->lock);
	if (copy_from_user((u8 *)l->code_virt + *ppos, ubuf, n)) {
		mutex_unlock(&l->lock);
		return -EFAULT;
	}
	wmb();
	ihost_write(l, IHOST_ICACHE_FLUSH, 1ULL);
	mutex_unlock(&l->lock);
	*ppos += n;
	return n;
}

static const struct file_operations code_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = code_read,
	.write = code_write,
	.llseek = default_llseek,
};

static ssize_t xram_read(struct file *f, char __user *ubuf, size_t count, loff_t *ppos)
{
	struct mmdsp_lab *l = f->private_data;
	u32 *tmp;
	int i;
	ssize_t ret;

	if (*ppos >= 4096)
		return 0;
	tmp = kmalloc(4096, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	mutex_lock(&l->lock);
	for (i = 0; i < 1024; i++)
		tmp[i] = readl(l->base + OFF_MEM24 + i * 4);
	mutex_unlock(&l->lock);
	ret = simple_read_from_buffer(ubuf, count, ppos, tmp, 4096);
	kfree(tmp);
	return ret;
}

static ssize_t xram_write(struct file *f, const char __user *ubuf, size_t count, loff_t *ppos)
{
	struct mmdsp_lab *l = f->private_data;
	u32 *tmp;
	size_t n, i;

	if (*ppos >= 4096 || (*ppos & 3))
		return -EINVAL;
	n = min_t(size_t, count, 4096 - *ppos) & ~3u;
	if (!n)
		return -EINVAL;
	tmp = kmalloc(n, GFP_KERNEL);
	if (!tmp)
		return -ENOMEM;
	if (copy_from_user(tmp, ubuf, n)) {
		kfree(tmp);
		return -EFAULT;
	}
	mutex_lock(&l->lock);
	for (i = 0; i < n / 4; i++)
		writel(tmp[i], l->base + OFF_MEM24 + *ppos + i * 4);
	wmb();
	mutex_unlock(&l->lock);
	kfree(tmp);
	*ppos += n;
	return n;
}

static const struct file_operations xram_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = xram_read,
	.write = xram_write,
	.llseek = default_llseek,
};

static ssize_t ctrl_write(struct file *f, const char __user *ubuf, size_t count, loff_t *ppos)
{
	struct mmdsp_lab *l = f->private_data;
	char cmd[64];
	size_t n = min_t(size_t, count, sizeof(cmd) - 1);
	unsigned int val = 0;

	if (copy_from_user(cmd, ubuf, n))
		return -EFAULT;
	cmd[n] = '\0';
	while (n > 0 && (cmd[n - 1] == '\n' || cmd[n - 1] == '\r' || cmd[n - 1] == ' '))
		cmd[--n] = '\0';

	mutex_lock(&l->lock);
	if (!strcmp(cmd, "reset")) {
		mmdsp_reset_and_cfg(l);
	} else if (!strcmp(cmd, "hardreset")) {
		mmdsp_stop(l);
		regulator_disable(l->reg_mmdsp);
		udelay(200);
		if (regulator_enable(l->reg_mmdsp))
			pr_err("mmdsp_lab: regulator re-enable failed\n");
		udelay(50);
		mmdsp_reset_and_cfg(l);
	} else if (!strcmp(cmd, "stop")) {
		mmdsp_stop(l);
	} else if (!strcmp(cmd, "start")) {
		mmdsp_start(l);
	} else if (!strcmp(cmd, "clear_xram")) {
		int i;

		for (i = 0; i < 1024; i++)
			writel(0, l->base + OFF_MEM24 + i * 4);
	} else if (sscanf(cmd, "step %u", &val) == 1) {
		unsigned int i;
		u16 ubk = readw(l->base + H_EMUL_UBKCMD);

		writew(ubk | BIT(3), l->base + H_EMUL_UBKCMD);
		for (i = 0; i < val && i < 10000; i++) {
			writew(1, l->base + H_EMUL_STEPCMD);
			udelay(2);
		}
	} else if (sscanf(cmd, "run_us %u", &val) == 1) {
		ktime_t t0, t1;

		val = min_t(unsigned int, val, 1000000u);
		ihost_write(l, IHOST_CLEAR_PERFMETER, 1ULL);
		ihost_write(l, IHOST_CLEAR_PERFMETER, 0ULL);
		t0 = ktime_get();
		mmdsp_start(l);
		if (val >= 10000)
			msleep(val / 1000);
		else
			udelay(val);
		writew(0, l->base + H_EMUL_UBKCMD);
		writew(1, l->base + H_EMUL_CLOCKCMD);
		t1 = ktime_get();
		udelay(20);
		l->last_run_ns = ktime_to_ns(ktime_sub(t1, t0));
	} else {
		mutex_unlock(&l->lock);
		return -EINVAL;
	}
	mutex_unlock(&l->lock);
	return count;
}

static const struct file_operations ctrl_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = ctrl_write,
};

static int __init mmdsp_lab_init(void)
{
	struct mmdsp_lab *l;
	int ret;

	l = kzalloc(sizeof(*l), GFP_KERNEL);
	if (!l)
		return -ENOMEM;
	mutex_init(&l->lock);

	l->cm_dev = bus_find_device_by_name(&platform_bus_type, NULL, "soc:db8500-cm");
	if (!l->cm_dev) {
		pr_err("mmdsp_lab: soc:db8500-cm device not found\n");
		ret = -ENODEV;
		goto err_free;
	}

	l->reg_mmdsp = regulator_get(l->cm_dev, "sia-mmdsp");
	if (IS_ERR(l->reg_mmdsp)) {
		ret = PTR_ERR(l->reg_mmdsp);
		pr_err("mmdsp_lab: regulator_get(sia-mmdsp) failed: %d\n", ret);
		goto err_dev;
	}

	ret = regulator_enable(l->reg_mmdsp);
	if (ret) {
		pr_err("mmdsp_lab: regulator_enable(sia-mmdsp) failed: %d\n", ret);
		goto err_reg;
	}

	l->base = ioremap(SIA_PHYS_BASE, SIA_MAP_SIZE);
	if (!l->base) {
		ret = -ENOMEM;
		goto err_dis;
	}

	l->code_virt = dma_alloc_coherent(l->cm_dev, CODE_BUF_SIZE, &l->code_phys, GFP_KERNEL);
	if (!l->code_virt) {
		ret = -ENOMEM;
		goto err_iounmap;
	}
	l->data_virt = dma_alloc_coherent(l->cm_dev, DATA_BUF_SIZE, &l->data_phys, GFP_KERNEL);
	if (!l->data_virt) {
		ret = -ENOMEM;
		goto err_code;
	}

	mmdsp_reset_and_cfg(l);

	pr_info("mmdsp_lab: SIA MMDSP+ ready! ident=0x%04x identx=%04x %04x %04x %04x code_phys=%pad\n",
		readw(l->base + H_IDENT),
		readw(l->base + H_IDENTX(0)), readw(l->base + H_IDENTX(1)),
		readw(l->base + H_IDENTX(2)), readw(l->base + H_IDENTX(3)),
		&l->code_phys);

	l->dir = debugfs_create_dir("mmdsp_lab", NULL);
	debugfs_create_file("status", 0444, l->dir, l, &status_fops);
	debugfs_create_file("code", 0644, l->dir, l, &code_fops);
	debugfs_create_file("xram", 0644, l->dir, l, &xram_fops);
	debugfs_create_file("ctrl", 0200, l->dir, l, &ctrl_fops);

	g_lab = l;
	return 0;

err_code:
	dma_free_coherent(l->cm_dev, CODE_BUF_SIZE, l->code_virt, l->code_phys);
err_iounmap:
	iounmap(l->base);
err_dis:
	regulator_disable(l->reg_mmdsp);
err_reg:
	regulator_put(l->reg_mmdsp);
err_dev:
	put_device(l->cm_dev);
err_free:
	kfree(l);
	return ret;
}

static void __exit mmdsp_lab_exit(void)
{
	struct mmdsp_lab *l = g_lab;

	if (!l)
		return;
	debugfs_remove_recursive(l->dir);
	mmdsp_stop(l);
	writew(1, l->base + H_SOFTRESET);
	udelay(20);
	dma_free_coherent(l->cm_dev, DATA_BUF_SIZE, l->data_virt, l->data_phys);
	dma_free_coherent(l->cm_dev, CODE_BUF_SIZE, l->code_virt, l->code_phys);
	iounmap(l->base);
	regulator_disable(l->reg_mmdsp);
	regulator_put(l->reg_mmdsp);
	put_device(l->cm_dev);
	kfree(l);
	g_lab = NULL;
	pr_info("mmdsp_lab: SIA MMDSP+ cleanly powered down\n");
}

module_init(mmdsp_lab_init);
module_exit(mmdsp_lab_exit);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DB8500 SIA MMDSP+ 64-bit VLIW bare-metal lab");

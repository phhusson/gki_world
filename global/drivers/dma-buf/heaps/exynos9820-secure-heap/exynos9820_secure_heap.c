// SPDX-License-Identifier: GPL-2.0
/*
 * Exynos9820 secure DMA-BUF heaps (PPMPU)
 *
 * Backs secure video decoder buffers (vfw_heap, vstream_heap, vframe_heap,
 * vscaler_heap) with no-map reserved-memory carveouts managed via gen_pool
 * (eliminating kernel linear-map aliases and speculative-read SErrors) and
 * protects/unprotects them in the secure monitor via
 * SMC_DRM_PPMP_PROT / SMC_DRM_PPMP_UNPROT.
 */

#define pr_fmt(fmt) "exynos9820_secure_heap: " fmt

#include <linux/arm-smccc.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/err.h>
#include <linux/genalloc.h>
#include <linux/log2.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_reserved_mem.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <asm/cacheflush.h>

#ifdef MODULE
static inline void exynos_dcache_clean_inval(unsigned long start,
					     unsigned long end)
{
	u64 ctr, line_size, addr;

	asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
	line_size = 4UL << ((ctr >> 16) & 0xf);
	addr = start & ~(line_size - 1);
	for (; addr < end; addr += line_size)
		asm volatile("dc civac, %0" :: "r"(addr) : "memory");
	asm volatile("dsb sy" ::: "memory");
}
#else
#define exynos_dcache_clean_inval(start, end) \
	dcache_clean_inval_poc((start), (end))
#endif

#define EXYNOS_SVP_IOC_MAGIC		'S'

struct exynos_svp_buf_info {
	s32 fd;
	u32 prot_id;
	u32 iova;
	u32 size;
	u64 phys;
};

struct exynos_svp_staging_info {
	u64 phys;
	u32 size;
	u32 pad;
};

#define EXYNOS_SVP_IOC_GET_INFO		_IOWR(EXYNOS_SVP_IOC_MAGIC, 1, struct exynos_svp_buf_info)
#define EXYNOS_SVP_IOC_ALLOC_STAGING	_IOWR(EXYNOS_SVP_IOC_MAGIC, 2, struct exynos_svp_staging_info)
#define EXYNOS_SVP_IOC_FLUSH_STAGING	_IOW(EXYNOS_SVP_IOC_MAGIC, 3, struct exynos_svp_staging_info)

#define ION_SECURE_DMA_BASE		0x80000000UL
#define ION_SECURE_DMA_END		0xd8000000UL

#define SMC_DRM_PPMP_PROT		0x82002110
#define SMC_DRM_PPMP_UNPROT		0x82002111

#define DRMDRV_OK			0

/* Matches vendor struct ion_buffer_prot_info ABI */
struct exynos_buffer_prot_info {
	u32 chunk_count;
	u32 dma_addr;
	u32 flags;
	u32 chunk_size;
	u64 bus_address;
};

struct exynos_secure_heap_desc {
	const char *rmem_name;
	const char *heap_name;
	unsigned int prot_id;
	unsigned int prot_align;
};

static const struct exynos_secure_heap_desc exynos_secure_heaps[] = {
	{ "vstream_cma", "vstream_heap", 3, SZ_64K },
	{ "vframe_mem",  "vframe_heap",  5, SZ_64K },
	{ "vscaler_mem", "vscaler_heap", 6, SZ_64K },
};

/* Shared secure IOVA pool across all protected heaps */
static struct gen_pool *g_iova_pool;
static DEFINE_SPINLOCK(g_iova_lock);

struct exynos_secure_heap {
	struct dma_heap *heap;
	struct gen_pool *phys_pool;
	spinlock_t phys_lock;
	phys_addr_t phys_base;
	size_t phys_size;
	const char *name;
	unsigned int prot_id;
	unsigned int prot_align;
};

struct exynos_secure_buffer {
	struct exynos_secure_heap *heap;
	struct list_head attachments;
	struct mutex lock;
	unsigned long len;
	phys_addr_t phys;
	u32 sec_iova;
	struct exynos_buffer_prot_info *protdesc;
	bool protected;
};

struct exynos_secure_attachment {
	struct device *dev;
	struct sg_table table;
	struct list_head list;
};

static int exynos_secure_phys_alloc(struct exynos_secure_heap *sheap,
				    unsigned long size, phys_addr_t *out_phys)
{
	unsigned long addr;

	spin_lock(&sheap->phys_lock);
	addr = gen_pool_alloc(sheap->phys_pool, size);
	spin_unlock(&sheap->phys_lock);
	if (!addr)
		return -ENOMEM;

	*out_phys = (phys_addr_t)addr;
	return 0;
}

static void exynos_secure_phys_free(struct exynos_secure_heap *sheap,
				    phys_addr_t phys, unsigned long size)
{
	spin_lock(&sheap->phys_lock);
	gen_pool_free(sheap->phys_pool, (unsigned long)phys, size);
	spin_unlock(&sheap->phys_lock);
}

static int exynos_secure_iova_alloc(unsigned long size, u32 *out_iova)
{
	unsigned long addr;

	spin_lock(&g_iova_lock);
	addr = gen_pool_alloc(g_iova_pool, size);
	spin_unlock(&g_iova_lock);
	if (!addr)
		return -ENOMEM;

	*out_iova = (u32)addr;
	return 0;
}

static void exynos_secure_iova_free(u32 iova, unsigned long size)
{
	spin_lock(&g_iova_lock);
	gen_pool_free(g_iova_pool, iova, size);
	spin_unlock(&g_iova_lock);
}

static int exynos_secure_attach(struct dma_buf *dmabuf,
				struct dma_buf_attachment *attachment)
{
	struct exynos_secure_buffer *buffer = dmabuf->priv;
	struct exynos_secure_attachment *a;
	int ret;

	a = kzalloc(sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;

	ret = sg_alloc_table(&a->table, 1, GFP_KERNEL);
	if (ret) {
		kfree(a);
		return ret;
	}

	sg_dma_address(a->table.sgl) = buffer->sec_iova;
	sg_dma_len(a->table.sgl) = buffer->len;

	a->dev = attachment->dev;
	INIT_LIST_HEAD(&a->list);
	attachment->priv = a;

	mutex_lock(&buffer->lock);
	list_add(&a->list, &buffer->attachments);
	mutex_unlock(&buffer->lock);

	return 0;
}

static void exynos_secure_detach(struct dma_buf *dmabuf,
				 struct dma_buf_attachment *attachment)
{
	struct exynos_secure_buffer *buffer = dmabuf->priv;
	struct exynos_secure_attachment *a = attachment->priv;

	mutex_lock(&buffer->lock);
	list_del(&a->list);
	mutex_unlock(&buffer->lock);

	sg_free_table(&a->table);
	kfree(a);
}

static struct sg_table *
exynos_secure_map_dma_buf(struct dma_buf_attachment *attachment,
			  enum dma_data_direction direction)
{
	struct exynos_secure_attachment *a = attachment->priv;

	return &a->table;
}

static void exynos_secure_unmap_dma_buf(struct dma_buf_attachment *attachment,
					struct sg_table *table,
					enum dma_data_direction direction)
{
}

static int exynos_secure_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	return -EACCES;
}

static void exynos_secure_release(struct dma_buf *dmabuf)
{
	struct exynos_secure_buffer *buffer = dmabuf->priv;
	struct exynos_secure_heap *sheap = buffer->heap;
	struct arm_smccc_res res = {};

	if (buffer->protected) {
		arm_smccc_smc(SMC_DRM_PPMP_UNPROT,
			      virt_to_phys(buffer->protdesc), 0, 0, 0, 0, 0, 0,
			      &res);
		if (res.a0 != DRMDRV_OK) {
			pr_err("%s: PPMP_UNPROT failed: a0=0x%lx id=%u iova=0x%x phys=%pa len=0x%lx\n",
			       sheap->name, res.a0, sheap->prot_id,
			       buffer->sec_iova, &buffer->phys, buffer->len);
			/* Do not return still-protected memory/IOVA to pool */
			kfree(buffer);
			return;
		}
		pr_info("%s: PPMP_UNPROT ok: id=%u iova=0x%x phys=%pa len=0x%lx\n",
			sheap->name, sheap->prot_id, buffer->sec_iova,
			&buffer->phys, buffer->len);
		buffer->protected = false;
	}

	if (buffer->sec_iova)
		exynos_secure_iova_free(buffer->sec_iova, buffer->len);
	if (buffer->protdesc)
		kfree(buffer->protdesc);
	if (buffer->phys)
		exynos_secure_phys_free(sheap, buffer->phys, buffer->len);
	kfree(buffer);
}

static const struct dma_buf_ops exynos_secure_buf_ops = {
	.attach = exynos_secure_attach,
	.detach = exynos_secure_detach,
	.map_dma_buf = exynos_secure_map_dma_buf,
	.unmap_dma_buf = exynos_secure_unmap_dma_buf,
	.release = exynos_secure_release,
	.mmap = exynos_secure_mmap,
};

struct exynos_svp_file {
	void *staging_va;
	phys_addr_t staging_pa;
	size_t staging_size;
	struct mutex lock;
};

static int exynos_svp_open(struct inode *inode, struct file *file)
{
	struct exynos_svp_file *sf;

	sf = kzalloc(sizeof(*sf), GFP_KERNEL);
	if (!sf)
		return -ENOMEM;
	mutex_init(&sf->lock);
	file->private_data = sf;
	return 0;
}

static int exynos_svp_release(struct inode *inode, struct file *file)
{
	struct exynos_svp_file *sf = file->private_data;

	if (sf->staging_va)
		free_pages_exact(sf->staging_va, sf->staging_size);
	kfree(sf);
	return 0;
}

static int exynos_svp_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct exynos_svp_file *sf = file->private_data;
	unsigned long size = vma->vm_end - vma->vm_start;

	if (!sf->staging_va || size > sf->staging_size)
		return -EINVAL;
	return remap_pfn_range(vma, vma->vm_start,
			       sf->staging_pa >> PAGE_SHIFT,
			       size, vma->vm_page_prot);
}

static long exynos_svp_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct exynos_svp_file *sf = file->private_data;

	switch (cmd) {
	case EXYNOS_SVP_IOC_GET_INFO: {
		struct exynos_svp_buf_info info;
		struct exynos_secure_buffer *buf;
		struct dma_buf *dmabuf;

		if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
			return -EFAULT;
		dmabuf = dma_buf_get(info.fd);
		if (IS_ERR(dmabuf))
			return PTR_ERR(dmabuf);
		if (dmabuf->ops != &exynos_secure_buf_ops) {
			dma_buf_put(dmabuf);
			return -EINVAL;
		}
		buf = dmabuf->priv;
		info.phys = buf->phys;
		info.iova = buf->sec_iova;
		info.size = buf->len;
		info.prot_id = buf->heap->prot_id;
		dma_buf_put(dmabuf);
		if (copy_to_user((void __user *)arg, &info, sizeof(info)))
			return -EFAULT;
		return 0;
	}
	case EXYNOS_SVP_IOC_ALLOC_STAGING: {
		struct exynos_svp_staging_info st;
		size_t sz;

		if (copy_from_user(&st, (void __user *)arg, sizeof(st)))
			return -EFAULT;
		sz = PAGE_ALIGN(st.size);
		if (!sz || sz > SZ_8M)
			return -EINVAL;
		mutex_lock(&sf->lock);
		if (sf->staging_va)
			free_pages_exact(sf->staging_va, sf->staging_size);
		sf->staging_va = alloc_pages_exact(sz, GFP_KERNEL | GFP_DMA32 | __GFP_ZERO);
		if (!sf->staging_va) {
			sf->staging_size = 0;
			mutex_unlock(&sf->lock);
			return -ENOMEM;
		}
		sf->staging_size = sz;
		sf->staging_pa = virt_to_phys(sf->staging_va);
		st.phys = sf->staging_pa;
		st.size = sz;
		mutex_unlock(&sf->lock);
		if (copy_to_user((void __user *)arg, &st, sizeof(st)))
			return -EFAULT;
		return 0;
	}
	case EXYNOS_SVP_IOC_FLUSH_STAGING: {
		struct exynos_svp_staging_info st;
		size_t sz;

		if (copy_from_user(&st, (void __user *)arg, sizeof(st)))
			return -EFAULT;
		mutex_lock(&sf->lock);
		if (!sf->staging_va) {
			mutex_unlock(&sf->lock);
			return -EINVAL;
		}
		sz = st.size && st.size <= sf->staging_size ? st.size : sf->staging_size;
		exynos_dcache_clean_inval((unsigned long)sf->staging_va,
					  (unsigned long)sf->staging_va + sz);
		mutex_unlock(&sf->lock);
		return 0;
	}
	default:
		return -ENOTTY;
	}
}

static const struct file_operations exynos_svp_fops = {
	.owner = THIS_MODULE,
	.open = exynos_svp_open,
	.release = exynos_svp_release,
	.mmap = exynos_svp_mmap,
	.unlocked_ioctl = exynos_svp_ioctl,
};

static struct miscdevice exynos_svp_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "exynos_svp",
	.fops = &exynos_svp_fops,
};


static struct dma_buf *exynos_secure_allocate(struct dma_heap *heap,
					      unsigned long len,
					      u32 fd_flags,
					      u64 heap_flags)
{
	struct exynos_secure_heap *sheap = dma_heap_get_drvdata(heap);
	struct exynos_secure_buffer *buffer;
	struct exynos_buffer_prot_info *protdesc;
	struct dma_buf_export_info exp_info = {};
	struct arm_smccc_res res = {};
	struct dma_buf *dmabuf;
	unsigned long aligned_len;
	int ret;

	aligned_len = ALIGN(len, sheap->prot_align);
	if (!aligned_len)
		return ERR_PTR(-EINVAL);

	buffer = kzalloc(sizeof(*buffer), GFP_KERNEL);
	if (!buffer)
		return ERR_PTR(-ENOMEM);

	INIT_LIST_HEAD(&buffer->attachments);
	mutex_init(&buffer->lock);
	buffer->heap = sheap;
	buffer->len = aligned_len;

	ret = exynos_secure_phys_alloc(sheap, aligned_len, &buffer->phys);
	if (ret)
		goto err_free_buf;

	protdesc = kzalloc(sizeof(*protdesc), GFP_KERNEL);
	if (!protdesc) {
		ret = -ENOMEM;
		goto err_release_phys;
	}
	buffer->protdesc = protdesc;

	ret = exynos_secure_iova_alloc(aligned_len, &buffer->sec_iova);
	if (ret)
		goto err_free_protdesc;

	protdesc->chunk_count = 1;
	protdesc->dma_addr = buffer->sec_iova;
	protdesc->flags = sheap->prot_id;
	protdesc->chunk_size = aligned_len;
	protdesc->bus_address = buffer->phys;
	exynos_dcache_clean_inval((unsigned long)protdesc,
				  (unsigned long)protdesc + sizeof(*protdesc));

	arm_smccc_smc(SMC_DRM_PPMP_PROT, virt_to_phys(protdesc),
		      0, 0, 0, 0, 0, 0, &res);
	if (res.a0 != DRMDRV_OK) {
		pr_err("%s: PPMP_PROT failed: a0=0x%lx id=%u iova=0x%x phys=%pa len=0x%lx\n",
		       sheap->name, res.a0, sheap->prot_id, buffer->sec_iova,
		       &buffer->phys, aligned_len);
		ret = -EACCES;
		goto err_free_iova;
	}
	buffer->protected = true;
	pr_info("%s: PPMP_PROT ok: id=%u iova=0x%x phys=%pa len=0x%lx\n",
		sheap->name, sheap->prot_id, buffer->sec_iova,
		&buffer->phys, aligned_len);

	exp_info.exp_name = dma_heap_get_name(heap);
	exp_info.ops = &exynos_secure_buf_ops;
	exp_info.size = buffer->len;
	exp_info.flags = fd_flags;
	exp_info.priv = buffer;
	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		ret = PTR_ERR(dmabuf);
		goto err_unprot;
	}

	return dmabuf;

err_unprot:
	arm_smccc_smc(SMC_DRM_PPMP_UNPROT, virt_to_phys(protdesc),
		      0, 0, 0, 0, 0, 0, &res);
	if (res.a0 != DRMDRV_OK) {
		pr_err("%s: PPMP_UNPROT rollback failed: a0=0x%lx\n",
		       sheap->name, res.a0);
		kfree(buffer);
		return ERR_PTR(ret);
	}
err_free_iova:
	exynos_secure_iova_free(buffer->sec_iova, aligned_len);
err_free_protdesc:
	kfree(protdesc);
err_release_phys:
	exynos_secure_phys_free(sheap, buffer->phys, aligned_len);
err_free_buf:
	kfree(buffer);
	return ERR_PTR(ret);
}

static const struct dma_heap_ops exynos_secure_heap_ops = {
	.allocate = exynos_secure_allocate,
};

static int __init exynos_secure_register_one(const struct exynos_secure_heap_desc *desc)
{
	struct dma_heap_export_info exp_info = {};
	struct exynos_secure_heap *sheap;
	struct reserved_mem *rmem;
	struct device_node *np;

	np = of_find_node_by_name(NULL, desc->rmem_name);
	if (!np) {
		pr_info("no %s reserved-memory node found, skipping %s\n",
			desc->rmem_name, desc->heap_name);
		return 0;
	}
	rmem = of_reserved_mem_lookup(np);
	of_node_put(np);
	if (!rmem || !rmem->size) {
		pr_err("failed to look up %s reserved-memory\n", desc->rmem_name);
		return -ENODEV;
	}

	sheap = kzalloc(sizeof(*sheap), GFP_KERNEL);
	if (!sheap)
		return -ENOMEM;

	sheap->name = desc->heap_name;
	sheap->phys_base = rmem->base;
	sheap->phys_size = rmem->size;
	sheap->prot_id = desc->prot_id;
	sheap->prot_align = desc->prot_align;
	spin_lock_init(&sheap->phys_lock);

	sheap->phys_pool = gen_pool_create(ilog2(desc->prot_align), -1);
	if (!sheap->phys_pool) {
		kfree(sheap);
		return -ENOMEM;
	}
	if (gen_pool_add(sheap->phys_pool, sheap->phys_base,
			 sheap->phys_size, -1)) {
		gen_pool_destroy(sheap->phys_pool);
		kfree(sheap);
		return -ENOMEM;
	}

	exp_info.name = desc->heap_name;
	exp_info.ops = &exynos_secure_heap_ops;
	exp_info.priv = sheap;

	sheap->heap = dma_heap_add(&exp_info);
	if (IS_ERR(sheap->heap)) {
		int ret = PTR_ERR(sheap->heap);

		gen_pool_destroy(sheap->phys_pool);
		kfree(sheap);
		return ret;
	}

	pr_info("registered /dev/dma_heap/%s (no-map %pa+0x%zx, prot_id=%u, align=0x%x)\n",
		desc->heap_name, &sheap->phys_base, sheap->phys_size,
		sheap->prot_id, sheap->prot_align);
	return 0;
}

static int __init exynos9820_secure_heap_init(void)
{
	int i, registered = 0, ret;

	g_iova_pool = gen_pool_create(PAGE_SHIFT, -1);
	if (!g_iova_pool)
		return -ENOMEM;
	if (gen_pool_add(g_iova_pool, ION_SECURE_DMA_BASE,
			 ION_SECURE_DMA_END - ION_SECURE_DMA_BASE, -1)) {
		gen_pool_destroy(g_iova_pool);
		g_iova_pool = NULL;
		return -ENOMEM;
	}

	for (i = 0; i < ARRAY_SIZE(exynos_secure_heaps); i++) {
		ret = exynos_secure_register_one(&exynos_secure_heaps[i]);
		if (ret == 0)
			registered++;
		else
			pr_err("failed to register %s: %d\n",
			       exynos_secure_heaps[i].heap_name, ret);
	}

	if (!registered) {
		gen_pool_destroy(g_iova_pool);
		g_iova_pool = NULL;
		return -ENODEV;
	}

	ret = misc_register(&exynos_svp_misc);
	if (ret)
		pr_err("failed to register /dev/exynos_svp: %d\n", ret);
	else
		pr_info("registered /dev/exynos_svp\n");

	return 0;
}
module_init(exynos9820_secure_heap_init);

MODULE_DESCRIPTION("Exynos9820 Secure DMA-BUF Heaps (PPMPU)");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
MODULE_IMPORT_NS("DMA_BUF_HEAP");

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos9820 NPU GEM DMA & PRIME dma-buf support.
 */

#include <linux/dma-buf.h>
#include <linux/limits.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>
#include <drm/drm_utils.h>

#include "exynos_npu.h"

#define EXYNOS_NPU_MAX_BO_SIZE		(128ULL * 1024 * 1024)
/*
 * ARM Cortex-M7 maps 0xE0000000-0xFFFFFFFF to its internal Private Peripheral
 * Bus (PPB), so NPU firmware/DMA buffers must stay below 0xE0000000.
 * Requesting at least 2 pages ensures dma_alloc_wc() allocates from low CMA
 * rather than a single order-0 page from upper ZONE_DMA32.
 */
#define EXYNOS_NPU_MAX_DMA_ADDR		0xE0000000ULL

struct drm_gem_object *
exynos_npu_prime_import_sg_table(struct drm_device *dev,
				 struct dma_buf_attachment *attach,
				 struct sg_table *sgt)
{
	struct drm_gem_object *obj;
	struct drm_gem_dma_object *dma_obj;

	obj = drm_gem_dma_prime_import_sg_table(dev, attach, sgt);
	if (IS_ERR(obj))
		return obj;

	dma_obj = to_drm_gem_dma_obj(obj);
	if ((u64)dma_obj->dma_addr + obj->size > EXYNOS_NPU_MAX_DMA_ADDR) {
		drm_err(dev, "imported dma-buf outside NPU DMA window (%pad + %zu)\n",
			&dma_obj->dma_addr, obj->size);
		drm_gem_object_put(obj);
		return ERR_PTR(-ERANGE);
	}

	return obj;
}

int exynos_npu_ioctl_bo_create(struct drm_device *ddev, void *data,
			       struct drm_file *file)
{
	struct drm_exynos_npu_bo_create *args = data;
	struct drm_gem_dma_object *dma_obj;
	u32 handle = 0;
	int cookie, ret;

	if (!args->size || args->size > EXYNOS_NPU_MAX_BO_SIZE || args->flags)
		return -EINVAL;

	if (!drm_dev_enter(ddev, &cookie))
		return -ENODEV;

	dma_obj = drm_gem_dma_create(ddev, max_t(size_t, args->size, 2 * PAGE_SIZE));
	if (IS_ERR(dma_obj)) {
		ret = PTR_ERR(dma_obj);
		goto out_exit;
	}
	if ((u64)dma_obj->dma_addr + dma_obj->base.size > EXYNOS_NPU_MAX_DMA_ADDR) {
		drm_err(ddev, "allocated BO outside Cortex-M7 DMA window (%pad + %zu)\n",
			&dma_obj->dma_addr, dma_obj->base.size);
		drm_gem_object_put(&dma_obj->base);
		ret = -ERANGE;
		goto out_exit;
	}

	ret = drm_gem_create_mmap_offset(&dma_obj->base);
	if (ret) {
		drm_gem_object_put(&dma_obj->base);
		goto out_exit;
	}

	ret = drm_gem_handle_create(file, &dma_obj->base, &handle);
	if (ret) {
		drm_gem_object_put(&dma_obj->base);
		goto out_exit;
	}

	args->size = dma_obj->base.size;
	args->handle = handle;
	args->dma_addr = (u64)dma_obj->dma_addr;
	args->mmap_offset = drm_vma_node_offset_addr(&dma_obj->base.vma_node);

	/* Drop initial allocation reference; handle now holds its own ref */
	drm_gem_object_put(&dma_obj->base);

out_exit:
	drm_dev_exit(cookie);
	return ret;
}

int exynos_npu_ioctl_bo_info(struct drm_device *ddev, void *data,
			     struct drm_file *file)
{
	struct drm_exynos_npu_bo_info *args = data;
	struct drm_gem_object *obj;
	struct drm_gem_dma_object *dma_obj;
	int ret = 0;

	obj = drm_gem_object_lookup(file, args->handle);
	if (!obj)
		return -ENOENT;

	dma_obj = to_drm_gem_dma_obj(obj);
	args->size = obj->size;
	args->dma_addr = (u64)dma_obj->dma_addr;
	args->flags = obj->import_attach ? DRM_EXYNOS_NPU_BO_IMPORTED : 0;

	if (!obj->import_attach) {
		ret = drm_gem_create_mmap_offset(obj);
		if (!ret)
			args->mmap_offset = drm_vma_node_offset_addr(&obj->vma_node);
	} else {
		args->mmap_offset = 0;
	}

	drm_gem_object_put(obj);
	return ret;
}

int exynos_npu_ioctl_bo_wait(struct drm_device *ddev, void *data,
			     struct drm_file *file)
{
	struct drm_exynos_npu_bo_wait *args = data;
	unsigned long timeout;
	int cookie, ret;

	if (args->flags)
		return -EINVAL;

	if (!drm_dev_enter(ddev, &cookie))
		return -ENODEV;

	timeout = drm_timeout_abs_to_jiffies(args->timeout_ns);
	ret = drm_gem_dma_resv_wait(file, args->handle, true, timeout);

	drm_dev_exit(cookie);
	return ret;
}

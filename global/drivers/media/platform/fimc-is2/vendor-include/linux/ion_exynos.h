/*
 * include/linux/ion_exynos.h
 *
 * Copyright (C) 2018 Samsung Electronics Co., Ltd.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#ifndef __LINUX_ION_EXYNOS_H__
#define __LINUX_ION_EXYNOS_H__

#include <linux/dma-direction.h>
#include <linux/dma-heap.h>

struct dma_buf_attachment;

#define ION_FLAG_CACHED 1
#define ION_FLAG_NOZEROED 8
#define ION_FLAG_PROTECTED 16

#ifdef CONFIG_ION_EXYNOS
struct dma_buf *ion_alloc_dmabuf(const char *heap_name,
				 size_t len, unsigned int flags);
bool ion_cached_dmabuf(struct dma_buf *dmabuf);
bool ion_hwrender_dmabuf(struct dma_buf *dmabuf);
#else
static inline struct dma_buf *ion_alloc_dmabuf(const char *heap_name,
					       size_t len, unsigned int flags)
{
	/*
	 * Unused on mainline Linux 7.2: fimc-is-mem.c uses standard
	 * dma_alloc_coherent() (with optional DTS memory-region CMA pool)
	 * instead of the non-mainline dma_heap_alloc_buf_by_name() helper.
	 */
	return ERR_PTR(-ENOTSUPP);
}

static inline bool ion_cached_dmabuf(struct dma_buf *dmabuf)
{
	return false;
}

static inline bool ion_cached_hwrender(struct dma_buf *dmabuf)
{
	return false;
}
#endif

#include <linux/dma-buf.h>
#include <linux/scatterlist.h>
/* Mainline: use the DMA/IOMMU mapping of the dma-buf attachment. */
static inline dma_addr_t ion_iovmm_map(struct dma_buf_attachment *attachment,
				       off_t offset, size_t size,
				       enum dma_data_direction direction,
				       int prop)
{
	struct sg_table *sgt = dma_buf_map_attachment(attachment, direction);
	return IS_ERR(sgt) ? 0 : sg_dma_address(sgt->sgl);
}
#define ion_iovmm_unmap(attachment, iova) do { } while (0)
static inline dma_addr_t ion_iovmm_map_attr(struct dma_buf_attachment *attachment,
					    off_t offset, size_t size,
					    enum dma_data_direction direction,
					    int prop, int map_attr)
{
	return ion_iovmm_map(attachment, offset, size, direction, prop);
}
#define ion_iovmm_unmap_attr(attachment, iova, map_attr) do { } while (0)


#endif /* __LINUX_ION_EXYNOS_H__ */

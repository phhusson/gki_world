/* 7.2 compat shims for the vendor FIMC-IS driver. */
#ifndef __EXYNOS_FIMC_COMPAT_H
#define __EXYNOS_FIMC_COMPAT_H
#include <linux/vmalloc.h>
#include <linux/string.h>
#include <linux/pinctrl/consumer.h>
#include <linux/dma-buf.h>
#include <linux/iosys-map.h>
#include <linux/scatterlist.h>
#include <linux/ktime.h>
#include <linux/random.h>
#include <linux/gpio.h>
#include <asm/neon.h>
#include <asm/cacheflush.h>
#include <media/videobuf2-core.h>
#include <media/videobuf2-dma-sg.h>

#define pr_warning pr_warn
#define vfree_atomic(v) vfree(v)
#define __dma_map_area(addr, size, dir) do { } while (0)
#define __dma_unmap_area(addr, size, dir) do { } while (0)
#define fpsimd_set_task_using(...) do { } while (0)
/*
 * 7.2's kernel_neon_begin() requires a per-task caller buffer (preemptible
 * task context) and is non-reentrant (nested calls trip BUG_ON at fpsimd.c).
 * DDK ISRs run in threaded IRQ context inside fpsimd_get() and invoke
 * callbacks (e.g. fimc_is_lib_camera_callback -> fimc_is_lib_isp_shot) that
 * call fpsimd_get() again, so track per-task state + nesting depth.
 */
void fimc_is_fpsimd_get(void);
void fimc_is_fpsimd_put(void);
#define fpsimd_get() fimc_is_fpsimd_get()
#define fpsimd_put() fimc_is_fpsimd_put()

static inline int pm_qos_request_active(void *req) { return 0; }

static inline void *dma_buf_kmap(struct dma_buf *db, unsigned long page)
{
	struct iosys_map map;
	if (dma_buf_vmap(db, &map))
		return NULL;
	return map.vaddr;
}

static inline void dma_buf_kunmap(struct dma_buf *db, unsigned long page,
				  void *vaddr)
{
	struct iosys_map map;
	iosys_map_set_vaddr(&map, vaddr);
	dma_buf_vunmap(db, &map);
}

static inline dma_addr_t vb2_dma_sg_plane_dma_addr(struct vb2_buffer *vb,
						   unsigned int plane)
{
	struct sg_table *sgt = vb2_dma_sg_plane_desc(vb, plane);
	return sgt ? sg_dma_address(sgt->sgl) : 0;
}

#define devm_ioremap_nocache(dev, addr, size) devm_ioremap(dev, addr, size)
static inline int pm_qos_add_request(void *req, int type, int value) { return 0; }
static inline int pm_qos_remove_request(void *req) { return 0; }
#define PM_QOS_RESERVED 0
#define PM_QOS_BUS_THROUGHPUT 1
#define PM_QOS_DEVICE_THROUGHPUT 2
#define PM_QOS_INTCAM_THROUGHPUT 3
#define PM_QOS_CAM_THROUGHPUT 4
#define PM_QOS_CPU_ONLINE_MIN 5
#define PM_QOS_CPU_SYSTEM_WAKEUP 6
#define PM_QOS_CLUSTER 7
#define in_irq() in_hardirq()
#define setup_timer(t, f, d) timer_setup(t, f, d)
#define del_timer(t) timer_delete(t)
#define del_timer_sync(t) timer_delete_sync(t)
#define hrtimer_init(t, c, m) hrtimer_setup(t, NULL, c, m)
#define kernel_setsockopt(...) (-EOPNOTSUPP)
#define phy_set(...) 0
#define sys_umask(m) 0
#define PM_QOS_CLUSTER0_FREQ_MIN 10
#define PM_QOS_CLUSTER0_FREQ_MAX 11
#define PM_QOS_CLUSTER1_FREQ_MIN 12
#define PM_QOS_CLUSTER1_FREQ_MAX 13
#define PM_QOS_CLUSTER2_FREQ_MIN 14
#define PM_QOS_CLUSTER2_FREQ_MAX 15
static inline int pm_qos_update_request(void *req, int value) { return 0; }
static inline int exynos_tmu_isp_add_notifier(struct notifier_block *nb) { return 0; }

#define ioremap_nocache(addr, size) ioremap(addr, size)
#define __gpio_set_value gpio_set_value

#define strlcpy strscpy
static inline u32 fimc_is_get_random_int(void) { return get_random_u32(); }
#define get_random_int fimc_is_get_random_int
#ifdef MODULE
static inline void fimc_is_dcache_clean_inval(const void *addr, size_t size)
{
	u64 ctr, ls, a = (unsigned long)addr, e = a + size;

	asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
	ls = 4UL << ((ctr >> 16) & 0xf);
	for (a &= ~(ls - 1); a < e; a += ls)
		asm volatile("dc civac, %0" :: "r"(a) : "memory");
	asm volatile("dsb sy" ::: "memory");
}
#define __flush_dcache_area(addr, size) \
	fimc_is_dcache_clean_inval((addr), (size))
#else
#define __flush_dcache_area(addr, size) \
	dcache_clean_inval_poc((unsigned long)(addr), (unsigned long)(addr) + (size))
#endif
#endif

/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
/*
 * Samsung Exynos9820 (Makalu) NPU DRM Accel UAPI
 */
#ifndef _EXYNOS_NPU_ACCEL_H_
#define _EXYNOS_NPU_ACCEL_H_

#include <uapi/drm/drm.h>

#if defined(__cplusplus)
extern "C" {
#endif

/**
 * enum drm_exynos_npu_ioctl_id - Driver-specific DRM Accel IOCTL IDs.
 */
enum drm_exynos_npu_ioctl_id {
	DRM_EXYNOS_NPU_GET_INFO = 0,
	DRM_EXYNOS_NPU_BO_CREATE,
	DRM_EXYNOS_NPU_BO_INFO,
	DRM_EXYNOS_NPU_BO_WAIT,
	DRM_EXYNOS_NPU_MODEL_LOAD,
	DRM_EXYNOS_NPU_MODEL_UNLOAD,
	DRM_EXYNOS_NPU_SUBMIT,
};

/**
 * struct drm_exynos_npu_info - Query NPU hardware, firmware, and runtime info.
 */
struct drm_exynos_npu_info {
	__u32 powered;
	__u32 fw_version;
	__u32 max_slot;
	__u32 sysmmu_ctrl;
	__u32 idp_sram_size;
	__u32 tcu_sram_size;
	__u32 irq_resp;
	__u32 irq_rprt;
	__u32 reset_count;
	__u32 pad;
	__u64 freq_hz;
};

/**
 * struct drm_exynos_npu_bo_create - Allocate a 32-bit DMA-coherent GEM BO.
 */
struct drm_exynos_npu_bo_create {
	__u64 size;		/* in: requested bytes; out: page-aligned bytes */
	__u32 flags;		/* in: MBZ */
	__u32 handle;		/* out: GEM handle */
	__u64 dma_addr;		/* out: 32-bit NPU DMA address */
	__u64 mmap_offset;	/* out: fake offset for mmap(2) */
};

/**
 * struct drm_exynos_npu_bo_info - Query DMA address & mmap offset for any GEM BO
 * (including PRIME-imported dma-bufs).
 */
struct drm_exynos_npu_bo_info {
	__u32 handle;		/* in: GEM handle */
	__u32 flags;		/* out: bit 0 = imported dma-buf */
	__u64 size;		/* out: BO size in bytes */
	__u64 dma_addr;		/* out: 32-bit NPU DMA address */
	__u64 mmap_offset;	/* out: fake offset for mmap(2) (0 if imported) */
};

#define DRM_EXYNOS_NPU_BO_IMPORTED	(1U << 0)

/**
 * struct drm_exynos_npu_bo_wait - Wait on all dma_resv fences attached to a BO.
 */
struct drm_exynos_npu_bo_wait {
	__u32 handle;		/* in: GEM handle */
	__u32 flags;		/* in: MBZ */
	__s64 timeout_ns;	/* in: absolute CLOCK_MONOTONIC deadline (ns) */
};

/**
 * struct drm_exynos_npu_model_load - Load an NCP v9 graph into NPU firmware.
 *
 * The kernel pins @ncp_bo_handle for the lifetime of the loaded model and
 * automatically purges/unloads it if the DRM file is closed.
 */
struct drm_exynos_npu_model_load {
	__u32 ncp_bo_handle;	/* in: GEM handle containing NCP header + body */
	__u32 ncp_offset;	/* in: byte offset of ncp_header inside BO */
	__u32 ncp_hdr_size;	/* in: ncp_header.hdr_size passed to LOAD cmd */
	__u32 flags;		/* in: MBZ */
	__u32 model_id;		/* out: kernel-assigned model handle (oid) */
	__u32 fw_error;		/* out: firmware NDONE error code (0 on DONE) */
};

/**
 * struct drm_exynos_npu_model_unload - Purge and unload a loaded NCP model.
 */
struct drm_exynos_npu_model_unload {
	__u32 model_id;		/* in: model handle returned by MODEL_LOAD */
	__u32 flags;		/* in: MBZ */
};

/**
 * struct drm_exynos_npu_bo_ref - Buffer reference for implicit dma_resv sync.
 */
struct drm_exynos_npu_bo_ref {
	__u32 handle;		/* in: GEM handle */
	__u32 flags;		/* in: READ / WRITE bitmask */
};

#define DRM_EXYNOS_NPU_BO_REF_READ	(1U << 0)
#define DRM_EXYNOS_NPU_BO_REF_WRITE	(1U << 1)

/**
 * struct drm_exynos_npu_submit - Submit an async PROCESS job via drm_sched.
 *
 * The scheduler waits for all implicit dma_resv fences on @bos and all
 * explicit @in_syncs before pushing NPU_CMD_PROCESS to firmware, then signals
 * @out_sync and attaches the completion dma_fence to every BO in @bos.
 */
struct drm_exynos_npu_submit {
	__u32 model_id;		/* in: loaded model handle */
	__u32 flags;		/* in: MBZ */
	__u32 frame_av_bo;	/* in: GEM BO containing address_vector[] */
	__u32 frame_av_offset;	/* in: byte offset of address_vector[] in BO */
	__u32 frame_av_cnt;	/* in: number of address_vector entries */
	__u32 bo_count;		/* in: count of drm_exynos_npu_bo_ref entries */
	__u64 bos;		/* in: __user pointer to drm_exynos_npu_bo_ref[] */
	__u32 in_sync_count;	/* in: count of input drm_syncobj handles */
	__u32 out_sync;		/* in: output drm_syncobj handle (0 = none) */
	__u64 in_syncs;		/* in: __user pointer to __u32 syncobj handles */
	__u32 frame_id;		/* out: assigned frame ID */
	__u32 pad;
};

#define DRM_IOCTL_EXYNOS_NPU_GET_INFO \
	DRM_IOR(DRM_COMMAND_BASE + DRM_EXYNOS_NPU_GET_INFO, struct drm_exynos_npu_info)
#define DRM_IOCTL_EXYNOS_NPU_BO_CREATE \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_EXYNOS_NPU_BO_CREATE, struct drm_exynos_npu_bo_create)
#define DRM_IOCTL_EXYNOS_NPU_BO_INFO \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_EXYNOS_NPU_BO_INFO, struct drm_exynos_npu_bo_info)
#define DRM_IOCTL_EXYNOS_NPU_BO_WAIT \
	DRM_IOW(DRM_COMMAND_BASE + DRM_EXYNOS_NPU_BO_WAIT, struct drm_exynos_npu_bo_wait)
#define DRM_IOCTL_EXYNOS_NPU_MODEL_LOAD \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_EXYNOS_NPU_MODEL_LOAD, struct drm_exynos_npu_model_load)
#define DRM_IOCTL_EXYNOS_NPU_MODEL_UNLOAD \
	DRM_IOW(DRM_COMMAND_BASE + DRM_EXYNOS_NPU_MODEL_UNLOAD, struct drm_exynos_npu_model_unload)
#define DRM_IOCTL_EXYNOS_NPU_SUBMIT \
	DRM_IOWR(DRM_COMMAND_BASE + DRM_EXYNOS_NPU_SUBMIT, struct drm_exynos_npu_submit)

#if defined(__cplusplus)
}
#endif

#endif /* _EXYNOS_NPU_ACCEL_H_ */

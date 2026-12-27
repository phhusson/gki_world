/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Samsung Exynos9820 (Makalu) NPU DRM Accel driver internals.
 */
#ifndef _EXYNOS_NPU_H_
#define _EXYNOS_NPU_H_

#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/devfreq.h>
#include <linux/dma-fence.h>
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/spinlock.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>

#include <drm/drm_device.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/gpu_scheduler.h>
#include "exynos_npu_accel.h"

/* Mailbox protocol constants (Exynos9820 NPU.bin) */
#define NPU_FW_NAME			"NPU.bin"
#define NPU_MAILBOX_BASE		0x80000
#define NPU_MAILBOX_HDR_SECTION_LEN	4096

#define MAILBOX_VERSION			4
#define COMMAND_VERSION			6
#define MAILBOX_SIGNATURE1		0x0C0FFEE0
#define MAILBOX_SIGNATURE2		0xC0DEC0DE
#define MESSAGE_MAGIC			0xC0DECAFE

#define MBOX_H2F_LOW			0
#define MBOX_H2F_HIGH			1
#define MBOX_F2H_RESP			0
#define MBOX_F2H_REPORT			1

/* Mailbox commands */
#define NPU_CMD_LOAD			0
#define NPU_CMD_UNLOAD			1
#define NPU_CMD_PROCESS			2
#define NPU_CMD_PROFILE_CTL		3
#define NPU_CMD_PURGE			4
#define NPU_CMD_POWERDOWN		5
#define NPU_CMD_FW_TEST			6
#define NPU_CMD_DONE			100
#define NPU_CMD_NDONE			101

/* Maximum concurrent mailbox message IDs (0..31) */
#define NPU_MAX_MIDS			32
#define NPU_SCHED_CREDITS		8
#define NPU_JOB_TIMEOUT_MS		3000
#define NPU_MAX_BO_REFS			64
#define NPU_MAX_IN_SYNCS		32
#define NPU_FW_LOG_SIZE			(64 * 1024)

/* Mailbox SFR register layout (0x178b0000) */
struct npu_intr_group {
	u32 g;
	u32 c;
	u32 m;
	u32 s;
	u32 ms;
};

struct npu_mbox_sfr {
	u32 mcuctl;
	u32 pad0;
	struct npu_intr_group grp[5];
	u32 pad1;
	u32 version;
};

/* Mailbox SRAM structures (at tcu_sram + 0x80000 - sizeof(hdr)) */
struct npu_mbox_ctrl {
	u32 sgmt_ofs;
	u32 sgmt_len;
	u32 wptr;
	u32 rptr;
};

struct npu_mbox_hdr {
	u32 max_slot;
	u32 debug_time;
	u32 debug_code;
	u32 log_level;
	u32 reserved[9];
	struct npu_mbox_ctrl h2fctrl[2];
	struct npu_mbox_ctrl f2hctrl[2];
	u32 totsize;
	u32 version;
	u32 signature2;
	u32 signature1;
};

struct npu_message {
	u32 magic;
	u32 mid;
	u32 command;
	u32 length;
	u32 self;
	u32 data;
};

struct npu_command {
	union {
		struct { u32 oid; u32 tid; } load;
		struct { u32 oid; } unload;
		struct { u32 oid; u32 fid; } process;
		struct { u32 ctl; } profile_ctl;
		struct { u32 oid; } purge;
		struct { u32 dummy; } powerdown;
		struct { u32 param; } fw_test;
		struct { u32 fid; } done;
		struct { u32 fid; u32 error; } ndone;
		u32 raw[2];
	} c;
	u32 length;
	u32 payload;
};

struct exynos_npu_job;

enum exynos_npu_slot_type {
	NPU_SLOT_FREE = 0,
	NPU_SLOT_SYNC,
	NPU_SLOT_JOB,
};

struct exynos_npu_mid_slot {
	enum exynos_npu_slot_type type;
	struct completion *comp;
	struct npu_message *resp_msg;
	struct npu_command *resp_cmd;
	struct exynos_npu_job *job;
};

struct exynos_npu_model {
	struct kref refcount;
	struct exynos_npu_device *npu;
	struct drm_gem_object *ncp_bo;
	u32 oid;
	u32 reset_epoch;
	bool unloaded;
};

struct exynos_npu_job {
	struct drm_sched_job base;
	struct kref refcount;
	struct exynos_npu_device *npu;
	struct exynos_npu_model *model;

	struct drm_gem_object *frame_av_bo;
	u32 frame_av_dma_addr;
	u32 frame_av_cnt;
	u32 frame_id;
	int mid;

	struct drm_gem_object **bos;
	u32 *bo_flags;
	u32 bo_count;

	struct dma_fence *hw_fence;
	struct dma_fence *done_fence;
};

struct exynos_npu_file_priv {
	struct exynos_npu_device *npu;
	struct drm_sched_entity sched_entity;
	struct xarray models;		/* local model_id (oid) -> struct exynos_npu_model * */
	struct mutex models_lock;
};

struct exynos_npu_device {
	struct drm_device drm;
	struct device *dev;

	struct devfreq *devfreq;
	struct devfreq_dev_profile df_profile;
	struct clk *clk;

	void __iomem *tcu_sram;
	size_t tcu_sram_size;
	void __iomem *idp_sram;
	size_t idp_sram_size;
	void __iomem *sfr_npu0;
	void __iomem *sfr_npu1;
	void __iomem *pmu_npu_cpu;
	void __iomem *mbox_sfr;
	void __iomem *pwm_npu;

	int irq_resp;
	int irq_rprt;

	struct mutex hw_lock;		/* protects power state, clk, mailbox TX */
	bool powered;
	unsigned long cur_freq;
	u32 reset_epoch;
	atomic_t reset_count;
	struct ida oid_ida;
	atomic_t next_fid;

	/* Unified 32-slot mailbox MID dispatch table */
	spinlock_t mbox_lock;
	struct exynos_npu_mid_slot slots[NPU_MAX_MIDS];
	u32 next_mid_hint;

	atomic_t irq_resp_cnt;
	atomic_t irq_rprt_cnt;

	/* Firmware report log ring */
	spinlock_t log_lock;
	struct work_struct rprt_work;
	char *fw_log;
	size_t fw_log_len;

	/* DRM GPU scheduler & dma_fence context */
	struct drm_gpu_scheduler sched;
	struct mutex sched_lock;
	spinlock_t fence_lock;
	u64 fence_context;
	u64 fence_seqno;
};

static inline struct exynos_npu_device *to_exynos_npu(struct drm_device *drm)
{
	return container_of(drm, struct exynos_npu_device, drm);
}

struct platform_device;

/* exynos_npu_hw.c */
extern const struct attribute_group *exynos_npu_groups[];

int exynos_npu_hw_init(struct exynos_npu_device *npu, struct platform_device *pdev);
void exynos_npu_hw_fini(struct exynos_npu_device *npu);
int exynos_npu_ensure_powered(struct exynos_npu_device *npu);
int exynos_npu_hw_reset(struct exynos_npu_device *npu);
int exynos_npu_send_sync_cmd(struct exynos_npu_device *npu, u32 command,
			     u32 arg0, u32 arg1, u32 length, u32 payload,
			     u32 timeout_ms, u32 *resp_cmd, u32 *resp_err);
int exynos_npu_submit_hw_job(struct exynos_npu_device *npu,
			     struct exynos_npu_job *job);
void exynos_npu_abort_inflight_jobs(struct exynos_npu_device *npu, int errno);
void exynos_npu_fill_info(struct exynos_npu_device *npu,
			  struct drm_exynos_npu_info *info);

/* exynos_npu_gem.c */
struct drm_gem_object *
exynos_npu_prime_import_sg_table(struct drm_device *dev,
				 struct dma_buf_attachment *attach,
				 struct sg_table *sgt);
int exynos_npu_ioctl_bo_create(struct drm_device *ddev, void *data,
			       struct drm_file *file);
int exynos_npu_ioctl_bo_info(struct drm_device *ddev, void *data,
			     struct drm_file *file);
int exynos_npu_ioctl_bo_wait(struct drm_device *ddev, void *data,
			     struct drm_file *file);

/* exynos_npu_job.c */
int exynos_npu_sched_init(struct exynos_npu_device *npu);
void exynos_npu_sched_fini(struct exynos_npu_device *npu);
int exynos_npu_file_open(struct exynos_npu_file_priv *fpriv);
void exynos_npu_file_close(struct exynos_npu_file_priv *fpriv);
void exynos_npu_job_complete(struct exynos_npu_job *job, int err);
int exynos_npu_ioctl_model_load(struct drm_device *ddev, void *data,
				struct drm_file *file);
int exynos_npu_ioctl_model_unload(struct drm_device *ddev, void *data,
				  struct drm_file *file);
int exynos_npu_ioctl_submit(struct drm_device *ddev, void *data,
			    struct drm_file *file);

#endif /* _EXYNOS_NPU_H_ */

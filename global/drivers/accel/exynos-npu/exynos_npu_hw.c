// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos9820 (Makalu) NPU hardware, firmware, mailbox IPC, devfreq,
 * and sysfs support.
 */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/devfreq.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/pm_runtime.h>
#include <linux/sched/clock.h>
#include <linux/sysfs.h>

#include "exynos_npu.h"

/* SFR offsets */
#define NPU0_CMU_BUS_USER		0x0100
#define NPU0_CMU_CPU_USER		0x0120
#define NPU0_CMU_OPT			0x0800
#define NPU0_CMU_DIV_BUSP		0x1800
#define NPU0_CMU_DIV_CPU		0x1804
#define NPU0_CMU_QCH			0x30c0
#define NPU0_CM7_CFG1			0x1040c
#define NPU0_SYSMMU_CTRL		0x30000

#define NPU1_CMU_BUS_USER		0x0100
#define NPU1_CMU_OPT			0x0800
#define NPU1_CMU_DIV_BUSP		0x1800
#define NPU1_CMU_QCH			0x307c

#define PMU_NPU_CPU_CFG			0x0000
#define PMU_NPU_CPU_STAT		0x0004
#define PMU_NPU_CPU_OUT			0x0020

/* IP HWACG Q-channel offsets (same on NPU0 0x179f* and NPU1 0x17af*) */
static const u32 npu_ip_hwacg_offs[] = {
	0xf45ec, 0xf4dec, 0xf40ec, 0xf48ec,
	0xf58ec, 0xf5cec, 0xfc0ec, 0xf50ec, 0xf54ec,
};

static inline void __iomem *npu_mbox_base(struct exynos_npu_device *npu)
{
	return npu->tcu_sram + NPU_MAILBOX_BASE;
}

static inline void __iomem *npu_mbox_hdr_va(struct exynos_npu_device *npu)
{
	return npu_mbox_base(npu) - sizeof(struct npu_mbox_hdr);
}

static inline u32 mbox_line_off(u32 sgmt_len, u32 ptr)
{
	return ptr & (sgmt_len - 1);
}

static void npu_log_append(struct exynos_npu_device *npu,
			   const char *data, size_t n)
{
	unsigned long flags;
	size_t space;

	if (!n || !npu->fw_log)
		return;

	spin_lock_irqsave(&npu->log_lock, flags);
	if (n >= NPU_FW_LOG_SIZE) {
		memcpy(npu->fw_log, data + (n - NPU_FW_LOG_SIZE), NPU_FW_LOG_SIZE);
		npu->fw_log_len = NPU_FW_LOG_SIZE;
	} else {
		space = NPU_FW_LOG_SIZE - npu->fw_log_len;
		if (n > space) {
			size_t drop = n - space;

			memmove(npu->fw_log, npu->fw_log + drop,
				npu->fw_log_len - drop);
			npu->fw_log_len -= drop;
		}
		memcpy(npu->fw_log + npu->fw_log_len, data, n);
		npu->fw_log_len += n;
	}
	spin_unlock_irqrestore(&npu->log_lock, flags);
}

static void npu_drain_report_mbox(struct exynos_npu_device *npu)
{
	void __iomem *hdr_va = npu_mbox_hdr_va(npu);
	void __iomem *ctrl_va = hdr_va + offsetof(struct npu_mbox_hdr,
						  f2hctrl[MBOX_F2H_REPORT]);
	u32 sgmt_ofs, sgmt_len, wptr, rptr;
	void __iomem *base;
	char tmp[256];

	if (!npu->powered)
		return;

	sgmt_ofs = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, sgmt_ofs));
	sgmt_len = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, sgmt_len));
	wptr = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, wptr));
	rptr = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, rptr));

	if (!sgmt_len || sgmt_len > 32768 || (sgmt_len & (sgmt_len - 1)))
		return;
	if (wptr >= sgmt_len)
		wptr %= sgmt_len;
	if (rptr >= sgmt_len)
		rptr %= sgmt_len;

	base = npu_mbox_base(npu) - sgmt_ofs;

	for (int lim = 0; lim < 64 && rptr != wptr; lim++) {
		u32 avail = (wptr > rptr) ? (wptr - rptr) : (sgmt_len - rptr);
		u32 chunk = min_t(u32, avail, sizeof(tmp));

		memcpy_fromio(tmp, base + rptr, chunk);
		npu_log_append(npu, tmp, chunk);
		rptr += chunk;
		if (rptr >= sgmt_len)
			rptr = 0;
	}
	writel(rptr, ctrl_va + offsetof(struct npu_mbox_ctrl, rptr));
}

static int npu_mbox_pop_resp_locked(struct exynos_npu_device *npu,
				    struct npu_message *msg,
				    struct npu_command *cmd)
{
	void __iomem *hdr_va = npu_mbox_hdr_va(npu);
	void __iomem *ctrl_va = hdr_va + offsetof(struct npu_mbox_hdr,
						  f2hctrl[MBOX_F2H_RESP]);
	u32 sgmt_ofs, sgmt_len, wptr, rptr, avail;
	void __iomem *base;

	sgmt_ofs = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, sgmt_ofs));
	sgmt_len = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, sgmt_len));
	wptr = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, wptr));
	rptr = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, rptr));

	avail = wptr - rptr;
	if (avail < sizeof(*msg))
		return 0;

	base = npu_mbox_base(npu) - sgmt_ofs;
	msg->magic   = readl(base + mbox_line_off(sgmt_len, rptr + 0x00));
	msg->mid     = readl(base + mbox_line_off(sgmt_len, rptr + 0x04));
	msg->command = readl(base + mbox_line_off(sgmt_len, rptr + 0x08));
	msg->length  = readl(base + mbox_line_off(sgmt_len, rptr + 0x0c));
	msg->self    = rptr;
	msg->data    = readl(base + mbox_line_off(sgmt_len, rptr + 0x14));

	if (msg->magic != MESSAGE_MAGIC || msg->length != sizeof(*cmd))
		return -EPROTO;

	memcpy_fromio(cmd, base + mbox_line_off(sgmt_len, msg->data),
		      sizeof(*cmd));
	writel(msg->data + sizeof(*cmd),
	       ctrl_va + offsetof(struct npu_mbox_ctrl, rptr));
	return 1;
}

static int npu_mbox_push_cmd_locked(struct exynos_npu_device *npu, int q_idx,
				    struct npu_message *msg,
				    const struct npu_command *cmd)
{
	void __iomem *hdr_va = npu_mbox_hdr_va(npu);
	void __iomem *ctrl_va = hdr_va + offsetof(struct npu_mbox_hdr,
						  h2fctrl[q_idx]);
	u32 sgmt_ofs, sgmt_len, wptr, rptr, writable;
	u32 cmd_start, cmd_end, rem;
	void __iomem *base;

	sgmt_ofs = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, sgmt_ofs));
	sgmt_len = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, sgmt_len));
	wptr = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, wptr));
	rptr = readl(ctrl_va + offsetof(struct npu_mbox_ctrl, rptr));

	writable = sgmt_len - (wptr - rptr);
	if (writable < sizeof(*msg) + sizeof(*cmd))
		return -ENOSPC;

	cmd_start = wptr + sizeof(*msg);
	cmd_end = cmd_start + sizeof(*cmd);
	rem = sgmt_len - mbox_line_off(sgmt_len, cmd_start);
	if (rem < sizeof(*cmd)) {
		cmd_start += rem;
		cmd_end += rem;
	}
	if ((cmd_end - rptr) > sgmt_len)
		return -ENOSPC;

	base = npu_mbox_base(npu) - sgmt_ofs;
	msg->magic = MESSAGE_MAGIC;
	msg->length = sizeof(*cmd);
	msg->data = cmd_start;

	writel(msg->magic,   base + mbox_line_off(sgmt_len, wptr + 0x00));
	writel(msg->mid,     base + mbox_line_off(sgmt_len, wptr + 0x04));
	writel(msg->command, base + mbox_line_off(sgmt_len, wptr + 0x08));
	writel(msg->length,  base + mbox_line_off(sgmt_len, wptr + 0x0c));
	writel(msg->data,    base + mbox_line_off(sgmt_len, wptr + 0x14));

	memcpy_toio(base + mbox_line_off(sgmt_len, cmd_start),
		    cmd, sizeof(*cmd));
	wmb();
	writel(cmd_end, ctrl_va + offsetof(struct npu_mbox_ctrl, wptr));

	if (msg->command == NPU_CMD_PROCESS)
		writel(0xffffffff, npu->mbox_sfr +
		       offsetof(struct npu_mbox_sfr, grp[2].g));
	else
		writel(0x10000, npu->mbox_sfr +
		       offsetof(struct npu_mbox_sfr, grp[0].g));

	return 0;
}

static int npu_alloc_mid_locked(struct exynos_npu_device *npu)
{
	int i;

	for (i = 0; i < NPU_MAX_MIDS; i++) {
		u32 mid = (npu->next_mid_hint + i) % NPU_MAX_MIDS;

		if (npu->slots[mid].type == NPU_SLOT_FREE) {
			npu->next_mid_hint = (mid + 1) % NPU_MAX_MIDS;
			return mid;
		}
	}
	return -EBUSY;
}

static irqreturn_t exynos_npu_resp_isr(int irq, void *data)
{
	struct exynos_npu_device *npu = data;
	void __iomem *grp3 = npu->mbox_sfr + offsetof(struct npu_mbox_sfr, grp[3]);
	u32 val = readl(grp3 + offsetof(struct npu_intr_group, ms));
	struct npu_message msg;
	struct npu_command cmd;
	unsigned long flags;
	int lim;

	writel(val ? val : 0xffffffff, grp3 + offsetof(struct npu_intr_group, c));
	atomic_inc(&npu->irq_resp_cnt);

	for (lim = 0; lim < 32; lim++) {
		struct exynos_npu_mid_slot slot = {};
		int ret;

		spin_lock_irqsave(&npu->mbox_lock, flags);
		if (!npu->powered) {
			spin_unlock_irqrestore(&npu->mbox_lock, flags);
			break;
		}
		ret = npu_mbox_pop_resp_locked(npu, &msg, &cmd);
		if (ret > 0 && msg.mid < NPU_MAX_MIDS) {
			slot = npu->slots[msg.mid];
			memset(&npu->slots[msg.mid], 0, sizeof(npu->slots[msg.mid]));
		}
		spin_unlock_irqrestore(&npu->mbox_lock, flags);

		if (ret <= 0)
			break;

		if (slot.type == NPU_SLOT_SYNC) {
			if (slot.resp_msg)
				*slot.resp_msg = msg;
			if (slot.resp_cmd)
				*slot.resp_cmd = cmd;
			complete(slot.comp);
		} else if (slot.type == NPU_SLOT_JOB && slot.job) {
			int err = 0;

			if (msg.command != NPU_CMD_DONE) {
				dev_err(npu->dev,
					"PROCESS job fid=%u NDONE err=%#x\n",
					slot.job->frame_id, cmd.c.ndone.error);
				err = -EIO;
			}
			exynos_npu_job_complete(slot.job, err);
		}
	}

	return IRQ_HANDLED;
}

static void exynos_npu_rprt_work(struct work_struct *w)
{
	struct exynos_npu_device *npu =
		container_of(w, struct exynos_npu_device, rprt_work);

	mutex_lock(&npu->hw_lock);
	if (npu->powered)
		npu_drain_report_mbox(npu);
	mutex_unlock(&npu->hw_lock);
}

static irqreturn_t exynos_npu_rprt_isr(int irq, void *data)
{
	struct exynos_npu_device *npu = data;
	void __iomem *grp4 = npu->mbox_sfr + offsetof(struct npu_mbox_sfr, grp[4]);
	u32 val = readl(grp4 + offsetof(struct npu_intr_group, ms));

	writel(val ? val : 0xffffffff, grp4 + offsetof(struct npu_intr_group, c));
	atomic_inc(&npu->irq_rprt_cnt);
	schedule_work(&npu->rprt_work);
	return IRQ_HANDLED;
}

int exynos_npu_send_sync_cmd(struct exynos_npu_device *npu, u32 command,
			     u32 arg0, u32 arg1, u32 length, u32 payload,
			     u32 timeout_ms, u32 *resp_cmd, u32 *resp_err)
{
	DECLARE_COMPLETION_ONSTACK(comp);
	struct npu_message msg = {}, rmsg = {};
	struct npu_command cmd = {}, rcmd = {};
	unsigned long flags;
	int mid, q_idx, ret;

	q_idx = (command == NPU_CMD_PROCESS) ? MBOX_H2F_HIGH : MBOX_H2F_LOW;
	if (!timeout_ms)
		timeout_ms = 3000;

	cmd.c.raw[0] = arg0;
	cmd.c.raw[1] = arg1;
	cmd.length = length;
	cmd.payload = payload;

	mutex_lock(&npu->hw_lock);
	if (!npu->powered) {
		mutex_unlock(&npu->hw_lock);
		return -ENODEV;
	}

	spin_lock_irqsave(&npu->mbox_lock, flags);
	mid = npu_alloc_mid_locked(npu);
	if (mid < 0) {
		spin_unlock_irqrestore(&npu->mbox_lock, flags);
		mutex_unlock(&npu->hw_lock);
		return mid;
	}
	npu->slots[mid].type = NPU_SLOT_SYNC;
	npu->slots[mid].comp = &comp;
	npu->slots[mid].resp_msg = &rmsg;
	npu->slots[mid].resp_cmd = &rcmd;

	msg.mid = mid;
	msg.command = command;
	ret = npu_mbox_push_cmd_locked(npu, q_idx, &msg, &cmd);
	if (ret)
		memset(&npu->slots[mid], 0, sizeof(npu->slots[mid]));
	spin_unlock_irqrestore(&npu->mbox_lock, flags);
	mutex_unlock(&npu->hw_lock);

	if (ret)
		return ret;

	if (!wait_for_completion_timeout(&comp, msecs_to_jiffies(timeout_ms))) {
		spin_lock_irqsave(&npu->mbox_lock, flags);
		if (npu->slots[mid].type == NPU_SLOT_SYNC &&
		    npu->slots[mid].comp == &comp)
			memset(&npu->slots[mid], 0, sizeof(npu->slots[mid]));
		spin_unlock_irqrestore(&npu->mbox_lock, flags);

		mutex_lock(&npu->hw_lock);
		if (npu->powered)
			npu_drain_report_mbox(npu);
		mutex_unlock(&npu->hw_lock);
		return -ETIMEDOUT;
	}

	if (resp_cmd)
		*resp_cmd = rmsg.command;
	if (resp_err)
		*resp_err = (rmsg.command == NPU_CMD_NDONE) ?
			    rcmd.c.ndone.error : 0;

	return 0;
}

int exynos_npu_submit_hw_job(struct exynos_npu_device *npu,
			     struct exynos_npu_job *job)
{
	struct npu_message msg = {};
	struct npu_command cmd = {};
	unsigned long flags;
	int mid, ret;

	cmd.c.process.oid = job->model->oid;
	cmd.c.process.fid = job->frame_id;
	cmd.length = job->frame_av_cnt;
	cmd.payload = job->frame_av_dma_addr;

	mutex_lock(&npu->hw_lock);
	if (!npu->powered) {
		mutex_unlock(&npu->hw_lock);
		return -ENODEV;
	}
	if (job->model->reset_epoch != npu->reset_epoch || job->model->unloaded) {
		mutex_unlock(&npu->hw_lock);
		return -ECANCELED;
	}

	spin_lock_irqsave(&npu->mbox_lock, flags);
	mid = npu_alloc_mid_locked(npu);
	if (mid < 0) {
		spin_unlock_irqrestore(&npu->mbox_lock, flags);
		mutex_unlock(&npu->hw_lock);
		return mid;
	}
	job->mid = mid;
	npu->slots[mid].type = NPU_SLOT_JOB;
	npu->slots[mid].job = job;

	msg.mid = mid;
	msg.command = NPU_CMD_PROCESS;
	ret = npu_mbox_push_cmd_locked(npu, MBOX_H2F_HIGH, &msg, &cmd);
	if (ret) {
		memset(&npu->slots[mid], 0, sizeof(npu->slots[mid]));
		job->mid = -1;
	}
	spin_unlock_irqrestore(&npu->mbox_lock, flags);
	mutex_unlock(&npu->hw_lock);

	return ret;
}

void exynos_npu_abort_inflight_jobs(struct exynos_npu_device *npu, int err)
{
	struct exynos_npu_mid_slot saved[NPU_MAX_MIDS];
	unsigned long flags;
	int i;

	spin_lock_irqsave(&npu->mbox_lock, flags);
	memcpy(saved, npu->slots, sizeof(saved));
	memset(npu->slots, 0, sizeof(npu->slots));
	spin_unlock_irqrestore(&npu->mbox_lock, flags);

	for (i = 0; i < NPU_MAX_MIDS; i++) {
		if (saved[i].type == NPU_SLOT_JOB && saved[i].job)
			exynos_npu_job_complete(saved[i].job, err);
		else if (saved[i].type == NPU_SLOT_SYNC && saved[i].comp)
			complete(saved[i].comp);
	}
}

static void npu_hw_clkgate_disable(struct exynos_npu_device *npu)
{
	u32 val;
	int i;

	val = readl(npu->sfr_npu0 + NPU0_CMU_OPT);
	writel(val & ~0x30000000, npu->sfr_npu0 + NPU0_CMU_OPT);
	val = readl(npu->sfr_npu1 + NPU1_CMU_OPT);
	writel(val & ~0x30000000, npu->sfr_npu1 + NPU1_CMU_OPT);

	val = readl(npu->sfr_npu0 + NPU0_CMU_QCH);
	writel((val & ~0x7) | 0x6, npu->sfr_npu0 + NPU0_CMU_QCH);
	val = readl(npu->sfr_npu1 + NPU1_CMU_QCH);
	writel((val & ~0x7) | 0x6, npu->sfr_npu1 + NPU1_CMU_QCH);

	for (i = 0; i < ARRAY_SIZE(npu_ip_hwacg_offs); i++) {
		u32 off = npu_ip_hwacg_offs[i];

		writel(0x3f0002, npu->sfr_npu0 + off);
		writel(0x200000, npu->sfr_npu0 + off + 4);
		writel(0x3f0002, npu->sfr_npu1 + off);
		writel(0x200000, npu->sfr_npu1 + off + 4);
	}
}

static void npu_hw_clkgate_enable(struct exynos_npu_device *npu)
{
	u32 val;
	int i;

	for (i = 0; i < ARRAY_SIZE(npu_ip_hwacg_offs); i++) {
		u32 off = npu_ip_hwacg_offs[i];

		writel(0x3f0003, npu->sfr_npu0 + off);
		writel(0x10000000, npu->sfr_npu0 + off + 4);
		writel(0x3f0003, npu->sfr_npu1 + off);
		writel(0x10000000, npu->sfr_npu1 + off + 4);
	}

	val = readl(npu->sfr_npu0 + NPU0_CMU_QCH);
	writel((val & ~0x7) | 0x2, npu->sfr_npu0 + NPU0_CMU_QCH);
	val = readl(npu->sfr_npu1 + NPU1_CMU_QCH);
	writel((val & ~0x7) | 0x2, npu->sfr_npu1 + NPU1_CMU_QCH);

	val = readl(npu->sfr_npu0 + NPU0_CMU_OPT);
	writel(val | 0x30000000, npu->sfr_npu0 + NPU0_CMU_OPT);
	val = readl(npu->sfr_npu1 + NPU1_CMU_OPT);
	writel(val | 0x30000000, npu->sfr_npu1 + NPU1_CMU_OPT);
}

static void npu_hw_cmu_init(struct exynos_npu_device *npu)
{
	writel(0x00, npu->sfr_npu0 + NPU0_CMU_DIV_CPU);
	writel(0x03, npu->sfr_npu0 + NPU0_CMU_DIV_BUSP);
	writel(0x10, npu->sfr_npu0 + NPU0_CMU_CPU_USER);
	writel(0x10, npu->sfr_npu0 + NPU0_CMU_BUS_USER);

	writel(0x01, npu->sfr_npu1 + NPU1_CMU_DIV_BUSP);
	writel(0x10, npu->sfr_npu1 + NPU1_CMU_BUS_USER);
}

static int npu_mbox_handshake(struct exynos_npu_device *npu)
{
	static const u32 sect_sizes[4] = { 1024, 1024, 2048, 8192 };
	void __iomem *hdr_va = npu_mbox_hdr_va(npu);
	u32 sig1 = 0, cur_ofs;
	int i;

	for (i = 0; i < 3000; i++) {
		sig1 = readl(hdr_va + offsetof(struct npu_mbox_hdr, signature1));
		if (sig1 == MAILBOX_SIGNATURE1)
			break;
		msleep(1);
	}
	if (sig1 != MAILBOX_SIGNATURE1) {
		dev_err(npu->dev,
			"firmware boot timeout (sig1=%#x debug_code=%#x)\n",
			sig1,
			readl(hdr_va + offsetof(struct npu_mbox_hdr, debug_code)));
		return -ETIMEDOUT;
	}

	cur_ofs = NPU_MAILBOX_HDR_SECTION_LEN;
	for (i = 0; i < 4; i++) {
		void __iomem *cva;

		cur_ofs += sect_sizes[i];
		if (i < 2)
			cva = hdr_va + offsetof(struct npu_mbox_hdr, h2fctrl[i]);
		else
			cva = hdr_va + offsetof(struct npu_mbox_hdr, f2hctrl[i - 2]);

		writel(cur_ofs,       cva + offsetof(struct npu_mbox_ctrl, sgmt_ofs));
		writel(sect_sizes[i], cva + offsetof(struct npu_mbox_ctrl, sgmt_len));
		writel(0,             cva + offsetof(struct npu_mbox_ctrl, wptr));
		writel(0,             cva + offsetof(struct npu_mbox_ctrl, rptr));
	}

	writel(0, hdr_va + offsetof(struct npu_mbox_hdr, max_slot));
	writel((u32)div_u64(sched_clock(), NSEC_PER_MSEC),
	       hdr_va + offsetof(struct npu_mbox_hdr, debug_time));
	writel((COMMAND_VERSION << 16) | MAILBOX_VERSION,
	       hdr_va + offsetof(struct npu_mbox_hdr, version));
	writel(192, hdr_va + offsetof(struct npu_mbox_hdr, log_level));
	wmb();
	writel(MAILBOX_SIGNATURE2,
	       hdr_va + offsetof(struct npu_mbox_hdr, signature2));

	return 0;
}

static int npu_power_on_locked(struct exynos_npu_device *npu)
{
	const struct firmware *fw = NULL;
	unsigned long flags;
	u32 val;
	int ret;

	if (npu->powered)
		return 0;

	ret = request_firmware(&fw, NPU_FW_NAME, npu->dev);
	if (ret) {
		dev_err(npu->dev, "failed to request firmware %s: %d\n",
			NPU_FW_NAME, ret);
		return ret;
	}
	if (fw->size > npu->tcu_sram_size - NPU_MAILBOX_HDR_SECTION_LEN) {
		dev_err(npu->dev, "firmware too large (%zu > %zu)\n",
			fw->size, npu->tcu_sram_size);
		release_firmware(fw);
		return -EFBIG;
	}

	ret = pm_runtime_resume_and_get(npu->dev);
	if (ret) {
		dev_err(npu->dev, "pm_runtime_resume_and_get failed: %d\n", ret);
		release_firmware(fw);
		return ret;
	}

	ret = clk_prepare_enable(npu->clk);
	if (ret) {
		dev_err(npu->dev, "clk_prepare_enable failed: %d\n", ret);
		pm_runtime_put_sync(npu->dev);
		release_firmware(fw);
		return ret;
	}

	npu_hw_cmu_init(npu);
	if (npu->cur_freq)
		clk_set_rate(npu->clk, npu->cur_freq);

	/* Hold Cortex-M7 in reset while loading NPU.bin into TCU SRAM */
	val = readl(npu->pmu_npu_cpu + PMU_NPU_CPU_OUT);
	writel(val & ~0x3, npu->pmu_npu_cpu + PMU_NPU_CPU_OUT);
	val = readl(npu->pmu_npu_cpu + PMU_NPU_CPU_CFG);
	writel(val & ~0x1, npu->pmu_npu_cpu + PMU_NPU_CPU_CFG);

	memset_io(npu->tcu_sram, 0, npu->tcu_sram_size);
	memset_io(npu->idp_sram, 0, npu->idp_sram_size);
	memcpy_toio(npu->tcu_sram, fw->data, fw->size);
	wmb();
	release_firmware(fw);

	spin_lock_irqsave(&npu->log_lock, flags);
	npu->fw_log_len = 0;
	spin_unlock_irqrestore(&npu->log_lock, flags);

	/* Configure Cortex-M7 SysTick (26 MHz OSC) and disable HWACG */
	writel(0x3f79f, npu->sfr_npu0 + NPU0_CM7_CFG1);
	npu_hw_clkgate_disable(npu);

	/* Power up & release Cortex-M7 from reset (WDT bit 1 kept disabled) */
	val = readl(npu->pmu_npu_cpu + PMU_NPU_CPU_CFG);
	writel(val | 0x1, npu->pmu_npu_cpu + PMU_NPU_CPU_CFG);
	val = readl(npu->pmu_npu_cpu + PMU_NPU_CPU_OUT);
	writel((val & ~0x3) | 0x1, npu->pmu_npu_cpu + PMU_NPU_CPU_OUT);

	ret = npu_mbox_handshake(npu);
	if (ret)
		goto err_off;

	spin_lock_irqsave(&npu->mbox_lock, flags);
	memset(npu->slots, 0, sizeof(npu->slots));
	npu->powered = true;
	spin_unlock_irqrestore(&npu->mbox_lock, flags);

	enable_irq(npu->irq_resp);
	enable_irq(npu->irq_rprt);

	msleep(20);
	npu_drain_report_mbox(npu);

	dev_info(npu->dev,
		 "NPU booted (sig1=%#x ver=%#x max_slot=%u sysmmu_ctrl=%#x)\n",
		 readl(npu_mbox_hdr_va(npu) + offsetof(struct npu_mbox_hdr, signature1)),
		 readl(npu_mbox_hdr_va(npu) + offsetof(struct npu_mbox_hdr, version)),
		 readl(npu_mbox_hdr_va(npu) + offsetof(struct npu_mbox_hdr, max_slot)),
		 readl(npu->sfr_npu0 + NPU0_SYSMMU_CTRL));
	return 0;

err_off:
	val = readl(npu->pmu_npu_cpu + PMU_NPU_CPU_OUT);
	writel(val & ~0x1, npu->pmu_npu_cpu + PMU_NPU_CPU_OUT);
	val = readl(npu->pmu_npu_cpu + PMU_NPU_CPU_CFG);
	writel(val & ~0x1, npu->pmu_npu_cpu + PMU_NPU_CPU_CFG);
	npu_hw_clkgate_enable(npu);
	clk_disable_unprepare(npu->clk);
	pm_runtime_put_sync(npu->dev);
	return ret;
}

static void npu_power_off_locked(struct exynos_npu_device *npu, bool graceful)
{
	unsigned long flags;
	u32 val;

	if (!npu->powered)
		return;

	if (graceful) {
		/* Release hw_lock briefly to let POWERDOWN complete via IRQ */
		mutex_unlock(&npu->hw_lock);
		if (exynos_npu_send_sync_cmd(npu, NPU_CMD_POWERDOWN,
					     0, 0, 0, 0, 500, NULL, NULL))
			dev_warn(npu->dev, "POWERDOWN cmd timed out\n");
		mutex_lock(&npu->hw_lock);
		if (!npu->powered)
			return;
	}

	disable_irq(npu->irq_resp);
	disable_irq(npu->irq_rprt);
	npu_drain_report_mbox(npu);

	spin_lock_irqsave(&npu->mbox_lock, flags);
	npu->powered = false;
	spin_unlock_irqrestore(&npu->mbox_lock, flags);

	npu->reset_epoch++;

	npu_hw_clkgate_enable(npu);

	val = readl(npu->pmu_npu_cpu + PMU_NPU_CPU_OUT);
	writel(val & ~0x3, npu->pmu_npu_cpu + PMU_NPU_CPU_OUT);
	val = readl(npu->pmu_npu_cpu + PMU_NPU_CPU_CFG);
	writel(val & ~0x1, npu->pmu_npu_cpu + PMU_NPU_CPU_CFG);

	clk_disable_unprepare(npu->clk);
	pm_runtime_put_sync(npu->dev);

	dev_info(npu->dev, "NPU powered off%s\n", graceful ? " cleanly" : " (forced)");
}

int exynos_npu_ensure_powered(struct exynos_npu_device *npu)
{
	int ret = 0;

	mutex_lock(&npu->hw_lock);
	if (!npu->powered)
		ret = npu_power_on_locked(npu);
	mutex_unlock(&npu->hw_lock);
	return ret;
}

int exynos_npu_hw_reset(struct exynos_npu_device *npu)
{
	int ret;

	atomic_inc(&npu->reset_count);
	mutex_lock(&npu->hw_lock);
	npu_power_off_locked(npu, false);
	ret = npu_power_on_locked(npu);
	mutex_unlock(&npu->hw_lock);
	return ret;
}

void exynos_npu_fill_info(struct exynos_npu_device *npu,
			  struct drm_exynos_npu_info *info)
{
	memset(info, 0, sizeof(*info));

	mutex_lock(&npu->hw_lock);
	info->powered = npu->powered ? 1 : 0;
	info->idp_sram_size = (u32)npu->idp_sram_size;
	info->tcu_sram_size = (u32)npu->tcu_sram_size;
	info->freq_hz = npu->cur_freq;
	info->irq_resp = atomic_read(&npu->irq_resp_cnt);
	info->irq_rprt = atomic_read(&npu->irq_rprt_cnt);
	info->reset_count = atomic_read(&npu->reset_count);
	if (npu->powered) {
		void __iomem *h = npu_mbox_hdr_va(npu);

		info->fw_version  = readl(h + offsetof(struct npu_mbox_hdr, version));
		info->max_slot    = readl(h + offsetof(struct npu_mbox_hdr, max_slot));
		info->sysmmu_ctrl = readl(npu->sfr_npu0 + NPU0_SYSMMU_CTRL);
	}
	mutex_unlock(&npu->hw_lock);
}

/* Devfreq support for EXYNOS9820_CLK_ACPM_DVFS_NPU */
static int exynos_npu_df_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct exynos_npu_device *npu = dev_get_drvdata(dev);
	struct dev_pm_opp *opp;
	unsigned long rate;
	int ret = 0;

	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);
	rate = dev_pm_opp_get_freq(opp);
	dev_pm_opp_put(opp);

	mutex_lock(&npu->hw_lock);
	if (npu->powered)
		ret = clk_set_rate(npu->clk, rate);
	if (!ret) {
		npu->cur_freq = rate;
		*freq = rate;
	}
	mutex_unlock(&npu->hw_lock);
	return ret;
}

static int exynos_npu_df_get_cur_freq(struct device *dev, unsigned long *freq)
{
	struct exynos_npu_device *npu = dev_get_drvdata(dev);

	*freq = npu->cur_freq;
	return 0;
}

/* Sysfs attributes */
static ssize_t power_state_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct exynos_npu_device *npu = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", npu->powered ? 1 : 0);
}

static ssize_t power_state_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct exynos_npu_device *npu = dev_get_drvdata(dev);
	bool en;
	int ret = 0;

	ret = kstrtobool(buf, &en);
	if (ret)
		return ret;

	mutex_lock(&npu->hw_lock);
	if (en)
		ret = npu_power_on_locked(npu);
	else
		npu_power_off_locked(npu, true);
	mutex_unlock(&npu->hw_lock);

	return ret ? ret : count;
}
static DEVICE_ATTR_RW(power_state);

static ssize_t status_show(struct device *dev, struct device_attribute *attr,
			   char *buf)
{
	struct exynos_npu_device *npu = dev_get_drvdata(dev);
	int len = 0;

	mutex_lock(&npu->hw_lock);
	len += sysfs_emit_at(buf, len,
			     "powered: %u  freq: %lu MHz  irqs: resp=%d rprt=%d  resets: %d  fw_log: %zu bytes\n",
			     npu->powered ? 1 : 0, npu->cur_freq / 1000000,
			     atomic_read(&npu->irq_resp_cnt),
			     atomic_read(&npu->irq_rprt_cnt),
			     atomic_read(&npu->reset_count),
			     npu->fw_log_len);
	if (npu->powered) {
		void __iomem *h = npu_mbox_hdr_va(npu);

		npu_drain_report_mbox(npu);
		len += sysfs_emit_at(buf, len,
				     "mbox: sig1=%#x sig2=%#x ver=%#x max_slot=%u debug_code=%#x sysmmu_ctrl=%#x\n",
				     readl(h + offsetof(struct npu_mbox_hdr, signature1)),
				     readl(h + offsetof(struct npu_mbox_hdr, signature2)),
				     readl(h + offsetof(struct npu_mbox_hdr, version)),
				     readl(h + offsetof(struct npu_mbox_hdr, max_slot)),
				     readl(h + offsetof(struct npu_mbox_hdr, debug_code)),
				     readl(npu->sfr_npu0 + NPU0_SYSMMU_CTRL));
	}
	mutex_unlock(&npu->hw_lock);

	return len;
}
static DEVICE_ATTR_RO(status);

static ssize_t fw_log_read(struct file *filp, struct kobject *kobj,
			   const struct bin_attribute *attr, char *buf,
			   loff_t off, size_t count)
{
	struct device *dev = kobj_to_dev(kobj);
	struct exynos_npu_device *npu = dev_get_drvdata(dev);
	unsigned long flags;
	size_t avail = 0;

	if (npu->powered) {
		mutex_lock(&npu->hw_lock);
		if (npu->powered)
			npu_drain_report_mbox(npu);
		mutex_unlock(&npu->hw_lock);
	}

	spin_lock_irqsave(&npu->log_lock, flags);
	if (off < npu->fw_log_len) {
		avail = min_t(size_t, count, npu->fw_log_len - off);
		memcpy(buf, npu->fw_log + off, avail);
	}
	spin_unlock_irqrestore(&npu->log_lock, flags);

	return avail;
}
static BIN_ATTR_RO(fw_log, NPU_FW_LOG_SIZE);

static struct attribute *exynos_npu_attrs[] = {
	&dev_attr_power_state.attr,
	&dev_attr_status.attr,
	NULL,
};

static const struct bin_attribute *const exynos_npu_bin_attrs[] = {
	&bin_attr_fw_log,
	NULL,
};

static const struct attribute_group exynos_npu_group = {
	.attrs = exynos_npu_attrs,
	.bin_attrs = exynos_npu_bin_attrs,
};

const struct attribute_group *exynos_npu_groups[] = {
	&exynos_npu_group,
	NULL,
};

static void __iomem *npu_map_byname(struct platform_device *pdev,
				    const char *name, size_t *out_size)
{
	struct resource *res;
	void __iomem *va;

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, name);
	if (!res)
		return ERR_PTR(-ENODEV);
	if (out_size)
		*out_size = resource_size(res);
	va = devm_ioremap(&pdev->dev, res->start, resource_size(res));
	return va ? va : ERR_PTR(-ENOMEM);
}

int exynos_npu_hw_init(struct exynos_npu_device *npu, struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int ret;

	npu->dev = dev;
	mutex_init(&npu->hw_lock);
	spin_lock_init(&npu->mbox_lock);
	spin_lock_init(&npu->log_lock);
	INIT_WORK(&npu->rprt_work, exynos_npu_rprt_work);
	ida_init(&npu->oid_ida);
	atomic_set(&npu->next_fid, 0);

	npu->fw_log = devm_kzalloc(dev, NPU_FW_LOG_SIZE, GFP_KERNEL);
	if (!npu->fw_log)
		return -ENOMEM;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(dev, ret, "failed to set 32-bit DMA mask\n");

	npu->tcu_sram = npu_map_byname(pdev, "tcu_sram", &npu->tcu_sram_size);
	if (IS_ERR(npu->tcu_sram))
		return PTR_ERR(npu->tcu_sram);

	npu->idp_sram = npu_map_byname(pdev, "idp_sram", &npu->idp_sram_size);
	if (IS_ERR(npu->idp_sram))
		return PTR_ERR(npu->idp_sram);

	npu->sfr_npu0 = npu_map_byname(pdev, "sfr_npu0", NULL);
	if (IS_ERR(npu->sfr_npu0))
		return PTR_ERR(npu->sfr_npu0);

	npu->sfr_npu1 = npu_map_byname(pdev, "sfr_npu1", NULL);
	if (IS_ERR(npu->sfr_npu1))
		return PTR_ERR(npu->sfr_npu1);

	npu->pmu_npu_cpu = npu_map_byname(pdev, "pmu_npu_cpu", NULL);
	if (IS_ERR(npu->pmu_npu_cpu))
		return PTR_ERR(npu->pmu_npu_cpu);

	npu->mbox_sfr = npu_map_byname(pdev, "mbox_sfr", NULL);
	if (IS_ERR(npu->mbox_sfr))
		return PTR_ERR(npu->mbox_sfr);

	npu->pwm_npu = npu_map_byname(pdev, "pwm_npu", NULL);
	if (IS_ERR(npu->pwm_npu))
		return PTR_ERR(npu->pwm_npu);

	npu->clk = devm_clk_get(dev, "npu");
	if (IS_ERR(npu->clk))
		return dev_err_probe(dev, PTR_ERR(npu->clk), "failed to get npu clk\n");
	npu->cur_freq = clk_get_rate(npu->clk);

	npu->irq_resp = platform_get_irq_byname(pdev, "response");
	if (npu->irq_resp < 0)
		return npu->irq_resp;
	npu->irq_rprt = platform_get_irq_byname(pdev, "report");
	if (npu->irq_rprt < 0)
		return npu->irq_rprt;

	ret = devm_request_irq(dev, npu->irq_resp, exynos_npu_resp_isr,
			       IRQF_NO_AUTOEN, "exynos-npu-resp", npu);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request resp irq\n");

	ret = devm_request_irq(dev, npu->irq_rprt, exynos_npu_rprt_isr,
			       IRQF_NO_AUTOEN, "exynos-npu-rprt", npu);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request rprt irq\n");

	if (!devm_pm_opp_of_add_table(dev)) {
		npu->df_profile.initial_freq = npu->cur_freq;
		npu->df_profile.target = exynos_npu_df_target;
		npu->df_profile.get_cur_freq = exynos_npu_df_get_cur_freq;
		npu->devfreq = devm_devfreq_add_device(dev, &npu->df_profile,
						       DEVFREQ_GOV_USERSPACE,
						       NULL);
		if (IS_ERR(npu->devfreq)) {
			dev_warn(dev, "devfreq init failed: %ld\n",
				 PTR_ERR(npu->devfreq));
			npu->devfreq = NULL;
		}
	}

	pm_runtime_enable(dev);
	return 0;
}

void exynos_npu_hw_fini(struct exynos_npu_device *npu)
{
	mutex_lock(&npu->hw_lock);
	npu_power_off_locked(npu, true);
	mutex_unlock(&npu->hw_lock);
	cancel_work_sync(&npu->rprt_work);
	ida_destroy(&npu->oid_ida);
	pm_runtime_disable(npu->dev);
}

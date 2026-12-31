/*
 * Copyright (C) ST-Ericsson SA 2010
 * Author: Pierre Peiffer <pierre.peiffer@stericsson.com> for ST-Ericsson.
 * License terms: GNU General Public License (GPL), version 2.
 */

#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/mfd/db8500-prcmu.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/semaphore.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#include <cm/engine/api/communication_engine.h>
#include <cm/engine/configuration/inc/configuration_status.h>

#include "u8500_cm_regs.h"
#include "cmioctl.h"
#include "osal-kernel.h"
#include "cm_service.h"
#include "cmld.h"
#include "cm_debug.h"
#include "cm_dma.h"

void __iomem *prcmu_base;
void __iomem *prcmu_tcdm_base;

int remapRegions(void)
{
	unsigned i;

	for (i = 0; i < NB_MPC; i++) {
		osalEnv.mpc[i].base.data = ioremap((phys_addr_t)(uintptr_t)osalEnv.mpc[i].base_phys, ONE_MB);
		if (!osalEnv.mpc[i].base.data) {
			pr_err("%s: could not remap base address for %s\n", __func__, osalEnv.mpc[i].name);
			return -ENOMEM;
		}
	}

	osalEnv.hwsem_base = ioremap(U8500_HSEM_BASE, 4 * ONE_KB);
	if (!osalEnv.hwsem_base) {
		pr_err("%s: could not remap HWSEM Base\n", __func__);
		return -ENOMEM;
	}

	osalEnv.esram_base = ioremap(osalEnv.esram_base_phys, cfgESRAMSize * ONE_KB);
	if (!osalEnv.esram_base) {
		pr_err("%s: could not remap ESRAM Base\n", __func__);
		return -ENOMEM;
	}

	/* Allocate write-combined NMF SDRAM code/data segments dynamically from CMA */
	for (i = 0; i < NB_MPC; i++) {
		dma_addr_t dma_addr;

		osalEnv.mpc[i].sdram_code.data = dma_alloc_wc(osalEnv.dev,
							      osalEnv.mpc[i].sdram_code.size,
							      &dma_addr, GFP_KERNEL);
		if (!osalEnv.mpc[i].sdram_code.data) {
			dev_err(osalEnv.dev, "could not allocate %lu KiB SDRAM Code for %s\n",
				osalEnv.mpc[i].sdram_code.size / ONE_KB, osalEnv.mpc[i].name);
			return -ENOMEM;
		}
		if (dma_addr & (U8500_CM_SDRAM_ALIGN - 1)) {
			dev_err(osalEnv.dev, "SDRAM Code for %s misaligned: %pad\n",
				osalEnv.mpc[i].name, &dma_addr);
			osalEnv.mpc[i].sdram_code_phys = (u32)dma_addr;
			return -ENOMEM;
		}
		osalEnv.mpc[i].sdram_code_phys = (u32)dma_addr;
		memset(osalEnv.mpc[i].sdram_code.data, 0, osalEnv.mpc[i].sdram_code.size);

		if (osalEnv.mpc[i].sdram_data.size == 0) {
			osalEnv.mpc[i].sdram_data_phys = osalEnv.mpc[0].sdram_data_phys;
			osalEnv.mpc[i].sdram_data.data = osalEnv.mpc[0].sdram_data.data;
			osalEnv.mpc[i].sdram_data.size = osalEnv.mpc[0].sdram_data.size;
		} else {
			osalEnv.mpc[i].sdram_data.data = dma_alloc_wc(osalEnv.dev,
								      osalEnv.mpc[i].sdram_data.size,
								      &dma_addr, GFP_KERNEL);
			if (!osalEnv.mpc[i].sdram_data.data) {
				dev_err(osalEnv.dev, "could not allocate %lu KiB SDRAM Data for %s\n",
					osalEnv.mpc[i].sdram_data.size / ONE_KB, osalEnv.mpc[i].name);
				return -ENOMEM;
			}
			if (dma_addr & (U8500_CM_SDRAM_ALIGN - 1)) {
				dev_err(osalEnv.dev, "SDRAM Data for %s misaligned: %pad\n",
					osalEnv.mpc[i].name, &dma_addr);
				osalEnv.mpc[i].sdram_data_phys = (u32)dma_addr;
				return -ENOMEM;
			}
			osalEnv.mpc[i].sdram_data_phys = (u32)dma_addr;
			memset(osalEnv.mpc[i].sdram_data.data, 0, osalEnv.mpc[i].sdram_data.size);
		}
	}

	dev_info(osalEnv.dev, "NMF SDRAM via CMA: sva_code=0x%08x (%luK) sia_code=0x%08x (%luK) data=0x%08x (%luK)\n",
		 osalEnv.mpc[SVA].sdram_code_phys, osalEnv.mpc[SVA].sdram_code.size / ONE_KB,
		 osalEnv.mpc[SIA].sdram_code_phys, osalEnv.mpc[SIA].sdram_code.size / ONE_KB,
		 osalEnv.mpc[SVA].sdram_data_phys, osalEnv.mpc[SVA].sdram_data.size / ONE_KB);

	return 0;
}

void unmapRegions(void)
{
	void *data0 = osalEnv.mpc[0].sdram_data.data;
	unsigned i;

	for (i = 0; i < NB_MPC; i++) {
		if (osalEnv.mpc[i].base.data) {
			iounmap(osalEnv.mpc[i].base.data);
			osalEnv.mpc[i].base.data = NULL;
		}
		if (osalEnv.mpc[i].sdram_code.data) {
			dma_free_wc(osalEnv.dev, osalEnv.mpc[i].sdram_code.size,
				    osalEnv.mpc[i].sdram_code.data,
				    (dma_addr_t)osalEnv.mpc[i].sdram_code_phys);
			osalEnv.mpc[i].sdram_code.data = NULL;
			osalEnv.mpc[i].sdram_code_phys = 0;
		}
		if (osalEnv.mpc[i].sdram_data.data) {
			if (i == 0 || osalEnv.mpc[i].sdram_data.data != data0)
				dma_free_wc(osalEnv.dev, osalEnv.mpc[i].sdram_data.size,
					    osalEnv.mpc[i].sdram_data.data,
					    (dma_addr_t)osalEnv.mpc[i].sdram_data_phys);
			osalEnv.mpc[i].sdram_data.data = NULL;
			osalEnv.mpc[i].sdram_data_phys = 0;
		}
	}

	if (osalEnv.hwsem_base) {
		iounmap(osalEnv.hwsem_base);
		osalEnv.hwsem_base = NULL;
	}
	if (osalEnv.esram_base) {
		iounmap(osalEnv.esram_base);
		osalEnv.esram_base = NULL;
	}
}

int getNmfHwMappingDesc(t_nmf_hw_mapping_desc *nmfHwMappingDesc)
{
	if (!nmfHwMappingDesc)
		return -ENXIO;

	nmfHwMappingDesc->esramDesc.systemAddr.physical = (t_cm_physical_address)osalEnv.esram_base_phys;
	nmfHwMappingDesc->esramDesc.systemAddr.logical = (t_cm_logical_address)osalEnv.esram_base;
	nmfHwMappingDesc->esramDesc.size = cfgESRAMSize * ONE_KB;

	nmfHwMappingDesc->hwSemaphoresMappingBaseAddr.physical = U8500_HSEM_BASE;
	nmfHwMappingDesc->hwSemaphoresMappingBaseAddr.logical = (t_cm_logical_address)osalEnv.hwsem_base;

	return 0;
}

void getMpcSystemAddress(unsigned i, t_cm_system_address *mpcSystemAddress)
{
	mpcSystemAddress->physical = (t_cm_physical_address)osalEnv.mpc[i].base_phys;
	mpcSystemAddress->logical  = (t_cm_logical_address)osalEnv.mpc[i].base.data;
}

void getMpcSdramSegments(unsigned i, t_nmf_memory_segment *codeSegment, t_nmf_memory_segment *dataSegment)
{
	codeSegment->systemAddr.logical = (t_cm_logical_address)osalEnv.mpc[i].sdram_code.data;
	codeSegment->systemAddr.physical = osalEnv.mpc[i].sdram_code_phys;
	codeSegment->size = osalEnv.mpc[i].sdram_code.size;

	dataSegment->systemAddr.logical = (t_cm_logical_address)osalEnv.mpc[i].sdram_data.data;
	dataSegment->systemAddr.physical = osalEnv.mpc[i].sdram_data_phys;
	dataSegment->size = osalEnv.mpc[i].sdram_data.size;
}

void OSAL_PostDfc(t_nmf_mpc2host_handle upLayerTHIS, t_uint32 methodIndex, t_event_params_handle ptr, t_uint32 size)
{
	t_skelwrapper *skelwrapper = (t_skelwrapper *)upLayerTHIS;
	struct osal_msg *message;

	if (skelwrapper->kcb) {
		skelwrapper->kcb(skelwrapper->kcb_priv, methodIndex, ptr, size);
		CM_ENGINE_AcknowledgeEvent(skelwrapper->mpc2hostId);
		return;
	}

	if (skelwrapper->channelPriv->state == CHANNEL_CLOSED) {
		pr_warn("%s: message discarded (channel closed)\n", __func__);
		return;
	}

	message = kmalloc(sizeof(*message), GFP_ATOMIC);
	if (!message) {
		pr_err("%s: message discarded (alloc failed)\n", __func__);
		return;
	}

	INIT_LIST_HEAD(&message->msg_entry);
	message->msg_type = MSG_INTERFACE;
	message->d.itf.skelwrap = skelwrapper;
	message->d.itf.methodIdx = methodIndex;
	message->d.itf.anyPtr = ptr;
	message->d.itf.ptrSize = size;

	spin_lock_bh(&skelwrapper->channelPriv->bh_lock);
	list_add_tail(&message->msg_entry, &skelwrapper->channelPriv->messageQueue);
	spin_unlock_bh(&skelwrapper->channelPriv->bh_lock);

	wake_up(&skelwrapper->channelPriv->waitq);
}

#define MAX_LOCKS 8
static unsigned long semused;
static unsigned long lockused;
static struct mutex cmld_locks[MAX_LOCKS];
static struct semaphore cmld_semaphores[MAX_LOCKS];

t_nmf_osal_sync_handle OSAL_CreateLock(void)
{
	int i;

	for (i = 0; i < MAX_LOCKS; i++)
		if (!test_and_set_bit(i, &lockused)) {
			mutex_init(&cmld_locks[i]);
			return (t_nmf_osal_sync_handle)&cmld_locks[i];
		}
	return (t_nmf_osal_sync_handle)NULL;
}

void OSAL_Lock(t_nmf_osal_sync_handle handle)
{
	mutex_lock((struct mutex *)handle);
}

void OSAL_Unlock(t_nmf_osal_sync_handle handle)
{
	mutex_unlock((struct mutex *)handle);
}

void OSAL_DestroyLock(t_nmf_osal_sync_handle handle)
{
	int i = ((struct mutex *)handle - cmld_locks);
	clear_bit(i, &lockused);
}

t_nmf_osal_sem_handle OSAL_CreateSemaphore(t_uint32 value)
{
	int i;

	for (i = 0; i < MAX_LOCKS; i++)
		if (!test_and_set_bit(i, &semused)) {
			sema_init(&cmld_semaphores[i], value);
			return (t_nmf_osal_sem_handle)&cmld_semaphores[i];
		}
	return (t_nmf_osal_sem_handle)NULL;
}

void OSAL_SemaphorePost(t_nmf_osal_sem_handle handle, t_uint8 aCtx)
{
	up((struct semaphore *)handle);
}

t_nmf_osal_sync_error OSAL_SemaphoreWaitTimed(t_nmf_osal_sem_handle handle, t_uint32 timeOutInMs)
{
	if (down_timeout((struct semaphore *)handle, msecs_to_jiffies(timeOutInMs)))
		return SYNC_ERROR_TIMEOUT;
	return SYNC_OK;
}

void OSAL_DestroySemaphore(t_nmf_osal_sem_handle handle)
{
	int i = ((struct semaphore *)handle - cmld_semaphores);
	clear_bit(i, &semused);
}

void *OSAL_Alloc(t_cm_size size)
{
	void *mem;

	if (size == 0)
		return NULL;
	mem = (size < (2 * PAGE_SIZE - 64)) ? kmalloc(size, GFP_KERNEL) : NULL;
	if (!mem)
		mem = vmalloc(size);
	return mem;
}

void *OSAL_Alloc_Zero(t_cm_size size)
{
	void *mem;

	if (size == 0)
		return NULL;
	mem = (size < (2 * PAGE_SIZE - 64)) ? kzalloc(size, GFP_KERNEL) : NULL;
	if (!mem)
		mem = vzalloc(size);
	return mem;
}

void OSAL_Free(void *mem)
{
	if (!mem)
		return;
	if (is_vmalloc_addr(mem))
		vfree(mem);
	else
		kfree(mem);
}

t_cm_error OSAL_Copy(void *dst, const void *src, t_cm_size size)
{
	if ((unsigned long)src >= TASK_SIZE) {
		memcpy(dst, src, size);
		return CM_OK;
	}
	if (copy_from_user(dst, src, size))
		return CM_UNKNOWN_MEMORY_HANDLE;
	return CM_OK;
}

void OSAL_Write64(t_nmf_trace_channel channel, t_uint8 isTimestamped, t_uint64 value)
{
}

void OSAL_Log(const char *format, int param1, int param2, int param3, int param4, int param5, int param6)
{
	printk(format, param1, param2, param3, param4, param5, param6);
}

void OSAL_DisablePwrRessource(t_nmf_power_resource resource, t_uint32 firstParam, t_uint32 secondParam)
{
	switch (resource) {
	case CM_OSAL_POWER_SxA_CLOCK: {
		unsigned idx = COREIDX(firstParam);
		struct osal_msg msg;

		if (idx >= NB_MPC)
			return;
		if (firstParam == SIA_CORE_ID)
			cmdma_stop_dma();
		if (regulator_disable(osalEnv.mpc[idx].mmdsp_regulator) < 0)
			pr_err("CM Driver(%s): can't disable regulator %s-mmdsp\n",
			       __func__, osalEnv.mpc[idx].name);
		msg.msg_type = MSG_SERVICE;
		msg.d.srv.srvType = NMF_SERVICE_SHUTDOWN;
		msg.d.srv.srvData.shutdown.coreid = firstParam;
		dispatch_service_msg(&msg);
		break;
	}
	case CM_OSAL_POWER_SxA_AUTOIDLE:
		break;
	case CM_OSAL_POWER_SxA_HARDWARE: {
		unsigned idx = COREIDX(firstParam);
		if (idx >= NB_MPC)
			return;
		if (firstParam == SIA_CORE_ID) {
			if (osalEnv.ipi2c_clk)
				clk_disable_unprepare(osalEnv.ipi2c_clk);
			if (osalEnv.bml_clk)
				clk_disable_unprepare(osalEnv.bml_clk);
		}
		if (regulator_disable(osalEnv.mpc[idx].pipe_regulator) < 0)
			pr_err("CM Driver(%s): can't disable regulator %s-pipe\n",
			       __func__, osalEnv.mpc[idx].name);
		if (firstParam == SVA_CORE_ID) {
			prcmu_qos_remove_requirement(PRCMU_QOS_DDR_OPP, "sva");
			prcmu_qos_remove_requirement(PRCMU_QOS_APE_OPP, "sva");
		}
		break;
	}
	case CM_OSAL_POWER_HSEM:
	case CM_OSAL_POWER_SDRAM:
		break;
	case CM_OSAL_POWER_ESRAM: {
		int i;
		secondParam = (firstParam + secondParam - U8500_ESRAM_BANK1 - 1);
		if (((int)secondParam) < 0)
			break;
		secondParam /= (2 * U8500_ESRAM_BANK_SIZE);
		WARN_ON(secondParam > 1);
		if (firstParam < U8500_ESRAM_BANK1)
			firstParam = 0;
		else
			firstParam = (firstParam - U8500_ESRAM_BANK1) / (2 * U8500_ESRAM_BANK_SIZE);
		for (i = firstParam; i <= secondParam; i++) {
			if (regulator_disable(osalEnv.esram_regulator[i]) < 0)
				pr_err("CM Driver(%s): can't disable esram %s\n", __func__, i ? "34" : "12");
		}
		break;
	}
	default:
		break;
	}
}

t_cm_error OSAL_EnablePwrRessource(t_nmf_power_resource resource, t_uint32 firstParam, t_uint32 secondParam)
{
	switch (resource) {
	case CM_OSAL_POWER_SxA_CLOCK: {
		unsigned idx = COREIDX(firstParam);
		if (idx >= NB_MPC)
			return CM_INVALID_PARAMETER;
		if (regulator_enable(osalEnv.mpc[idx].mmdsp_regulator) < 0)
			pr_err("CM Driver(%s): can't enable regulator %s-mmdsp\n",
			       __func__, osalEnv.mpc[idx].name);
		break;
	}
	case CM_OSAL_POWER_SxA_AUTOIDLE:
		break;
	case CM_OSAL_POWER_SxA_HARDWARE: {
		unsigned idx = COREIDX(firstParam);
		if (idx >= NB_MPC)
			return CM_INVALID_PARAMETER;
		if (firstParam == SVA_CORE_ID) {
			prcmu_qos_add_requirement(PRCMU_QOS_APE_OPP, "sva", 100);
			prcmu_qos_add_requirement(PRCMU_QOS_DDR_OPP, "sva", 100);
		}
		if (regulator_enable(osalEnv.mpc[idx].pipe_regulator) < 0)
			pr_err("CM Driver(%s): can't enable regulator %s-pipe\n",
			       __func__, osalEnv.mpc[idx].name);
		if (firstParam == SIA_CORE_ID) {
			if (osalEnv.bml_clk)
				clk_prepare_enable(osalEnv.bml_clk);
			if (osalEnv.ipi2c_clk)
				clk_prepare_enable(osalEnv.ipi2c_clk);
			/* mmio_cam_init_mmdsp_timer: clear SIA_TIMER_ITC */
			if (osalEnv.mpc[SIA].base.data)
				writel(0, (void __iomem *)osalEnv.mpc[SIA].base.data + 0x5bc00);
		}
		break;
	}
	case CM_OSAL_POWER_HSEM:
	case CM_OSAL_POWER_SDRAM:
		break;
	case CM_OSAL_POWER_ESRAM: {
		int i;
		secondParam = (firstParam + secondParam - U8500_ESRAM_BANK1 - 1);
		if (((int)secondParam) < 0)
			break;
		secondParam /= (2 * U8500_ESRAM_BANK_SIZE);
		WARN_ON(secondParam > 1);
		if (firstParam < U8500_ESRAM_BANK1)
			firstParam = 0;
		else
			firstParam = (firstParam - U8500_ESRAM_BANK1) / (2 * U8500_ESRAM_BANK_SIZE);
		for (i = firstParam; i <= secondParam; i++) {
			if (regulator_enable(osalEnv.esram_regulator[i]) < 0)
				pr_err("CM Driver(%s): can't enable esram %s\n", __func__, i ? "34" : "12");
		}
		break;
	}
	default:
		return CM_INVALID_PARAMETER;
	}
	return CM_OK;
}

void OSAL_GeneratePanic(t_nmf_core_id coreId, t_uint32 reason)
{
	struct osal_msg msg;

	msg.msg_type = MSG_SERVICE;
	msg.d.srv.srvType = NMF_SERVICE_PANIC;
	msg.d.srv.srvData.panic.panicReason = MPC_NOT_RESPONDING_PANIC;
	msg.d.srv.srvData.panic.panicSource = MPC_EE;
	msg.d.srv.srvData.panic.info.mpc.coreid = coreId;
	msg.d.srv.srvData.panic.info.mpc.faultingComponent = 0;
	msg.d.srv.srvData.panic.info.mpc.panicInfo1 = reason;
	msg.d.srv.srvData.panic.info.mpc.panicInfo2 = 0;
	dispatch_service_msg(&msg);
}

void OSAL_Panic(void)
{
	pr_err("FATAL ISSUE IN THE CM DRIVER !!\n");
	WARN_ON(1);
}

void OSAL_CleanDCache(t_uint32 startAddr, t_uint32 size)
{
	wmb();
}

void OSAL_mb(void)
{
	mb();
}

t_uint64 OSAL_GetPrcmuTimer(void)
{
	t_uint64 msbBefore;
	t_uint32 lsb;
	t_uint64 msbAfter;

	msbBefore = ~ioread32(prcmu_tcdm_base + 0xDE4);
	lsb = ~ioread32(prcmu_base + 0x454);
	msbAfter = ~ioread32(prcmu_tcdm_base + 0xDE4);

	if (msbBefore == msbAfter || lsb >= 0x80000000UL)
		return (((msbBefore & 0xffffffUL) << 32) + lsb);
	return (((msbAfter & 0xffffffUL) << 32) + lsb);
}

PUBLIC void OSAL_DisableServiceMessages(void)
{
	tasklet_disable(&cmld_service_tasklet);
}

PUBLIC void OSAL_EnableServiceMessages(void)
{
	tasklet_enable(&cmld_service_tasklet);
}

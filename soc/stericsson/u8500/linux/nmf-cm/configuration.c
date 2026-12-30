/*
 * Copyright (C) ST-Ericsson SA 2010
 * Author: Pierre Peiffer <pierre.peiffer@stericsson.com> for ST-Ericsson.
 * License terms: GNU General Public License (GPL), version 2.
 */

#include <linux/module.h>
#include <cm/engine/api/configuration_engine.h>
#include <cm/engine/configuration/inc/configuration_status.h>
#include <cm/engine/power_mgt/inc/power.h>
#include "u8500_cm_regs.h"
#include "osal-kernel.h"

/*
 * Keep CM's ESRAM pool strictly within 0x40020000..0x4007FFFF (384 KiB):
 * DMA40-LCPA sits at 0x40010000..0x400107FF (ESRAM0) and DMA40-LCLA sits
 * at 0x40080000..0x40081FFF (ESRAM3+4).  Overlapping 0x40010000 let SVA
 * overwrite live DMA40 descriptors and deadlock eMMC (mmc_blk_rw_wait).
 */
#define U8500_ESRAM_CM_BASE U8500_ESRAM_BANK1
#define U8500_ESRAM_CM_SIZE 384

struct OsalEnvironment osalEnv = {
	.mpc = {
		{
			.coreId           = SVA_CORE_ID,
			.name             = "sva",
			.base_phys        = (void *)U8500_SVA_BASE,
			.trace_read_count = ATOMIC_INIT(0),
		},
		{
			.coreId           = SIA_CORE_ID,
			.name             = "sia",
			.base_phys        = (void *)U8500_SIA_BASE,
			.trace_read_count = ATOMIC_INIT(0),
		},
	},
};

module_param_named(cm_debug_level, cm_debug_level, long, S_IWUSR | S_IRUGO);
MODULE_PARM_DESC(cm_debug_level, "Debug level of NMF Core");

module_param_named(cm_error_break, cm_error_break, long, S_IWUSR | S_IRUGO);
MODULE_PARM_DESC(cm_error_break, "Stop on error");

module_param_named(cmIntensiveCheckState, cmIntensiveCheckState, long, S_IWUSR | S_IRUGO);
MODULE_PARM_DESC(cmIntensiveCheckState, "Add additional intensive checks");

DECLARE_MPC_PARAM(SVA, SDRAM_DATA_SIZE, "", 1);
DECLARE_MPC_PARAM(SIA, 0, "\n\t\t\t(0 means shared with SVA)", 2);

bool cfgCommunicationLocationInSDRAM = true;
module_param(cfgCommunicationLocationInSDRAM, bool, S_IRUGO);

bool cfgSemaphoreTypeHSEM = true;
module_param(cfgSemaphoreTypeHSEM, bool, S_IRUGO);

int cfgESRAMSize;
module_param(cfgESRAMSize, uint, S_IRUGO);

int init_config(void)
{
	if (cfgMpcSDRAMCodeSize_SVA == 0 || cfgMpcSDRAMCodeSize_SIA == 0) {
		pr_err("SDRAM code size must be greater than 0\n");
		return -EINVAL;
	}
	if (cfgMpcSDRAMDataSize_SVA == 0) {
		pr_err("SDRAM data size for SVA must be greater than 0\n");
		return -EINVAL;
	}

	osalEnv.esram_base_phys = U8500_ESRAM_CM_BASE;
	cfgESRAMSize = U8500_ESRAM_CM_SIZE;

	osalEnv.mpc[SVA].nbYramBanks     = cfgMpcYBanks_SVA;
	osalEnv.mpc[SVA].eeId            = cfgSchedulerTypeHybrid_SVA ? HYBRID_EXECUTIVE_ENGINE : SYNCHRONOUS_EXECUTIVE_ENGINE;
	osalEnv.mpc[SVA].sdram_code.size = cfgMpcSDRAMCodeSize_SVA * ONE_KB;
	osalEnv.mpc[SVA].sdram_data.size = cfgMpcSDRAMDataSize_SVA * ONE_KB;
	osalEnv.mpc[SVA].base.size       = 128 * ONE_KB;
	spin_lock_init(&osalEnv.mpc[SVA].trace_reader_lock);

	osalEnv.mpc[SIA].nbYramBanks     = cfgMpcYBanks_SIA;
	osalEnv.mpc[SIA].eeId            = cfgSchedulerTypeHybrid_SIA ? HYBRID_EXECUTIVE_ENGINE : SYNCHRONOUS_EXECUTIVE_ENGINE;
	osalEnv.mpc[SIA].sdram_code.size = cfgMpcSDRAMCodeSize_SIA * ONE_KB;
	osalEnv.mpc[SIA].sdram_data.size = cfgMpcSDRAMDataSize_SIA * ONE_KB;
	osalEnv.mpc[SIA].base.size       = 128 * ONE_KB;
	spin_lock_init(&osalEnv.mpc[SIA].trace_reader_lock);

	return 0;
}

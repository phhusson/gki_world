/*
 * Copyright (C) ST-Ericsson SA 2010
 * Author: Pierre Peiffer <pierre.peiffer@stericsson.com> for ST-Ericsson.
 * License terms: GNU General Public License (GPL), version 2.
 */

#ifndef OSAL_KERNEL_H
#define OSAL_KERNEL_H

#include <linux/clk.h>
#include <linux/interrupt.h>
#include <linux/regulator/consumer.h>
#include <linux/plist.h>
#include <linux/version.h>
#include <cm/engine/api/channel_engine.h>
#include <cm/engine/api/control/configuration_engine.h>
#include <cm/engine/api/perfmeter_engine.h>
#define _CM_ELF_H
#include <cm/engine/os_adaptation_layer/inc/os_adaptation_layer.h>

#include "configuration.h"

struct cm_mem_blob {
	void *data;
	unsigned long size;
};

struct mpcConfig {
	const t_nmf_core_id coreId;
	const char *name;
	t_uint8 nbYramBanks;
	t_nmf_executive_engine_id eeId;
	const void *base_phys;
	struct cm_mem_blob base;
	u32 sdram_code_phys;
	struct cm_mem_blob sdram_code;
	u32 sdram_data_phys;
	struct cm_mem_blob sdram_data;
	int interrupt0;
	int interrupt1;
	struct tasklet_struct tasklet;
	struct regulator *mmdsp_regulator;
	struct regulator *pipe_regulator;
	atomic_t trace_read_count;
	spinlock_t trace_reader_lock;
	struct task_struct *trace_reader;
};

struct OsalEnvironment {
	struct device *dev;
	struct mpcConfig mpc[NB_MPC];
	int hsem_irq;
	struct tasklet_struct hsem_tasklet;
	void __iomem *hwsem_base;
	unsigned long esram_base_phys;
	void __iomem *esram_base;
	struct regulator *esram_regulator[NB_ESRAM];
	struct clk *bml_clk;
	struct clk *ipi2c_clk;
};

typedef struct {
	struct list_head entry;
	t_cm_bf_mpc2host_handle mpc2hostId;
	t_nmf_mpc2host_handle upperLayerThis;
	struct cm_channel_priv *channelPriv;
	void (*kcb)(void *priv, u32 method_idx, const void *params, size_t size);
	void *kcb_priv;
} t_skelwrapper;

struct osal_msg {
	struct {
		struct list_head entry;
		t_message_type type;
	} hdr;
#define msg_entry hdr.entry
#define msg_type hdr.type
	union {
		struct {
			t_skelwrapper *skelwrap;
			t_uint32 methodIdx;
			t_event_params_handle anyPtr;
			t_uint32 ptrSize;
		} itf;
		struct {
			t_nmf_service_type srvType;
			t_nmf_service_data srvData;
		} srv;
	} d;
};

extern struct OsalEnvironment osalEnv;

int remapRegions(void);
void unmapRegions(void);
int getNmfHwMappingDesc(t_nmf_hw_mapping_desc *nmfHwMappingDesc);
void getMpcSystemAddress(unsigned i, t_cm_system_address *mpcSystemAddress);
void getMpcSdramSegments(unsigned i, t_nmf_memory_segment *codeSegment, t_nmf_memory_segment *dataSegment);

extern void __iomem *prcmu_base;
extern void __iomem *prcmu_tcdm_base;
extern const char *cmld_devname[];

#endif /* OSAL_KERNEL_H */

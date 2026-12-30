/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * In-kernel API exported by u8500_cm.ko for DB8500 SVA/SIA media drivers
 * (e.g. u8500-vdec V4L2 M2M H.264 decoder).
 */
#ifndef U8500_CM_KAPI_H
#define U8500_CM_KAPI_H

#include <linux/types.h>

/* Core IDs matching share/inc/nmf.h (ARM=0, SVA=1, SIA=2) */
#define U8500_CM_CORE_SVA		1
#define U8500_CM_CORE_SIA		2

/* MPC memory types matching cm/engine/memory/inc/memory_type.h */
#define U8500_CM_MEM_ESRAM16		2
#define U8500_CM_MEM_SDRAM16		4
#define U8500_CM_MEM_SDRAM24		5

/* Scheduling priorities */
#define U8500_CM_PRIO_NORMAL		1
#define U8500_CM_PRIO_URGENT		2

typedef void (*u8500_cm_kcb_t)(void *priv, u32 method_idx,
			       const void *params, size_t size);

struct u8500_cm_domain_cfg {
	u8 core_id;
	u32 esram_code_off, esram_code_sz;
	u32 esram_data_off, esram_data_sz;
	u32 sdram_code_off, sdram_code_sz;
	u32 sdram_data_off, sdram_data_sz;
};

struct u8500_cm_client;
struct u8500_cm_kbind;

struct u8500_cm_client *u8500_cm_client_create(void);
void u8500_cm_client_destroy(struct u8500_cm_client *cl);

int u8500_cm_push_component(const char *name, const void *data, size_t size);

int u8500_cm_create_domain(struct u8500_cm_client *cl,
			   const struct u8500_cm_domain_cfg *cfg,
			   u32 *domain_out);
void u8500_cm_destroy_domain(u32 domain);

int u8500_cm_instantiate(struct u8500_cm_client *cl, u32 domain,
			 const char *tmpl, const char *local_name,
			 const void *data, size_t size, u32 prio,
			 u32 *comp_out);
int u8500_cm_start_component(struct u8500_cm_client *cl, u32 comp);
int u8500_cm_stop_component(struct u8500_cm_client *cl, u32 comp);
int u8500_cm_destroy_component(struct u8500_cm_client *cl, u32 comp);

int u8500_cm_bind_sync(struct u8500_cm_client *cl, u32 client_comp,
		       const char *client_itf, u32 server_comp,
		       const char *server_itf);
int u8500_cm_bind_async(struct u8500_cm_client *cl, u32 client_comp,
			const char *client_itf, u32 server_comp,
			const char *server_itf, u32 depth,
			const void *ev_data, size_t ev_size);

int u8500_cm_bind_from_host(struct u8500_cm_client *cl, u32 server_comp,
			    const char *server_itf, u32 depth,
			    const void *sk_data, size_t sk_size,
			    u32 *h2m_out);
void u8500_cm_unbind_from_host(u32 h2m);

int u8500_cm_bind_to_host(struct u8500_cm_client *cl, u32 client_comp,
			  const char *client_itf, u32 depth,
			  const void *st_data, size_t st_size,
			  u8500_cm_kcb_t cb, void *priv,
			  struct u8500_cm_kbind **bind_out);
void u8500_cm_unbind_to_host(struct u8500_cm_client *cl,
			     struct u8500_cm_kbind *bind);

int u8500_cm_push_event(struct u8500_cm_client *cl, u32 h2m,
			const void *args, size_t size, u32 method_idx);

int u8500_cm_alloc_mpc_mem(struct u8500_cm_client *cl, u32 domain,
			   u32 mem_type, u32 size_words, u32 align_mask,
			   u32 *handle_out, u32 *phys_out, void **virt_out);
void u8500_cm_free_mpc_mem(u32 handle);

#endif /* U8500_CM_KAPI_H */

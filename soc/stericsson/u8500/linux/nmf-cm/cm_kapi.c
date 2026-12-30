// SPDX-License-Identifier: GPL-2.0-only
/*
 * In-kernel API wrapper over ST-Ericsson NMF Component Manager (u8500_cm.ko).
 */

#include <linux/atomic.h>
#include <linux/export.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <cm/engine/api/cm_engine.h>
#include "osal-kernel.h"
#include "u8500_cm_kapi.h"

struct u8500_cm_client {
	t_nmf_client_id id;
	struct mutex h2m_lock;
};

struct u8500_cm_kbind {
	u32 client_comp;
	char itf[MAX_INTERFACE_NAME_LENGTH];
	t_skelwrapper skel;
};

static atomic_t cm_kclient_seq = ATOMIC_INIT(1);

struct u8500_cm_client *u8500_cm_client_create(void)
{
	struct u8500_cm_client *cl;

	cl = kzalloc(sizeof(*cl), GFP_KERNEL);
	if (!cl)
		return NULL;

	/* Synthetic client IDs in upper range so they never collide with PIDs */
	cl->id = (t_nmf_client_id)(0x40000000 | (atomic_inc_return(&cm_kclient_seq) & 0x0fffffff));
	mutex_init(&cl->h2m_lock);
	return cl;
}
EXPORT_SYMBOL_GPL(u8500_cm_client_create);

void u8500_cm_client_destroy(struct u8500_cm_client *cl)
{
	if (!cl)
		return;
	CM_ENGINE_FlushComponents(cl->id);
	CM_ENGINE_FlushMemoryDomains(cl->id);
	kfree(cl);
}
EXPORT_SYMBOL_GPL(u8500_cm_client_destroy);

int u8500_cm_push_component(const char *name, const void *data, size_t size)
{
	t_cm_error err;

	if (!name || !data || !size)
		return -EINVAL;
	err = CM_ENGINE_PushComponent(name, data, (t_cm_size)size);
	return (err == CM_OK || err == CM_COMPONENT_EXIST) ? 0 : -EIO;
}
EXPORT_SYMBOL_GPL(u8500_cm_push_component);

int u8500_cm_create_domain(struct u8500_cm_client *cl,
			   const struct u8500_cm_domain_cfg *cfg,
			   u32 *domain_out)
{
	t_cm_domain_memory dom = {};
	t_cm_domain_id id = 0;
	t_cm_error err;

	if (!cl || !cfg || !domain_out)
		return -EINVAL;

	dom.coreId = (t_nmf_core_id)cfg->core_id;
	dom.esramCode.offset = cfg->esram_code_off;
	dom.esramCode.size   = cfg->esram_code_sz;
	dom.esramData.offset = cfg->esram_data_off;
	dom.esramData.size   = cfg->esram_data_sz;
	dom.sdramCode.offset = cfg->sdram_code_off;
	dom.sdramCode.size   = cfg->sdram_code_sz;
	dom.sdramData.offset = cfg->sdram_data_off;
	dom.sdramData.size   = cfg->sdram_data_sz;

	err = CM_ENGINE_CreateMemoryDomain(cl->id, &dom, &id);
	if (err != CM_OK) {
		pr_err("u8500_cm: CreateMemoryDomain failed (%d)\n", err);
		return -ENOMEM;
	}
	*domain_out = (u32)id;
	return 0;
}
EXPORT_SYMBOL_GPL(u8500_cm_create_domain);

void u8500_cm_destroy_domain(u32 domain)
{
	if (domain)
		CM_ENGINE_DestroyMemoryDomain((t_cm_domain_id)domain);
}
EXPORT_SYMBOL_GPL(u8500_cm_destroy_domain);

int u8500_cm_instantiate(struct u8500_cm_client *cl, u32 domain,
			 const char *tmpl, const char *local_name,
			 const void *data, size_t size, u32 prio,
			 u32 *comp_out)
{
	t_cm_instance_handle h = 0;
	t_cm_error err;

	if (!cl || !tmpl || !comp_out)
		return -EINVAL;

	err = CM_ENGINE_InstantiateComponent(tmpl, (t_cm_domain_id)domain,
					     cl->id, (t_nmf_ee_priority)prio,
					     local_name, (const char *)data, &h);
	if (err != CM_OK) {
		pr_err("u8500_cm: Instantiate(%s) failed (%d)\n", tmpl, err);
		return -EIO;
	}
	*comp_out = (u32)h;
	return 0;
}
EXPORT_SYMBOL_GPL(u8500_cm_instantiate);

int u8500_cm_start_component(struct u8500_cm_client *cl, u32 comp)
{
	t_cm_error err = CM_ENGINE_StartComponent((t_cm_instance_handle)comp, cl->id);
	return (err == CM_OK) ? 0 : -EIO;
}
EXPORT_SYMBOL_GPL(u8500_cm_start_component);

int u8500_cm_stop_component(struct u8500_cm_client *cl, u32 comp)
{
	t_cm_error err = CM_ENGINE_StopComponent((t_cm_instance_handle)comp, cl->id);
	return (err == CM_OK) ? 0 : -EIO;
}
EXPORT_SYMBOL_GPL(u8500_cm_stop_component);

int u8500_cm_destroy_component(struct u8500_cm_client *cl, u32 comp)
{
	t_cm_error err = CM_ENGINE_DestroyComponent((t_cm_instance_handle)comp, cl->id);
	return (err == CM_OK) ? 0 : -EIO;
}
EXPORT_SYMBOL_GPL(u8500_cm_destroy_component);

int u8500_cm_bind_sync(struct u8500_cm_client *cl, u32 client_comp,
		       const char *client_itf, u32 server_comp,
		       const char *server_itf)
{
	t_cm_error err = CM_ENGINE_BindComponent((t_cm_instance_handle)client_comp,
						 client_itf,
						 (t_cm_instance_handle)server_comp,
						 server_itf, FALSE, cl->id, NULL);
	if (err != CM_OK) {
		pr_err("u8500_cm: BindSync(%s->%s) failed (%d)\n",
		       client_itf, server_itf, err);
		return -EIO;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(u8500_cm_bind_sync);

int u8500_cm_bind_async(struct u8500_cm_client *cl, u32 client_comp,
			const char *client_itf, u32 server_comp,
			const char *server_itf, u32 depth,
			const void *ev_data, size_t ev_size)
{
	t_cm_error err;

	err = CM_ENGINE_BindComponentAsynchronous((t_cm_instance_handle)client_comp,
						  client_itf,
						  (t_cm_instance_handle)server_comp,
						  server_itf, depth,
						  CM_MM_MPC_SDRAM24, cl->id,
						  (const char *)ev_data, NULL);
	if (err != CM_OK) {
		pr_err("u8500_cm: BindAsync(%s->%s) failed (%d)\n",
		       client_itf, server_itf, err);
		return -EIO;
	}
	return 0;
}
EXPORT_SYMBOL_GPL(u8500_cm_bind_async);

int u8500_cm_bind_from_host(struct u8500_cm_client *cl, u32 server_comp,
			    const char *server_itf, u32 depth,
			    const void *sk_data, size_t sk_size,
			    u32 *h2m_out)
{
	t_cm_bf_host2mpc_handle h2m = 0;
	t_cm_error err;

	err = CM_ENGINE_BindComponentFromCMCore((t_cm_instance_handle)server_comp,
						server_itf, depth,
						CM_MM_MPC_SDRAM24, &h2m,
						cl->id, (const char *)sk_data);
	if (err != CM_OK) {
		pr_err("u8500_cm: BindFromHost(%s) failed (%d)\n", server_itf, err);
		return -EIO;
	}
	*h2m_out = (u32)h2m;
	return 0;
}
EXPORT_SYMBOL_GPL(u8500_cm_bind_from_host);

void u8500_cm_unbind_from_host(u32 h2m)
{
	if (h2m)
		CM_ENGINE_UnbindComponentFromCMCore((t_cm_bf_host2mpc_handle)h2m);
}
EXPORT_SYMBOL_GPL(u8500_cm_unbind_from_host);

int u8500_cm_bind_to_host(struct u8500_cm_client *cl, u32 client_comp,
			  const char *client_itf, u32 depth,
			  const void *st_data, size_t st_size,
			  u8500_cm_kcb_t cb, void *priv,
			  struct u8500_cm_kbind **bind_out)
{
	struct u8500_cm_kbind *kb;
	t_cm_error err;

	if (!cl || !client_itf || !cb || !bind_out)
		return -EINVAL;

	kb = kzalloc(sizeof(*kb), GFP_KERNEL);
	if (!kb)
		return -ENOMEM;

	kb->client_comp = client_comp;
	strscpy(kb->itf, client_itf, sizeof(kb->itf));
	kb->skel.kcb = cb;
	kb->skel.kcb_priv = priv;

	err = CM_ENGINE_BindComponentToCMCore((t_cm_instance_handle)client_comp,
					      kb->itf, depth,
					      (t_nmf_mpc2host_handle)&kb->skel,
					      (const char *)st_data,
					      &kb->skel.mpc2hostId, cl->id);
	if (err != CM_OK) {
		pr_err("u8500_cm: BindToHost(%s) failed (%d)\n", client_itf, err);
		kfree(kb);
		return -EIO;
	}
	*bind_out = kb;
	return 0;
}
EXPORT_SYMBOL_GPL(u8500_cm_bind_to_host);

void u8500_cm_unbind_to_host(struct u8500_cm_client *cl,
			     struct u8500_cm_kbind *bind)
{
	t_nmf_mpc2host_handle up = 0;

	if (!cl || !bind)
		return;
	CM_ENGINE_UnbindComponentToCMCore((t_cm_instance_handle)bind->client_comp,
					  bind->itf, &up, cl->id);
	kfree(bind);
}
EXPORT_SYMBOL_GPL(u8500_cm_unbind_to_host);

int u8500_cm_push_event(struct u8500_cm_client *cl, u32 h2m,
			const void *args, size_t size, u32 method_idx)
{
	t_event_params_handle ev;
	t_cm_error err;

	mutex_lock(&cl->h2m_lock);
	ev = CM_ENGINE_AllocEvent((t_cm_bf_host2mpc_handle)h2m);
	if (!ev) {
		mutex_unlock(&cl->h2m_lock);
		return -ENOSPC;
	}
	if (size && args)
		memcpy(ev, args, size);
	err = CM_ENGINE_PushEvent((t_cm_bf_host2mpc_handle)h2m, ev, method_idx);
	mutex_unlock(&cl->h2m_lock);
	return (err == CM_OK) ? 0 : -EIO;
}
EXPORT_SYMBOL_GPL(u8500_cm_push_event);

int u8500_cm_alloc_mpc_mem(struct u8500_cm_client *cl, u32 domain,
			   u32 mem_type, u32 size_words, u32 align_mask,
			   u32 *handle_out, u32 *phys_out, void **virt_out)
{
	t_cm_memory_handle h = 0;
	t_cm_system_address sys = {};
	t_cm_error err;

	err = CM_ENGINE_AllocMpcMemory((t_cm_domain_id)domain, cl->id,
				       (t_cm_mpc_memory_type)mem_type,
				       size_words, align_mask, &h);
	if (err != CM_OK)
		return -ENOMEM;

	err = CM_ENGINE_GetMpcMemorySystemAddress(h, &sys);
	if (err != CM_OK) {
		CM_ENGINE_FreeMpcMemory(h);
		return -EIO;
	}
	if (handle_out)
		*handle_out = (u32)h;
	if (phys_out)
		*phys_out = (u32)sys.physical;
	if (virt_out)
		*virt_out = (void *)(uintptr_t)sys.logical;
	return 0;
}
EXPORT_SYMBOL_GPL(u8500_cm_alloc_mpc_mem);

void u8500_cm_free_mpc_mem(u32 handle)
{
	if (handle)
		CM_ENGINE_FreeMpcMemory((t_cm_memory_handle)handle);
}
EXPORT_SYMBOL_GPL(u8500_cm_free_mpc_mem);

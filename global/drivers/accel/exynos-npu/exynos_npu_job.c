// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos9820 NPU drm_sched job execution, dma_fence / drm_syncobj
 * synchronization, and NCP model lifecycle management.
 */

#include <linux/dma-resv.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_syncobj.h>

#include "exynos_npu.h"

static struct exynos_npu_job *to_exynos_npu_job(struct drm_sched_job *sched_job)
{
	return container_of(sched_job, struct exynos_npu_job, base);
}

static void exynos_npu_model_release(struct kref *ref)
{
	struct exynos_npu_model *model =
		container_of(ref, struct exynos_npu_model, refcount);

	if (model->oid)
		ida_free(&model->npu->oid_ida, model->oid);
	if (model->ncp_bo)
		drm_gem_object_put(model->ncp_bo);
	kfree(model);
}

static void exynos_npu_model_put(struct exynos_npu_model *model)
{
	if (model)
		kref_put(&model->refcount, exynos_npu_model_release);
}

static const char *exynos_npu_fence_get_driver_name(struct dma_fence *fence)
{
	return "exynos-npu";
}

static const char *exynos_npu_fence_get_timeline_name(struct dma_fence *fence)
{
	return "exynos9820-npu";
}

static const struct dma_fence_ops exynos_npu_fence_ops = {
	.get_driver_name = exynos_npu_fence_get_driver_name,
	.get_timeline_name = exynos_npu_fence_get_timeline_name,
};

static void exynos_npu_job_release(struct kref *ref)
{
	struct exynos_npu_job *job =
		container_of(ref, struct exynos_npu_job, refcount);
	u32 i;

	if (job->hw_fence) {
		if (job->hw_fence->ops)
			dma_fence_put(job->hw_fence);
		else
			kfree(job->hw_fence);
	}
	dma_fence_put(job->done_fence);

	for (i = 0; i < job->bo_count; i++) {
		if (job->bos && job->bos[i])
			drm_gem_object_put(job->bos[i]);
	}
	kfree(job->bos);
	kfree(job->bo_flags);

	if (job->frame_av_bo)
		drm_gem_object_put(job->frame_av_bo);

	exynos_npu_model_put(job->model);
	kfree(job);
}

static void exynos_npu_job_put(struct exynos_npu_job *job)
{
	kref_put(&job->refcount, exynos_npu_job_release);
}

void exynos_npu_job_complete(struct exynos_npu_job *job, int err)
{
	if (err)
		dma_fence_set_error(job->hw_fence, err);
	dma_fence_signal(job->hw_fence);
	exynos_npu_job_put(job);
}

static struct dma_fence *exynos_npu_job_run(struct drm_sched_job *sched_job)
{
	struct exynos_npu_job *job = to_exynos_npu_job(sched_job);
	struct exynos_npu_device *npu = job->npu;
	struct dma_fence *fence = job->hw_fence;
	int ret;

	if (unlikely(job->base.s_fence->finished.error))
		return NULL;

	dma_fence_init(fence, &exynos_npu_fence_ops, &npu->fence_lock,
		       npu->fence_context, ++npu->fence_seqno);

	/* Take a reference for drm_sched (returned) and one for HW completion */
	dma_fence_get(fence);
	kref_get(&job->refcount);

	ret = exynos_npu_submit_hw_job(npu, job);
	if (ret) {
		exynos_npu_job_put(job);
		dma_fence_set_error(fence, ret);
		dma_fence_signal(fence);
	}

	return fence;
}

static enum drm_gpu_sched_stat
exynos_npu_job_timedout(struct drm_sched_job *bad)
{
	struct exynos_npu_job *job = to_exynos_npu_job(bad);
	struct exynos_npu_device *npu = job->npu;
	int ret;

	dev_err(npu->dev,
		"NPU job timed out (oid=%u fid=%u mid=%d), resetting firmware\n",
		job->model->oid, job->frame_id, job->mid);

	drm_sched_stop(&npu->sched, bad);
	exynos_npu_abort_inflight_jobs(npu, -ETIMEDOUT);

	ret = exynos_npu_hw_reset(npu);
	if (ret)
		dev_err(npu->dev, "NPU reset after timeout failed: %d\n", ret);

	drm_sched_start(&npu->sched, 0);
	return DRM_GPU_SCHED_STAT_RESET;
}

static void exynos_npu_job_free(struct drm_sched_job *sched_job)
{
	struct exynos_npu_job *job = to_exynos_npu_job(sched_job);

	drm_sched_job_cleanup(sched_job);
	exynos_npu_job_put(job);
}

static const struct drm_sched_backend_ops exynos_npu_sched_ops = {
	.run_job = exynos_npu_job_run,
	.timedout_job = exynos_npu_job_timedout,
	.free_job = exynos_npu_job_free,
};

int exynos_npu_sched_init(struct exynos_npu_device *npu)
{
	struct drm_sched_init_args args = {
		.ops = &exynos_npu_sched_ops,
		.num_rqs = DRM_SCHED_PRIORITY_COUNT,
		.credit_limit = NPU_SCHED_CREDITS,
		.timeout = msecs_to_jiffies(NPU_JOB_TIMEOUT_MS),
		.name = dev_name(npu->dev),
		.dev = npu->dev,
	};
	int ret;

	mutex_init(&npu->sched_lock);
	spin_lock_init(&npu->fence_lock);
	npu->fence_context = dma_fence_context_alloc(1);

	ret = drm_sched_init(&npu->sched, &args);
	if (ret) {
		dev_err(npu->dev, "drm_sched_init failed: %d\n", ret);
		return ret;
	}
	return 0;
}

void exynos_npu_sched_fini(struct exynos_npu_device *npu)
{
	drm_sched_fini(&npu->sched);
}

int exynos_npu_file_open(struct exynos_npu_file_priv *fpriv)
{
	struct drm_gpu_scheduler *sched = &fpriv->npu->sched;

	xa_init(&fpriv->models);
	mutex_init(&fpriv->models_lock);

	return drm_sched_entity_init(&fpriv->sched_entity,
				     DRM_SCHED_PRIORITY_NORMAL,
				     &sched, 1, NULL);
}

static void exynos_npu_model_unload_fw(struct exynos_npu_model *model)
{
	struct exynos_npu_device *npu = model->npu;

	if (model->unloaded)
		return;
	model->unloaded = true;

	/* Only send PURGE/UNLOAD if firmware is still running this epoch */
	if (npu->powered && model->reset_epoch == npu->reset_epoch) {
		exynos_npu_send_sync_cmd(npu, NPU_CMD_PURGE, model->oid,
					 0, 0, 0, 2000, NULL, NULL);
		exynos_npu_send_sync_cmd(npu, NPU_CMD_UNLOAD, model->oid,
					 0, 0, 0, 2000, NULL, NULL);
	}
}

void exynos_npu_file_close(struct exynos_npu_file_priv *fpriv)
{
	struct exynos_npu_model *model;
	unsigned long idx;

	/* Wait for all queued jobs from this client to finish before unloading */
	drm_sched_entity_destroy(&fpriv->sched_entity);

	mutex_lock(&fpriv->models_lock);
	xa_for_each(&fpriv->models, idx, model) {
		xa_erase(&fpriv->models, idx);
		dma_resv_wait_timeout(model->ncp_bo->resv, DMA_RESV_USAGE_READ,
				      false, msecs_to_jiffies(NPU_JOB_TIMEOUT_MS));
		exynos_npu_model_unload_fw(model);
		exynos_npu_model_put(model);
	}
	mutex_unlock(&fpriv->models_lock);
	xa_destroy(&fpriv->models);
}

int exynos_npu_ioctl_model_load(struct drm_device *ddev, void *data,
				struct drm_file *file)
{
	struct exynos_npu_device *npu = to_exynos_npu(ddev);
	struct exynos_npu_file_priv *fpriv = file->driver_priv;
	struct drm_exynos_npu_model_load *args = data;
	struct drm_gem_object *ncp_bo;
	struct drm_gem_dma_object *dma_obj;
	struct exynos_npu_model *model;
	u32 resp_cmd = 0, resp_err = 0, oid;
	int cookie, ret;

	if (args->flags || !args->ncp_hdr_size)
		return -EINVAL;

	if (!drm_dev_enter(ddev, &cookie))
		return -ENODEV;

	ncp_bo = drm_gem_object_lookup(file, args->ncp_bo_handle);
	if (!ncp_bo) {
		ret = -ENOENT;
		goto out_exit;
	}

	if ((u64)args->ncp_offset + args->ncp_hdr_size > ncp_bo->size) {
		ret = -EINVAL;
		goto out_put_bo;
	}

	ret = exynos_npu_ensure_powered(npu);
	if (ret)
		goto out_put_bo;

	model = kzalloc(sizeof(*model), GFP_KERNEL);
	if (!model) {
		ret = -ENOMEM;
		goto out_put_bo;
	}

	int oid_id;

	oid_id = ida_alloc_range(&npu->oid_ida, 1, 7, GFP_KERNEL);
	if (oid_id < 0) {
		kfree(model);
		ret = oid_id;
		goto out_put_bo;
	}
	oid = (u32)oid_id;
	kref_init(&model->refcount);
	model->npu = npu;
	model->ncp_bo = ncp_bo; /* takes ownership of lookup ref */
	model->oid = oid;
	model->reset_epoch = npu->reset_epoch;

	dma_obj = to_drm_gem_dma_obj(ncp_bo);
	ret = exynos_npu_send_sync_cmd(npu, NPU_CMD_LOAD, oid, 0,
				       args->ncp_hdr_size,
				       (u32)dma_obj->dma_addr + args->ncp_offset,
				       3000, &resp_cmd, &resp_err);
	if (ret) {
		exynos_npu_model_put(model);
		goto out_exit;
	}

	args->fw_error = resp_err;
	if (resp_cmd != NPU_CMD_DONE) {
		exynos_npu_model_put(model);
		ret = -EINVAL;
		goto out_exit;
	}

	mutex_lock(&fpriv->models_lock);
	ret = xa_insert(&fpriv->models, oid, model, GFP_KERNEL);
	mutex_unlock(&fpriv->models_lock);
	if (ret) {
		exynos_npu_model_unload_fw(model);
		exynos_npu_model_put(model);
		goto out_exit;
	}

	args->model_id = oid;
	drm_dev_exit(cookie);
	return 0;

out_put_bo:
	drm_gem_object_put(ncp_bo);
out_exit:
	drm_dev_exit(cookie);
	return ret;
}

int exynos_npu_ioctl_model_unload(struct drm_device *ddev, void *data,
				  struct drm_file *file)
{
	struct exynos_npu_file_priv *fpriv = file->driver_priv;
	struct drm_exynos_npu_model_unload *args = data;
	struct exynos_npu_model *model;
	int cookie, ret = 0;

	if (args->flags)
		return -EINVAL;

	if (!drm_dev_enter(ddev, &cookie))
		return -ENODEV;

	mutex_lock(&fpriv->models_lock);
	model = xa_erase(&fpriv->models, args->model_id);
	mutex_unlock(&fpriv->models_lock);

	if (!model) {
		ret = -ENOENT;
		goto out_exit;
	}

	/* Wait for all in-flight PROCESS jobs referencing this model to finish */
	dma_resv_wait_timeout(model->ncp_bo->resv, DMA_RESV_USAGE_READ,
			      true, msecs_to_jiffies(NPU_JOB_TIMEOUT_MS));

	exynos_npu_model_unload_fw(model);
	exynos_npu_model_put(model);

out_exit:
	drm_dev_exit(cookie);
	return ret;
}

static int exynos_npu_add_bo_ref(struct exynos_npu_job *job,
				 struct drm_gem_object *obj, u32 flags)
{
	u32 i;

	for (i = 0; i < job->bo_count; i++) {
		if (job->bos[i] == obj) {
			job->bo_flags[i] |= flags;
			drm_gem_object_put(obj);
			return 0;
		}
	}

	job->bos[job->bo_count] = obj;
	job->bo_flags[job->bo_count] = flags;
	job->bo_count++;
	return 0;
}

int exynos_npu_ioctl_submit(struct drm_device *ddev, void *data,
			    struct drm_file *file)
{
	struct exynos_npu_device *npu = to_exynos_npu(ddev);
	struct exynos_npu_file_priv *fpriv = file->driver_priv;
	struct drm_exynos_npu_submit *args = data;
	struct drm_syncobj *out_syncobj = NULL;
	struct exynos_npu_model *model = NULL;
	struct exynos_npu_job *job = NULL;
	struct drm_gem_dma_object *av_dma;
	struct ww_acquire_ctx acquire_ctx;
	u32 max_bos, i;
	int cookie, ret;

	if (args->flags || !args->frame_av_cnt ||
	    args->bo_count > NPU_MAX_BO_REFS ||
	    args->in_sync_count > NPU_MAX_IN_SYNCS)
		return -EINVAL;

	if (!drm_dev_enter(ddev, &cookie))
		return -ENODEV;

	/* Look up and pin model */
	mutex_lock(&fpriv->models_lock);
	model = xa_load(&fpriv->models, args->model_id);
	if (model && !model->unloaded)
		kref_get(&model->refcount);
	else
		model = NULL;
	mutex_unlock(&fpriv->models_lock);

	if (!model) {
		ret = -ENOENT;
		goto out_exit;
	}

	if (!npu->powered || model->reset_epoch != npu->reset_epoch) {
		ret = -ECANCELED;
		goto out_put_model;
	}

	if (args->out_sync) {
		out_syncobj = drm_syncobj_find(file, args->out_sync);
		if (!out_syncobj) {
			ret = -ENOENT;
			goto out_put_model;
		}
	}

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job) {
		ret = -ENOMEM;
		goto out_put_syncobj;
	}

	kref_init(&job->refcount);
	job->npu = npu;
	job->model = model; /* takes ownership of model ref */
	model = NULL;
	job->mid = -1;
	job->frame_id = (u32)atomic_inc_return(&npu->next_fid);
	job->frame_av_cnt = args->frame_av_cnt;

	job->hw_fence = kzalloc(sizeof(*job->hw_fence), GFP_KERNEL);
	if (!job->hw_fence) {
		ret = -ENOMEM;
		goto out_put_job;
	}

	job->frame_av_bo = drm_gem_object_lookup(file, args->frame_av_bo);
	if (!job->frame_av_bo) {
		ret = -ENOENT;
		goto out_put_job;
	}
	if ((u64)args->frame_av_offset + (u64)args->frame_av_cnt * 16ULL >
	    job->frame_av_bo->size) {
		ret = -EINVAL;
		goto out_put_job;
	}
	av_dma = to_drm_gem_dma_obj(job->frame_av_bo);
	job->frame_av_dma_addr = (u32)av_dma->dma_addr + args->frame_av_offset;

	/* Collect deduplicated BO list: user refs + frame_av_bo + model->ncp_bo */
	max_bos = args->bo_count + 2;
	job->bos = kcalloc(max_bos, sizeof(*job->bos), GFP_KERNEL);
	job->bo_flags = kcalloc(max_bos, sizeof(*job->bo_flags), GFP_KERNEL);
	if (!job->bos || !job->bo_flags) {
		ret = -ENOMEM;
		goto out_put_job;
	}

	if (args->bo_count) {
		struct drm_exynos_npu_bo_ref *refs;

		refs = memdup_array_user(u64_to_user_ptr(args->bos),
					 args->bo_count, sizeof(*refs));
		if (IS_ERR(refs)) {
			ret = PTR_ERR(refs);
			goto out_put_job;
		}
		for (i = 0; i < args->bo_count; i++) {
			struct drm_gem_object *bo;

			if (refs[i].flags & ~(DRM_EXYNOS_NPU_BO_REF_READ |
					      DRM_EXYNOS_NPU_BO_REF_WRITE)) {
				kfree(refs);
				ret = -EINVAL;
				goto out_put_job;
			}
			bo = drm_gem_object_lookup(file, refs[i].handle);
			if (!bo) {
				kfree(refs);
				ret = -ENOENT;
				goto out_put_job;
			}
			exynos_npu_add_bo_ref(job, bo,
					      refs[i].flags ? refs[i].flags :
					      DRM_EXYNOS_NPU_BO_REF_READ);
		}
		kfree(refs);
	}

	/* Ensure frame_av_bo and ncp_bo participate in implicit fencing too */
	drm_gem_object_get(job->frame_av_bo);
	exynos_npu_add_bo_ref(job, job->frame_av_bo, DRM_EXYNOS_NPU_BO_REF_READ);
	drm_gem_object_get(job->model->ncp_bo);
	exynos_npu_add_bo_ref(job, job->model->ncp_bo, DRM_EXYNOS_NPU_BO_REF_READ);

	ret = drm_sched_job_init(&job->base, &fpriv->sched_entity,
				 1, file, file->client_id);
	if (ret)
		goto out_put_job;

	/* Add explicit input drm_syncobj dependencies */
	if (args->in_sync_count) {
		u32 *in_handles;

		in_handles = memdup_array_user(u64_to_user_ptr(args->in_syncs),
					       args->in_sync_count,
					       sizeof(*in_handles));
		if (IS_ERR(in_handles)) {
			ret = PTR_ERR(in_handles);
			goto out_cleanup_sched_job;
		}
		for (i = 0; i < args->in_sync_count; i++) {
			ret = drm_sched_job_add_syncobj_dependency(&job->base,
								   file,
								   in_handles[i],
								   0);
			if (ret) {
				kfree(in_handles);
				goto out_cleanup_sched_job;
			}
		}
		kfree(in_handles);
	}

	/* Lock all BO dma_resv objects and wire up implicit dma_fences */
	ret = drm_gem_lock_reservations(job->bos, job->bo_count, &acquire_ctx);
	if (ret)
		goto out_cleanup_sched_job;

	for (i = 0; i < job->bo_count; i++) {
		bool is_write = !!(job->bo_flags[i] & DRM_EXYNOS_NPU_BO_REF_WRITE);

		ret = dma_resv_reserve_fences(job->bos[i]->resv, 1);
		if (ret)
			goto out_unlock_resv;

		ret = drm_sched_job_add_implicit_dependencies(&job->base,
							      job->bos[i],
							      is_write);
		if (ret)
			goto out_unlock_resv;
	}

	/* Point of no return: arm, push to drm_sched, attach output fences */
	mutex_lock(&npu->sched_lock);
	drm_sched_job_arm(&job->base);
	job->done_fence = dma_fence_get(&job->base.s_fence->finished);
	kref_get(&job->refcount); /* dropped by exynos_npu_job_free() */
	drm_sched_entity_push_job(&job->base);

	for (i = 0; i < job->bo_count; i++) {
		enum dma_resv_usage usage =
			(job->bo_flags[i] & DRM_EXYNOS_NPU_BO_REF_WRITE) ?
			DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ;

		dma_resv_add_fence(job->bos[i]->resv, job->done_fence, usage);
	}
	mutex_unlock(&npu->sched_lock);

	drm_gem_unlock_reservations(job->bos, job->bo_count, &acquire_ctx);

	if (out_syncobj) {
		drm_syncobj_replace_fence(out_syncobj, job->done_fence);
		drm_syncobj_put(out_syncobj);
	}

	args->frame_id = job->frame_id;
	exynos_npu_job_put(job);
	drm_dev_exit(cookie);
	return 0;

out_unlock_resv:
	drm_gem_unlock_reservations(job->bos, job->bo_count, &acquire_ctx);
out_cleanup_sched_job:
	drm_sched_job_cleanup(&job->base);
out_put_job:
	exynos_npu_job_put(job);
out_put_syncobj:
	if (out_syncobj)
		drm_syncobj_put(out_syncobj);
out_put_model:
	exynos_npu_model_put(model);
out_exit:
	drm_dev_exit(cookie);
	return ret;
}

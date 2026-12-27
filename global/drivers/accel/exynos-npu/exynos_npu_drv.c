// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Exynos9820 (Makalu) NPU DRM Compute Accelerator driver.
 */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#include <drm/drm_accel.h>
#include <drm/drm_drv.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_ioctl.h>

#include "exynos_npu.h"

static int exynos_npu_ioctl_get_info(struct drm_device *ddev, void *data,
				     struct drm_file *file)
{
	struct exynos_npu_device *npu = to_exynos_npu(ddev);
	struct drm_exynos_npu_info *args = data;

	exynos_npu_fill_info(npu, args);
	return 0;
}

static int exynos_npu_open(struct drm_device *ddev, struct drm_file *file)
{
	struct exynos_npu_device *npu = to_exynos_npu(ddev);
	struct exynos_npu_file_priv *fpriv;
	int ret;

	fpriv = kzalloc(sizeof(*fpriv), GFP_KERNEL);
	if (!fpriv)
		return -ENOMEM;

	fpriv->npu = npu;
	ret = exynos_npu_file_open(fpriv);
	if (ret) {
		kfree(fpriv);
		return ret;
	}

	file->driver_priv = fpriv;
	return 0;
}

static void exynos_npu_postclose(struct drm_device *ddev, struct drm_file *file)
{
	struct exynos_npu_file_priv *fpriv = file->driver_priv;

	if (!fpriv)
		return;

	exynos_npu_file_close(fpriv);
	kfree(fpriv);
}

static const struct drm_ioctl_desc exynos_npu_ioctls[] = {
#define EXYNOS_NPU_IOCTL(n, func) \
	DRM_IOCTL_DEF_DRV(EXYNOS_NPU_##n, exynos_npu_ioctl_##func, 0)

	EXYNOS_NPU_IOCTL(GET_INFO, get_info),
	EXYNOS_NPU_IOCTL(BO_CREATE, bo_create),
	EXYNOS_NPU_IOCTL(BO_INFO, bo_info),
	EXYNOS_NPU_IOCTL(BO_WAIT, bo_wait),
	EXYNOS_NPU_IOCTL(MODEL_LOAD, model_load),
	EXYNOS_NPU_IOCTL(MODEL_UNLOAD, model_unload),
	EXYNOS_NPU_IOCTL(SUBMIT, submit),
};

DEFINE_DRM_ACCEL_FOPS(exynos_npu_fops);

static const struct drm_driver exynos_npu_drm_driver = {
	.driver_features = DRIVER_COMPUTE_ACCEL | DRIVER_GEM |
			   DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE,
	.open = exynos_npu_open,
	.postclose = exynos_npu_postclose,
	.ioctls = exynos_npu_ioctls,
	.num_ioctls = ARRAY_SIZE(exynos_npu_ioctls),
	.fops = &exynos_npu_fops,
	.gem_prime_import_sg_table = exynos_npu_prime_import_sg_table,

	.name = "exynos_npu",
	.desc = "Samsung Exynos9820 (Makalu) NPU Accel driver",
	.major = 1,
	.minor = 0,
};

static int exynos_npu_probe(struct platform_device *pdev)
{
	struct exynos_npu_device *npu;
	int ret;

	npu = devm_drm_dev_alloc(&pdev->dev, &exynos_npu_drm_driver,
				 struct exynos_npu_device, drm);
	if (IS_ERR(npu))
		return PTR_ERR(npu);

	platform_set_drvdata(pdev, npu);

	ret = exynos_npu_hw_init(npu, pdev);
	if (ret)
		return ret;

	ret = exynos_npu_sched_init(npu);
	if (ret) {
		exynos_npu_hw_fini(npu);
		return ret;
	}

	ret = drm_dev_register(&npu->drm, 0);
	if (ret) {
		exynos_npu_sched_fini(npu);
		exynos_npu_hw_fini(npu);
		return ret;
	}

	dev_info(&pdev->dev,
		 "Exynos9820 NPU accel ready (/dev/accel/accel%d, initial %lu MHz)\n",
		 npu->drm.accel->index, npu->cur_freq / 1000000);
	return 0;
}

static void exynos_npu_remove(struct platform_device *pdev)
{
	struct exynos_npu_device *npu = platform_get_drvdata(pdev);

	drm_dev_unregister(&npu->drm);
	exynos_npu_sched_fini(npu);
	exynos_npu_hw_fini(npu);
}

static const struct of_device_id exynos_npu_of_match[] = {
	{ .compatible = "samsung,exynos9820-npu" },
	{ }
};
MODULE_DEVICE_TABLE(of, exynos_npu_of_match);

static struct platform_driver exynos_npu_driver = {
	.probe = exynos_npu_probe,
	.remove = exynos_npu_remove,
	.driver = {
		.name = "exynos9820-npu",
		.of_match_table = exynos_npu_of_match,
		.dev_groups = exynos_npu_groups,
	},
};
module_platform_driver(exynos_npu_driver);

MODULE_DESCRIPTION("Samsung Exynos9820 (Makalu) NPU DRM Accel driver");
MODULE_LICENSE("GPL");

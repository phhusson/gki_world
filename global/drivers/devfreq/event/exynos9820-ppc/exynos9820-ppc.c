// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exynos9820 CORE PPC (Performance Profiling Counter) memory monitor &
 * devfreq-event driver.
 *
 * Exposes per-component DRAM/bus port utilization via sysfs (cpucl0, cpucl2,
 * g3d, irps, and per-port raw counters) and feeds the peak port load to
 * exynos-bus for MIF devfreq scaling.
 */

#include <linux/delay.h>
#include <linux/devfreq-event.h>
#include <linux/io.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>

#define PPC_VER			0x0000
#define PPC_PMNC		0x0004
#define PPC_CNTENS		0x0008
#define PPC_CNTENC		0x000c
#define PPC_PMCNT		0x0034
#define PPC_CCNT		0x0048

#define PPC_PMNC_QCH_OP		BIT(24)
#define PPC_PMNC_RESET_ALL	(BIT(2) | BIT(1))
#define PPC_PMNC_GLBCNTEN	BIT(0)
#define PPC_CNTENS_ALL		(BIT(31) | BIT(0))

#define PPC_MAX_PORTS		16
#define PPC_CACHE_MAX_AGE_NS	(250ULL * NSEC_PER_MSEC)

enum ppc_group {
	PPC_GRP_CPUCL0,
	PPC_GRP_CPUCL2,
	PPC_GRP_G3D,
	PPC_GRP_IRPS,
	PPC_GRP_OTHER,
	PPC_GRP_MAX
};

static const char * const ppc_group_names[PPC_GRP_MAX] = {
	[PPC_GRP_CPUCL0] = "cpucl0",
	[PPC_GRP_CPUCL2] = "cpucl2",
	[PPC_GRP_G3D]    = "g3d",
	[PPC_GRP_IRPS]   = "irps",
	[PPC_GRP_OTHER]  = "other",
};

struct ppc_port {
	const char *name;
	void __iomem *base;
	enum ppc_group group;
	u32 pmcnt;
	u32 ccnt;
	u32 permille;
};

struct exynos9820_ppc {
	struct device *dev;
	struct devfreq_event_dev *edev;
	struct devfreq_event_desc desc;
	struct mutex lock;

	struct ppc_port ports[PPC_MAX_PORTS];
	unsigned int num_ports;

	bool running;
	bool edev_enabled;
	u32 sample_ms;
	u64 start_ns;
	u64 last_sample_ns;
	u64 last_window_ns;

	u32 grp_permille[PPC_GRP_MAX];
	u32 grp_pmcnt[PPC_GRP_MAX];
	u32 grp_ccnt[PPC_GRP_MAX];
	u32 max_permille;
	u32 max_pmcnt;
	u32 max_ccnt;
};

static enum ppc_group ppc_classify_name(const char *name)
{
	if (!name)
		return PPC_GRP_OTHER;
	if (!strncmp(name, "cpucl0", 6))
		return PPC_GRP_CPUCL0;
	if (!strncmp(name, "cpucl2", 6))
		return PPC_GRP_CPUCL2;
	if (!strncmp(name, "g3d", 3))
		return PPC_GRP_G3D;
	if (!strncmp(name, "irps", 4))
		return PPC_GRP_IRPS;
	return PPC_GRP_OTHER;
}

static void ppc_hw_reset_start(struct exynos9820_ppc *ppc)
{
	unsigned int i;

	for (i = 0; i < ppc->num_ports; i++) {
		void __iomem *base = ppc->ports[i].base;

		writel_relaxed(PPC_PMNC_QCH_OP | PPC_PMNC_RESET_ALL,
			       base + PPC_PMNC);
		writel_relaxed(PPC_CNTENS_ALL, base + PPC_CNTENS);
	}
	for (i = 0; i < ppc->num_ports; i++)
		writel_relaxed(PPC_PMNC_QCH_OP | PPC_PMNC_GLBCNTEN,
			       ppc->ports[i].base + PPC_PMNC);

	ppc->start_ns = ktime_get_ns();
	ppc->running = true;
}

static void ppc_hw_stop(struct exynos9820_ppc *ppc)
{
	unsigned int i;

	for (i = 0; i < ppc->num_ports; i++)
		writel_relaxed(PPC_PMNC_QCH_OP, ppc->ports[i].base + PPC_PMNC);

	ppc->running = false;
}

static void ppc_hw_clear(struct exynos9820_ppc *ppc)
{
	unsigned int i;

	for (i = 0; i < ppc->num_ports; i++)
		writel_relaxed(PPC_PMNC_RESET_ALL,
			       ppc->ports[i].base + PPC_PMNC);

	ppc->running = false;
}

static void ppc_snapshot_locked(struct exynos9820_ppc *ppc, bool restart)
{
	u64 now;
	unsigned int i;

	ppc_hw_stop(ppc);
	now = ktime_get_ns();
	ppc->last_window_ns = now > ppc->start_ns ? (now - ppc->start_ns) : 0;
	ppc->last_sample_ns = now;

	memset(ppc->grp_permille, 0, sizeof(ppc->grp_permille));
	memset(ppc->grp_pmcnt, 0, sizeof(ppc->grp_pmcnt));
	memset(ppc->grp_ccnt, 0, sizeof(ppc->grp_ccnt));
	ppc->max_permille = 0;
	ppc->max_pmcnt = 0;
	ppc->max_ccnt = 0;

	for (i = 0; i < ppc->num_ports; i++) {
		struct ppc_port *p = &ppc->ports[i];
		u32 ccnt = readl_relaxed(p->base + PPC_CCNT);
		u32 pmcnt = readl_relaxed(p->base + PPC_PMCNT);
		u32 pm = ccnt ? (u32)div_u64((u64)pmcnt * 1000ULL, ccnt) : 0;

		if (pm > 1000)
			pm = 1000;

		p->ccnt = ccnt;
		p->pmcnt = pmcnt;
		p->permille = pm;

		if (pm > ppc->grp_permille[p->group] ||
		    !ppc->grp_ccnt[p->group]) {
			ppc->grp_permille[p->group] = pm;
			ppc->grp_pmcnt[p->group] = pmcnt;
			ppc->grp_ccnt[p->group] = ccnt;
		}

		if (pmcnt > ppc->max_pmcnt || !ppc->max_ccnt) {
			ppc->max_pmcnt = pmcnt;
			ppc->max_ccnt = ccnt;
			ppc->max_permille = pm;
		}
	}

	if (restart)
		ppc_hw_reset_start(ppc);
	else
		ppc_hw_clear(ppc);
}

static void ppc_ensure_fresh_locked(struct exynos9820_ppc *ppc)
{
	u64 now = ktime_get_ns();

	if (ppc->last_sample_ns &&
	    (now - ppc->last_sample_ns) <= PPC_CACHE_MAX_AGE_NS)
		return;

	if (ppc->running && ppc->edev_enabled) {
		/*
		 * Devfreq owns the running window; if it has already
		 * accumulated at least 10 ms, snapshot and immediately restart.
		 */
		if ((now - ppc->start_ns) >= 10ULL * NSEC_PER_MSEC) {
			ppc_snapshot_locked(ppc, true);
			return;
		}
	}

	/* Standalone on-demand sample */
	ppc_hw_reset_start(ppc);
	msleep(ppc->sample_ms);
	ppc_snapshot_locked(ppc, ppc->edev_enabled);
}

/* devfreq-event ops */
static int exynos9820_ppc_enable(struct devfreq_event_dev *edev)
{
	struct exynos9820_ppc *ppc = devfreq_event_get_drvdata(edev);

	mutex_lock(&ppc->lock);
	ppc->edev_enabled = true;
	ppc_hw_reset_start(ppc);
	mutex_unlock(&ppc->lock);

	return 0;
}

static int exynos9820_ppc_disable(struct devfreq_event_dev *edev)
{
	struct exynos9820_ppc *ppc = devfreq_event_get_drvdata(edev);

	mutex_lock(&ppc->lock);
	ppc->edev_enabled = false;
	ppc_hw_clear(ppc);
	mutex_unlock(&ppc->lock);

	return 0;
}

static int exynos9820_ppc_set_event(struct devfreq_event_dev *edev)
{
	struct exynos9820_ppc *ppc = devfreq_event_get_drvdata(edev);

	mutex_lock(&ppc->lock);
	if (!ppc->running)
		ppc_hw_reset_start(ppc);
	mutex_unlock(&ppc->lock);

	return 0;
}

static int exynos9820_ppc_get_event(struct devfreq_event_dev *edev,
				    struct devfreq_event_data *edata)
{
	struct exynos9820_ppc *ppc = devfreq_event_get_drvdata(edev);

	mutex_lock(&ppc->lock);
	if (!ppc->running)
		ppc_hw_reset_start(ppc);
	else
		ppc_snapshot_locked(ppc, true);

	edata->load_count = ppc->max_pmcnt;
	edata->total_count = ppc->max_ccnt;
	mutex_unlock(&ppc->lock);

	return 0;
}

static const struct devfreq_event_ops exynos9820_ppc_ops = {
	.enable    = exynos9820_ppc_enable,
	.disable   = exynos9820_ppc_disable,
	.set_event = exynos9820_ppc_set_event,
	.get_event = exynos9820_ppc_get_event,
};

/* sysfs interface */
static ssize_t summary_show(struct device *dev, struct device_attribute *attr,
			    char *buf)
{
	struct exynos9820_ppc *ppc = dev_get_drvdata(dev);
	unsigned int g, i;
	u64 bus_mhz = 0;
	u64 win_ms;
	int len = 0;

	mutex_lock(&ppc->lock);
	ppc_ensure_fresh_locked(ppc);

	win_ms = div_u64(ppc->last_window_ns, NSEC_PER_MSEC);
	if (ppc->last_window_ns && ppc->max_ccnt)
		bus_mhz = div64_u64((u64)ppc->max_ccnt * 1000ULL,
				    ppc->last_window_ns);

	len += sysfs_emit_at(buf, len,
			     "window: %llu ms  core_clk: %llu MHz  max: %u.%u%%\n",
			     win_ms, bus_mhz,
			     ppc->max_permille / 10, ppc->max_permille % 10);
	len += sysfs_emit_at(buf, len,
			     "component  util%%    pmcnt        ccnt      ports\n");

	for (g = 0; g < PPC_GRP_OTHER; g++) {
		bool first = true;

		len += sysfs_emit_at(buf, len, "%-9s %3u.%u%% %10u %10u  (",
				     ppc_group_names[g],
				     ppc->grp_permille[g] / 10,
				     ppc->grp_permille[g] % 10,
				     ppc->grp_pmcnt[g],
				     ppc->grp_ccnt[g]);
		for (i = 0; i < ppc->num_ports; i++) {
			if (ppc->ports[i].group != g)
				continue;
			len += sysfs_emit_at(buf, len, "%s%s=%u.%u%%",
					     first ? "" : " ",
					     ppc->ports[i].name,
					     ppc->ports[i].permille / 10,
					     ppc->ports[i].permille % 10);
			first = false;
		}
		len += sysfs_emit_at(buf, len, ")\n");
	}
	mutex_unlock(&ppc->lock);

	return len;
}
static DEVICE_ATTR_RO(summary);

static ssize_t ports_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	struct exynos9820_ppc *ppc = dev_get_drvdata(dev);
	unsigned int i;
	int len = 0;

	mutex_lock(&ppc->lock);
	ppc_ensure_fresh_locked(ppc);
	for (i = 0; i < ppc->num_ports; i++) {
		struct ppc_port *p = &ppc->ports[i];

		len += sysfs_emit_at(buf, len, "%s %u %u %u\n",
				     p->name, p->pmcnt, p->ccnt, p->permille);
	}
	mutex_unlock(&ppc->lock);

	return len;
}
static DEVICE_ATTR_RO(ports);

#define PPC_GRP_ATTR(_name, _grp)					\
static ssize_t _name##_show(struct device *dev,				\
			    struct device_attribute *attr, char *buf)	\
{									\
	struct exynos9820_ppc *ppc = dev_get_drvdata(dev);		\
	u32 val;							\
	mutex_lock(&ppc->lock);						\
	ppc_ensure_fresh_locked(ppc);					\
	val = ppc->grp_permille[_grp];					\
	mutex_unlock(&ppc->lock);					\
	return sysfs_emit(buf, "%u\n", val);				\
}									\
static DEVICE_ATTR_RO(_name)

PPC_GRP_ATTR(cpucl0, PPC_GRP_CPUCL0);
PPC_GRP_ATTR(cpucl2, PPC_GRP_CPUCL2);
PPC_GRP_ATTR(g3d, PPC_GRP_G3D);
PPC_GRP_ATTR(irps, PPC_GRP_IRPS);

static ssize_t max_show(struct device *dev, struct device_attribute *attr,
			char *buf)
{
	struct exynos9820_ppc *ppc = dev_get_drvdata(dev);
	u32 val;

	mutex_lock(&ppc->lock);
	ppc_ensure_fresh_locked(ppc);
	val = ppc->max_permille;
	mutex_unlock(&ppc->lock);

	return sysfs_emit(buf, "%u\n", val);
}
static DEVICE_ATTR_RO(max);

static ssize_t sample_ms_show(struct device *dev,
			      struct device_attribute *attr, char *buf)
{
	struct exynos9820_ppc *ppc = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", ppc->sample_ms);
}

static ssize_t sample_ms_store(struct device *dev,
			       struct device_attribute *attr,
			       const char *buf, size_t count)
{
	struct exynos9820_ppc *ppc = dev_get_drvdata(dev);
	u32 ms;
	int ret;

	ret = kstrtou32(buf, 0, &ms);
	if (ret)
		return ret;
	if (ms < 10 || ms > 1000)
		return -EINVAL;

	mutex_lock(&ppc->lock);
	ppc->sample_ms = ms;
	mutex_unlock(&ppc->lock);

	return count;
}
static DEVICE_ATTR_RW(sample_ms);

static struct attribute *exynos9820_ppc_attrs[] = {
	&dev_attr_summary.attr,
	&dev_attr_ports.attr,
	&dev_attr_cpucl0.attr,
	&dev_attr_cpucl2.attr,
	&dev_attr_g3d.attr,
	&dev_attr_irps.attr,
	&dev_attr_max.attr,
	&dev_attr_sample_ms.attr,
	NULL,
};
ATTRIBUTE_GROUPS(exynos9820_ppc);

static int exynos9820_ppc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos9820_ppc *ppc;
	struct resource *res;
	unsigned int i;

	ppc = devm_kzalloc(dev, sizeof(*ppc), GFP_KERNEL);
	if (!ppc)
		return -ENOMEM;

	ppc->dev = dev;
	ppc->sample_ms = 100;
	mutex_init(&ppc->lock);

	for (i = 0; i < PPC_MAX_PORTS; i++) {
		res = platform_get_resource(pdev, IORESOURCE_MEM, i);
		if (!res)
			break;

		ppc->ports[i].base = devm_ioremap_resource(dev, res);
		if (IS_ERR(ppc->ports[i].base))
			return PTR_ERR(ppc->ports[i].base);

		if (of_property_read_string_index(dev->of_node, "reg-names", i,
						  &ppc->ports[i].name))
			ppc->ports[i].name = devm_kasprintf(dev, GFP_KERNEL,
							    "port%u", i);
		ppc->ports[i].group = ppc_classify_name(ppc->ports[i].name);
	}

	if (!i)
		return dev_err_probe(dev, -ENODEV, "no PPC register windows\n");
	ppc->num_ports = i;

	ppc->desc.name = dev->of_node->name;
	ppc->desc.ops = &exynos9820_ppc_ops;
	ppc->desc.driver_data = ppc;

	platform_set_drvdata(pdev, ppc);

	ppc->edev = devm_devfreq_event_add_edev(dev, &ppc->desc);
	if (IS_ERR(ppc->edev))
		return dev_err_probe(dev, PTR_ERR(ppc->edev),
				     "failed to register devfreq-event\n");

	dev_info(dev, "Exynos9820 PPC monitor ready (%u memory ports, ver %#x)\n",
		 ppc->num_ports, readl_relaxed(ppc->ports[0].base + PPC_VER));

	return 0;
}

static const struct of_device_id exynos9820_ppc_of_match[] = {
	{ .compatible = "samsung,exynos9820-ppc" },
	{ }
};
MODULE_DEVICE_TABLE(of, exynos9820_ppc_of_match);

static struct platform_driver exynos9820_ppc_driver = {
	.probe = exynos9820_ppc_probe,
	.driver = {
		.name = "exynos9820-ppc",
		.of_match_table = exynos9820_ppc_of_match,
		.dev_groups = exynos9820_ppc_groups,
	},
};
module_platform_driver(exynos9820_ppc_driver);

MODULE_DESCRIPTION("Exynos9820 CORE PPC memory bandwidth monitor and devfreq-event driver");
MODULE_LICENSE("GPL");

/* 7.2 stub: only the clock-dump helpers are used. */
#ifndef __STUB_EXYNOS_PD_H
#define __STUB_EXYNOS_PD_H
struct exynos_pm_domain {
	const char *name;
	int genpd_status;
};
static inline struct exynos_pm_domain *exynos_pd_lookup_name(const char *name)
{
	return NULL;
}
static inline int exynos_pd_status(struct exynos_pm_domain *pd)
{
	return pd ? 1 : 0;
}
#endif

/* 7.2 compat: linux/of_gpio.h was removed.  The vendor sensor modules
 * still use the legacy of_get_named_gpio() number API, so translate it
 * through the mainline descriptor API. */
#ifndef __COMPAT_OF_GPIO_H
#define __COMPAT_OF_GPIO_H
#include <linux/of.h>
#include <linux/property.h>
#include <linux/gpio/consumer.h>

static inline int of_get_named_gpio(struct device_node *np,
				    const char *propname, int index)
{
	return of_get_named_gpio_number(np, propname, index);
}
#endif

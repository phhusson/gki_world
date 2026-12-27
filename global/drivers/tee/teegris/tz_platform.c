/*
 * Copyright (C) 2012-2017, Samsung Electronics Co., Ltd.
 *
 * This software is licensed under the terms of the GNU General Public
 * License version 2, as published by the Free Software Foundation, and
 * may be copied, distributed, and modified under those terms.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/arm-smccc.h>

#include "tzdev.h"
#include "tz_platform.h"

/* TZDEV platform specific functions */
int __weak tzdev_platform_register(void)
{
	return 0;
}

void __weak tzdev_platform_unregister(void)
{
	return;
}

int __weak tzdev_platform_init(void)
{
	return tzdev_run_init_sequence();
}

int __weak tzdev_platform_fini(void)
{
	return 0;
}

int __weak tzdev_platform_open(struct inode *inode, struct file *filp)
{
	(void)inode;
	(void)filp;

	return 0;
}

int __weak tzdev_platform_close(struct inode *inode, struct file *filp)
{
	(void)inode;
	(void)filp;

	return 0;
}

long __weak tzdev_fd_platform_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	(void)filp;
	(void)cmd;
	(void)arg;

	return -ENOTTY;
}

int __weak tzdev_fd_platform_close(struct inode *inode, struct file *filp)
{
	(void)inode;
	(void)filp;

	return 0;
}

int __weak tzdev_platform_smc_call(struct tzdev_smc_data *data)
{
	struct arm_smccc_res res;

	arm_smccc_smc(data->args[0] | TZDEV_SMC_MAGIC,
		      data->args[1], data->args[2], data->args[3],
		      data->args[4], data->args[5], data->args[6], 0, &res);

	data->args[0] = (uint32_t)res.a0;
	data->args[1] = (uint32_t)res.a1;
	data->args[2] = (uint32_t)res.a2;
	data->args[3] = (uint32_t)res.a3;

	return 0;
}

uint32_t __weak tzdev_platform_get_sysconf_flags(void)
{
	return 0;
}

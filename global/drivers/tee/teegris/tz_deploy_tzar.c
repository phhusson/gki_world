// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2012-2018 Samsung Electronics, Inc.
 *
 * Loads the TEEgris startup.tzar container via request_firmware() and
 * uploads it to the secure world startup loader socket.
 */

#include <linux/delay.h>
#include <linux/err.h>
#include <linux/firmware.h>
#include <linux/kernel.h>
#include <linux/kthread.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>

#include "tz_common.h"
#include "tz_deploy_tzar.h"
#include "tz_iwsock.h"
#include "tz_mem.h"
#include "tzdev.h"
#include "tzlog.h"
#include "teec/iw_messages.h"

#define MAX_LOADING_ATTEMPTS		10
#define MAX_CONNECTION_ATTEMPTS		20
#define CONNECTION_ATTEMPT_TIMEOUT	100

static const char *const tzar_fw_names[] = {
	"teegris/startup.tzar",
	"teegris/startup_old.tzar",
	"startup.tzar",
	"startup_old.tzar",
};

enum iw_startup_loader_cmd_type {
	CMD_STARTUP_LOADER_INVALID_ID,
	CMD_STARTUP_LOADER_UPLOAD_CONTAINER,
	CMD_STARTUP_LOADER_REPLY,
	CMD_STARTUP_LOADER_REPLY_UPLOAD_CONTAINER,
	CMD_STARTUP_LOADER_MAX
};

struct cmd_startup_loader_upload_container {
	struct cmd_request base;
	struct shared_buffer_description buf_desc;
} IW_STRUCTURE;

struct cmd_startup_loader_reply_upload_container {
	struct cmd_reply base;
} IW_STRUCTURE;

static int tz_load_tzar_firmware(const struct firmware **out_fw,
				 const char **out_name)
{
	struct tz_cdev *cdev = tzdev_get_cdev();
	struct device *dev = cdev ? cdev->device : NULL;
	unsigned int i;
	int ret = -ENOENT;

	for (i = 0; i < ARRAY_SIZE(tzar_fw_names); i++) {
		ret = request_firmware(out_fw, tzar_fw_names[i], dev);
		if (!ret) {
			*out_name = tzar_fw_names[i];
			return 0;
		}
	}

	return ret;
}

static int tz_deploy_handler(void *arg)
{
	const struct firmware *fw = NULL;
	const char *fw_name = NULL;
	struct sock_desc *sd = NULL;
	struct cmd_startup_loader_upload_container command;
	struct cmd_startup_loader_reply_upload_container reply;
	size_t aligned_size;
	unsigned int attempt;
	int retry_cnt, ret = -ENOENT;
	void *tzar = NULL;

	(void)arg;
	memset(&reply, 0, sizeof(reply));
	reply.base.result = -1;

	ret = tz_load_tzar_firmware(&fw, &fw_name);
	if (ret) {
		tzdev_print(0, "startup.tzar firmware not found (%d); "
			    "extract from stock recovery/boot with extract-tzar\n",
			    ret);
		return ret;
	}

	tzdev_print(0, "loaded %s (%zu bytes)\n", fw_name, fw->size);
	aligned_size = PAGE_ALIGN(fw->size);

	for (retry_cnt = 0; retry_cnt < MAX_LOADING_ATTEMPTS; retry_cnt++) {
		tzar = vmalloc(aligned_size);
		if (!tzar) {
			tzdev_print(0, "vmalloc fail\n");
			ret = -ENOMEM;
			break;
		}

		memcpy(tzar, fw->data, fw->size);
		if (aligned_size > fw->size)
			memset((u8 *)tzar + fw->size, 0, aligned_size - fw->size);

		ret = tzdev_mem_register(tzar, aligned_size, 0, NULL, NULL);
		if (ret < 0) {
			tzdev_print(0, "tzdev_mem_register fail, ret=%d\n", ret);
			goto out_tzar;
		}

		memset(&command, 0, sizeof(command));
		command.base.cmd = CMD_STARTUP_LOADER_UPLOAD_CONTAINER;
		command.buf_desc.offset = 0;
		command.buf_desc.id = ret;
		command.buf_desc.size = (unsigned int)fw->size;

		sd = tz_iwsock_socket(1);
		if (IS_ERR(sd)) {
			ret = PTR_ERR(sd);
			sd = NULL;
			tzdev_print(0, "tz_iwsock_socket fail, ret=%d\n", ret);
			goto out_mem;
		}

		for (attempt = 0; attempt < MAX_CONNECTION_ATTEMPTS; attempt++) {
			ret = tz_iwsock_connect(sd, STARTUP_LOADER_SOCK, 0);
			if (!ret)
				break;

			msleep(CONNECTION_ATTEMPT_TIMEOUT);
		}
		if (ret < 0) {
			tzdev_print(0, "tz_iwsock_connect fail, ret=%d\n", ret);
			goto out_sock;
		}

		ret = tz_iwsock_write(sd, &command, sizeof(command), 0);
		if (ret != sizeof(command)) {
			tzdev_print(0, "tz_iwsock_write fail, ret=%d\n", ret);
			goto out_sock;
		}

		ret = tz_iwsock_read(sd, &reply, sizeof(reply), 0);
		if (ret < 0 || reply.base.result != 0) {
			tzdev_print(0, "startup load result=%d read=%d\n",
				    reply.base.result, ret);
			goto out_sock;
		}

		ret = 0;
		tzdev_print(0, "startup container upload complete (%s)\n", fw_name);
		tz_iwsock_release(sd);
		tzdev_mem_release(command.buf_desc.id);
		vfree(tzar);
		break;

out_sock:
		tz_iwsock_release(sd);
		sd = NULL;
out_mem:
		tzdev_mem_release(command.buf_desc.id);
out_tzar:
		vfree(tzar);
		tzar = NULL;
		msleep(CONNECTION_ATTEMPT_TIMEOUT);
	}

	release_firmware(fw);

	if (ret)
		tzdev_print(0, "tzdev: startup loader failed (ret=%d)\n", ret);

	return ret;
}

int tzdev_deploy_tzar(void)
{
	struct task_struct *t;

	t = kthread_run(tz_deploy_handler, NULL, "tzdev_deploy_tzar");
	if (IS_ERR(t)) {
		pr_err("tzdev: can't start startup.tzar deployment thread\n");
		return PTR_ERR(t);
	}

	return 0;
}

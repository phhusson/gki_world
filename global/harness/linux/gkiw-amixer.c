// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny ALSA control helper for the gki_world initramfs.
 *
 *   gkiw-amixer list [substring]
 *   gkiw-amixer get <name>
 *   gkiw-amixer set <name> <value>
 *
 * Uses the kernel UAPI directly; no alsa-lib.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/ioctl.h>

#include <sound/asound.h>

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int ret = ioctl(fd, req, arg);

	if (ret < 0)
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return ret;
}

static int ctl_open(void)
{
	const char *paths[] = { "/dev/snd/controlC0", "/dev/snd/controlC1" };
	int i, fd;

	for (i = 0; i < 2; i++) {
		fd = open(paths[i], O_RDWR);
		if (fd >= 0)
			return fd;
	}
	perror("open control");
	return -1;
}

static int list_controls(int fd, const char *filter, int do_list)
{
	struct snd_ctl_elem_list list;
	struct snd_ctl_elem_id *ids;
	unsigned int i;
	int ret;

	memset(&list, 0, sizeof(list));
	if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list, "elem_list"))
		return -1;
	if (!list.count)
		return 0;

	ids = calloc(list.count, sizeof(*ids));
	if (!ids)
		return -1;
	list.pids = ids;
	list.space = list.count;
	if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list, "elem_list")) {
		free(ids);
		return -1;
	}

	for (i = 0; i < list.used; i++) {
		if (filter && !strstr((char *)ids[i].name, filter))
			continue;
		if (do_list)
			printf("%s\n", ids[i].name);
	}

	free(ids);
	return 0;
}

static int get_control(int fd, const char *name)
{
	struct snd_ctl_elem_list list;
	struct snd_ctl_elem_id *ids;
	struct snd_ctl_elem_info info;
	struct snd_ctl_elem_value val;
	unsigned int i;
	int ret = -1;

	memset(&list, 0, sizeof(list));
	if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list, "elem_list"))
		return -1;
	if (!list.count)
		return -1;

	ids = calloc(list.count, sizeof(*ids));
	if (!ids)
		return -1;
	list.pids = ids;
	list.space = list.count;
	if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list, "elem_list"))
		goto out;

	for (i = 0; i < list.used; i++) {
		if (strcmp((char *)ids[i].name, name))
			continue;

		memset(&info, 0, sizeof(info));
		info.id = ids[i];
		if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info, "elem_info"))
			goto out;

		memset(&val, 0, sizeof(val));
		val.id = ids[i];
		if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &val, "elem_read"))
			goto out;

		printf("'%s' type %u count %u value %ld", name, info.type,
		       info.count, val.value.integer.value[0]);
		if (info.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED)
			printf(" (enum item %ld)", val.value.enumerated.item[0]);
		printf("\n");
		ret = 0;
		break;
	}

	if (ret)
		fprintf(stderr, "control '%s' not found\n", name);
out:
	free(ids);
	return ret;
}

static int set_control(int fd, const char *name, long value)
{
	struct snd_ctl_elem_list list;
	struct snd_ctl_elem_id *ids;
	struct snd_ctl_elem_info info;
	struct snd_ctl_elem_value val;
	unsigned int i;
	int ret = -1;

	memset(&list, 0, sizeof(list));
	if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list, "elem_list"))
		return -1;
	if (!list.count)
		return -1;

	ids = calloc(list.count, sizeof(*ids));
	if (!ids)
		return -1;
	list.pids = ids;
	list.space = list.count;
	if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_LIST, &list, "elem_list"))
		goto out;

	for (i = 0; i < list.used; i++) {
		if (strcmp((char *)ids[i].name, name))
			continue;

		memset(&info, 0, sizeof(info));
		info.id = ids[i];
		if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info, "elem_info"))
			goto out;

		memset(&val, 0, sizeof(val));
		val.id = ids[i];
		if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &val, "elem_read"))
			goto out;

		val.value.integer.value[0] = value;
		if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val, "elem_write"))
			goto out;

		printf("set '%s' = %ld (type %u, count %u)\n", name, value,
		       info.type, info.count);
		ret = 0;
		break;
	}

	if (ret)
		fprintf(stderr, "control '%s' not found\n", name);
out:
	free(ids);
	return ret;
}

int main(int argc, char **argv)
{
	int fd, ret;

	if (argc < 2) {
		fprintf(stderr, "usage: %s list [substr] | set <name> <value>\n",
			argv[0]);
		return 1;
	}

	fd = ctl_open();
	if (fd < 0)
		return 1;

	if (!strcmp(argv[1], "list"))
		ret = list_controls(fd, argc > 2 ? argv[2] : NULL, 1);
	else if (!strcmp(argv[1], "get") && argc > 2)
		ret = get_control(fd, argv[2]);
	else if (!strcmp(argv[1], "set") && argc > 3)
		ret = set_control(fd, argv[2], strtol(argv[3], NULL, 0));
	else
		ret = -1;

	close(fd);
	return ret ? 1 : 0;
}

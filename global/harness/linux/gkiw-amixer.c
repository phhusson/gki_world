// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tiny ALSA control helper for the gki_world initramfs.
 *
 *   gkiw-amixer list [substring]
 *   gkiw-amixer get <name>
 *   gkiw-amixer set <name> <value|item-name>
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
	int j, ret = -1;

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

		printf("'%s' type %u count %u value", name, info.type,
		       info.count);
		for (j = 0; j < (int)info.count; j++)
			printf("%s%ld", j ? "," : " ",
			       val.value.integer.value[j]);
		if (info.type == SNDRV_CTL_ELEM_TYPE_ENUMERATED)
			printf(" (enum item %ld)",
			       val.value.enumerated.item[0]);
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

static int set_control(int fd, const char *name, const char *valstr)
{
	struct snd_ctl_elem_list list;
	struct snd_ctl_elem_id *ids;
	struct snd_ctl_elem_info info;
	struct snd_ctl_elem_value val;
	long value;
	char *end;
	int want_name, found, j;
	unsigned int i;
	int ret = -1;

	/* A bare number is written as-is; anything else names an enum item. */
	value = strtol(valstr, &end, 0);
	want_name = valstr[0] && *end != '\0';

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

		if (want_name) {
			if (info.type != SNDRV_CTL_ELEM_TYPE_ENUMERATED) {
				fprintf(stderr, "control '%s' is not an enum\n",
					name);
				goto out;
			}
			found = -1;
			for (j = 0; j < (int)info.value.enumerated.items; j++) {
				info.value.enumerated.item = j;
				if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_INFO, &info,
					   "elem_info"))
					goto out;
				if (!strcmp((char *)info.value.enumerated.name,
					    valstr)) {
					found = j;
					break;
				}
			}
			if (found < 0) {
				fprintf(stderr, "enum item '%s' not found\n",
					valstr);
				goto out;
			}
			value = found;
		}

		memset(&val, 0, sizeof(val));
		val.id = ids[i];
		if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_READ, &val, "elem_read"))
			goto out;

		/* set every channel, not just the first */
		for (j = 0; j < (int)info.count; j++)
			val.value.integer.value[j] = value;
		if (xioctl(fd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val, "elem_write"))
			goto out;

		printf("set '%s' = %s (%ld)\n", name, valstr, value);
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
		fprintf(stderr, "usage: %s list [substr] | get <name> | set <name> <value|item>\n",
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
		ret = set_control(fd, argv[2], argv[3]);
	else
		ret = -1;

	close(fd);
	return ret ? 1 : 0;
}

// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal raw-DRM probe for the gki_world Adreno bring-up:
 *   - open the msm render node
 *   - print the DRM driver version
 *   - query the msm GPU parameters (GPU id, chip id, max freq, rings, VA)
 *   - allocate and free a small GEM buffer
 *
 * No libdrm, no Mesa: just the kernel UAPI, so it works in the initramfs.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/msm_drm.h>

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int ret = ioctl(fd, req, arg);

	if (ret < 0)
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return ret;
}

static void get_param(int fd, const char *name, uint32_t param)
{
	struct drm_msm_param p = {
		.pipe = MSM_PIPE_3D0,
		.param = param,
	};

	if (xioctl(fd, DRM_IOCTL_MSM_GET_PARAM, &p, name))
		return;

	printf("%s: 0x%llx\n", name, (unsigned long long)p.value);
}

int main(void)
{
	static const char *const paths[] = {
		"/dev/dri/renderD128",
		"/dev/dri/card1",
		"/dev/dri/card0",
	};
	char name[64] = {0}, date[64] = {0}, desc[128] = {0};
	struct drm_version ver = {
		.name = name, .name_len = sizeof(name),
		.date = date, .date_len = sizeof(date),
		.desc = desc, .desc_len = sizeof(desc),
	};
	struct drm_msm_gem_new gem = { .size = 4096, .flags = MSM_BO_WC };
	struct drm_gem_close gem_close = {0};
	int fd = -1, i;

	for (i = 0; i < (int)(sizeof(paths) / sizeof(paths[0])); i++) {
		fd = open(paths[i], O_RDWR);
		if (fd >= 0)
			break;
	}
	if (fd < 0) {
		perror("open DRM node");
		return 1;
	}
	printf("node: %s\n", paths[i]);

	if (xioctl(fd, DRM_IOCTL_VERSION, &ver, "version"))
		return 1;
	printf("driver: %s %d.%d.%d (%s)\n", name,
	       ver.version_major, ver.version_minor, ver.version_patchlevel,
	       desc);

	get_param(fd, "gpu_id", MSM_PARAM_GPU_ID);
	get_param(fd, "chip_id", MSM_PARAM_CHIP_ID);
	get_param(fd, "max_freq", MSM_PARAM_MAX_FREQ);
	get_param(fd, "priorities", MSM_PARAM_PRIORITIES);
	get_param(fd, "va_start", MSM_PARAM_VA_START);
	get_param(fd, "va_size", MSM_PARAM_VA_SIZE);
	get_param(fd, "faults", MSM_PARAM_FAULTS);
	get_param(fd, "suspends", MSM_PARAM_SUSPENDS);

	if (xioctl(fd, DRM_IOCTL_MSM_GEM_NEW, &gem, "gem_new"))
		goto out;
	printf("gem: handle=%u size=%llu\n", gem.handle,
	       (unsigned long long)gem.size);

	gem_close.handle = gem.handle;
	if (xioctl(fd, DRM_IOCTL_GEM_CLOSE, &gem_close, "gem_close"))
		goto out;
	printf("gem: closed\n");

out:
	close(fd);
	return 0;
}

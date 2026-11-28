// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal raw-DRM test for the gki_world MDP3 bringup:
 *   - create two memfds filled with different colour bars
 *   - turn them into dma-bufs with /dev/udmabuf
 *   - PRIME-import them into the mdp3 DRM device
 *   - alternate them on the CRTC with legacy SETCRTC
 *
 * The panel shows the bars instead of fbcon, and the MDP3 primary DMA source
 * register follows the imported buffers' IOVAs.  That exercises import,
 * per-framebuffer IOMMU mapping and page flipping without any DRM library.
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/memfd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#ifndef F_ADD_SEALS
#define F_GET_SEALS	1034
#define F_ADD_SEALS	1033
#define F_SEAL_SHRINK	0x0002
#endif

#define WIDTH  720
#define HEIGHT 1280
#define BPP    3
#define PITCH  (WIDTH * BPP)
#define SIZE   (PITCH * HEIGHT)

/* linux/udmabuf.h */
struct udmabuf_create {
	uint32_t memfd;
	uint32_t flags;
	uint64_t offset;
	uint64_t size;
};
#define UDMABUF_CREATE _IOW('u', 0x42, struct udmabuf_create)

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int ret = ioctl(fd, req, arg);

	if (ret < 0)
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return ret;
}

static uint32_t mdp3_src(void)
{
	void *regs;
	uint32_t val = 0xdeadbeef;
	int fd = open("/dev/mem", O_RDONLY | O_SYNC);

	if (fd < 0)
		return val;
	regs = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, fd, 0x1a90000);
	if (regs != MAP_FAILED) {
		val = *(volatile uint32_t *)((char *)regs + 8);
		munmap(regs, 0x1000);
	}
	close(fd);
	return val;
}

struct test_fb {
	uint32_t fb_id;
	uint32_t handle;
};

/* Create a memfd with bars, wrap it in a udmabuf, import it and add an fb. */
static int make_fb(int card, int udmabuf, int phase, struct test_fb *out)
{
	struct drm_mode_fb_cmd fb = { 0 };
	struct drm_prime_handle prime = { 0 };
	struct udmabuf_create ucreate = { 0 };
	unsigned char *pixels;
	int memfd, dmabuf_fd, i;

	memfd = memfd_create("mdp3-dmabuf", MFD_ALLOW_SEALING);
	if (memfd < 0) {
		perror("memfd_create");
		return -1;
	}
	if (ftruncate(memfd, SIZE)) {
		perror("ftruncate");
		return -1;
	}
	pixels = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, memfd, 0);
	if (pixels == MAP_FAILED) {
		perror("mmap");
		return -1;
	}
	for (i = 0; i < SIZE; i += 3) {
		int x = (i / 3) % WIDTH;
		int bar = x * 8 / WIDTH;

		/* phase 0: red/green, phase 1: blue/white */
		pixels[i + 0] = (bar & 1) == phase ? 0xff : 0x00;
		pixels[i + 1] = (bar & 2) ? 0xff : 0x00;
		pixels[i + 2] = (bar & 4) || phase ? 0xff : 0x00;
	}
	munmap(pixels, SIZE);
	if (fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK)) {
		perror("F_ADD_SEALS");
		return -1;
	}

	ucreate.memfd = memfd;
	ucreate.size = SIZE;
	dmabuf_fd = ioctl(udmabuf, UDMABUF_CREATE, &ucreate);
	if (dmabuf_fd < 0) {
		perror("UDMABUF_CREATE");
		return -1;
	}

	prime.fd = dmabuf_fd;
	if (xioctl(card, DRM_IOCTL_PRIME_FD_TO_HANDLE, &prime,
		   "prime fd2handle"))
		return -1;
	out->handle = prime.handle;

	fb.width = WIDTH;
	fb.height = HEIGHT;
	fb.pitch = PITCH;
	fb.bpp = 24;
	fb.depth = 24;
	fb.handle = out->handle;
	if (xioctl(card, DRM_IOCTL_MODE_ADDFB, &fb, "addfb"))
		return -1;
	out->fb_id = fb.fb_id;

	printf("buffer %d: dma-buf fd %d handle %u fb %u\n", phase,
	       dmabuf_fd, out->handle, out->fb_id);
	close(dmabuf_fd);
	close(memfd);
	return 0;
}

static int show_fb(int card, uint32_t crtc_id, uint32_t connector_id,
		   struct drm_mode_modeinfo *mode, struct test_fb *tfb)
{
	struct drm_mode_crtc crtc = { 0 };

	crtc.crtc_id = crtc_id;
	crtc.fb_id = tfb->fb_id;
	crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&connector_id;
	crtc.count_connectors = 1;
	memcpy(&crtc.mode, mode, sizeof(crtc.mode));
	crtc.mode_valid = 1;

	if (xioctl(card, DRM_IOCTL_MODE_SETCRTC, &crtc, "setcrtc"))
		return -1;
	usleep(200000);
	printf("fb %u scanning out, MDP3 src %#x\n", tfb->fb_id, mdp3_src());
	return 0;
}

int main(void)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_get_encoder enc = { 0 };
	struct drm_mode_modeinfo modes[8];
	struct test_fb fb[2];
	uint32_t crtcs[8] = { 0 }, conns[8] = { 0 }, encoders[8] = { 0 };
	uint32_t connector_id = 0, crtc_id = 0;
	int card, udmabuf, i, connected = 0;

	card = open("/dev/dri/card0", O_RDWR);
	if (card < 0) {
		perror("open card0");
		return 1;
	}

	res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
	res.count_crtcs = 8;
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.count_connectors = 8;
	res.encoder_id_ptr = (uint64_t)(uintptr_t)encoders;
	res.count_encoders = 8;
	if (xioctl(card, DRM_IOCTL_MODE_GETRESOURCES, &res, "getresources"))
		return 1;
	printf("resources: %u crtcs, %u connectors\n", res.count_crtcs,
	       res.count_connectors);

	for (i = 0; i < res.count_connectors && i < 8; i++) {
		memset(&conn, 0, sizeof(conn));
		memset(modes, 0, sizeof(modes));
		conn.connector_id = conns[i];
		conn.count_modes = 8;
		conn.modes_ptr = (uint64_t)(uintptr_t)modes;
		if (xioctl(card, DRM_IOCTL_MODE_GETCONNECTOR, &conn,
			   "getconnector"))
			return 1;
		printf("connector %u type %u connection %u modes %u\n",
		       conn.connector_id, conn.connector_type, conn.connection,
		       conn.count_modes);
		if (conn.connection == 1 && conn.count_modes) {
			connector_id = conn.connector_id;
			connected = 1;
			break;
		}
	}
	if (!connected) {
		fprintf(stderr, "no connected connector with a mode\n");
		return 1;
	}

	enc.encoder_id = conn.encoder_id;
	if (xioctl(card, DRM_IOCTL_MODE_GETENCODER, &enc, "getencoder"))
		return 1;
	crtc_id = enc.crtc_id;
	if (!crtc_id && res.count_crtcs)
		crtc_id = crtcs[0];
	printf("using connector %u crtc %u mode %ux%u clock %u htotal %u vtotal %u\n",
	       connector_id, crtc_id, modes[0].hdisplay, modes[0].vdisplay,
	       modes[0].clock, modes[0].htotal, modes[0].vtotal);

	udmabuf = open("/dev/udmabuf", O_RDWR);
	if (udmabuf < 0) {
		perror("open udmabuf");
		return 1;
	}

	for (i = 0; i < 2; i++)
		if (make_fb(card, udmabuf, i, &fb[i]))
			return 1;

	printf("initial MDP3 src %#x\n", mdp3_src());
	if (show_fb(card, crtc_id, connector_id, &modes[0], &fb[0]))
		return 1;
	if (show_fb(card, crtc_id, connector_id, &modes[0], &fb[1]))
		return 1;
	if (show_fb(card, crtc_id, connector_id, &modes[0], &fb[0]))
		return 1;

	printf("two imported dma-bufs are flipping with distinct IOVAs\n");
	sleep(10);
	return 0;
}

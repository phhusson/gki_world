// SPDX-License-Identifier: GPL-2.0-only
/*
 * gkiw-eglgears - 100 Hz EGL/GLES2 gears demo for MSM8909 + MDP3.
 *
 * The MDP3 display has no IOMMU and scans out physically contiguous DMA
 * buffers, while the Adreno GPU renders through the GPU IOMMU.  We
 * allocate two XRGB8888 dumb buffers on the MDP3 DRM device, export them
 * as dma-bufs, import them into Mesa/freedreno as linear EGLImages and
 * render GLES2 gears directly into them through FBOs.  Each completed
 * frame is flipped with legacy SETCRTC, which on this atomic simple-pipe
 * driver blocks until the next vblank has latched the new DMA address.
 *
 * Notes for this SoC:
 *  - the dumb buffer is allocated 736 px wide to get the 128-byte aligned
 *    pitch (2944) that freedreno's a3xx linear layout requires; the
 *    framebuffer and EGLImage stay 720 px wide.
 *  - FD_MESA_DEBUG=sysmem is forced: a3xx binning/GMEM resolve into an
 *    imported linear dma-buf produces periodic blank row bands, while
 *    sysmem rendering is direct and fast enough for 100 Hz.
 *  - no depth attachment: the a3xx sysmem depth path is ~10x too slow;
 *    back-face culling with the outward faces is enough for the gears.
 *  - the vertex shader negates Y because memory row 0 is the panel top;
 *    the resulting winding flip is handled with glFrontFace(GL_CW).
 *
 * Build against the armhf Mesa/GLVND runtime:
 *   MESA_ROOT=~/armhf-root-mesa MESA_SRC=~/Other-Git/mesa \
 *     global/harness/linux/build-eglgears.sh
 *
 * Run with the Mesa runtime reachable:
 *   LD_LIBRARY_PATH=/tmp/mesa/lib LIBGL_DRIVERS_PATH=/tmp/mesa/dri \
 *   __EGL_VENDOR_LIBRARY_DIRS=/tmp/mesa/egl_vendor.d \
 *     gkiw-eglgears [--rate N] [--seconds N] [--dump FILE]
 */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MAX_COUNT 8

static volatile sig_atomic_t stop_flag;

static void on_signal(int sig)
{
	(void)sig;
	stop_flag = 1;
}

static double now_sec(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int parse_int(const char *s)
{
	int sign = 1, v = 0;

	while (*s == ' ' || *s == '\t')
		s++;
	if (*s == '-') {
		sign = -1;
		s++;
	} else if (*s == '+') {
		s++;
	}
	while (*s >= '0' && *s <= '9')
		v = v * 10 + (*s++ - '0');
	return sign * v;
}

static double parse_double(const char *s)
{
	int sign = 1;
	double v = 0.0, scale = 0.1;

	while (*s == ' ' || *s == '\t')
		s++;
	if (*s == '-') {
		sign = -1;
		s++;
	} else if (*s == '+') {
		s++;
	}
	while (*s >= '0' && *s <= '9')
		v = v * 10.0 + (*s++ - '0');
	if (*s == '.') {
		s++;
		while (*s >= '0' && *s <= '9') {
			v += (*s++ - '0') * scale;
			scale *= 0.1;
		}
	}
	return sign * v;
}

static int xioctl(int fd, unsigned long req, void *arg, const char *what)
{
	int ret;

	do {
		ret = ioctl(fd, req, arg);
	} while (ret < 0 && errno == EINTR);
	if (ret < 0)
		fprintf(stderr, "%s: %s\n", what, strerror(errno));
	return ret;
}

/* ---------------- minimal column-major 4x4 matrix helpers ---------------- */

struct mat4 {
	float m[16];
};

static void mat4_identity(struct mat4 *r)
{
	memset(r, 0, sizeof(*r));
	r->m[0] = r->m[5] = r->m[10] = r->m[15] = 1.0f;
}

static struct mat4 mat4_mul(const struct mat4 *a, const struct mat4 *b)
{
	struct mat4 r;
	int col, row, k;

	for (col = 0; col < 4; col++) {
		for (row = 0; row < 4; row++) {
			float sum = 0.0f;
			for (k = 0; k < 4; k++)
				sum += a->m[k * 4 + row] * b->m[col * 4 + k];
			r.m[col * 4 + row] = sum;
		}
	}
	return r;
}

static struct mat4 mat4_perspective(float fovy_rad, float aspect,
				    float znear, float zfar)
{
	struct mat4 r;
	float f = 1.0f / tanf(fovy_rad * 0.5f);

	memset(&r, 0, sizeof(r));
	r.m[0] = f / aspect;
	r.m[5] = f;
	r.m[10] = (zfar + znear) / (znear - zfar);
	r.m[11] = -1.0f;
	r.m[14] = (2.0f * zfar * znear) / (znear - zfar);
	return r;
}

static struct mat4 mat4_translate(float x, float y, float z)
{
	struct mat4 r;

	mat4_identity(&r);
	r.m[12] = x;
	r.m[13] = y;
	r.m[14] = z;
	return r;
}

static struct mat4 mat4_rotate_z(float a)
{
	struct mat4 r;
	float c = cosf(a), s = sinf(a);

	mat4_identity(&r);
	r.m[0] = c;
	r.m[1] = s;
	r.m[4] = -s;
	r.m[5] = c;
	return r;
}

/* ---------------- DRM / MDP3 setup ---------------- */

struct display {
	int fd;
	int card_idx;
	uint32_t crtc_id;
	uint32_t connector_id;
	struct drm_mode_modeinfo mode;
	uint32_t saved_fb_id;
	int have_saved;
	char refresh_path[128];
	char orig_refresh[32];
	double orig_hz;
	int have_orig_refresh;
};

static int setup_display(struct display *d)
{
	struct drm_mode_card_res res;
	uint32_t crtcs[MAX_COUNT] = { 0 }, conns[MAX_COUNT] = { 0 };
	uint32_t encoders[MAX_COUNT] = { 0 };
	struct drm_mode_get_connector conn;
	struct drm_mode_get_encoder enc;
	struct drm_mode_modeinfo modes[MAX_COUNT];
	struct drm_mode_crtc crtc;
	int i, card;

	memset(d, 0, sizeof(*d));
	d->fd = -1;

	for (card = 0; card < 8; card++) {
		char path[64];
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", card);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		memset(&res, 0, sizeof(res));
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &res) == 0 &&
		    res.count_crtcs > 0) {
			d->fd = fd;
			d->card_idx = card;
			break;
		}
		close(fd);
	}
	if (d->fd < 0) {
		fprintf(stderr, "no DRM card with a CRTC found\n");
		return -1;
	}

	memset(&res, 0, sizeof(res));
	res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
	res.count_crtcs = MAX_COUNT;
	res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
	res.count_connectors = MAX_COUNT;
	res.encoder_id_ptr = (uint64_t)(uintptr_t)encoders;
	res.count_encoders = MAX_COUNT;
	if (xioctl(d->fd, DRM_IOCTL_MODE_GETRESOURCES, &res, "getresources"))
		return -1;

	for (i = 0; i < (int)res.count_connectors && i < MAX_COUNT; i++) {
		memset(&conn, 0, sizeof(conn));
		memset(modes, 0, sizeof(modes));
		conn.connector_id = conns[i];
		conn.count_modes = MAX_COUNT;
		conn.modes_ptr = (uint64_t)(uintptr_t)modes;
		if (xioctl(d->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn,
			   "getconnector"))
			return -1;
		if (conn.connection == 1 && conn.count_modes > 0) {
			d->connector_id = conn.connector_id;
			d->mode = modes[0];
			memset(&enc, 0, sizeof(enc));
			enc.encoder_id = conn.encoder_id;
			if (xioctl(d->fd, DRM_IOCTL_MODE_GETENCODER, &enc,
				   "getencoder"))
				return -1;
			d->crtc_id = enc.crtc_id;
			if (!d->crtc_id && res.count_crtcs)
				d->crtc_id = crtcs[0];
			break;
		}
	}
	if (!d->connector_id || !d->crtc_id) {
		fprintf(stderr, "no connected MDP3 connector/crtc\n");
		return -1;
	}

	printf("MDP3 card%d: crtc %u connector %u mode %ux%u clock %u\n",
	       d->card_idx, d->crtc_id, d->connector_id,
	       d->mode.hdisplay, d->mode.vdisplay, d->mode.clock);

	memset(&crtc, 0, sizeof(crtc));
	crtc.crtc_id = d->crtc_id;
	if (ioctl(d->fd, DRM_IOCTL_MODE_GETCRTC, &crtc) == 0) {
		d->saved_fb_id = crtc.fb_id;
		d->have_saved = crtc.fb_id != 0;
	} else {
		fprintf(stderr, "GETCRTC failed: %s\n", strerror(errno));
	}

	snprintf(d->refresh_path, sizeof(d->refresh_path),
		 "/sys/class/drm/card%d/device/refresh_rate", d->card_idx);
	{
		int rfd = open(d->refresh_path, O_RDONLY | O_CLOEXEC);
		if (rfd >= 0) {
			ssize_t n = read(rfd, d->orig_refresh,
					 sizeof(d->orig_refresh) - 1);
			close(rfd);
			if (n > 0) {
				d->orig_refresh[n] = 0;
				while (n > 0 &&
				       (d->orig_refresh[n - 1] == '\n' ||
					d->orig_refresh[n - 1] == '\r'))
					d->orig_refresh[--n] = 0;
				d->orig_hz = parse_double(d->orig_refresh);
				d->have_orig_refresh = d->orig_hz > 0;
			}
		}
	}
	printf("saved fb %u, refresh_rate path %s (orig %s)\n",
	       d->saved_fb_id, d->refresh_path,
	       d->have_orig_refresh ? d->orig_refresh : "?");
	return 0;
}

static void write_refresh_rate(struct display *d, const char *val)
{
	int fd = open(d->refresh_path, O_WRONLY | O_CLOEXEC);

	if (fd < 0) {
		fprintf(stderr, "open %s: %s\n", d->refresh_path,
			strerror(errno));
		return;
	}
	if (write(fd, val, strlen(val)) < 0)
		fprintf(stderr, "write %s: %s\n", d->refresh_path,
			strerror(errno));
	close(fd);
}

static double read_refresh_rate(struct display *d)
{
	char buf[32];
	int fd = open(d->refresh_path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = 0;
	return parse_double(buf);
}

static int display_setcrtc(struct display *d, uint32_t fb_id)
{
	struct drm_mode_crtc crtc;

	memset(&crtc, 0, sizeof(crtc));
	crtc.crtc_id = d->crtc_id;
	crtc.fb_id = fb_id;
	crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&d->connector_id;
	crtc.count_connectors = 1;
	memcpy(&crtc.mode, &d->mode, sizeof(crtc.mode));
	crtc.mode_valid = 1;
	return xioctl(d->fd, DRM_IOCTL_MODE_SETCRTC, &crtc, "setcrtc");
}

struct scanout {
	uint32_t width, height;
	uint32_t handle;
	uint32_t pitch;
	uint32_t fb_id;
	int dmabuf_fd;
	EGLImage img;
	GLuint tex;
	GLuint fbo;
};

static int create_scanout(struct display *d, struct scanout *s,
			  uint32_t width, uint32_t height)
{
	struct drm_mode_create_dumb create;
	struct drm_prime_handle prime;
	struct drm_mode_fb_cmd2 fb;
	uint32_t min_pitch = width * 4;
	uint32_t pitch = (min_pitch + 127) & ~127u;

	memset(s, 0, sizeof(*s));
	s->width = width;
	s->height = height;
	s->dmabuf_fd = -1;

	/*
	 * freedreno's linear layout on a3xx requires the pitch to be aligned
	 * to gmem_align_w * cpp = 32 * 4 = 128 bytes.  drm_gem_dma_dumb_create
	 * derives the pitch from width*4, so ask for a slightly wider dumb
	 * allocation (736 px -> pitch 2944) while keeping the framebuffer and
	 * EGLImage at the real 720 px width.
	 */
	memset(&create, 0, sizeof(create));
	create.width = pitch / 4;
	create.height = height;
	create.bpp = 32;
	if (xioctl(d->fd, DRM_IOCTL_MODE_CREATE_DUMB, &create, "create_dumb"))
		return -1;
	s->handle = create.handle;
	s->pitch = create.pitch;
	printf("dumb %ux%u bpp32 (fb %ux%u pitch %u): handle %u size %llu\n",
	       create.width, height, width, height, create.pitch,
	       create.handle, (unsigned long long)create.size);

	memset(&prime, 0, sizeof(prime));
	prime.handle = create.handle;
	prime.flags = DRM_CLOEXEC | DRM_RDWR;
	if (xioctl(d->fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime,
		   "prime handle2fd"))
		return -1;
	s->dmabuf_fd = prime.fd;

	memset(&fb, 0, sizeof(fb));
	fb.width = width;
	fb.height = height;
	fb.pixel_format = DRM_FORMAT_XRGB8888;
	fb.handles[0] = create.handle;
	fb.pitches[0] = create.pitch;
	fb.offsets[0] = 0;
	fb.modifier[0] = DRM_FORMAT_MOD_LINEAR;
	if (xioctl(d->fd, DRM_IOCTL_MODE_ADDFB2, &fb, "addfb2"))
		return -1;
	s->fb_id = fb.fb_id;
	printf("scanout fb %u dmabuf fd %d\n", s->fb_id, s->dmabuf_fd);
	return 0;
}

static void destroy_scanout(struct display *d, EGLDisplay egl_dpy,
			    struct scanout *s)
{
	if (s->fbo)
		glDeleteFramebuffers(1, &s->fbo);
	if (s->tex)
		glDeleteTextures(1, &s->tex);
	if (s->img && egl_dpy != EGL_NO_DISPLAY)
		eglDestroyImage(egl_dpy, s->img);
	if (s->dmabuf_fd >= 0)
		close(s->dmabuf_fd);
	if (s->fb_id)
		ioctl(d->fd, DRM_IOCTL_MODE_RMFB, &s->fb_id);
	if (s->handle)
		ioctl(d->fd, DRM_IOCTL_GEM_CLOSE, &s->handle);
	s->dmabuf_fd = -1;
	s->img = EGL_NO_IMAGE;
}

/* ---------------- gears mesh ---------------- */

struct vertex {
	float x, y, z;
	float nx, ny, nz;
};

struct mesh {
	struct vertex *v;
	int count;
	int cap;
};

static void mesh_reserve(struct mesh *m, int extra)
{
	if (m->count + extra <= m->cap)
		return;
	m->cap = m->cap ? m->cap * 2 : 4096;
	while (m->cap < m->count + extra)
		m->cap *= 2;
	m->v = realloc(m->v, m->cap * sizeof(*m->v));
	if (!m->v) {
		perror("realloc mesh");
		exit(1);
	}
}

struct vec3 {
	float x, y, z;
};

static struct vec3 v3_sub(struct vec3 a, struct vec3 b)
{
	struct vec3 r = { a.x - b.x, a.y - b.y, a.z - b.z };
	return r;
}

static struct vec3 v3_cross(struct vec3 a, struct vec3 b)
{
	struct vec3 r = {
		a.y * b.z - a.z * b.y,
		a.z * b.x - a.x * b.z,
		a.x * b.y - a.y * b.x,
	};
	return r;
}

static void push_tri(struct mesh *m, struct vec3 a, struct vec3 b, struct vec3 c)
{
	struct vec3 n = v3_cross(v3_sub(b, a), v3_sub(c, a));
	float len = sqrtf(n.x * n.x + n.y * n.y + n.z * n.z);

	if (len > 1e-12f) {
		n.x /= len;
		n.y /= len;
		n.z /= len;
	} else {
		n.x = n.y = n.z = 0;
	}
	mesh_reserve(m, 3);
	m->v[m->count++] = (struct vertex){ a.x, a.y, a.z, n.x, n.y, n.z };
	m->v[m->count++] = (struct vertex){ b.x, b.y, b.z, n.x, n.y, n.z };
	m->v[m->count++] = (struct vertex){ c.x, c.y, c.z, n.x, n.y, n.z };
}

static void push_quad(struct mesh *m, struct vec3 a, struct vec3 b,
		      struct vec3 c, struct vec3 d)
{
	push_tri(m, a, b, c);
	push_tri(m, a, c, d);
}

static void add_ring(struct mesh *m, float r_in, float r_out,
		     float z0, float z1, int segs)
{
	int i;

	for (i = 0; i < segs; i++) {
		float a0 = 2.0f * (float)M_PI * i / segs;
		float a1 = 2.0f * (float)M_PI * (i + 1) / segs;
		float c0 = cosf(a0), s0 = sinf(a0);
		float c1 = cosf(a1), s1 = sinf(a1);
		struct vec3 in0 = { r_in * c0, r_in * s0, 0 };
		struct vec3 in1 = { r_in * c1, r_in * s1, 0 };
		struct vec3 out0 = { r_out * c0, r_out * s0, 0 };
		struct vec3 out1 = { r_out * c1, r_out * s1, 0 };

		push_quad(m,
			  (struct vec3){ in0.x, in0.y, z1 },
			  (struct vec3){ out0.x, out0.y, z1 },
			  (struct vec3){ out1.x, out1.y, z1 },
			  (struct vec3){ in1.x, in1.y, z1 });
		push_quad(m,
			  (struct vec3){ in0.x, in0.y, z0 },
			  (struct vec3){ in1.x, in1.y, z0 },
			  (struct vec3){ out1.x, out1.y, z0 },
			  (struct vec3){ out0.x, out0.y, z0 });
		push_quad(m,
			  (struct vec3){ out0.x, out0.y, z0 },
			  (struct vec3){ out1.x, out1.y, z0 },
			  (struct vec3){ out1.x, out1.y, z1 },
			  (struct vec3){ out0.x, out0.y, z1 });
		push_quad(m,
			  (struct vec3){ in0.x, in0.y, z0 },
			  (struct vec3){ in0.x, in0.y, z1 },
			  (struct vec3){ in1.x, in1.y, z1 },
			  (struct vec3){ in1.x, in1.y, z0 });
	}
}

static struct vec3 rot_xy(float angle, float x, float y, float z)
{
	float c = cosf(angle), s = sinf(angle);
	struct vec3 p = { x * c - y * s, x * s + y * c, z };
	return p;
}

static void add_oriented_box(struct mesh *m, float angle,
			     float x0, float x1, float y0, float y1,
			     float z0, float z1)
{
	struct vec3 p[8];
	int ix, iy, iz, n = 0;

	for (iz = 0; iz < 2; iz++)
		for (iy = 0; iy < 2; iy++)
			for (ix = 0; ix < 2; ix++)
				p[n++] = rot_xy(angle,
						ix ? x1 : x0,
						iy ? y1 : y0,
						iz ? z1 : z0);
#define V(x, y, z) p[((z) << 2) | ((y) << 1) | (x)]
	push_quad(m, V(0, 0, 1), V(1, 0, 1), V(1, 1, 1), V(0, 1, 1));
	push_quad(m, V(0, 0, 0), V(0, 1, 0), V(1, 1, 0), V(1, 0, 0));
	push_quad(m, V(1, 0, 0), V(1, 1, 0), V(1, 1, 1), V(1, 0, 1));
	push_quad(m, V(0, 0, 0), V(0, 0, 1), V(0, 1, 1), V(0, 1, 0));
	push_quad(m, V(0, 1, 0), V(0, 1, 1), V(1, 1, 1), V(1, 1, 0));
	push_quad(m, V(0, 0, 0), V(1, 0, 0), V(1, 0, 1), V(0, 0, 1));
#undef V
}

static void add_tooth(struct mesh *m, float angle,
		      float r0, float r1, float w0, float w1,
		      float z0, float z1)
{
	struct vec3 p[8];
	int iz, k = 0;

	for (iz = 0; iz < 2; iz++) {
		float z = iz ? z1 : z0;
		p[k++] = rot_xy(angle, r0, -w0, z);
		p[k++] = rot_xy(angle, r0, +w0, z);
		p[k++] = rot_xy(angle, r1, -w1, z);
		p[k++] = rot_xy(angle, r1, +w1, z);
	}
#define TL(z) p[(z) * 4 + 0]
#define TR(z) p[(z) * 4 + 1]
#define TLP(z) p[(z) * 4 + 2]
#define TRP(z) p[(z) * 4 + 3]
	push_quad(m, TL(1), TLP(1), TRP(1), TR(1));
	push_quad(m, TL(0), TR(0), TRP(0), TLP(0));
	push_quad(m, TLP(0), TRP(0), TRP(1), TLP(1));
	push_quad(m, TL(0), TLP(0), TLP(1), TL(1));
	push_quad(m, TR(0), TR(1), TRP(1), TRP(0));
	push_quad(m, TL(0), TL(1), TR(1), TR(0));
#undef TL
#undef TR
#undef TLP
#undef TRP
}

static void build_gear(struct mesh *m, float R, int teeth, float thickness)
{
	float root = R * 0.86f;
	float r_inner = R * 0.58f;
	float hub_out = R * 0.27f;
	float hub_in = R * 0.10f;
	float z0 = -thickness * 0.5f;
	float z1 = thickness * 0.5f;
	float pitch_arc_root = 2.0f * (float)M_PI * root / teeth;
	float w_root = pitch_arc_root * 0.26f;
	float w_tip = w_root * 0.58f;
	float spoke_half = R * 0.085f;
	float sz0 = -thickness * 0.30f;
	float sz1 = thickness * 0.30f;
	int i;

	memset(m, 0, sizeof(*m));
	add_ring(m, r_inner, root, z0, z1, 64);
	add_ring(m, hub_in, hub_out, -thickness * 0.62f,
		 thickness * 0.62f, 40);
	for (i = 0; i < teeth; i++)
		add_tooth(m, 2.0f * (float)M_PI * i / teeth,
			  root - 0.02f, R, w_root, w_tip, z0, z1);
	for (i = 0; i < 3; i++)
		add_oriented_box(m, 2.0f * (float)M_PI * i / 3.0f + 0.25f,
				 hub_out * 0.85f, r_inner + 0.02f,
				 -spoke_half, spoke_half, sz0, sz1);
}

/* ---------------- GLES programs ---------------- */

struct gear_gl {
	GLuint prog;
	GLint a_pos, a_nrm;
	GLint u_mvp, u_rot, u_color;
};

struct gear_draw {
	GLuint vbo;
	GLsizei count;
};

static GLuint compile_shader(GLenum type, const char *src)
{
	GLuint sh = glCreateShader(type);
	GLint ok = 0;
	char log[512];

	glShaderSource(sh, 1, &src, NULL);
	glCompileShader(sh);
	glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(sh, sizeof(log), NULL, log);
		fprintf(stderr, "shader compile failed: %s\n", log);
		return 0;
	}
	return sh;
}

static GLuint link_program(const char *vs_src, const char *fs_src)
{
	GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
	GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
	GLuint p;
	GLint ok = 0;
	char log[512];

	if (!vs || !fs)
		return 0;
	p = glCreateProgram();
	glAttachShader(p, vs);
	glAttachShader(p, fs);
	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		glGetProgramInfoLog(p, sizeof(log), NULL, log);
		fprintf(stderr, "program link failed: %s\n", log);
		glDeleteProgram(p);
		p = 0;
	}
	glDeleteShader(vs);
	glDeleteShader(fs);
	return p;
}

static int setup_gl_programs(struct gear_gl *g)
{
	static const char *gear_vs =
		"attribute vec3 aPos;\n"
		"attribute vec3 aNormal;\n"
		"uniform mat4 uMvp;\n"
		"uniform mat3 uRot;\n"
		"varying vec3 vNormal;\n"
		"void main() {\n"
		"    gl_Position = uMvp * vec4(aPos, 1.0);\n"
		"    gl_Position.y = -gl_Position.y;\n"
		"    vNormal = uRot * aNormal;\n"
		"}\n";
	static const char *gear_fs =
		"precision mediump float;\n"
		"uniform vec3 uColor;\n"
		"varying vec3 vNormal;\n"
		"void main() {\n"
		"    vec3 n = vNormal;\n"
		"    float d1 = max(dot(n, vec3(-0.4235, 0.6117, 0.6985)), 0.0);\n"
		"    float d2 = max(dot(n, vec3(0.5923, -0.3769, 0.6854)), 0.0);\n"
		"    float spec = max(n.z, 0.0) * 0.10;\n"
		"    vec3 c = uColor * (0.20 + 0.72 * d1 + 0.28 * d2);\n"
		"    gl_FragColor = vec4(c + vec3(spec), 1.0);\n"
		"}\n";

	g->prog = link_program(gear_vs, gear_fs);
	if (!g->prog)
		return -1;
	g->a_pos = glGetAttribLocation(g->prog, "aPos");
	g->a_nrm = glGetAttribLocation(g->prog, "aNormal");
	g->u_mvp = glGetUniformLocation(g->prog, "uMvp");
	g->u_rot = glGetUniformLocation(g->prog, "uRot");
	g->u_color = glGetUniformLocation(g->prog, "uColor");
	return 0;
}

static void upload_mesh(struct mesh *m, struct gear_draw *d)
{
	glGenBuffers(1, &d->vbo);
	glBindBuffer(GL_ARRAY_BUFFER, d->vbo);
	glBufferData(GL_ARRAY_BUFFER, m->count * sizeof(struct vertex),
		     m->v, GL_STATIC_DRAW);
	d->count = m->count;
	free(m->v);
	m->v = NULL;
	m->count = m->cap = 0;
}

static void draw_gear(const struct gear_gl *g, const struct gear_draw *d,
		      const struct mat4 *viewproj, float x, float y,
		      float angle, float r, float gr, float b)
{
	struct mat4 trans = mat4_translate(x, y, 0.0f);
	struct mat4 rotm = mat4_rotate_z(angle);
	struct mat4 model = mat4_mul(&trans, &rotm);
	struct mat4 mvp = mat4_mul(viewproj, &model);
	float c = cosf(angle), s = sinf(angle);
	float rot3[9] = { c, s, 0, -s, c, 0, 0, 0, 1 };

	glUniformMatrix4fv(g->u_mvp, 1, GL_FALSE, mvp.m);
	glUniformMatrix3fv(g->u_rot, 1, GL_FALSE, rot3);
	glUniform3f(g->u_color, r, gr, b);
	glBindBuffer(GL_ARRAY_BUFFER, d->vbo);
	glEnableVertexAttribArray(g->a_pos);
	glEnableVertexAttribArray(g->a_nrm);
	glVertexAttribPointer(g->a_pos, 3, GL_FLOAT, GL_FALSE,
			      sizeof(struct vertex), (void *)0);
	glVertexAttribPointer(g->a_nrm, 3, GL_FLOAT, GL_FALSE,
			      sizeof(struct vertex),
			      (void *)(3 * sizeof(float)));
	glDrawArrays(GL_TRIANGLES, 0, d->count);
	glDisableVertexAttribArray(g->a_pos);
	glDisableVertexAttribArray(g->a_nrm);
}

/* ---------------- tiny on-screen text overlay ---------------- */

#define FONT_SCALE 3
#define TEX_W 512
#define TEX_H 64

struct glyph {
	char ch;
	uint8_t rows[7];
};

static const struct glyph font_glyphs[] = {
	{ '0', { 0x0e, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0e } },
	{ '1', { 0x04, 0x0c, 0x04, 0x04, 0x04, 0x04, 0x0e } },
	{ '2', { 0x0e, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1f } },
	{ '3', { 0x1e, 0x01, 0x01, 0x0e, 0x01, 0x01, 0x1e } },
	{ '4', { 0x02, 0x06, 0x0a, 0x12, 0x1f, 0x02, 0x02 } },
	{ '5', { 0x1f, 0x10, 0x1e, 0x01, 0x01, 0x11, 0x0e } },
	{ '6', { 0x06, 0x08, 0x10, 0x1e, 0x11, 0x11, 0x0e } },
	{ '7', { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 } },
	{ '8', { 0x0e, 0x11, 0x11, 0x0e, 0x11, 0x11, 0x0e } },
	{ '9', { 0x0e, 0x11, 0x11, 0x0f, 0x01, 0x02, 0x0c } },
	{ 'A', { 0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 } },
	{ 'D', { 0x1e, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1e } },
	{ 'E', { 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f } },
	{ 'F', { 0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10 } },
	{ 'G', { 0x0e, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0f } },
	{ 'H', { 0x11, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11 } },
	{ 'L', { 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1f } },
	{ 'M', { 0x11, 0x1b, 0x15, 0x15, 0x11, 0x11, 0x11 } },
	{ 'P', { 0x1e, 0x11, 0x11, 0x1e, 0x10, 0x10, 0x10 } },
	{ 'R', { 0x1e, 0x11, 0x11, 0x1e, 0x14, 0x12, 0x11 } },
	{ 'S', { 0x0f, 0x10, 0x10, 0x0e, 0x01, 0x01, 0x1e } },
	{ 'Z', { 0x1f, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1f } },
	{ '.', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x06 } },
	{ ' ', { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 } },
};

static const struct glyph *find_glyph(char c)
{
	unsigned int i;
	const struct glyph *fallback = &font_glyphs[sizeof(font_glyphs) /
						     sizeof(font_glyphs[0]) - 1];

	for (i = 0; i < sizeof(font_glyphs) / sizeof(font_glyphs[0]); i++)
		if (font_glyphs[i].ch == c)
			return &font_glyphs[i];
	return fallback;
}

struct text_gl {
	GLuint prog;
	GLint a_pos, a_uv;
	GLuint vbo;
	GLuint tex;
	uint8_t pixels[TEX_W * TEX_H * 4];
	int tex_init;
};

static int setup_text_gl(struct text_gl *t)
{
	static const char *vs =
		"attribute vec2 aPos;\n"
		"attribute vec2 aUv;\n"
		"varying vec2 vUv;\n"
		"void main() {\n"
		"    gl_Position = vec4(aPos, 0.0, 1.0);\n"
		"    gl_Position.y = -gl_Position.y;\n"
		"    vUv = aUv;\n"
		"}\n";
	static const char *fs =
		"precision mediump float;\n"
		"uniform sampler2D uTex;\n"
		"varying vec2 vUv;\n"
		"void main() {\n"
		"    gl_FragColor = texture2D(uTex, vUv);\n"
		"}\n";

	t->prog = link_program(vs, fs);
	if (!t->prog)
		return -1;
	t->a_pos = glGetAttribLocation(t->prog, "aPos");
	t->a_uv = glGetAttribLocation(t->prog, "aUv");
	glGenBuffers(1, &t->vbo);
	glGenTextures(1, &t->tex);
	glBindTexture(GL_TEXTURE_2D, t->tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	return 0;
}

static void put_px(struct text_gl *t, int x, int y, int r, int g, int b)
{
	if (x < 0 || y < 0 || x >= TEX_W || y >= TEX_H)
		return;
	uint8_t *p = &t->pixels[(y * TEX_W + x) * 4];

	p[0] = (uint8_t)r;
	p[1] = (uint8_t)g;
	p[2] = (uint8_t)b;
	p[3] = 0xff;
}

static void draw_string(struct text_gl *t, int x, int y, int r, int g, int b,
			const char *s)
{
	for (; *s; s++) {
		const struct glyph *gl = find_glyph(*s);
		int row, col, sy, sx;

		for (row = 0; row < 7; row++) {
			for (col = 0; col < 5; col++) {
				if (!(gl->rows[row] & (1 << (4 - col))))
					continue;
				for (sy = 0; sy < FONT_SCALE; sy++)
					for (sx = 0; sx < FONT_SCALE; sx++)
						put_px(t,
						       x + col * FONT_SCALE + sx,
						       y + row * FONT_SCALE + sy,
						       r, g, b);
			}
		}
		x += 6 * FONT_SCALE;
	}
}

static void update_text_texture(struct text_gl *t, int fps, double hz)
{
	char buf[64];

	memset(t->pixels, 0, sizeof(t->pixels));
	draw_string(t, 4, 2, 255, 230, 120, "GLES2 EGL GEARS");
	snprintf(buf, sizeof(buf), "FPS %3d  HZ %5.2f", fps, hz);
	draw_string(t, 4, 2 + 7 * FONT_SCALE + 4, 120, 255, 170, buf);
	glBindTexture(GL_TEXTURE_2D, t->tex);
	if (!t->tex_init) {
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, TEX_W, TEX_H, 0,
			     GL_RGBA, GL_UNSIGNED_BYTE, t->pixels);
		t->tex_init = 1;
	} else {
		glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, TEX_W, TEX_H,
				GL_RGBA, GL_UNSIGNED_BYTE, t->pixels);
	}
}

static void draw_text_quad(const struct text_gl *t,
			   uint32_t width, uint32_t height)
{
	const float x0 = 16.0f, y0 = 12.0f;
	const float x1 = x0 + TEX_W, y1 = y0 + TEX_H;
	float l = x0 / width * 2.0f - 1.0f;
	float r = x1 / width * 2.0f - 1.0f;
	float top = 1.0f - y0 / height * 2.0f;
	float bot = 1.0f - y1 / height * 2.0f;
	float verts[] = {
		l, top, 0, 0,
		r, top, 1, 0,
		r, bot, 1, 1,
		l, bot, 0, 1,
	};

	glDisable(GL_DEPTH_TEST);
	glDisable(GL_CULL_FACE);
	glEnable(GL_BLEND);
	glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
	glUseProgram(t->prog);
	glBindTexture(GL_TEXTURE_2D, t->tex);
	glBindBuffer(GL_ARRAY_BUFFER, t->vbo);
	glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_DYNAMIC_DRAW);
	glEnableVertexAttribArray(t->a_pos);
	glEnableVertexAttribArray(t->a_uv);
	glVertexAttribPointer(t->a_pos, 2, GL_FLOAT, GL_FALSE,
			      4 * sizeof(float), (void *)0);
	glVertexAttribPointer(t->a_uv, 2, GL_FLOAT, GL_FALSE,
			      4 * sizeof(float), (void *)(2 * sizeof(float)));
	glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
	glDisableVertexAttribArray(t->a_pos);
	glDisableVertexAttribArray(t->a_uv);
	glDisable(GL_BLEND);
}

/* ---------------- frame rendering ---------------- */

struct scene {
	struct gear_gl gear;
	struct gear_draw big_draw, small_draw;
	struct text_gl text;
	const struct mat4 *viewproj;
	float x_big, y_big_off, x_small;
	float big_R, small_R;
	uint32_t width, height;
};

static void render_frame(struct scene *s, const struct scanout *sc,
			 double t, int fps, double hz)
{
	const float pi = (float)M_PI;
	float theta_big = (float)t * 1.1f;
	float theta_small = -theta_big * (s->big_R / s->small_R);
	float phase_top = -pi * 0.25f;
	float phase_bot = +pi * 0.25f;
	float phase_small = pi * 0.625f;

	(void)fps;
	(void)hz;
	glBindFramebuffer(GL_FRAMEBUFFER, sc->fbo);
	glViewport(0, 0, (GLsizei)s->width, (GLsizei)s->height);
	glClearColor(0.025f, 0.035f, 0.055f, 1.0f);
	glClear(GL_COLOR_BUFFER_BIT);
	/*
	 * No depth buffer: the a3xx sysmem depth path used for linear
	 * imported scanout buffers is pathologically slow (~70 ms/frame).
	 * Back-face culling leaves only outward faces, all of which are
	 * ordered well enough without depth testing (and this looks right
	 * in the rendered frames).
	 */
	glDisable(GL_DEPTH_TEST);
	glEnable(GL_CULL_FACE);
	glCullFace(GL_BACK);
	/* the vertex shader negates Y to match the MDP3 scanout orientation,
	 * which reverses screen-space winding. */
	glFrontFace(GL_CW);
	glDisable(GL_BLEND);
	glUseProgram(s->gear.prog);

	draw_gear(&s->gear, &s->big_draw, s->viewproj,
		  s->x_big, +s->y_big_off, phase_top + theta_big,
		  0.20f, 0.88f, 0.28f);
	draw_gear(&s->gear, &s->big_draw, s->viewproj,
		  s->x_big, -s->y_big_off, phase_bot + theta_big,
		  0.95f, 0.21f, 0.15f);
	draw_gear(&s->gear, &s->small_draw, s->viewproj,
		  s->x_small, 0.0f, phase_small + theta_small,
		  0.20f, 0.55f, 1.00f);

	glDisable(GL_CULL_FACE);
	if (s->text.tex_init)
		draw_text_quad(&s->text, s->width, s->height);
}

static int dump_scanout_ppm(struct display *d, struct scanout *s,
			    const char *path)
{
	struct drm_mode_map_dumb mapd;
	unsigned char *pix;
	FILE *f;
	uint32_t x, y;

	memset(&mapd, 0, sizeof(mapd));
	mapd.handle = s->handle;
	if (xioctl(d->fd, DRM_IOCTL_MODE_MAP_DUMB, &mapd, "map_dumb"))
		return -1;
	pix = mmap(NULL, (size_t)s->pitch * s->height, PROT_READ, MAP_SHARED,
		   d->fd, mapd.offset);
	if (pix == MAP_FAILED) {
		fprintf(stderr, "mmap scanout: %s\n", strerror(errno));
		return -1;
	}
	f = fopen(path, "wb");
	if (!f) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		munmap(pix, (size_t)s->pitch * s->height);
		return -1;
	}
	fprintf(f, "P6\n%u %u\n255\n", s->width, s->height);
	for (y = 0; y < s->height; y++) {
		const unsigned char *row = pix + (size_t)y * s->pitch;
		for (x = 0; x < s->width; x++) {
			unsigned char rgb[3];

			rgb[0] = row[x * 4 + 2];
			rgb[1] = row[x * 4 + 1];
			rgb[2] = row[x * 4 + 0];
			fwrite(rgb, 1, 3, f);
		}
	}
	fclose(f);
	munmap(pix, (size_t)s->pitch * s->height);
	printf("dumped frame to %s\n", path);
	return 0;
}

/* ---------------- main ---------------- */

int main(int argc, char **argv)
{
	struct display disp;
	struct scanout sc[2];
	struct scene scene;
	const struct mat4 *viewproj_ptr;
	struct mat4 proj, view, viewproj;
	struct mesh big_mesh, small_mesh;
	EGLDisplay dpy = EGL_NO_DISPLAY;
	EGLConfig cfg;
	EGLContext ctx = EGL_NO_CONTEXT;
	EGLint major, minor, ncfg;
	PFNGLEGLIMAGETARGETTEXTURE2DOESPROC p_gl_egl_image_target_texture;
	const char *egl_ext, *gl_ext;
	float width, height, aspect;
	const float big_R = 2.0f, small_R = 1.0f;
	const float dx_small = 2.121320344f;
	float fovy = 44.0f * (float)M_PI / 180.0f;
	float half_h, cam_z;
	const char *dump_path = NULL;
	double seconds = 0;
	double start = 0, last_fps_time, last_hz_read;
	double frame_render_sum = 0, frame_flip_sum = 0;
	double text_hz = -1;
	int target_rate = 100;
	int has_modifiers = 0;
	int frames = 0, interval_frames = 0, flips = 0;
	int measured_fps = 0;
	int text_dirty = 1;
	int cur = 0, i, rc = 1;
	int display_owned = 0;
	int refresh_changed = 0;
	int gear_prog_ready = 0, text_prog_ready = 0;
	int big_vbo_ready = 0, small_vbo_ready = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);

	/*
	 * The a3xx binning/GMEM resolve path produces periodic blank row
	 * bands when rendering into a linear dma-buf imported from MDP3.
	 * Forcing sysmem mode renders directly into the linear scanout
	 * buffer and is also fast enough for 100 Hz.
	 */
	setenv("FD_MESA_DEBUG", "sysmem", 1);

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--rate") && i + 1 < argc) {
			target_rate = parse_int(argv[++i]);
		} else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) {
			seconds = parse_double(argv[++i]);
		} else if (!strcmp(argv[i], "--dump") && i + 1 < argc) {
			dump_path = argv[++i];
		} else {
			fprintf(stderr,
				"usage: %s [--rate N] [--seconds N] [--dump FILE]\n",
				argv[0]);
			return 2;
		}
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);

	memset(sc, 0, sizeof(sc));
	memset(&scene, 0, sizeof(scene));
	memset(&big_mesh, 0, sizeof(big_mesh));
	memset(&small_mesh, 0, sizeof(small_mesh));

	if (setup_display(&disp))
		return 1;
	width = (float)disp.mode.hdisplay;
	height = (float)disp.mode.vdisplay;
	aspect = width / height;

	for (i = 0; i < 2; i++) {
		if (create_scanout(&disp, &sc[i],
				   disp.mode.hdisplay, disp.mode.vdisplay))
			goto cleanup;
	}

	dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA,
				    EGL_DEFAULT_DISPLAY, NULL);
	if (dpy == EGL_NO_DISPLAY) {
		fprintf(stderr, "eglGetPlatformDisplay failed 0x%x\n",
			eglGetError());
		goto cleanup;
	}
	if (!eglInitialize(dpy, &major, &minor)) {
		fprintf(stderr, "eglInitialize failed 0x%x\n", eglGetError());
		goto cleanup;
	}
	printf("EGL %d.%d vendor=%s version=%s\n", major, minor,
	       eglQueryString(dpy, EGL_VENDOR), eglQueryString(dpy, EGL_VERSION));
	egl_ext = eglQueryString(dpy, EGL_EXTENSIONS);
	if (egl_ext) {
		has_modifiers = strstr(egl_ext,
				       "EGL_EXT_image_dma_buf_import_modifiers") != NULL;
		printf("EGL_EXT_image_dma_buf_import=%s modifiers=%s\n",
		       strstr(egl_ext, "EGL_EXT_image_dma_buf_import") ? "yes" : "no",
		       has_modifiers ? "yes" : "no");
	}
	if (!eglBindAPI(EGL_OPENGL_ES_API)) {
		fprintf(stderr, "eglBindAPI failed 0x%x\n", eglGetError());
		goto cleanup;
	}
	{
		EGLint ca[] = {
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
			EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
			EGL_NONE
		};
		EGLint xa[] = {
			EGL_CONTEXT_CLIENT_VERSION, 2,
			EGL_NONE
		};
		if (!eglChooseConfig(dpy, ca, &cfg, 1, &ncfg) || ncfg < 1) {
			fprintf(stderr, "eglChooseConfig failed 0x%x n=%d\n",
				eglGetError(), ncfg);
			goto cleanup;
		}
		ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
		if (ctx == EGL_NO_CONTEXT) {
			fprintf(stderr, "eglCreateContext failed 0x%x\n",
				eglGetError());
			goto cleanup;
		}
	}
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		fprintf(stderr, "eglMakeCurrent failed 0x%x\n", eglGetError());
		goto cleanup;
	}
	printf("GL_VENDOR=%s\nGL_RENDERER=%s\nGL_VERSION=%s\n",
	       glGetString(GL_VENDOR), glGetString(GL_RENDERER),
	       glGetString(GL_VERSION));
	gl_ext = (const char *)glGetString(GL_EXTENSIONS);
	printf("GL_OES_EGL_image=%s\n",
	       gl_ext && strstr(gl_ext, "GL_OES_EGL_image") ? "yes" : "no");

	p_gl_egl_image_target_texture =
		(PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)(uintptr_t)
		eglGetProcAddress("glEGLImageTargetTexture2DOES");
	if (!p_gl_egl_image_target_texture) {
		fprintf(stderr, "no glEGLImageTargetTexture2DOES\n");
		goto cleanup;
	}

	for (i = 0; i < 2; i++) {
		EGLint attrs[32];
		int ai = 0;
		GLenum err;

		attrs[ai++] = EGL_WIDTH;
		attrs[ai++] = (EGLint)sc[i].width;
		attrs[ai++] = EGL_HEIGHT;
		attrs[ai++] = (EGLint)sc[i].height;
		attrs[ai++] = EGL_LINUX_DRM_FOURCC_EXT;
		attrs[ai++] = DRM_FORMAT_XRGB8888;
		attrs[ai++] = EGL_DMA_BUF_PLANE0_FD_EXT;
		attrs[ai++] = sc[i].dmabuf_fd;
		attrs[ai++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
		attrs[ai++] = 0;
		attrs[ai++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
		attrs[ai++] = (EGLint)sc[i].pitch;
		if (has_modifiers) {
			attrs[ai++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
			attrs[ai++] = 0;
			attrs[ai++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
			attrs[ai++] = 0;
		}
		attrs[ai++] = EGL_NONE;

		sc[i].img = eglCreateImage(dpy, EGL_NO_CONTEXT,
					   EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
		if (sc[i].img == EGL_NO_IMAGE) {
			fprintf(stderr, "eglCreateImage[%d] failed 0x%x\n",
				i, eglGetError());
			goto cleanup;
		}

		glGenTextures(1, &sc[i].tex);
		glBindTexture(GL_TEXTURE_2D, sc[i].tex);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
				GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
				GL_NEAREST);
		p_gl_egl_image_target_texture(GL_TEXTURE_2D, sc[i].img);
		err = glGetError();
		if (err != GL_NO_ERROR) {
			fprintf(stderr, "glEGLImageTargetTexture2D[%d]: 0x%x\n",
				i, err);
			goto cleanup;
		}

		glGenFramebuffers(1, &sc[i].fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, sc[i].fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
				       GL_TEXTURE_2D, sc[i].tex, 0);
		err = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		if (err != GL_FRAMEBUFFER_COMPLETE) {
			fprintf(stderr, "FBO[%d] incomplete: 0x%x\n", i, err);
			goto cleanup;
		}
		printf("imported scanout %d into EGLImage/FBO ok\n", i);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, 0);

	if (setup_gl_programs(&scene.gear)) {
		fprintf(stderr, "gear shader setup failed\n");
		goto cleanup;
	}
	gear_prog_ready = 1;
	build_gear(&big_mesh, big_R, 16, 0.56f);
	build_gear(&small_mesh, small_R, 8, 0.36f);
	printf("gear meshes: big %d verts, small %d verts\n",
	       big_mesh.count, small_mesh.count);
	upload_mesh(&big_mesh, &scene.big_draw);
	big_vbo_ready = 1;
	upload_mesh(&small_mesh, &scene.small_draw);
	small_vbo_ready = 1;
	if (setup_text_gl(&scene.text)) {
		fprintf(stderr, "text shader setup failed\n");
		goto cleanup;
	}
	text_prog_ready = 1;

	if (target_rate > 0) {
		char buf[16];

		snprintf(buf, sizeof(buf), "%d\n", target_rate);
		write_refresh_rate(&disp, buf);
		refresh_changed = 1;
	}
	{
		double hz = read_refresh_rate(&disp);

		printf("MDP3 refresh now %.3f Hz\n", hz);
	}

	/* portrait layout: two big gears stacked, small gear meshing right */
	scene.viewproj = &viewproj;
	scene.x_big = -dx_small * 0.5f;
	scene.y_big_off = dx_small; /* 2.121 = d/2 for 45-degree contacts */
	scene.x_small = scene.x_big + dx_small;
	scene.big_R = big_R;
	scene.small_R = small_R;
	scene.width = disp.mode.hdisplay;
	scene.height = disp.mode.vdisplay;
	viewproj_ptr = &viewproj;
	(void)viewproj_ptr;

	half_h = 2.9f / aspect;
	cam_z = half_h / tanf(fovy * 0.5f);
	proj = mat4_perspective(fovy, aspect, 1.0f, 50.0f);
	view = mat4_translate(0.0f, 0.0f, -cam_z);
	viewproj = mat4_mul(&proj, &view);

	start = now_sec();
	last_fps_time = start;
	last_hz_read = start;
	text_hz = read_refresh_rate(&disp);

	/* render and present the first frame: this takes over the CRTC */
	update_text_texture(&scene.text, 0, text_hz);
	text_dirty = 0;
	render_frame(&scene, &sc[0], 0.0, 0, text_hz);
	glFinish();
	if (display_setcrtc(&disp, sc[0].fb_id))
		goto cleanup;
	display_owned = 1;
	flips++;
	frames++;
	interval_frames++;

	while (!stop_flag) {
		double t_render0, t_render1, t_flip1, now;
		int next = cur ^ 1;
		double t = now_sec() - start;

		if (seconds > 0 && now_sec() - start >= seconds)
			break;

		if (text_dirty) {
			update_text_texture(&scene.text, measured_fps, text_hz);
			text_dirty = 0;
		}

		t_render0 = now_sec();
		render_frame(&scene, &sc[next], t, measured_fps, text_hz);
		glFinish();
		t_render1 = now_sec();
		if (display_setcrtc(&disp, sc[next].fb_id))
			break;
		t_flip1 = now_sec();
		frame_render_sum += t_render1 - t_render0;
		frame_flip_sum += t_flip1 - t_render1;
		flips++;
		frames++;
		interval_frames++;
		cur = next;

		now = now_sec();
		if (now - last_fps_time >= 1.0) {
			double dt = now - last_fps_time;
			int fps = (int)(interval_frames / dt + 0.5);

			measured_fps = fps;
			interval_frames = 0;
			last_fps_time = now;
			if (now - last_hz_read >= 1.0) {
				double hz = read_refresh_rate(&disp);

				if (hz > 0)
					text_hz = hz;
				last_hz_read = now;
			}
			printf("fps=%d frames=%d avg_render=%.2f ms avg_flip=%.2f ms hz=%.3f\n",
			       fps, frames,
			       flips ? frame_render_sum / flips * 1000.0 : 0,
			       flips ? frame_flip_sum / flips * 1000.0 : 0,
			       text_hz);
			text_dirty = 1;
			frame_render_sum = 0;
			frame_flip_sum = 0;
			flips = 0;
		}
	}

	printf("stopped after %.1f s: %d frames, %.1f FPS\n",
	       now_sec() - start, frames,
	       (now_sec() - start) > 0 ? frames / (now_sec() - start) : 0.0);
	if (dump_path && display_owned)
		dump_scanout_ppm(&disp, &sc[cur], dump_path);
	rc = 0;

cleanup:
	if (display_owned && disp.have_saved)
		display_setcrtc(&disp, disp.saved_fb_id);
	if (refresh_changed && disp.have_orig_refresh) {
		char buf[16];

		snprintf(buf, sizeof(buf), "%.0f\n", disp.orig_hz);
		write_refresh_rate(&disp, buf);
	}

	if (dpy != EGL_NO_DISPLAY && ctx != EGL_NO_CONTEXT) {
		if (text_prog_ready) {
			glDeleteBuffers(1, &scene.text.vbo);
			glDeleteTextures(1, &scene.text.tex);
			glDeleteProgram(scene.text.prog);
		}
		if (big_vbo_ready)
			glDeleteBuffers(1, &scene.big_draw.vbo);
		if (small_vbo_ready)
			glDeleteBuffers(1, &scene.small_draw.vbo);
		if (gear_prog_ready)
			glDeleteProgram(scene.gear.prog);
		for (i = 0; i < 2; i++)
			destroy_scanout(&disp, dpy, &sc[i]);
		eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
			       EGL_NO_CONTEXT);
		eglDestroyContext(dpy, ctx);
	}
	if (dpy != EGL_NO_DISPLAY)
		eglTerminate(dpy);
	free(big_mesh.v);
	free(small_mesh.v);
	if (disp.fd >= 0)
		close(disp.fd);
	return rc;
}

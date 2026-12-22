#define _GNU_SOURCE
#include <drm/drm.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_mode.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <math.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "vk_dyn.h"
#include "anyisp_profile.h"
#include "fast_awb.h"

#ifndef V4L2_PIX_FMT_SRGGB10P
#define V4L2_PIX_FMT_SRGGB10P v4l2_fourcc('p', 'R', 'A', 'A')
#endif
#ifndef MEDIA_BUS_FMT_SRGGB10_1X10
#define MEDIA_BUS_FMT_SRGGB10_1X10 0x300f
#endif

static volatile sig_atomic_t g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

static double now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec * 1e-6;
}

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do { r = ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
    return r;
}

/* ---------------- QCOM CAMSS ---------------- */
#define CAM_MAX_BUFS 4
typedef struct {
    int      vfd, w, h, nbufs;
    uint32_t bpl, size;
    size_t   buf_len[CAM_MAX_BUFS];
    void    *buf_ptr[CAM_MAX_BUFS];
} cam_ctx_t;

static int subdev_set_fmt(const char *path, uint32_t pad, int w, int h, uint32_t code) {
    int fd = open(path, O_RDWR);
    if (fd < 0) { perror(path); return -1; }
    struct v4l2_subdev_format fmt = { .which = V4L2_SUBDEV_FORMAT_ACTIVE, .pad = pad };
    fmt.format.width = (uint32_t)w; fmt.format.height = (uint32_t)h;
    fmt.format.code = code; fmt.format.field = V4L2_FIELD_NONE;
    int ret = xioctl(fd, VIDIOC_SUBDEV_S_FMT, &fmt);
    close(fd);
    return ret;
}

static int media_enable_link(int mfd, uint32_t se, uint32_t sp, uint32_t de, uint32_t dp) {
    struct media_link_desc ld = {0};
    ld.source.entity = se; ld.source.index = (uint16_t)sp; ld.source.flags = MEDIA_PAD_FL_SOURCE;
    ld.sink.entity = de;   ld.sink.index = (uint16_t)dp;   ld.sink.flags = MEDIA_PAD_FL_SINK;
    ld.flags = MEDIA_LNK_FL_ENABLED;
    return xioctl(mfd, MEDIA_IOC_SETUP_LINK, &ld);
}

static int cam_open(cam_ctx_t *cam, int w, int h) {
    memset(cam, 0, sizeof(*cam)); cam->vfd = -1;
    int mfd = open("/dev/media0", O_RDWR);
    if (mfd < 0) return -1;
    if (media_enable_link(mfd, 1, 1, 7, 0) < 0 ||
        media_enable_link(mfd, 7, 1, 25, 0) < 0 ||
        media_enable_link(mfd, 25, 1, 34, 0) < 0) { close(mfd); return -1; }
    close(mfd);
    const uint32_t code = MEDIA_BUS_FMT_SRGGB10_1X10;
    if (subdev_set_fmt("/dev/v4l-subdev12", 0, w, h, code) < 0 ||
        subdev_set_fmt("/dev/v4l-subdev0", 0, w, h, code) < 0 ||
        subdev_set_fmt("/dev/v4l-subdev0", 1, w, h, code) < 0 ||
        subdev_set_fmt("/dev/v4l-subdev2", 0, w, h, code) < 0 ||
        subdev_set_fmt("/dev/v4l-subdev2", 1, w, h, code) < 0 ||
        subdev_set_fmt("/dev/v4l-subdev5", 0, w, h, code) < 0 ||
        subdev_set_fmt("/dev/v4l-subdev5", 1, w, h, code) < 0 ||
        subdev_set_fmt("/dev/v4l-subdev8", 0, w, h, code) < 0 ||
        subdev_set_fmt("/dev/v4l-subdev8", 1, w, h, code) < 0) return -1;

    cam->vfd = open("/dev/video0", O_RDWR);
    if (cam->vfd < 0) return -1;
    struct v4l2_format fmt = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE };
    fmt.fmt.pix_mp.width = (uint32_t)w; fmt.fmt.pix_mp.height = (uint32_t)h;
    fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_SRGGB10P;
    fmt.fmt.pix_mp.field = V4L2_FIELD_NONE; fmt.fmt.pix_mp.num_planes = 1;
    if (xioctl(cam->vfd, VIDIOC_S_FMT, &fmt) < 0) return -1;
    cam->w = (int)fmt.fmt.pix_mp.width; cam->h = (int)fmt.fmt.pix_mp.height;
    cam->bpl = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
    cam->size = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
    fprintf(stderr, "[cam] video0: %dx%d pRAA bpl=%u size=%u\n", cam->w, cam->h, cam->bpl, cam->size);

    struct v4l2_requestbuffers req = { .count = CAM_MAX_BUFS, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP };
    if (xioctl(cam->vfd, VIDIOC_REQBUFS, &req) < 0) return -1;
    cam->nbufs = (int)req.count;
    for (int i = 0; i < cam->nbufs; i++) {
        struct v4l2_plane pl = {0};
        struct v4l2_buffer buf = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP, .index = (uint32_t)i, .length = 1, .m.planes = &pl };
        if (xioctl(cam->vfd, VIDIOC_QUERYBUF, &buf) < 0) return -1;
        cam->buf_len[i] = pl.length;
        cam->buf_ptr[i] = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, cam->vfd, pl.m.mem_offset);
        if (cam->buf_ptr[i] == MAP_FAILED) return -1;
        if (xioctl(cam->vfd, VIDIOC_QBUF, &buf) < 0) return -1;
    }
    enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    return xioctl(cam->vfd, VIDIOC_STREAMON, &t);
}

static int cam_dqbuf(cam_ctx_t *cam, int *idx, const uint8_t **ptr) {
    struct v4l2_plane pl = {0};
    struct v4l2_buffer buf = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP, .length = 1, .m.planes = &pl };
    if (xioctl(cam->vfd, VIDIOC_DQBUF, &buf) < 0) return -1;
    *idx = (int)buf.index;
    *ptr = (const uint8_t *)cam->buf_ptr[buf.index];
    return 0;
}

static int cam_qbuf(cam_ctx_t *cam, int idx) {
    struct v4l2_plane pl = {0};
    struct v4l2_buffer buf = { .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, .memory = V4L2_MEMORY_MMAP, .index = (uint32_t)idx, .length = 1, .m.planes = &pl };
    return xioctl(cam->vfd, VIDIOC_QBUF, &buf);
}

static void cam_close(cam_ctx_t *cam) {
    if (cam->vfd >= 0) {
        enum v4l2_buf_type t = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        (void)xioctl(cam->vfd, VIDIOC_STREAMOFF, &t);
        for (int i = 0; i < cam->nbufs; i++)
            if (cam->buf_ptr[i] && cam->buf_ptr[i] != MAP_FAILED) munmap(cam->buf_ptr[i], cam->buf_len[i]);
        close(cam->vfd); cam->vfd = -1;
    }
}

static anyisp_awb_result_t fast_awb_raw10p(anyisp_fast_awb_t *ctx, const uint8_t *rawp, uint32_t bpl, int w, int h, float bl, float wl) {
    double sr = 0, sg = 0, sb = 0; int cnt = 0;
    int sy = (h / 36) & ~1; if (sy < 2) sy = 2;
    int sx = (w / 48) & ~3; if (sx < 4) sx = 4;
    for (int y = 8; y + 1 < h - 8; y += sy) {
        const uint8_t *r0 = rawp + (size_t)y * bpl;
        const uint8_t *r1 = r0 + bpl;
        for (int x = 8; x + 3 < w - 8; x += sx) {
            size_t o = (size_t)(x >> 2) * 5u;
            uint8_t l0 = r0[o + 4], l1 = r1[o + 4];
            float rv  = (float)(((uint16_t)r0[o] << 2) | (l0 & 3u));
            float grv = (float)(((uint16_t)r0[o + 1] << 2) | ((l0 >> 2) & 3u));
            float gbv = (float)(((uint16_t)r1[o] << 2) | (l1 & 3u));
            float bv  = (float)(((uint16_t)r1[o + 1] << 2) | ((l1 >> 2) & 3u));
            if (rv >= wl * 0.96f || grv >= wl * 0.96f || gbv >= wl * 0.96f || bv >= wl * 0.96f) continue;
            float rn = rv - bl, gn = 0.5f * (grv + gbv) - bl, bn = bv - bl;
            if (rn > 4 && gn > 4 && bn > 4) { sr += rn; sg += gn; sb += bn; cnt++; }
        }
    }
    float gr = 1.6f, gb = 1.6f;
    if (cnt >= 16) {
        gr = (float)(sg / sr); gb = (float)(sg / sb);
        if (gr < 0.8f) gr = 0.8f; if (gr > 3.5f) gr = 3.5f;
        if (gb < 0.8f) gb = 0.8f; if (gb > 3.5f) gb = 3.5f;
    }
    if (!ctx->initialized) { ctx->smooth_g_r = gr; ctx->smooth_g_b = gb; ctx->initialized = true; }
    else { ctx->smooth_g_r = 0.75f * ctx->smooth_g_r + 0.25f * gr; ctx->smooth_g_b = 0.75f * ctx->smooth_g_b + 0.25f * gb; }
    anyisp_awb_result_t res = { ctx->smooth_g_r, 1.0f, ctx->smooth_g_b, 5000.0, 0.0 };
    anyisp_estimate_cct_duv(ctx->smooth_g_r, ctx->smooth_g_b, &res.cct_k, &res.duv);
    return res;
}

/* ---------------- DRM/KMS + Seamless VFP PLL ---------------- */
#define KMS_BUFS 2
typedef struct { uint32_t handle, fb_id, pitch; uint64_t size; int dmabuf_fd; void *map; } kms_buf_t;
typedef struct {
    int fd; uint32_t conn_id, crtc_id;
    struct drm_mode_modeinfo base_mode, cur_mode;
    struct drm_mode_crtc saved_crtc; bool have_saved;
    uint32_t w, h, vtotal_min, vtotal_max, vsync_len, vbp_len;
    double line_ms; kms_buf_t buf[KMS_BUFS]; int back;
} kms_ctx_t;

static int kms_open(kms_ctx_t *k, const char *path) {
    memset(k, 0, sizeof(*k));
    k->fd = open(path, O_RDWR | O_CLOEXEC);
    if (k->fd < 0) return -1;
    struct drm_mode_card_res res = {0};
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) return -1;
    uint32_t conns[16] = {0}, crtcs[16] = {0}, encs[16] = {0}, fbs[16] = {0};
    res.connector_id_ptr = (uintptr_t)conns; res.crtc_id_ptr = (uintptr_t)crtcs;
    res.encoder_id_ptr = (uintptr_t)encs; res.fb_id_ptr = (uintptr_t)fbs;
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) return -1;
    k->conn_id = conns[0]; k->crtc_id = crtcs[0];
    struct drm_mode_get_connector conn = { .connector_id = k->conn_id };
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) return -1;
    struct drm_mode_modeinfo modes[32] = {0}; uint32_t props[32] = {0}, ce[8] = {0}; uint64_t pv[32] = {0};
    conn.modes_ptr = (uintptr_t)modes; conn.props_ptr = (uintptr_t)props;
    conn.prop_values_ptr = (uintptr_t)pv; conn.encoders_ptr = (uintptr_t)ce;
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) return -1;
    k->vtotal_min = 0xffffffffu; k->vtotal_max = 0; k->base_mode = modes[0];
    for (uint32_t i = 0; i < conn.count_modes; i++) {
        if (modes[i].vtotal < k->vtotal_min) k->vtotal_min = modes[i].vtotal;
        if (modes[i].vtotal > k->vtotal_max) k->vtotal_max = modes[i].vtotal;
        if (modes[i].vrefresh == 60) k->base_mode = modes[i];
    }
    k->cur_mode = k->base_mode;
    k->w = k->base_mode.hdisplay; k->h = k->base_mode.vdisplay;
    k->vsync_len = k->base_mode.vsync_end - k->base_mode.vsync_start;
    k->vbp_len = k->base_mode.vtotal - k->base_mode.vsync_end;
    k->line_ms = (double)k->base_mode.htotal / (double)k->base_mode.clock;
    k->saved_crtc.crtc_id = k->crtc_id;
    if (xioctl(k->fd, DRM_IOCTL_MODE_GETCRTC, &k->saved_crtc) == 0) k->have_saved = true;
    fprintf(stderr, "[kms] %ux%u clock=%ukHz htotal=%u vtotal=[%u..%u] (line=%.5fms)\n",
            k->w, k->h, k->base_mode.clock, k->base_mode.htotal, k->vtotal_min, k->vtotal_max, k->line_ms);
    for (int i = 0; i < KMS_BUFS; i++) {
        struct drm_mode_create_dumb creq = { .width = k->w, .height = k->h, .bpp = 32 };
        if (xioctl(k->fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) return -1;
        struct drm_mode_fb_cmd2 fb2 = { .width = k->w, .height = k->h, .pixel_format = DRM_FORMAT_XRGB8888 };
        fb2.handles[0] = creq.handle; fb2.pitches[0] = creq.pitch;
        if (xioctl(k->fd, DRM_IOCTL_MODE_ADDFB2, &fb2) < 0) return -1;
        struct drm_mode_map_dumb mreq = { .handle = creq.handle };
        if (xioctl(k->fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) return -1;
        void *p = mmap(NULL, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, k->fd, mreq.offset);
        if (p == MAP_FAILED) return -1;
        struct drm_prime_handle ph = { .handle = creq.handle, .flags = DRM_CLOEXEC | DRM_RDWR };
        int dfd = -1;
        if (xioctl(k->fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &ph) == 0) dfd = ph.fd;
        k->buf[i] = (kms_buf_t){ creq.handle, fb2.fb_id, creq.pitch, creq.size, dfd, p };
    }
    return 0;
}

static void kms_set_vtotal(kms_ctx_t *k, uint32_t vt) {
    if (vt < k->vtotal_min) vt = k->vtotal_min;
    if (vt > k->vtotal_max) vt = k->vtotal_max;
    uint32_t vfp = vt - k->h - k->vsync_len - k->vbp_len;
    k->cur_mode.vsync_start = (uint16_t)(k->h + vfp);
    k->cur_mode.vsync_end = (uint16_t)(k->h + vfp + k->vsync_len);
    k->cur_mode.vtotal = (uint16_t)vt;
    k->cur_mode.vrefresh = (uint32_t)lround(1000.0 / (vt * k->line_ms));
}

static int kms_present(kms_ctx_t *k, int idx) {
    struct drm_mode_crtc crtc = {
        .set_connectors_ptr = (uintptr_t)&k->conn_id, .count_connectors = 1,
        .fb_id = k->buf[idx].fb_id, .crtc_id = k->crtc_id, .mode_valid = 1, .mode = k->cur_mode,
    };
    return xioctl(k->fd, DRM_IOCTL_MODE_SETCRTC, &crtc);
}

static double kms_wait_vblank(kms_ctx_t *k) {
    union drm_wait_vblank vbl = {0};
    vbl.request.type = _DRM_VBLANK_RELATIVE; vbl.request.sequence = 1;
    if (xioctl(k->fd, DRM_IOCTL_WAIT_VBLANK, &vbl) < 0) return now_ms();
    return vbl.reply.tval_sec * 1000.0 + vbl.reply.tval_usec * 1e-3;
}

static void kms_close(kms_ctx_t *k) {
    if (k->fd >= 0) {
        if (k->have_saved) (void)xioctl(k->fd, DRM_IOCTL_MODE_SETCRTC, &k->saved_crtc);
        for (int i = 0; i < KMS_BUFS; i++) {
            if (k->buf[i].fb_id) (void)xioctl(k->fd, DRM_IOCTL_MODE_RMFB, &k->buf[i].fb_id);
            if (k->buf[i].dmabuf_fd >= 0) close(k->buf[i].dmabuf_fd);
            if (k->buf[i].map && k->buf[i].map != MAP_FAILED) munmap(k->buf[i].map, k->buf[i].size);
            if (k->buf[i].handle) { struct drm_mode_destroy_dumb d = { .handle = k->buf[i].handle }; (void)xioctl(k->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d); }
        }
        close(k->fd); k->fd = -1;
    }
}

/* ---------------- Vulkan GMEM Fragment Pipeline ---------------- */
typedef struct {
    int32_t raw_w, raw_h, out_w, out_h, cfa_off_x, cfa_off_y;
    uint32_t flags; float white_level;
    float black_level[4], wb_and_exp[4], ccm_row0[4], ccm_row1[4], ccm_row2[4], out_meta[4];
} isp_pc_t;

typedef struct {
    VkInstance inst; VkPhysicalDevice phys; VkDevice dev; VkQueue q;
    VkCommandPool pool; VkCommandBuffer cmd; VkFence fence;
    VkRenderPass rp; VkDescriptorSetLayout dsl; VkPipelineLayout pl; VkPipeline pipe;
    VkDescriptorPool dp; VkDescriptorSet ds;
    VkBuffer raw_buf, lut_buf; VkDeviceMemory raw_mem, lut_mem; void *raw_ptr; size_t raw_size;
    VkImage lut_img; VkDeviceMemory lut_img_mem; VkImageView lut_view; VkSampler lut_sampler;
    VkImage out_img[KMS_BUFS]; VkDeviceMemory out_mem[KMS_BUFS]; VkImageView out_iv[KMS_BUFS]; VkFramebuffer fb[KMS_BUFS];
    bool zero_copy;
    void *out_ptr; size_t out_pitch; uint32_t W, H;
} vk_ctx_t;

#define VKC(x) do { VkResult _r = (x); if (_r != VK_SUCCESS) { fprintf(stderr, "[vk] %s -> %d\n", #x, (int)_r); return -1; } } while (0)

static int find_mt(VkPhysicalDevice pd, uint32_t bits, VkMemoryPropertyFlags props) {
    VkPhysicalDeviceMemoryProperties mp; vkGetPhysicalDeviceMemoryProperties(pd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && ((mp.memoryTypes[i].propertyFlags & props) == props)) return (int)i;
    return -1;
}

static VkShaderModule load_spv(VkDevice dev, const char *path) {
    FILE *f = fopen(path, "rb"); if (!f) { perror(path); return VK_NULL_HANDLE; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); rewind(f);
    uint32_t *b = malloc((size_t)sz); if (fread(b, 1, (size_t)sz, f) != (size_t)sz) { fclose(f); free(b); return VK_NULL_HANDLE; }
    fclose(f);
    VkShaderModuleCreateInfo ci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = (size_t)sz, .pCode = b };
    VkShaderModule m = VK_NULL_HANDLE;
    (void)vkCreateShaderModule(dev, &ci, NULL, &m);
    free(b); return m;
}

static int try_import_img_dmabuf(vk_ctx_t *v, const kms_buf_t *kb, int i) {
    if (kb->dmabuf_fd < 0) return -1;
    VkExternalMemoryImageCreateInfo ei = {
        .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO,
        .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
    };
    VkImageCreateInfo imci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ei,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
        .extent = { v->W, v->H, 1 }, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
    };
    if (vkCreateImage(v->dev, &imci, NULL, &v->out_img[i]) != VK_SUCCESS) {
        fprintf(stderr, "[vk] dmabuf[%d] CreateImage failed\n", i); return -1;
    }
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(v->dev, v->out_img[i], &mr);
    uint32_t bits = mr.memoryTypeBits;
    PFN_vkGetMemoryFdPropertiesKHR pfn =
        (PFN_vkGetMemoryFdPropertiesKHR)vkGetDeviceProcAddr(v->dev, "vkGetMemoryFdPropertiesKHR");
    if (pfn) {
        VkMemoryFdPropertiesKHR fp = { .sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
        if (pfn(v->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, kb->dmabuf_fd, &fp) == VK_SUCCESS)
            bits &= fp.memoryTypeBits;
    }
    int mt = find_mt(v->phys, bits, 0);
    if (mt < 0) {
        fprintf(stderr, "[vk] dmabuf[%d] no compatible mt (bits=0x%x)\n", i, bits);
        return -1;
    }
    int dfd = dup(kb->dmabuf_fd);
    if (dfd < 0) return -1;
    VkMemoryDedicatedAllocateInfo ded = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
        .image = v->out_img[i],
    };
    VkImportMemoryFdInfoKHR imp = {
        .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, .pNext = &ded,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, .fd = dfd,
    };
    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp,
        .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt,
    };
    VkResult ar = vkAllocateMemory(v->dev, &mai, NULL, &v->out_mem[i]);
    if (ar != VK_SUCCESS) {
        fprintf(stderr, "[vk] dmabuf[%d] AllocateMemory -> %d (fd=%d mr=%lu kb=%lu)\n",
                i, (int)ar, kb->dmabuf_fd, (unsigned long)mr.size, (unsigned long)kb->size);
        close(dfd);
        return -1;
    }
    if (vkBindImageMemory(v->dev, v->out_img[i], v->out_mem[i], 0) != VK_SUCCESS) {
        fprintf(stderr, "[vk] dmabuf[%d] BindImageMemory failed\n", i); return -1;
    }
    VkImageSubresource sub = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
    VkSubresourceLayout lay = {0};
    vkGetImageSubresourceLayout(v->dev, v->out_img[i], &sub, &lay);
    if (i == 0)
        fprintf(stderr, "[vk] dmabuf[0] rowPitch=%lu kmsPitch=%u size=%lu\n",
                (unsigned long)lay.rowPitch, kb->pitch, (unsigned long)mr.size);
    VkImageViewCreateInfo ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = v->out_img[i],
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    if (vkCreateImageView(v->dev, &ivci, NULL, &v->out_iv[i]) != VK_SUCCESS) return -1;
    VkFramebufferCreateInfo fbci = {
        .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = v->rp,
        .attachmentCount = 1, .pAttachments = &v->out_iv[i],
        .width = v->W, .height = v->H, .layers = 1,
    };
    if (vkCreateFramebuffer(v->dev, &fbci, NULL, &v->fb[i]) != VK_SUCCESS) return -1;
    return 0;
}

static bool has_ext(VkPhysicalDevice pd, const char *name) {
    uint32_t n = 0; vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
    VkExtensionProperties *e = calloc(n, sizeof(*e));
    vkEnumerateDeviceExtensionProperties(pd, NULL, &n, e);
    bool ok = false;
    for (uint32_t i = 0; i < n; i++) if (strcmp(e[i].extensionName, name) == 0) { ok = true; break; }
    free(e); return ok;
}

static int vk_open(vk_ctx_t *v, const char *vs_p, const char *fs_p, uint32_t cam_bpl, uint32_t cam_h,
                   const uint8_t *lut, size_t lut_bytes, const kms_ctx_t *k) {
    memset(v, 0, sizeof(*v)); v->W = k->w; v->H = k->h;
    v->raw_size = (((size_t)cam_bpl * (size_t)cam_h) + 3u) & ~3u;
    if (vk_dyn_load_global() < 0) return -1;
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VKC(vkCreateInstance(&ici, NULL, &v->inst));
    vk_dyn_load_instance(v->inst);
    uint32_t np = 1; VKC(vkEnumeratePhysicalDevices(v->inst, &np, &v->phys));
    VkPhysicalDeviceProperties props; vkGetPhysicalDeviceProperties(v->phys, &props);
    fprintf(stderr, "[vk] GPU: %s (GMEM FS)\n", props.deviceName);
    const char *exts[3]; uint32_t nexts = 0;
    bool can_dmabuf = has_ext(v->phys, VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) &&
                      has_ext(v->phys, VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
    if (can_dmabuf) {
        exts[nexts++] = VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME;
        exts[nexts++] = VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME;
        exts[nexts++] = VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME;
    }
    float qp = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &qp };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci,
        .enabledExtensionCount = nexts, .ppEnabledExtensionNames = exts,
    };
    VKC(vkCreateDevice(v->phys, &dci, NULL, &v->dev));
    vk_dyn_load_device(v->dev);
    vkGetDeviceQueue(v->dev, 0, 0, &v->q);

    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT };
    VKC(vkCreateCommandPool(v->dev, &cpci, NULL, &v->pool));
    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = v->pool, .commandBufferCount = 1 };
    VKC(vkAllocateCommandBuffers(v->dev, &cbai, &v->cmd));
    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VKC(vkCreateFence(v->dev, &fci, NULL, &v->fence));

    /* Raw SSBO (packed MIPI RAW10) */
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = v->raw_size, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT };
    VKC(vkCreateBuffer(v->dev, &bci, NULL, &v->raw_buf));
    VkMemoryRequirements mr; vkGetBufferMemoryRequirements(v->dev, v->raw_buf, &mr);
    int mt = find_mt(v->phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex = (uint32_t)mt };
    VKC(vkAllocateMemory(v->dev, &mai, NULL, &v->raw_mem));
    VKC(vkBindBufferMemory(v->dev, v->raw_buf, v->raw_mem, 0));
    VKC(vkMapMemory(v->dev, v->raw_mem, 0, v->raw_size, 0, &v->raw_ptr));

    bci.size = lut_bytes; bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VKC(vkCreateBuffer(v->dev, &bci, NULL, &v->lut_buf));
    vkGetBufferMemoryRequirements(v->dev, v->lut_buf, &mr);
    mt = find_mt(v->phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    mai.allocationSize = mr.size; mai.memoryTypeIndex = (uint32_t)mt;
    VKC(vkAllocateMemory(v->dev, &mai, NULL, &v->lut_mem));
    VKC(vkBindBufferMemory(v->dev, v->lut_buf, v->lut_mem, 0));
    void *lp = NULL; VKC(vkMapMemory(v->dev, v->lut_mem, 0, lut_bytes, 0, &lp));
    memcpy(lp, lut, lut_bytes); vkUnmapMemory(v->dev, v->lut_mem);

    /* Hardware 3D LUT texture (17x17x17 RGBA8, linear trilinear sampling) */
    VkImageCreateInfo lut_ici = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_3D,
        .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = { 17, 17, 17 },
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
    };
    VKC(vkCreateImage(v->dev, &lut_ici, NULL, &v->lut_img));
    vkGetImageMemoryRequirements(v->dev, v->lut_img, &mr);
    mt = find_mt(v->phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    mai.allocationSize = mr.size; mai.memoryTypeIndex = (uint32_t)mt;
    VKC(vkAllocateMemory(v->dev, &mai, NULL, &v->lut_img_mem));
    VKC(vkBindImageMemory(v->dev, v->lut_img, v->lut_img_mem, 0));
    VkImageViewCreateInfo lut_ivci = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = v->lut_img,
        .viewType = VK_IMAGE_VIEW_TYPE_3D, .format = VK_FORMAT_R8G8B8A8_UNORM,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    VKC(vkCreateImageView(v->dev, &lut_ivci, NULL, &v->lut_view));
    VkSamplerCreateInfo sci = {
        .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
    };
    VKC(vkCreateSampler(v->dev, &sci, NULL, &v->lut_sampler));
    /* Upload 3D LUT via vkCmdCopyBufferToImage (now accelerated by blit_2d!) */
    VkCommandBufferBeginInfo ubi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKC(vkResetCommandBuffer(v->cmd, 0));
    VKC(vkBeginCommandBuffer(v->cmd, &ubi));
    VkBufferImageCopy lcopy = {
        .imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
        .imageExtent = { 17, 17, 17 },
    };
    vkCmdCopyBufferToImage(v->cmd, v->lut_buf, v->lut_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &lcopy);
    VKC(vkEndCommandBuffer(v->cmd));
    VkSubmitInfo usi = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &v->cmd };
    VKC(vkResetFences(v->dev, 1, &v->fence));
    VKC(vkQueueSubmit(v->q, 1, &usi, v->fence));
    VKC(vkWaitForFences(v->dev, 1, &v->fence, VK_TRUE, UINT64_MAX));

    VkAttachmentDescription att = {
        .format = VK_FORMAT_B8G8R8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
        .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    VkAttachmentReference cref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sp = { .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1, .pColorAttachments = &cref };
    VkRenderPassCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sp };
    VKC(vkCreateRenderPass(v->dev, &rpci, NULL, &v->rp));

    v->zero_copy = can_dmabuf;
    for (int i = 0; i < KMS_BUFS; i++) {
        if (!v->zero_copy || try_import_img_dmabuf(v, &k->buf[i], i) < 0) {
            v->zero_copy = false;
            break;
        }
    }
    if (v->zero_copy) {
        fprintf(stderr, "[vk] TRUE ZERO-COPY dmabuf GMEM scanout ENABLED!\n");
    } else {
        fprintf(stderr, "[vk] dmabuf import failed, using copy-back fallback\n");
        VkImageCreateInfo imci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_B8G8R8A8_UNORM, .extent = { v->W, v->H, 1 },
            .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_LINEAR, .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        };
        VKC(vkCreateImage(v->dev, &imci, NULL, &v->out_img[0]));
        vkGetImageMemoryRequirements(v->dev, v->out_img[0], &mr);
        mt = find_mt(v->phys, mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        mai.allocationSize = mr.size; mai.memoryTypeIndex = (uint32_t)mt;
        VKC(vkAllocateMemory(v->dev, &mai, NULL, &v->out_mem[0]));
        VKC(vkBindImageMemory(v->dev, v->out_img[0], v->out_mem[0], 0));
        VkImageSubresource sub = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0 };
        VkSubresourceLayout lay = {0};
        vkGetImageSubresourceLayout(v->dev, v->out_img[0], &sub, &lay);
        v->out_pitch = (size_t)lay.rowPitch;
        VKC(vkMapMemory(v->dev, v->out_mem[0], 0, mr.size, 0, &v->out_ptr));
        VkImageViewCreateInfo ivci = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = v->out_img[0],
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
            .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
        };
        VKC(vkCreateImageView(v->dev, &ivci, NULL, &v->out_iv[0]));
        VkFramebufferCreateInfo fbci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO, .renderPass = v->rp, .attachmentCount = 1, .pAttachments = &v->out_iv[0], .width = v->W, .height = v->H, .layers = 1 };
        VKC(vkCreateFramebuffer(v->dev, &fbci, NULL, &v->fb[0]));
        v->fb[1] = v->fb[0];
    }

    VkDescriptorSetLayoutBinding bs[2] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, NULL },
    };
    VkDescriptorSetLayoutCreateInfo dslci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 2, .pBindings = bs };
    VKC(vkCreateDescriptorSetLayout(v->dev, &dslci, NULL, &v->dsl));
    VkPushConstantRange pcr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(isp_pc_t) };
    VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &v->dsl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr };
    VKC(vkCreatePipelineLayout(v->dev, &plci, NULL, &v->pl));

    VkShaderModule vs = load_spv(v->dev, vs_p), fs = load_spv(v->dev, fs_p);
    if (!vs || !fs) return -1;
    VkPipelineShaderStageCreateInfo stages[2] = {
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main" },
        { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main" },
    };
    VkPipelineVertexInputStateCreateInfo vi = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    VkViewport vp = { 0, 0, (float)v->W, (float)v->H, 0.0f, 1.0f };
    VkRect2D sc = { { 0, 0 }, { v->W, v->H } };
    VkPipelineViewportStateCreateInfo vps = { .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .pViewports = &vp, .scissorCount = 1, .pScissors = &sc };
    VkPipelineRasterizationStateCreateInfo rs = { .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f };
    VkPipelineMultisampleStateCreateInfo ms = { .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT };
    VkPipelineColorBlendAttachmentState cba = { .colorWriteMask = 0xf };
    VkPipelineColorBlendStateCreateInfo cb = { .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &cba };
    VkGraphicsPipelineCreateInfo gpi = {
        .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
        .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
        .pViewportState = &vps, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
        .layout = v->pl, .renderPass = v->rp,
    };
    VkResult pr = vkCreateGraphicsPipelines(v->dev, VK_NULL_HANDLE, 1, &gpi, NULL, &v->pipe);
    vkDestroyShaderModule(v->dev, vs, NULL); vkDestroyShaderModule(v->dev, fs, NULL);
    if (pr != VK_SUCCESS) return -1;

    VkDescriptorPoolSize ps[2] = {
        { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1 },
        { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 },
    };
    VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = ps };
    VKC(vkCreateDescriptorPool(v->dev, &dpci, NULL, &v->dp));
    VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = v->dp, .descriptorSetCount = 1, .pSetLayouts = &v->dsl };
    VKC(vkAllocateDescriptorSets(v->dev, &dsai, &v->ds));
    VkDescriptorBufferInfo b0 = { v->raw_buf, 0, v->raw_size };
    VkDescriptorImageInfo i1 = { v->lut_sampler, v->lut_view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
    VkWriteDescriptorSet ws[2] = {
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v->ds, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &b0 },
        { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = v->ds, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &i1 },
    };
    vkUpdateDescriptorSets(v->dev, 2, ws, 0, NULL);
    return 0;
}

static int vk_render(vk_ctx_t *v, const uint8_t *rawp, uint32_t cam_bpl, uint32_t cam_h,
                     const isp_pc_t *pc, int dst_idx, kms_buf_t *dst,
                     double *dt_in, double *dt_gpu, double *dt_out) {
    double a = now_ms();
    memcpy(v->raw_ptr, rawp, (size_t)cam_bpl * cam_h);
    double b = now_ms();
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    VKC(vkResetCommandBuffer(v->cmd, 0));
    VKC(vkBeginCommandBuffer(v->cmd, &bi));
    VkRenderPassBeginInfo rbi = {
        .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = v->rp,
        .framebuffer = v->fb[dst_idx], .renderArea = { { 0, 0 }, { v->W, v->H } },
    };
    vkCmdBeginRenderPass(v->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(v->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->pipe);
    vkCmdBindDescriptorSets(v->cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, v->pl, 0, 1, &v->ds, 0, NULL);
    vkCmdPushConstants(v->cmd, v->pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(*pc), pc);
    vkCmdDraw(v->cmd, 3, 1, 0, 0);
    vkCmdEndRenderPass(v->cmd);
    VKC(vkEndCommandBuffer(v->cmd));
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &v->cmd };
    VKC(vkResetFences(v->dev, 1, &v->fence));
    VKC(vkQueueSubmit(v->q, 1, &si, v->fence));
    VKC(vkWaitForFences(v->dev, 1, &v->fence, VK_TRUE, UINT64_MAX));
    double c = now_ms();
    if (!v->zero_copy) {
        size_t rb = (size_t)v->W * 4u;
        if (v->out_pitch == dst->pitch && dst->pitch == rb) {
            memcpy(dst->map, v->out_ptr, rb * v->H);
        } else {
            const uint8_t *s = (const uint8_t *)v->out_ptr;
            uint8_t *d = (uint8_t *)dst->map;
            for (uint32_t y = 0; y < v->H; y++) memcpy(d + (size_t)y * dst->pitch, s + (size_t)y * v->out_pitch, rb);
        }
    }
    double d = now_ms();
    *dt_in = b - a; *dt_gpu = c - b; *dt_out = d - c;
    return 0;
}

static int cmp_d(const void *a, const void *b) {
    double da = *(const double *)a, db = *(const double *)b; return (da > db) - (da < db);
}

int main(int argc, char **argv) {
    int raw_w = 1920, raw_h = 1080, max_frames = 30;
    bool use_pll = true; uint32_t rot = 1;
    bool toggle_hz = false;
    int freeze_sec = 0;
    int sweep_sec = 0;
    double fixed_hz = 0.0;
    double target_margin_ms = 2.5;
    float exposure = 1.0f, contrast = 1.0f;
    const char *lut_path = "/tmp/vk/anyisp_natural.lut17";
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) raw_w = atoi(argv[++i]);
        else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) raw_h = atoi(argv[++i]);
        else if (strcmp(argv[i], "--frames") == 0 && i + 1 < argc) max_frames = atoi(argv[++i]);
        else if (strcmp(argv[i], "--no-pll") == 0) use_pll = false;
        else if (strcmp(argv[i], "--toggle-hz") == 0) { toggle_hz = true; use_pll = false; }
        else if (strcmp(argv[i], "--freeze-toggle") == 0 && i + 1 < argc) { freeze_sec = atoi(argv[++i]); use_pll = false; }
        else if (strcmp(argv[i], "--freeze-sweep") == 0 && i + 1 < argc) { sweep_sec = atoi(argv[++i]); use_pll = false; }
        else if (strcmp(argv[i], "--fixed-hz") == 0 && i + 1 < argc) { fixed_hz = atof(argv[++i]); use_pll = false; }
        else if (strcmp(argv[i], "--rot") == 0 && i + 1 < argc) rot = (uint32_t)atoi(argv[++i]) & 3u;
        else if (strcmp(argv[i], "--lut") == 0 && i + 1 < argc) lut_path = argv[++i];
        else if (strcmp(argv[i], "--margin") == 0 && i + 1 < argc) target_margin_ms = atof(argv[++i]);
        else if (strcmp(argv[i], "--exposure") == 0 && i + 1 < argc) exposure = (float)atof(argv[++i]);
        else if (strcmp(argv[i], "--contrast") == 0 && i + 1 < argc) contrast = (float)atof(argv[++i]);
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);

    anyisp_profile_t prof; float bl[4] = { 64, 64, 64, 64 };
    anyisp_profile_init_default(&prof, ANYISP_CFA_RGGB, 1023.0f, bl);
    uint8_t *lut = NULL; size_t lut_bytes = 0;
    bool use_lut = (strcmp(lut_path, "none") != 0) && (anyisp_load_lut17_rgba8(lut_path, &lut, &lut_bytes) == 0);
    if (!use_lut) { lut_bytes = 17 * 17 * 17 * 4; lut = calloc(1, lut_bytes); }

    fprintf(stderr, "[main] GMEM FS mode=%dx%d frames=%d pll=%d rot=%u lut=%d\n",
            raw_w, raw_h, max_frames, use_pll, rot, use_lut);
    kms_ctx_t kms; if (kms_open(&kms, "/dev/dri/card0") < 0) return 1;
    cam_ctx_t cam; if (cam_open(&cam, raw_w, raw_h) < 0) { kms_close(&kms); return 1; }
    vk_ctx_t vk;
    if (vk_open(&vk, "/tmp/vk/raw_isp_fs.vert.spv", "/tmp/vk/raw_isp_fs.frag.spv",
                cam.bpl, (uint32_t)cam.h, lut, lut_bytes, &kms) < 0) { cam_close(&cam); kms_close(&kms); return 1; }
    free(lut);

    anyisp_fast_awb_t awb; anyisp_fast_awb_init(&awb);
    anyisp_awb_result_t cur_awb = { 1.6f, 1.0f, 1.6f, 5000.0, 0.0 };
    double *lat_h = calloc((size_t)max_frames, sizeof(double));
    double *gpu_h = calloc((size_t)max_frames, sizeof(double));
    double *err_h = calloc((size_t)max_frames, sizeof(double));
    int n_stat = 0;

    double prev_cam_ms = 0, last_vbl_ms = 0, smooth_render_ms = 0;
    double cam_period_ms = (raw_w >= 2104) ? 33.28 : 16.64;
    if (use_pll) kms_set_vtotal(&kms, (uint32_t)lround(cam_period_ms / kms.line_ms));
    else if (fixed_hz > 0.0) kms_set_vtotal(&kms, (uint32_t)lround(1000.0 / (fixed_hz * kms.line_ms)));

    double t_loop0 = now_ms();
    int frames = 0;
    while (g_running && frames < max_frames) {
        int bidx = 0; const uint8_t *rawp = NULL;
        double t0 = now_ms();
        if (cam_dqbuf(&cam, &bidx, &rawp) < 0) break;
        double t1 = now_ms();
        if (prev_cam_ms > 0) {
            double dp = t1 - prev_cam_ms;
            if (dp > 8.0 && dp < 100.0) cam_period_ms = 0.85 * cam_period_ms + 0.15 * dp;
        }
        prev_cam_ms = t1;
        if (frames == 0 || (frames % 4) == 0)
            cur_awb = fast_awb_raw10p(&awb, rawp, cam.bpl, cam.w, cam.h, 64.0f, 1023.0f);
        float ccm[9]; anyisp_profile_interpolate_ccm(&prof, cur_awb.cct_k, cur_awb.duv, ccm);
        double t2 = now_ms();

        isp_pc_t pc = {
            .raw_w = cam.w, .raw_h = cam.h, .out_w = (int32_t)kms.w, .out_h = (int32_t)kms.h,
            .flags = ((rot & 3u) << 4) | 1u | (use_lut ? 4u : 0u), .white_level = 1023.0f,
            .black_level = { 64, 64, 64, 64 },
            .wb_and_exp  = { cur_awb.g_r, 1.0f, cur_awb.g_b, exposure },
            .ccm_row0    = { ccm[0], ccm[1], ccm[2], contrast },
            .ccm_row1    = { ccm[3], ccm[4], ccm[5], use_lut ? 1.0f : 0.0f },
            .ccm_row2    = { ccm[6], ccm[7], ccm[8], (float)cam.bpl },
        };
        int dst = kms.back;
        double di = 0, dg = 0, dout = 0;
        if (vk_render(&vk, rawp, cam.bpl, (uint32_t)cam.h, &pc, dst, &kms.buf[dst], &di, &dg, &dout) < 0) { cam_qbuf(&cam, bidx); break; }
        cam_qbuf(&cam, bidx);
        double t3 = now_ms();

        double disp_ms = kms.cur_mode.vtotal * kms.line_ms, perr = 0.0;
        if (toggle_hz && frames > 0 && (frames % 20) == 0) {
            uint32_t target_hz = ((frames / 20) & 1) ? 65u : 60u;
            uint32_t want_vt = (uint32_t)lround(1000.0 / ((double)target_hz * kms.line_ms));
            fprintf(stderr, "[toggle] f=%d vt %u -> %u (%uHz)\n", frames, kms.cur_mode.vtotal, want_vt, target_hz);
            kms_set_vtotal(&kms, want_vt);
        } else if (use_pll && frames > 2) {
            /* Clamp display refresh rate to >= 48 Hz (vtotal <= 3075) to avoid
             * panel glitching, and apply a 12-line hysteresis deadband so vtotal
             * does not churn on every frame. */
            double render_ms = t3 - t1;
            if (smooth_render_ms <= 0.0 || render_ms > 200.0)
                smooth_render_ms = render_ms;
            else
                smooth_render_ms = 0.85 * smooth_render_ms + 0.15 * render_ms;
            double min_ms = kms.vtotal_min * kms.line_ms;       /* ~13.33 ms (75 Hz) */
            double max_ms = 1000.0 / 48.0;                      /* ~20.83 ms (48 Hz) */
            double total_want = smooth_render_ms + target_margin_ms;
            double sub_ms = total_want / ceil(total_want / max_ms);
            if (sub_ms < min_ms) sub_ms = min_ms;
            if (sub_ms > max_ms) sub_ms = max_ms;
            if (last_vbl_ms > 0) {
                double dt = fmod(t3 - last_vbl_ms, disp_ms);
                if (dt < 0) dt += disp_ms;
                perr = (disp_ms - dt) - target_margin_ms;
            }
            uint32_t want_vt = (uint32_t)lround(sub_ms / kms.line_ms);
            uint32_t max_vt = (uint32_t)lround(max_ms / kms.line_ms);
            if (want_vt > max_vt) want_vt = max_vt;
            int32_t dvt = (int32_t)want_vt - (int32_t)kms.cur_mode.vtotal;
            if (dvt > 20 || dvt < -20) {
                fprintf(stderr, "[pll] f=%d vt %u -> %u (dvt=%+d srend=%.2fms)\n",
                        frames, kms.cur_mode.vtotal, want_vt, dvt, smooth_render_ms);
                kms_set_vtotal(&kms, want_vt);
            }
        }
        kms_present(&kms, dst);
        double t4 = now_ms();
        last_vbl_ms = t4; kms.back = dst ^ 1;

        double c2d = t4 - t1;
        if (frames >= 5) { lat_h[n_stat] = c2d; gpu_h[n_stat] = dg; err_h[n_stat] = fabs(perr); n_stat++; }
        if (frames < 5 || (frames % 20) == 0) {
            fprintf(stderr, "[f=%3d] dq=%5.1f awb=%4.2f in=%4.1f gpu=%5.1f out=%5.1f vbl=%5.1f | c2d=%5.1fms | vt=%4u (%.2fHz) perr=%+5.1fms\n",
                    frames, t1 - t0, t2 - t1, di, dg, dout, t4 - t3, c2d, kms.cur_mode.vtotal, 1000.0 / (kms.cur_mode.vtotal * kms.line_ms), perr);
        }
        frames++;
        if ((freeze_sec > 0 || sweep_sec > 0) && frames >= 5) {
            int frozen_idx = dst;
            cam_close(&cam);
            int dur = freeze_sec > 0 ? freeze_sec : sweep_sec;
            double end_ms = now_ms() + (double)dur * 1000.0;
            if (sweep_sec > 0) {
                int vt = 2460, dir = -1, step = 0;
                fprintf(stderr, "[sweep] Camera stopped. Holding idx=%d, sweeping vtotal 2460<->2271 at 1 line/frame for %ds\n",
                        frozen_idx, dur);
                while (g_running && now_ms() < end_ms) {
                    kms_set_vtotal(&kms, (uint32_t)vt);
                    kms_present(&kms, frozen_idx);
                    if ((step % 120) == 0)
                        fprintf(stderr, "[sweep] step=%d vt=%d (%.2fHz)\n", step, vt, 1000.0 / (vt * kms.line_ms));
                    vt += dir;
                    if (vt <= 2271) { vt = 2271; dir = 1; }
                    else if (vt >= 2460) { vt = 2460; dir = -1; }
                    step++;
                }
            } else {
                fprintf(stderr, "[freeze] Camera stopped. Holding single static buffer idx=%d and toggling 60<->65Hz every 1s for %ds\n",
                        frozen_idx, dur);
                int step = 0;
                while (g_running && now_ms() < end_ms) {
                    uint32_t target_hz = (step & 1) ? 65u : 60u;
                    uint32_t want_vt = (uint32_t)lround(1000.0 / ((double)target_hz * kms.line_ms));
                    kms_set_vtotal(&kms, want_vt);
                    kms_present(&kms, frozen_idx);
                    if ((step % 10) == 0)
                        fprintf(stderr, "[freeze] t=%.0fs vt=%u (%uHz)\n",
                                (double)dur - (end_ms - now_ms()) * 1e-3, want_vt, target_hz);
                    step++;
                    usleep(1000000);
                }
            }
            break;
        }
    }
    double ts = (now_ms() - t_loop0) * 1e-3;
    if (n_stat > 0) {
        qsort(lat_h, (size_t)n_stat, sizeof(double), cmp_d);
        qsort(gpu_h, (size_t)n_stat, sizeof(double), cmp_d);
        qsort(err_h, (size_t)n_stat, sizeof(double), cmp_d);
        double sl = 0, sg = 0, se = 0;
        for (int i = 0; i < n_stat; i++) { sl += lat_h[i]; sg += gpu_h[i]; se += err_h[i]; }
        printf("SUMMARY gmem_fs=1 pll=%d lut=%d rot=%u mode=%dx%d frames=%d fps=%.2f "
               "gpu_avg=%.2fms cam2disp_ms(avg=%.2f p50=%.2f p95=%.2f min=%.2f max=%.2f) abs_perr_avg=%.2fms\n",
               use_pll, use_lut, rot, cam.w, cam.h, frames, frames / ts, sg / n_stat,
               sl / n_stat, lat_h[n_stat / 2], lat_h[(n_stat * 95) / 100], lat_h[0], lat_h[n_stat - 1], se / n_stat);
    }
    free(lat_h); free(gpu_h); free(err_h);
    cam_close(&cam); kms_close(&kms); anyisp_profile_free(&prof);
    return 0;
}

#include <errno.h>
#include <fcntl.h>
#include <linux/media.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>

static int xioctl(int fd, unsigned long req, void *arg) {
    int r;
    do { r = ioctl(fd, req, arg); } while (r == -1 && errno == EINTR);
    return r;
}

static struct media_entity_desc *find_ent(int mfd, const char *name, struct media_entity_desc *out) {
    memset(out, 0, sizeof(*out));
    out->id = MEDIA_ENT_ID_FLAG_NEXT;
    while (xioctl(mfd, MEDIA_IOC_ENUM_ENTITIES, out) == 0) {
        if (strcmp(out->name, name) == 0)
            return out;
        out->id |= MEDIA_ENT_ID_FLAG_NEXT;
    }
    return NULL;
}

static int set_link(int mfd, const char *src_name, uint16_t src_pad,
                    const char *dst_name, uint16_t dst_pad, uint32_t flags) {
    struct media_entity_desc s, d;
    if (!find_ent(mfd, src_name, &s)) { fprintf(stderr, "missing ent %s\n", src_name); return -1; }
    if (!find_ent(mfd, dst_name, &d)) { fprintf(stderr, "missing ent %s\n", dst_name); return -1; }
    struct media_link_desc lk;
    memset(&lk, 0, sizeof(lk));
    lk.source.entity = s.id;
    lk.source.index = src_pad;
    lk.sink.entity = d.id;
    lk.sink.index = dst_pad;
    lk.flags = flags;
    if (xioctl(mfd, MEDIA_IOC_SETUP_LINK, &lk) < 0) {
        fprintf(stderr, "setup_link %s:%u -> %s:%u failed: %s\n",
                src_name, src_pad, dst_name, dst_pad, strerror(errno));
        return -1;
    }
    fprintf(stderr, "LINK OK: %s:%u -> %s:%u\n", src_name, src_pad, dst_name, dst_pad);
    return 0;
}

static int set_sd_fmt(const char *dev, uint32_t pad, uint32_t w, uint32_t h, uint32_t code) {
    int fd = open(dev, O_RDWR);
    if (fd < 0) { fprintf(stderr, "open %s: %s\n", dev, strerror(errno)); return -1; }
    struct v4l2_subdev_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.which = V4L2_SUBDEV_FORMAT_ACTIVE;
    fmt.pad = pad;
    fmt.format.width = w;
    fmt.format.height = h;
    fmt.format.code = code;
    fmt.format.field = V4L2_FIELD_NONE;
    if (xioctl(fd, VIDIOC_SUBDEV_S_FMT, &fmt) < 0) {
        fprintf(stderr, "S_FMT %s pad %u: %s\n", dev, pad, strerror(errno));
        close(fd);
        return -1;
    }
    fprintf(stderr, "FMT %s pad %u: %ux%u code=0x%x\n",
            dev, pad, fmt.format.width, fmt.format.height, fmt.format.code);
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    const char *out_path = (argc > 1) ? argv[1] : "/tmp/frame.raw";
    int csid_idx = (argc > 2) ? atoi(argv[2]) : 0; /* 0 = csid0/vfe0, 1 = csid1/vfe1 */
    int hold_sec = (argc > 3) ? atoi(argv[3]) : 0;
    const char *mode = (argc > 4) ? argv[4] : "rgb";

    int is_ir = (strncmp(mode, "ir", 2) == 0);
    int csiphy_idx = is_ir ? (mode[2] ? atoi(mode + 2) : 2) : 4;
    const uint32_t W = is_ir ? 640 : 1928;
    const uint32_t H = is_ir ? 600 : 1092;
    const uint32_t CODE = is_ir ? MEDIA_BUS_FMT_Y8_1X8 : MEDIA_BUS_FMT_SGRBG10_1X10;
    const uint32_t PIXFMT = is_ir ? V4L2_PIX_FMT_GREY : V4L2_PIX_FMT_SGRBG10P;
    const char *sensor_dev = is_ir ? "/dev/v4l-subdev25" : "/dev/v4l-subdev26";

    char csiphy_name[32], csiphy_dev[32];
    char csid_name[32], vfe_rdi_name[32], vid_name[32], vid_dev[32];
    char csid_dev[32], vfe_dev[32];
    snprintf(csiphy_name, sizeof(csiphy_name), "msm_csiphy%d", csiphy_idx);
    snprintf(csiphy_dev, sizeof(csiphy_dev), "/dev/v4l-subdev%d",
             (csiphy_idx == 4) ? 3 : csiphy_idx);
    snprintf(csid_name, sizeof(csid_name), "msm_csid%d", csid_idx);
    snprintf(vfe_rdi_name, sizeof(vfe_rdi_name), "msm_vfe%d_rdi0", csid_idx);
    snprintf(vid_name, sizeof(vid_name), "msm_vfe%d_video0", csid_idx);
    snprintf(vid_dev, sizeof(vid_dev), "/dev/video%d", csid_idx * 4);
    snprintf(csid_dev, sizeof(csid_dev), "/dev/v4l-subdev%d", 4 + csid_idx);
    snprintf(vfe_dev, sizeof(vfe_dev), "/dev/v4l-subdev%d", (csid_idx == 0) ? 9 : (csid_idx == 1) ? 13 : (csid_idx == 2) ? 17 : 21);

    int mfd = open("/dev/media0", O_RDWR);
    if (mfd < 0) { perror("open /dev/media0"); return 1; }

    /* Reset previously enabled csiphy -> csid* links so we can switch pipelines cleanly. */
    const int phys[] = {0, 1, 2, 4};
    for (int p = 0; p < 4; p++) {
        char pn[32];
        snprintf(pn, sizeof(pn), "msm_csiphy%d", phys[p]);
        for (int j = 0; j < 5; j++) {
            char cn[32], vn[32];
            snprintf(cn, sizeof(cn), "msm_csid%d", j);
            snprintf(vn, sizeof(vn), "msm_vfe%d_rdi0", j);
            if (!(phys[p] == csiphy_idx && j == csid_idx))
                set_link(mfd, pn, 1, cn, 0, 0);
            if (p == 0 && j != csid_idx && j < 4)
                set_link(mfd, cn, 1, vn, 0, 0);
        }
    }
    if (set_link(mfd, csiphy_name, 1, csid_name, 0, MEDIA_LNK_FL_ENABLED) < 0) return 1;
    if (set_link(mfd, csid_name, 1, vfe_rdi_name, 0, MEDIA_LNK_FL_ENABLED) < 0) return 1;
    /* vfe*_rdi0 -> vfe*_video0 is typically immutable & already enabled. */
    set_link(mfd, vfe_rdi_name, 1, vid_name, 0, MEDIA_LNK_FL_ENABLED);
    close(mfd);

    /* Configure formats along pipeline */
    set_sd_fmt(sensor_dev, 0, W, H, CODE);
    set_sd_fmt(csiphy_dev, 0, W, H, CODE);
    set_sd_fmt(csiphy_dev, 1, W, H, CODE);
    set_sd_fmt(csid_dev,   0, W, H, CODE);
    set_sd_fmt(csid_dev,   1, W, H, CODE);
    set_sd_fmt(vfe_dev,    0, W, H, CODE);
    set_sd_fmt(vfe_dev,    1, W, H, CODE);

    int vfd = open(vid_dev, O_RDWR);
    if (vfd < 0) { perror("open video"); return 1; }

    struct v4l2_format vfmt;
    memset(&vfmt, 0, sizeof(vfmt));
    vfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    vfmt.fmt.pix_mp.width = W;
    vfmt.fmt.pix_mp.height = H;
    vfmt.fmt.pix_mp.pixelformat = PIXFMT;
    vfmt.fmt.pix_mp.field = V4L2_FIELD_NONE;
    vfmt.fmt.pix_mp.num_planes = 1;
    if (xioctl(vfd, VIDIOC_S_FMT, &vfmt) < 0) {
        fprintf(stderr, "S_FMT 0x%x failed: %s, trying fallback\n", PIXFMT, strerror(errno));
        vfmt.fmt.pix_mp.pixelformat = is_ir ? V4L2_PIX_FMT_Y10P : V4L2_PIX_FMT_SGRBG10;
        if (xioctl(vfd, VIDIOC_S_FMT, &vfmt) < 0) {
            perror("VIDIOC_S_FMT");
            return 1;
        }
    }
    fprintf(stderr, "VID %s: %ux%u fourcc=%.4s bpl=%u size=%u\n",
            vid_dev, vfmt.fmt.pix_mp.width, vfmt.fmt.pix_mp.height,
            (char *)&vfmt.fmt.pix_mp.pixelformat,
            vfmt.fmt.pix_mp.plane_fmt[0].bytesperline,
            vfmt.fmt.pix_mp.plane_fmt[0].sizeimage);

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    req.memory = V4L2_MEMORY_MMAP;
    if (xioctl(vfd, VIDIOC_REQBUFS, &req) < 0) { perror("REQBUFS"); return 1; }

    void *bufs[4] = {0};
    size_t lens[4] = {0};
    for (unsigned i = 0; i < req.count; i++) {
        struct v4l2_buffer b;
        struct v4l2_plane pl;
        memset(&b, 0, sizeof(b));
        memset(&pl, 0, sizeof(pl));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.index = i;
        b.length = 1;
        b.m.planes = &pl;
        if (xioctl(vfd, VIDIOC_QUERYBUF, &b) < 0) { perror("QUERYBUF"); return 1; }
        lens[i] = pl.length;
        bufs[i] = mmap(NULL, pl.length, PROT_READ | PROT_WRITE, MAP_SHARED, vfd, pl.m.mem_offset);
        if (bufs[i] == MAP_FAILED) { perror("mmap"); return 1; }
        memset(bufs[i], 0xAA, pl.length);
        if (xioctl(vfd, VIDIOC_QBUF, &b) < 0) { perror("QBUF"); return 1; }
    }

    enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    if (xioctl(vfd, VIDIOC_STREAMON, &bt) < 0) { perror("STREAMON"); return 1; }
    fprintf(stderr, "STREAMON OK, waiting for frames...\n");

    int saved = 0;
    for (int n = 0; n < 8; n++) {
        fd_set fds;
        struct timeval tv = { .tv_sec = 3, .tv_usec = 0 };
        FD_ZERO(&fds);
        FD_SET(vfd, &fds);
        int sr = select(vfd + 1, &fds, NULL, NULL, &tv);
        if (sr <= 0) {
            fprintf(stderr, "select timeout/err at frame %d: %d (%s)\n", n, sr, strerror(errno));
            break;
        }
        struct v4l2_buffer b;
        struct v4l2_plane pl;
        memset(&b, 0, sizeof(b));
        memset(&pl, 0, sizeof(pl));
        b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        b.memory = V4L2_MEMORY_MMAP;
        b.length = 1;
        b.m.planes = &pl;
        if (xioctl(vfd, VIDIOC_DQBUF, &b) < 0) { perror("DQBUF"); break; }
        unsigned char *p = bufs[b.index];
        uint32_t non_aa = 0, non_zero = 0;
        for (uint32_t k = 0; k < pl.bytesused; k++) {
            if (p[k] != 0xAA) non_aa++;
            if (p[k] != 0x00) non_zero++;
        }
        fprintf(stderr, "FRAME %d: bytesused=%u seq=%u non_00=%u non_AA=%u first=[%02x %02x %02x %02x %02x %02x %02x %02x]\n",
                n, pl.bytesused, b.sequence, non_zero, non_aa,
                p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
        if (n == 7) {
            FILE *fp = fopen(out_path, "wb");
            if (fp) {
                fwrite(bufs[b.index], 1, pl.bytesused, fp);
                fflush(fp);
                fclose(fp);
                saved = 1;
                fprintf(stderr, "SAVED %u bytes -> %s\n", pl.bytesused, out_path);
            }
        }
        xioctl(vfd, VIDIOC_QBUF, &b);
    }

    if (hold_sec > 0) {
        fprintf(stderr, "HOLDING stream open for %ds before STREAMOFF...\n", hold_sec);
        fflush(stderr);
        sleep(hold_sec);
    }

    xioctl(vfd, VIDIOC_STREAMOFF, &bt);
    close(vfd);
    return saved ? 0 : 2;
}

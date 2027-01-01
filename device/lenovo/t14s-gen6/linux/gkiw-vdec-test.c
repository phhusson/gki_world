#include <errno.h>
#include <fcntl.h>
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

static void list_fmts(int fd, enum v4l2_buf_type type, const char *label) {
    struct v4l2_fmtdesc fdsc;
    memset(&fdsc, 0, sizeof(fdsc));
    fdsc.type = type;
    printf("=== %s formats ===\n", label);
    while (xioctl(fd, VIDIOC_ENUM_FMT, &fdsc) == 0) {
        char fcc[5] = {0};
        memcpy(fcc, &fdsc.pixelformat, 4);
        printf("  [%u] %s (%s)\n", fdsc.index, fcc, fdsc.description);
        fdsc.index++;
    }
}

int main(int argc, char **argv) {
    const char *dev = (argc > 1) ? argv[1] : "/dev/video16";
    const char *in_path = (argc > 2) ? argv[2] : NULL;

    int fd = open(dev, O_RDWR | O_NONBLOCK);
    if (fd < 0) { perror("open"); return 1; }

    struct v4l2_capability cap;
    if (xioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) { perror("QUERYCAP"); return 1; }
    printf("CAP: driver=%s card=%s bus=%s caps=0x%x\n",
           cap.driver, cap.card, cap.bus_info, cap.device_caps);

    list_fmts(fd, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, "OUTPUT (coded)");
    list_fmts(fd, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, "CAPTURE (raw)");

    if (!in_path) { close(fd); return 0; }

    FILE *fp = fopen(in_path, "rb");
    if (!fp) { perror("fopen input"); return 1; }
    fseek(fp, 0, SEEK_END);
    long fsz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    uint8_t *stream = malloc(fsz);
    if (!stream || fread(stream, 1, fsz, fp) != (size_t)fsz) {
        fprintf(stderr, "failed reading %s\n", in_path);
        return 1;
    }
    fclose(fp);
    printf("Loaded %ld bytes from %s\n", fsz, in_path);

    /* Subscribe to SOURCE_CHANGE and EOS events. */
    struct v4l2_event_subscription sub = { .type = V4L2_EVENT_SOURCE_CHANGE };
    xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub);
    sub.type = V4L2_EVENT_EOS;
    xioctl(fd, VIDIOC_SUBSCRIBE_EVENT, &sub);

    /* Configure H.264 OUTPUT format. */
    struct v4l2_format ofmt;
    memset(&ofmt, 0, sizeof(ofmt));
    ofmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    ofmt.fmt.pix_mp.width = 320;
    ofmt.fmt.pix_mp.height = 240;
    ofmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
    ofmt.fmt.pix_mp.num_planes = 1;
    ofmt.fmt.pix_mp.plane_fmt[0].sizeimage = (uint32_t)(fsz < 65536 ? 65536 : fsz);
    if (xioctl(fd, VIDIOC_S_FMT, &ofmt) < 0) { perror("S_FMT OUTPUT"); return 1; }

    /* Configure NV12 CAPTURE format initially (updated on SOURCE_CHANGE). */
    struct v4l2_format cfmt;
    memset(&cfmt, 0, sizeof(cfmt));
    cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
    cfmt.fmt.pix_mp.width = 320;
    cfmt.fmt.pix_mp.height = 240;
    cfmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
    cfmt.fmt.pix_mp.num_planes = 1;
    if (xioctl(fd, VIDIOC_S_FMT, &cfmt) < 0) { perror("S_FMT CAPTURE"); return 1; }

    /* Request & queue OUTPUT buffer with full Annex-B bitstream. */
    struct v4l2_requestbuffers oreq = {
        .count = 1,
        .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
        .memory = V4L2_MEMORY_MMAP,
    };
    if (xioctl(fd, VIDIOC_REQBUFS, &oreq) < 0) { perror("REQBUFS OUTPUT"); return 1; }

    struct v4l2_plane opl = {0};
    struct v4l2_buffer ob = {
        .type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE,
        .memory = V4L2_MEMORY_MMAP,
        .index = 0,
        .length = 1,
        .m.planes = &opl,
    };
    if (xioctl(fd, VIDIOC_QUERYBUF, &ob) < 0) { perror("QUERYBUF OUTPUT"); return 1; }
    void *obuf = mmap(NULL, opl.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, opl.m.mem_offset);
    if (obuf == MAP_FAILED) { perror("mmap OUTPUT"); return 1; }
    memcpy(obuf, stream, fsz);
    opl.bytesused = (uint32_t)fsz;
    if (xioctl(fd, VIDIOC_QBUF, &ob) < 0) { perror("QBUF OUTPUT"); return 1; }

    enum v4l2_buf_type bt = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    if (xioctl(fd, VIDIOC_STREAMON, &bt) < 0) { perror("STREAMON OUTPUT"); return 1; }
    printf("OUTPUT STREAMON OK (firmware booted?)\n");

    /* Send STOP command so decoder flushes all frames after the stream. */
    struct v4l2_decoder_cmd dcmd = { .cmd = V4L2_DEC_CMD_STOP };
    xioctl(fd, VIDIOC_DECODER_CMD, &dcmd);

    int cap_on = 0, decoded = 0;
    void *cbufs[8] = {0};
    uint32_t clens[8] = {0};
    unsigned ccount = 0;

    for (int iter = 0; iter < 40; iter++) {
        fd_set rfds, efds;
        struct timeval tv = { .tv_sec = 0, .tv_usec = 250000 };
        FD_ZERO(&rfds);
        FD_ZERO(&efds);
        FD_SET(fd, &efds);
        if (cap_on) FD_SET(fd, &rfds);
        int sr = select(fd + 1, cap_on ? &rfds : NULL, NULL, &efds, &tv);
        if (sr < 0) { perror("select"); break; }

        if (FD_ISSET(fd, &efds)) {
            struct v4l2_event ev;
            while (xioctl(fd, VIDIOC_DQEVENT, &ev) == 0) {
                if (ev.type == V4L2_EVENT_SOURCE_CHANGE && !cap_on) {
                    memset(&cfmt, 0, sizeof(cfmt));
                    cfmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                    if (xioctl(fd, VIDIOC_G_FMT, &cfmt) < 0) { perror("G_FMT CAPTURE"); break; }
                    char fcc[5] = {0};
                    memcpy(fcc, &cfmt.fmt.pix_mp.pixelformat, 4);
                    printf("SOURCE_CHANGE: %ux%u %s bpl=%u size=%u\n",
                           cfmt.fmt.pix_mp.width, cfmt.fmt.pix_mp.height, fcc,
                           cfmt.fmt.pix_mp.plane_fmt[0].bytesperline,
                           cfmt.fmt.pix_mp.plane_fmt[0].sizeimage);

                    struct v4l2_requestbuffers creq = {
                        .count = 8,
                        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
                        .memory = V4L2_MEMORY_MMAP,
                    };
                    if (xioctl(fd, VIDIOC_REQBUFS, &creq) < 0) { perror("REQBUFS CAPTURE"); break; }
                    ccount = creq.count;
                    for (unsigned i = 0; i < ccount; i++) {
                        struct v4l2_plane cpl = {0};
                        struct v4l2_buffer cb = {
                            .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
                            .memory = V4L2_MEMORY_MMAP,
                            .index = i,
                            .length = 1,
                            .m.planes = &cpl,
                        };
                        if (xioctl(fd, VIDIOC_QUERYBUF, &cb) < 0) { perror("QUERYBUF CAPTURE"); break; }
                        clens[i] = cpl.length;
                        cbufs[i] = mmap(NULL, cpl.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, cpl.m.mem_offset);
                        memset(cbufs[i], 0xAA, cpl.length);
                        if (xioctl(fd, VIDIOC_QBUF, &cb) < 0) { perror("QBUF CAPTURE"); break; }
                    }
                    bt = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
                    if (xioctl(fd, VIDIOC_STREAMON, &bt) < 0) { perror("STREAMON CAPTURE"); break; }
                    cap_on = 1;
                    printf("CAPTURE STREAMON OK (%u bufs)\n", ccount);
                } else if (ev.type == V4L2_EVENT_EOS) {
                    printf("EOS event received\n");
                    goto done;
                }
            }
        }

        if (cap_on && FD_ISSET(fd, &rfds)) {
            struct v4l2_plane cpl = {0};
            struct v4l2_buffer cb = {
                .type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
                .memory = V4L2_MEMORY_MMAP,
                .length = 1,
                .m.planes = &cpl,
            };
            while (xioctl(fd, VIDIOC_DQBUF, &cb) == 0) {
                uint8_t *p = cbufs[cb.index];
                uint32_t non_aa = 0, non_zero = 0;
                for (uint32_t k = 0; k < cpl.bytesused; k++) {
                    if (p[k] != 0xAA) non_aa++;
                    if (p[k] != 0x00) non_zero++;
                }
                printf("DECODED FRAME %d: bytesused=%u non_00=%u non_AA=%u first=[%02x %02x %02x %02x] flags=0x%x\n",
                       decoded++, cpl.bytesused, non_zero, non_aa,
                       p[0], p[1], p[2], p[3], cb.flags);
                if (cb.flags & V4L2_BUF_FLAG_LAST)
                    goto done;
                xioctl(fd, VIDIOC_QBUF, &cb);
            }
        }
    }

done:
    printf("TOTAL DECODED FRAMES: %d\n", decoded);
    if (cap_on) {
        bt = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
        xioctl(fd, VIDIOC_STREAMOFF, &bt);
    }
    bt = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
    xioctl(fd, VIDIOC_STREAMOFF, &bt);
    close(fd);
    return decoded > 0 ? 0 : 2;
}

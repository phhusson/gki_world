#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/v4l2-subdev.h>
#include <linux/videodev2.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

static uint32_t parse_fourcc(const char *s)
{
	if (!s)
		return V4L2_PIX_FMT_UYVY;
	if (strcmp(s, "RAW10") == 0)
		return V4L2_PIX_FMT_SGRBG10;
	if (strcmp(s, "RAW8") == 0)
		return V4L2_PIX_FMT_SGRBG8;
	if (strlen(s) != 4)
		return V4L2_PIX_FMT_UYVY;
	return v4l2_fourcc(s[0], s[1], s[2], s[3]);
}

static void set_subdev_ctrl(const char *subdev, uint32_t id, int val)
{
	int sfd = open(subdev, O_RDWR);
	if (sfd < 0) {
		perror(subdev);
		return;
	}
	struct v4l2_control c = { .id = id, .value = val };
	if (ioctl(sfd, VIDIOC_S_CTRL, &c) < 0)
		fprintf(stderr, "S_CTRL 0x%x=%d on %s failed: %s\n",
			id, val, subdev, strerror(errno));
	else
		printf("CTRL %s 0x%x=%d\n", subdev, id, c.value);
	close(sfd);
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/video0";
	const char *subdev = NULL;
	const char *out_path = "/frame.raw";
	uint32_t width = 640, height = 480;
	uint32_t pixfmt = V4L2_PIX_FMT_UYVY;
	int nframes = 6;
	int exposure = -1, gain = -1, testpat = -1;
	int opt;

	setvbuf(stdout, NULL, _IONBF, 0);

	while ((opt = getopt(argc, argv, "d:s:o:w:h:f:n:e:g:t:")) != -1) {
		switch (opt) {
		case 'd': dev = optarg; break;
		case 's': subdev = optarg; break;
		case 'o': out_path = optarg; break;
		case 'w': width = (uint32_t)atoi(optarg); break;
		case 'h': height = (uint32_t)atoi(optarg); break;
		case 'f': pixfmt = parse_fourcc(optarg); break;
		case 'n': nframes = atoi(optarg); break;
		case 'e': exposure = atoi(optarg); break;
		case 'g': gain = atoi(optarg); break;
		case 't': testpat = atoi(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-d /dev/video0] [-s /dev/v4l-subdev0] [-o out] [-w W] [-h H] [-f FOURCC] [-n N] [-e exp] [-g gain] [-t pat]\n", argv[0]);
			return 1;
		}
	}

	if (subdev) {
		if (exposure >= 0)
			set_subdev_ctrl(subdev, V4L2_CID_EXPOSURE, exposure);
		if (gain >= 0)
			set_subdev_ctrl(subdev, V4L2_CID_ANALOGUE_GAIN, gain);
		if (testpat >= 0)
			set_subdev_ctrl(subdev, V4L2_CID_TEST_PATTERN, testpat);
	}

	int fd = open(dev, O_RDWR);
	if (fd < 0) {
		perror(dev);
		return 1;
	}

	struct v4l2_capability cap;
	memset(&cap, 0, sizeof(cap));
	if (ioctl(fd, VIDIOC_QUERYCAP, &cap) < 0) {
		perror("VIDIOC_QUERYCAP");
		return 1;
	}
	printf("V4L2: driver=%s card=%s caps=0x%08x\n", cap.driver, cap.card, cap.device_caps);

	struct v4l2_format fmt;
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	fmt.fmt.pix.width = width;
	fmt.fmt.pix.height = height;
	fmt.fmt.pix.pixelformat = pixfmt;
	fmt.fmt.pix.field = V4L2_FIELD_NONE;
	if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) {
		perror("VIDIOC_S_FMT");
		return 1;
	}
	printf("FMT: %ux%u fourcc=%.4s bpl=%u sizeimage=%u\n",
	       fmt.fmt.pix.width, fmt.fmt.pix.height,
	       (const char *)&fmt.fmt.pix.pixelformat,
	       fmt.fmt.pix.bytesperline, fmt.fmt.pix.sizeimage);

	struct v4l2_requestbuffers req;
	memset(&req, 0, sizeof(req));
	req.count = 4;
	req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	req.memory = V4L2_MEMORY_MMAP;
	if (ioctl(fd, VIDIOC_REQBUFS, &req) < 0) {
		perror("VIDIOC_REQBUFS");
		return 1;
	}

	void *bufs[8] = { NULL };
	size_t lens[8] = { 0 };
	for (unsigned i = 0; i < req.count && i < 8; i++) {
		struct v4l2_buffer b;
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		b.index = i;
		if (ioctl(fd, VIDIOC_QUERYBUF, &b) < 0) {
			perror("VIDIOC_QUERYBUF");
			return 1;
		}
		lens[i] = b.length;
		bufs[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
		if (bufs[i] == MAP_FAILED) {
			perror("mmap");
			return 1;
		}
		if (ioctl(fd, VIDIOC_QBUF, &b) < 0) {
			perror("VIDIOC_QBUF");
			return 1;
		}
	}

	enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	if (ioctl(fd, VIDIOC_STREAMON, &type) < 0) {
		perror("VIDIOC_STREAMON");
		return 1;
	}

	int saved = 0;
	for (int f = 0; f < nframes; f++) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 3000);
		if (pr <= 0) {
			fprintf(stderr, "frame %d poll timeout/err (pr=%d errno=%d)\n", f, pr, errno);
			break;
		}
		struct v4l2_buffer b;
		memset(&b, 0, sizeof(b));
		b.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
		b.memory = V4L2_MEMORY_MMAP;
		if (ioctl(fd, VIDIOC_DQBUF, &b) < 0) {
			perror("VIDIOC_DQBUF");
			break;
		}
		const uint8_t *p = (const uint8_t *)bufs[b.index];
		uint64_t sum = 0;
		for (uint32_t j = 0; j < b.bytesused; j++)
			sum += p[j];
		printf("frame %d: seq=%u bytes=%u mean=%.1f first8=%02x %02x %02x %02x %02x %02x %02x %02x\n",
		       f, b.sequence, b.bytesused,
		       b.bytesused ? (double)sum / b.bytesused : 0.0,
		       p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);

		if (f == nframes - 1) {
			int ofd = open(out_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
			if (ofd >= 0) {
				ssize_t wn = write(ofd, p, b.bytesused);
				close(ofd);
				printf("SAVED %zd bytes to %s\n", wn, out_path);
				saved = 1;
			} else {
				perror(out_path);
			}
		}

		if (ioctl(fd, VIDIOC_QBUF, &b) < 0) {
			perror("VIDIOC_QBUF requeue");
			break;
		}
	}

	ioctl(fd, VIDIOC_STREAMOFF, &type);
	for (unsigned i = 0; i < req.count && i < 8; i++) {
		if (bufs[i] && bufs[i] != MAP_FAILED)
			munmap(bufs[i], lens[i]);
	}
	close(fd);
	return saved ? 0 : 1;
}

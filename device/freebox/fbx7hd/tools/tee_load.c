#include <errno.h>
#include <fcntl.h>
#include <linux/tee.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

static const uint8_t uuid[16] = "QSEECOM-TEE-0001";

int main(int argc, char **argv) {
    if (argc < 3) return 1;
    int fd = open("/dev/tee0", O_RDWR);
    int f = open(argv[1], O_RDONLY);
    struct stat st; fstat(f, &st);
    void *d = malloc(st.st_size);
    read(f, d, st.st_size); close(f);
    uint64_t mdt = strtoull(argv[2], NULL, 0);
    uint8_t buf[512] = {0};
    struct tee_ioctl_open_session_arg *oa = (void *)buf;
    struct tee_ioctl_param *p = (void *)(oa + 1);
    struct tee_ioctl_buf_data bd = { .buf_ptr = (uintptr_t)buf, .buf_len = sizeof(*oa) + 3 * sizeof(*p) };
    memcpy(oa->uuid, uuid, 16);
    oa->num_params = 3;
    p[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT;
    p[0].a = (uintptr_t)d;
    p[0].b = st.st_size;
    p[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
    p[1].a = mdt;
    p[2].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_OUTPUT;
    int r = ioctl(fd, TEE_IOC_OPEN_SESSION, &bd);
    printf("load %s (len=%#lx mdt=%#lx): ioctl=%d errno=%d ret=%#x sess=%u app=%llu\n",
           argv[1], (long)st.st_size, (long)mdt, r, errno, oa->ret, oa->session, (unsigned long long)p[2].a);
    return 0;
}

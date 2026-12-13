/* Minimal MD RAM dumper for stock boot: mknod /dev/mem if needed,
 * mmap phys 0x8e000000 len 0x7e00000, write to argv[1]. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    const char *out = argc > 1 ? argv[1] : "/data/local/tmp/mdram_stock.bin";
    unsigned long long phys = 0x8e000000ull;
    size_t len = 0x7e00000;
    int fd = open("/dev/mem", O_RDONLY);
    void *p;
    int ofd;
    size_t off = 0;

    if (fd < 0) {
        if (mknod("/dev/mem", S_IFCHR | 0644, makedev(1, 1)) &&
            errno != EEXIST)
            fprintf(stderr, "mknod: %s\n", strerror(errno));
        fd = open("/dev/mem", O_RDONLY);
    }
    if (fd < 0) {
        fprintf(stderr, "open /dev/mem: %s\n", strerror(errno));
        return 1;
    }
    p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, (off_t)phys);
    if (p == MAP_FAILED) {
        fprintf(stderr, "mmap: %s\n", strerror(errno));
        return 1;
    }
    ofd = open(out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (ofd < 0) {
        fprintf(stderr, "open out: %s\n", strerror(errno));
        return 1;
    }
    while (off < len) {
        ssize_t w = write(ofd, (char *)p + off, len - off);
        if (w <= 0) {
            fprintf(stderr, "write: %s\n", strerror(errno));
            return 1;
        }
        off += (size_t)w;
    }
    fsync(ofd);
    close(ofd);
    printf("wrote %zu bytes to %s\n", off, out);
    return 0;
}

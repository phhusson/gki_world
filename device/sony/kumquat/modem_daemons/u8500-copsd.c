/*
 * u8500-copsd: Open-source COPS + Trim Area + ISSW TEE daemon for U8500 (Sony kumquat)
 *
 * Replaces the proprietary Android /system/bin/copsdaemon, /system/bin/tad,
 * libtee.so, libcops.so, libta.so, libmiscta.so, and libS1SL.so stack with a
 * single small static C binary talking directly to mainline Linux drivers:
 *   - /dev/sec        (u8500-shrm security channel: SIPC framing)
 *   - /dev/tee0       (drivers/tee/ux500 generic Linux TEE subsystem: cops_ta.ssw)
 *   - /dev/mmcblk0p2  (Sony Trim Area, read-only: unit 0x09f7 radio bands)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <linux/tee.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef TEE_IMPL_ID_UX500
#define TEE_IMPL_ID_UX500               5
#endif
#ifndef TEE_UX500_SESS_FLAG_PACKED_LEN
#define TEE_UX500_SESS_FLAG_PACKED_LEN  (1U << 0)
#endif

/* ---------------- COPS_DATA TLV v2 container format ---------------- */

#define COPS_DATA_VERSION       2U
#define COPS_PARAM_MODEM_DATA   0x1000U
#define COPS_PARAM_SIPC_MSG     0xF002U

#define COPS_IN_CAP             4096U
#define COPS_CDATA_CAP          4096U
#define COPS_OUT_CAP            4096U
#define SIPC_MIN_LEN            40U
#define SIPC_MAX_LEN            4096U

/* Sony Trim Area constants */
#define TA_BLOCK_SIZE           0x20000U /* 128 KiB */
#define TA_MAGIC                0x3BF8E9C1U
#define TA_UNIT_FLAG_VALID      0xFFFFFFFFU
#define TA_UNIT_RADIO_BANDS     0x09F7U  /* 2551: 16 bytes (GSM + WCDMA masks) */

struct cops_buf {
    uint8_t *data;
    uint32_t len;
    uint32_t cap;
};

static volatile sig_atomic_t g_stop = 0;
static int g_verbose = 0;

static void handle_sig(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void log_msg(int level, const char *fmt, ...)
{
    if (level > g_verbose)
        return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "u8500-copsd: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

static inline uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static void cops_buf_init(struct cops_buf *b)
{
    memset(b->data, 0, b->cap);
    put_le16(b->data + 0, COPS_DATA_VERSION);
    put_le16(b->data + 2, 0);
    b->len = 4;
}

static bool cops_buf_valid(const struct cops_buf *b)
{
    return b->len >= 4 &&
           get_le16(b->data + 0) == COPS_DATA_VERSION &&
           get_le16(b->data + 2) == 0;
}

static bool cops_buf_get_param(const struct cops_buf *b, uint16_t id,
                               const uint8_t **val_out, uint16_t *len_out)
{
    if (!cops_buf_valid(b))
        return false;
    uint32_t off = 4;
    while (off + 4 <= b->len) {
        uint16_t pid = get_le16(b->data + off);
        uint16_t tlen = get_le16(b->data + off + 2);
        if (tlen < 4 || off + tlen > b->len)
            return false;
        if (pid == id) {
            *val_out = b->data + off + 4;
            *len_out = (uint16_t)(tlen - 4);
            return true;
        }
        off += tlen;
    }
    return false;
}

static bool cops_buf_set_param(struct cops_buf *b, uint16_t id,
                               const uint8_t *val, uint16_t vlen)
{
    if (!cops_buf_valid(b))
        return false;
    uint32_t tlen = 4U + vlen;
    if (tlen > 0xffffU)
        return false;

    uint32_t off = 4;
    while (off + 4 <= b->len) {
        uint16_t pid = get_le16(b->data + off);
        uint16_t cur_tlen = get_le16(b->data + off + 2);
        if (cur_tlen < 4 || off + cur_tlen > b->len)
            return false;
        if (pid == id) {
            uint32_t tail = b->len - (off + cur_tlen);
            if (b->len - cur_tlen + tlen > b->cap)
                return false;
            if (tlen != cur_tlen && tail > 0)
                memmove(b->data + off + tlen, b->data + off + cur_tlen, tail);
            put_le16(b->data + off + 0, id);
            put_le16(b->data + off + 2, (uint16_t)tlen);
            if (vlen > 0)
                memcpy(b->data + off + 4, val, vlen);
            b->len = b->len - cur_tlen + tlen;
            return true;
        }
        off += cur_tlen;
    }

    if (b->len + tlen > b->cap)
        return false;
    put_le16(b->data + b->len + 0, id);
    put_le16(b->data + b->len + 2, (uint16_t)tlen);
    if (vlen > 0)
        memcpy(b->data + b->len + 4, val, vlen);
    b->len += tlen;
    return true;
}

static void cops_data_build_default(struct cops_buf *b)
{
    cops_buf_init(b);

    static const uint8_t def_imei[6] = { 0x62, 0x57, 0x25, 0x93, 0x3c, 0x00 };
    static const uint8_t def_pin[8]  = { '0', '0', '0', '0', 0, 0, 0, 0 };
    static const uint8_t unlocked = 0x02;
    uint8_t zero20[20] = { 0 };
    uint8_t modem_data[36] = { 0 };
    uint8_t u32buf[4];

    cops_buf_set_param(b, 0x0001, def_imei, sizeof(def_imei));
    cops_buf_set_param(b, 0x0004, def_pin, sizeof(def_pin));
    for (uint16_t id = 0x0010; id <= 0x0016; id++)
        cops_buf_set_param(b, id, &unlocked, 1);
    for (uint16_t id = 0x0020; id <= 0x0025; id++)
        cops_buf_set_param(b, id, zero20, sizeof(zero20));

    static const uint32_t lock_caps[5] = {
        0x0000001fU, 0x0000007fU, 0x0000801fU, 0x0001801fU, 0x00007fffU
    };
    for (uint16_t i = 0; i < 5; i++) {
        put_le32(u32buf, lock_caps[i]);
        cops_buf_set_param(b, (uint16_t)(0x0030 + i), u32buf, 4);
    }

    put_le32(modem_data + 8,  0x0000000fU);
    put_le32(modem_data + 12, 0x00000081U);
    cops_buf_set_param(b, COPS_PARAM_MODEM_DATA, modem_data, sizeof(modem_data));
}

/* ---------------- Sony Trim Area read-only parser ---------------- */

static bool ta_read_unit(const char *ta_dev, uint32_t target_id,
                         uint8_t *out, size_t *out_len, size_t max_len)
{
    int fd = open(ta_dev, O_RDONLY);
    if (fd < 0) {
        log_msg(0, "Trim Area open('%s') failed: %s", ta_dev, strerror(errno));
        return false;
    }

    uint8_t *blk = malloc(TA_BLOCK_SIZE);
    if (!blk) {
        close(fd);
        return false;
    }

    bool found = false;
    for (int bidx = 0; bidx < 64 && !found; bidx++) {
        ssize_t n = pread(fd, blk, TA_BLOCK_SIZE, (off_t)bidx * TA_BLOCK_SIZE);
        if (n < 16)
            break;
        if (get_le32(blk) != TA_MAGIC)
            continue;

        size_t pos = 0x0c;
        while (pos + 16 <= (size_t)n) {
            uint32_t uid   = get_le32(blk + pos + 0);
            uint32_t sz    = get_le32(blk + pos + 4);
            uint32_t magic = get_le32(blk + pos + 8);
            uint32_t flags = get_le32(blk + pos + 12);

            if (magic != TA_MAGIC) {
                pos += 4;
                continue;
            }
            if (pos + 16 + sz > (size_t)n)
                break;

            if (uid == target_id && flags == TA_UNIT_FLAG_VALID) {
                if (sz <= max_len) {
                    memcpy(out, blk + pos + 16, sz);
                    *out_len = sz;
                    found = true;
                    break;
                }
            }
            pos += 16U + ((sz + 3U) & ~3U);
        }
    }

    free(blk);
    close(fd);
    return found;
}

/* ---------------- SIPC message type -> cops_ta.ssw taf_id ---------------- */

static int sipc_type_to_taf_id(uint8_t msg_type)
{
    switch (msg_type) {
    case 0x10: return 0;   /* COPS_SERVICE_INIT / VERIFY */
    case 0x14: return 4;   /* COPS_SERVICE_READ_MODEM_DATA */
    case 0x16: return 7;
    case 0x18: return 6;
    case 0x1A: return 5;   /* COPS_SERVICE_GET_SEED */
    case 0x1C: return 22;  /* COPS_SERVICE_HANDLE_SIMDATA */
    case 0x1E: return 11;
    case 0x31: return 29;  /* COPS_SERVICE_VERIFY_IMSI */
    case 0x32: return 34;
    case 0x52: return 13;
    case 0x58: return 20;
    case 0x5C: return 14;
    case 0x5E: return 8;
    case 0x60: return 1;
    case 0x62:
    case 0x64: return 28;
    case 0x66: return 12;
    case 0x68: return 9;
    case 0x6A: return 15;
    case 0x6E: return 24;
    case 0x70: return 25;
    case 0x72: return 16;
    case 0x74: return 23;
    case 0x7A: return 26;
    case 0x7C: return 27;
    default:   return -1;
    }
}

/* ---------------- Mainline Linux /dev/tee0 client wrapper ---------------- */

struct tee_shm_buf {
    int fd;
    int id;
    size_t size;
    uint8_t *map;
};

struct tee_ctx {
    int fd;
    uint32_t session;
    struct tee_shm_buf shm_in;
    struct tee_shm_buf shm_cdata;
    struct tee_shm_buf shm_out;
};

static bool tee_shm_alloc_map(int tee_fd, size_t size, struct tee_shm_buf *out)
{
    memset(out, 0, sizeof(*out));
    out->fd = -1;

    struct tee_ioctl_shm_alloc_data data;
    memset(&data, 0, sizeof(data));
    data.size = size;

    int sfd = ioctl(tee_fd, TEE_IOC_SHM_ALLOC, &data);
    if (sfd < 0) {
        fprintf(stderr, "u8500-copsd: TEE_IOC_SHM_ALLOC(%zu) failed: %s\n",
                size, strerror(errno));
        return false;
    }

    void *ptr = mmap(NULL, data.size, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
    if (ptr == MAP_FAILED) {
        fprintf(stderr, "u8500-copsd: mmap(tee_shm %llu) failed: %s\n",
                (unsigned long long)data.size, strerror(errno));
        close(sfd);
        return false;
    }

    out->fd = sfd;
    out->id = data.id;
    out->size = (size_t)data.size;
    out->map = ptr;
    return true;
}

static void tee_shm_release(struct tee_shm_buf *b)
{
    if (b->map && b->map != MAP_FAILED) {
        munmap(b->map, b->size);
        b->map = NULL;
    }
    if (b->fd >= 0) {
        close(b->fd);
        b->fd = -1;
    }
}

static bool tee_open_ta(struct tee_ctx *ctx, const char *tee_dev, const char *ta_path)
{
    memset(ctx, 0, sizeof(*ctx));
    ctx->fd = -1;
    ctx->shm_in.fd = -1;
    ctx->shm_cdata.fd = -1;
    ctx->shm_out.fd = -1;

    ctx->fd = open(tee_dev, O_RDWR);
    if (ctx->fd < 0) {
        fprintf(stderr, "u8500-copsd: open '%s' failed: %s\n",
                tee_dev, strerror(errno));
        return false;
    }

    struct tee_ioctl_version_data vers;
    memset(&vers, 0, sizeof(vers));
    if (ioctl(ctx->fd, TEE_IOC_VERSION, &vers) < 0) {
        fprintf(stderr, "u8500-copsd: TEE_IOC_VERSION failed: %s\n",
                strerror(errno));
        goto err_close;
    }
    if (vers.impl_id != TEE_IMPL_ID_UX500) {
        fprintf(stderr, "u8500-copsd: unexpected TEE impl_id=%u (expected %u)\n",
                vers.impl_id, TEE_IMPL_ID_UX500);
        goto err_close;
    }

    int tfd = open(ta_path, O_RDONLY);
    if (tfd < 0) {
        fprintf(stderr, "u8500-copsd: open TA '%s' failed: %s\n",
                ta_path, strerror(errno));
        goto err_close;
    }
    struct stat st;
    if (fstat(tfd, &st) < 0 || st.st_size <= 0 || st.st_size > 2 * 1024 * 1024) {
        fprintf(stderr, "u8500-copsd: invalid TA size for '%s'\n", ta_path);
        close(tfd);
        goto err_close;
    }
    size_t ta_size = (size_t)st.st_size;

    struct tee_shm_buf ta_shm;
    if (!tee_shm_alloc_map(ctx->fd, ta_size, &ta_shm)) {
        close(tfd);
        goto err_close;
    }

    size_t off = 0;
    while (off < ta_size) {
        ssize_t r = read(tfd, ta_shm.map + off, ta_size - off);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            fprintf(stderr, "u8500-copsd: short read on TA '%s'\n", ta_path);
            close(tfd);
            tee_shm_release(&ta_shm);
            goto err_close;
        }
        off += (size_t)r;
    }
    close(tfd);

    /* Open session with signed .ssw TA in params[0] and packed-len flag in params[1] */
    struct {
        struct tee_ioctl_open_session_arg arg;
        struct tee_ioctl_param params[2];
    } req;
    memset(&req, 0, sizeof(req));
    req.arg.clnt_login = TEE_IOCTL_LOGIN_PUBLIC;
    req.arg.num_params = 2;

    req.params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
    req.params[0].a = 0;
    req.params[0].b = ta_size;
    req.params[0].c = (uint64_t)(uint32_t)ta_shm.id;

    req.params[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_VALUE_INPUT;
    req.params[1].a = TEE_UX500_SESS_FLAG_PACKED_LEN;

    struct tee_ioctl_buf_data buf = {
        .buf_ptr = (uintptr_t)&req,
        .buf_len = sizeof(req),
    };

    int rc = ioctl(ctx->fd, TEE_IOC_OPEN_SESSION, &buf);
    tee_shm_release(&ta_shm);
    if (rc < 0 || req.arg.ret != 0) {
        fprintf(stderr, "u8500-copsd: TEE_IOC_OPEN_SESSION failed (rc=%d errno=%d ret=0x%x orig=0x%x)\n",
                rc, errno, req.arg.ret, req.arg.ret_origin);
        goto err_close;
    }

    ctx->session = req.arg.session;

    if (!tee_shm_alloc_map(ctx->fd, COPS_IN_CAP, &ctx->shm_in) ||
        !tee_shm_alloc_map(ctx->fd, COPS_CDATA_CAP, &ctx->shm_cdata) ||
        !tee_shm_alloc_map(ctx->fd, COPS_OUT_CAP, &ctx->shm_out))
        goto err_sess;

    log_msg(0, "loaded TA '%s' (%zu bytes) on %s (session=%u, impl_caps=0x%x)",
            ta_path, ta_size, tee_dev, ctx->session, vers.impl_caps);
    return true;

err_sess:
    tee_shm_release(&ctx->shm_out);
    tee_shm_release(&ctx->shm_cdata);
    tee_shm_release(&ctx->shm_in);
    {
        struct tee_ioctl_close_session_arg carg = { .session = ctx->session };
        ioctl(ctx->fd, TEE_IOC_CLOSE_SESSION, &carg);
    }
err_close:
    close(ctx->fd);
    ctx->fd = -1;
    return false;
}

static bool tee_invoke_cops(struct tee_ctx *ctx, uint32_t taf_id,
                            struct cops_buf *in_b,
                            struct cops_buf *cdata_b,
                            struct cops_buf *out_b)
{
    struct {
        struct tee_ioctl_invoke_arg arg;
        struct tee_ioctl_param params[3];
    } req;
    memset(&req, 0, sizeof(req));

    req.arg.func = taf_id;
    req.arg.session = ctx->session;
    req.arg.num_params = 3;

    req.params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INPUT;
    req.params[0].a = 0;
    req.params[0].b = in_b->len;
    req.params[0].c = (uint64_t)(uint32_t)ctx->shm_in.id;

    req.params[1].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
    req.params[1].a = 0;
    req.params[1].b = cdata_b->len;
    req.params[1].c = (uint64_t)(uint32_t)ctx->shm_cdata.id;

    req.params[2].attr = TEE_IOCTL_PARAM_ATTR_TYPE_MEMREF_INOUT;
    req.params[2].a = 0;
    req.params[2].b = out_b->len;
    req.params[2].c = (uint64_t)(uint32_t)ctx->shm_out.id;

    struct tee_ioctl_buf_data buf = {
        .buf_ptr = (uintptr_t)&req,
        .buf_len = sizeof(req),
    };

    if (ioctl(ctx->fd, TEE_IOC_INVOKE, &buf) < 0) {
        log_msg(0, "TEE_IOC_INVOKE(taf=%u) ioctl failed: %s", taf_id, strerror(errno));
        return false;
    }

    if (req.arg.ret != 0) {
        log_msg(0, "TEE_IOC_INVOKE(taf=%u) returned err=0x%x origin=0x%x",
                taf_id, req.arg.ret, req.arg.ret_origin);
        return false;
    }

    if (req.params[1].b >= 4 && req.params[1].b <= cdata_b->cap)
        cdata_b->len = (uint32_t)req.params[1].b;
    if (req.params[2].b <= out_b->cap)
        out_b->len = (uint32_t)req.params[2].b;

    log_msg(1, "TEE_IOC_INVOKE(taf=%u) OK: cdata=%uB out=%uB",
            taf_id, cdata_b->len, out_b->len);
    return true;
}

static void tee_close_ta(struct tee_ctx *ctx)
{
    tee_shm_release(&ctx->shm_out);
    tee_shm_release(&ctx->shm_cdata);
    tee_shm_release(&ctx->shm_in);
    if (ctx->fd >= 0) {
        if (ctx->session) {
            struct tee_ioctl_close_session_arg carg = { .session = ctx->session };
            ioctl(ctx->fd, TEE_IOC_CLOSE_SESSION, &carg);
            ctx->session = 0;
        }
        close(ctx->fd);
        ctx->fd = -1;
    }
}

static bool load_file_into_cops_buf(const char *path, struct cops_buf *b)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;
    ssize_t n = read(fd, b->data, b->cap);
    close(fd);
    if (n < 4)
        return false;
    b->len = (uint32_t)n;
    return cops_buf_valid(b);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [-t cops_ta.ssw] [-T /dev/mmcblk0p2] [-c COPS_DATA_0.csd]\n"
        "          [-s /dev/sec] [-e /dev/tee0] [-v] [-b]\n"
        "  -t path   Signed cops_ta.ssw TrustZone TA (default: /lib/firmware/tee/cops_ta.ssw)\n"
        "  -T dev    Sony Trim Area block device, read-only (default: /dev/mmcblk0p2)\n"
        "  -c path   Optional COPS_DATA_0.csd file (default: built-in defaults in RAM)\n"
        "  -s dev    SHRM security device (default: /dev/sec)\n"
        "  -e dev    Linux TEE subsystem device (default: /dev/tee0)\n"
        "  -v        Increase verbosity\n"
        "  -b        Daemonize (run in background)\n",
        prog);
}

int main(int argc, char **argv)
{
    const char *ta_path    = "/lib/firmware/tee/cops_ta.ssw";
    const char *ta_dev     = "/dev/mmcblk0p2";
    const char *csd_path   = NULL;
    const char *sec_dev    = "/dev/sec";
    const char *tee_dev    = "/dev/tee0";
    bool background        = false;
    int opt;

    while ((opt = getopt(argc, argv, "t:T:c:s:e:vbh")) != -1) {
        switch (opt) {
        case 't': ta_path = optarg; break;
        case 'T': ta_dev = optarg; break;
        case 'c': csd_path = optarg; break;
        case 's': sec_dev = optarg; break;
        case 'e': tee_dev = optarg; break;
        case 'v': g_verbose++; break;
        case 'b': background = true; break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 1;
        }
    }

    if (background && daemon(0, 0) < 0) {
        perror("u8500-copsd: daemon");
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    struct tee_ctx tee;
    if (!tee_open_ta(&tee, tee_dev, ta_path))
        return 1;

    struct cops_buf in_b    = { .data = tee.shm_in.map,    .len = 0, .cap = (uint32_t)tee.shm_in.size };
    struct cops_buf cdata_b = { .data = tee.shm_cdata.map, .len = 0, .cap = (uint32_t)tee.shm_cdata.size };
    struct cops_buf out_b   = { .data = tee.shm_out.map,   .len = 0, .cap = (uint32_t)tee.shm_out.size };
    uint8_t sipc_rx[SIPC_MAX_LEN];

    if (csd_path && load_file_into_cops_buf(csd_path, &cdata_b)) {
        log_msg(0, "loaded COPS_DATA from '%s' (%u bytes)", csd_path, cdata_b.len);
    } else {
        cops_data_build_default(&cdata_b);
        log_msg(0, "initialized default COPS_DATA in RAM (%u bytes)", cdata_b.len);
    }

    if (ta_dev && ta_dev[0] != '\0') {
        uint8_t ta_bands[16];
        size_t ta_bands_len = 0;
        if (ta_read_unit(ta_dev, TA_UNIT_RADIO_BANDS,
                         ta_bands, &ta_bands_len, sizeof(ta_bands)) &&
            ta_bands_len == 16) {
            const uint8_t *cur = NULL;
            uint16_t cur_len = 0;
            uint8_t md[64];
            uint16_t md_len = 36;
            memset(md, 0, sizeof(md));
            if (cops_buf_get_param(&cdata_b, COPS_PARAM_MODEM_DATA, &cur, &cur_len) &&
                cur_len >= 24 && cur_len <= sizeof(md)) {
                memcpy(md, cur, cur_len);
                md_len = cur_len;
            }
            memcpy(md + 8, ta_bands, 16);
            cops_buf_set_param(&cdata_b, COPS_PARAM_MODEM_DATA, md, md_len);
            log_msg(0, "TA unit 0x%04x (%s): GSM_BANDS=0x%08x WCDMA_BANDS=0x%08x",
                    TA_UNIT_RADIO_BANDS, ta_dev,
                    get_le32(ta_bands + 0), get_le32(ta_bands + 4));
        } else {
            log_msg(0, "TA unit 0x%04x not found on '%s', using default band masks",
                    TA_UNIT_RADIO_BANDS, ta_dev);
        }
    }

    while (!g_stop) {
        int sfd = open(sec_dev, O_RDWR);
        if (sfd < 0) {
            log_msg(0, "waiting for %s (%s)...", sec_dev, strerror(errno));
            usleep(200000);
            continue;
        }
        log_msg(0, "opened %s (fd=%d), waiting for modem SIPC requests", sec_dev, sfd);

        while (!g_stop) {
            struct pollfd pfd = { .fd = sfd, .events = POLLIN };
            int pr = poll(&pfd, 1, 500);
            if (pr < 0) {
                if (errno == EINTR)
                    continue;
                log_msg(0, "poll error: %s", strerror(errno));
                break;
            }
            if (pr == 0)
                continue;
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                log_msg(0, "%s hangup/err (revents=0x%x), reopening", sec_dev, pfd.revents);
                break;
            }

            ssize_t n = read(sfd, sipc_rx, sizeof(sipc_rx));
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN)
                    continue;
                log_msg(0, "read(%s) error: %s, reopening", sec_dev, strerror(errno));
                break;
            }
            if (n == 0) {
                log_msg(0, "EOF on %s, reopening", sec_dev);
                break;
            }
            if ((size_t)n < SIPC_MIN_LEN) {
                log_msg(0, "short SIPC message (%zd bytes), ignoring", n);
                continue;
            }

            uint8_t msg_type = sipc_rx[0];
            uint16_t msg_len = get_le16(sipc_rx + 2);
            if (msg_len < SIPC_MIN_LEN || msg_len > (size_t)n) {
                log_msg(0, "malformed SIPC len=%u (read=%zd)", msg_len, n);
                continue;
            }

            int taf_id = sipc_type_to_taf_id(msg_type);
            if (taf_id < 0) {
                log_msg(0, "unhandled SIPC msg_type=0x%02x (len=%u)", msg_type, msg_len);
                continue;
            }

            log_msg(0, "RX SIPC type=0x%02x len=%u -> taf_id=%d",
                    msg_type, msg_len, taf_id);

            cops_buf_init(&in_b);
            if (!cops_buf_set_param(&in_b, COPS_PARAM_SIPC_MSG, sipc_rx, msg_len)) {
                log_msg(0, "failed to pack SIPC into TA input buffer");
                continue;
            }
            cops_buf_init(&out_b);

            if (!tee_invoke_cops(&tee, (uint32_t)taf_id, &in_b, &cdata_b, &out_b))
                continue;

            const uint8_t *reply = NULL;
            uint16_t reply_len = 0;
            if (!cops_buf_get_param(&out_b, COPS_PARAM_SIPC_MSG, &reply, &reply_len) ||
                reply_len < SIPC_MIN_LEN) {
                log_msg(0, "TA taf_id=%d returned no valid 0xF002 SIPC reply (out_len=%u)",
                        taf_id, out_b.len);
                continue;
            }

            ssize_t wn = write(sfd, reply, reply_len);
            if (wn != (ssize_t)reply_len) {
                log_msg(0, "write(%s) failed (%zd/%u): %s",
                        sec_dev, wn, reply_len, strerror(errno));
                break;
            }
            log_msg(0, "TX SIPC reply type=0x%02x len=%u rc=%u",
                    reply[0], reply_len, get_le32(reply + 8));
        }

        close(sfd);
        if (!g_stop)
            usleep(200000);
    }

    tee_close_ta(&tee);
    return 0;
}

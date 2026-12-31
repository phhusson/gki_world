/*
 * u8500-msa: Open-source Modem Storage Agent (FSA RPC server) for ST-Ericsson U8500
 *
 * Implements the stateless NFSv2-like ST-Ericsson FSA (File System Access)
 * RPC protocol over the mainline u8500-shrm /dev/rpc character device.
 *
 * Replaces the proprietary Android /system/bin/msa daemon with zero
 * dependencies beyond standard POSIX/Linux libc.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#define FSA_MAX_PACKET      0x20000U /* 128 KiB */
#define FSA_HDR_SIZE        8U
#define FSA_MAX_PAYLOAD     (FSA_MAX_PACKET - FSA_HDR_SIZE)
#define FSA_LIBRARY_ID      1U
#define FSA_NAMELEN         12U
#define FSA_COOKIE_LAST     0xFFFFFFFFU
#define FSA_IGNORE_U32      0xFFFFFFFFU
#define FSA_IGNORE_U64      0xFFFFFFFFFFFFFFFFULL

#define FSA_TYPE_OTHER      0U
#define FSA_TYPE_REG        1U
#define FSA_TYPE_DIR        2U

enum fsa_status {
    FSA_OK              = 0,
    FSA_ERR_ACCESS      = 1,
    FSA_ERR_NOENT       = 2,
    FSA_ERR_IO          = 3,
    FSA_ERR_EXIST       = 4,
    FSA_ERR_NOTDIR      = 5,
    FSA_ERR_ISDIR       = 6,
    FSA_ERR_FBIG        = 7,
    FSA_ERR_NOSPC       = 8,
    FSA_ERR_NAMETOOLONG = 9,
    FSA_ERR_NOTEMPTY    = 10,
    FSA_ERR_STALE       = 11,
};

enum fsa_proc {
    FSA_PROC_NULL       = 0,
    FSA_PROC_GETATTR    = 1,
    FSA_PROC_SETATTR    = 2,
    FSA_PROC_ROOT       = 3,
    FSA_PROC_LOOKUP     = 4,
    FSA_PROC_READ       = 5,
    FSA_PROC_WRITE      = 6,
    FSA_PROC_CREATE     = 7,
    FSA_PROC_REMOVE     = 8,
    FSA_PROC_RENAME     = 9,
    FSA_PROC_MKDIR      = 10,
    FSA_PROC_RMDIR      = 11,
    FSA_PROC_READDIR    = 12,
    FSA_PROC_POWERCTRL  = 13,
    FSA_PROC_MAX        = 13,
};

static const char *proc_name(uint32_t p)
{
    static const char *const names[] = {
        "NULL", "GETATTR", "SETATTR", "ROOT", "LOOKUP", "READ", "WRITE",
        "CREATE", "REMOVE", "RENAME", "MKDIR", "RMDIR", "READDIR", "POWERCTRL"
    };
    return (p <= FSA_PROC_MAX) ? names[p] : "UNKNOWN";
}

static const char *status_name(uint32_t s)
{
    static const char *const names[] = {
        "OK", "ACCESS", "NOENT", "IO", "EXIST", "NOTDIR",
        "ISDIR", "FBIG", "NOSPC", "NAMETOOLONG", "NOTEMPTY", "STALE"
    };
    return (s <= FSA_ERR_STALE) ? names[s] : "UNKNOWN";
}

static uint32_t errno_to_fsa(int err)
{
    switch (err) {
    case 0:            return FSA_OK;
    case EACCES:
    case EPERM:
    case EROFS:        return FSA_ERR_ACCESS;
    case ENOENT:       return FSA_ERR_NOENT;
    case EEXIST:       return FSA_ERR_EXIST;
    case ENOTDIR:      return FSA_ERR_NOTDIR;
    case EISDIR:       return FSA_ERR_ISDIR;
    case EFBIG:        return FSA_ERR_FBIG;
    case ENOSPC:
    case EDQUOT:       return FSA_ERR_NOSPC;
    case ENAMETOOLONG: return FSA_ERR_NAMETOOLONG;
    case ENOTEMPTY:    return FSA_ERR_NOTEMPTY;
    case ESTALE:       return FSA_ERR_STALE;
    default:           return FSA_ERR_IO;
    }
}

/* Global configuration and signal state */
static volatile sig_atomic_t g_stop = 0;
static int g_verbose = 0;
static bool g_readonly = false;
static char g_rootdir[PATH_MAX];
static size_t g_rootdir_len = 0;
static char g_atomic_path[PATH_MAX];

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
    fprintf(stderr, "u8500-msa: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

/* Handle table: maps uint32_t handle (1-based) <-> canonical absolute path */
struct handle_entry {
    uint32_t handle;
    char *path;
};

static struct handle_entry *g_handles = NULL;
static size_t g_handles_cnt = 0;
static size_t g_handles_cap = 0;
static uint32_t g_next_handle = 1;

static uint32_t handle_get_or_add(const char *path)
{
    for (size_t i = 0; i < g_handles_cnt; i++) {
        if (g_handles[i].path && strcmp(g_handles[i].path, path) == 0)
            return g_handles[i].handle;
    }
    if (g_handles_cnt == g_handles_cap) {
        size_t ncap = g_handles_cap ? g_handles_cap * 2 : 128;
        struct handle_entry *n = realloc(g_handles, ncap * sizeof(*n));
        if (!n)
            return 0;
        g_handles = n;
        g_handles_cap = ncap;
    }
    char *dup = strdup(path);
    if (!dup)
        return 0;
    uint32_t h = g_next_handle++;
    if (h == 0)
        h = g_next_handle++;
    g_handles[g_handles_cnt].handle = h;
    g_handles[g_handles_cnt].path = dup;
    g_handles_cnt++;
    return h;
}

static const char *handle_lookup(uint32_t handle)
{
    for (size_t i = 0; i < g_handles_cnt; i++) {
        if (g_handles[i].handle == handle)
            return g_handles[i].path;
    }
    return NULL;
}

static void handle_remove_path(const char *path)
{
    for (size_t i = 0; i < g_handles_cnt; i++) {
        if (g_handles[i].path && strcmp(g_handles[i].path, path) == 0) {
            free(g_handles[i].path);
            g_handles[i] = g_handles[g_handles_cnt - 1];
            g_handles_cnt--;
            return;
        }
    }
}

static void handle_rename_prefix(const char *old_path, const char *new_path)
{
    size_t old_len = strlen(old_path);
    for (size_t i = 0; i < g_handles_cnt; i++) {
        if (!g_handles[i].path)
            continue;
        if (strcmp(g_handles[i].path, old_path) == 0) {
            char *dup = strdup(new_path);
            if (dup) {
                free(g_handles[i].path);
                g_handles[i].path = dup;
            }
        } else if (strncmp(g_handles[i].path, old_path, old_len) == 0 &&
                   g_handles[i].path[old_len] == '/') {
            char buf[PATH_MAX];
            if (snprintf(buf, sizeof(buf), "%s%s", new_path,
                         g_handles[i].path + old_len) < (int)sizeof(buf)) {
                char *dup = strdup(buf);
                if (dup) {
                    free(g_handles[i].path);
                    g_handles[i].path = dup;
                }
            }
        }
    }
}

/* Verify path stays within g_rootdir */
static bool path_within_root(const char *p)
{
    if (strncmp(p, g_rootdir, g_rootdir_len) != 0)
        return false;
    char c = p[g_rootdir_len];
    return (c == '\0' || c == '/');
}

/* Join parent dir + validated single-component filename; resolve if must_exist */
static uint32_t build_child_path(const char *dir, const char *name,
                                 bool must_exist, char out[PATH_MAX])
{
    char raw[PATH_MAX];
    int n;

    if (strcmp(dir, "/") == 0)
        n = snprintf(raw, sizeof(raw), "/%s", name);
    else
        n = snprintf(raw, sizeof(raw), "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sizeof(raw))
        return FSA_ERR_NAMETOOLONG;

    if (must_exist) {
        if (!realpath(raw, out))
            return errno_to_fsa(errno);
    } else {
        /* Reject "." or ".." when creating/removing non-existent targets */
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            return FSA_ERR_ACCESS;
        strcpy(out, raw);
    }

    if (!path_within_root(out)) {
        log_msg(0, "blocked path escape: %s", out);
        return FSA_ERR_NOENT;
    }
    return FSA_OK;
}

/* Little-endian wire reader/writer */
struct wire_buf {
    uint8_t *buf;
    size_t cap;
    size_t len;
    size_t pos;
};

static inline uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t get_le64(const uint8_t *p)
{
    return (uint64_t)get_le32(p) | ((uint64_t)get_le32(p + 4) << 32);
}

static inline void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xff);
    p[1] = (uint8_t)((v >> 8) & 0xff);
    p[2] = (uint8_t)((v >> 16) & 0xff);
    p[3] = (uint8_t)((v >> 24) & 0xff);
}

static inline void put_le64(uint8_t *p, uint64_t v)
{
    put_le32(p, (uint32_t)(v & 0xffffffffU));
    put_le32(p + 4, (uint32_t)(v >> 32));
}

static bool rd_u32(struct wire_buf *r, uint32_t *v)
{
    if (r->len - r->pos < 4)
        return false;
    *v = get_le32(r->buf + r->pos);
    r->pos += 4;
    return true;
}

static bool rd_u64(struct wire_buf *r, uint64_t *v)
{
    if (r->len - r->pos < 8)
        return false;
    *v = get_le64(r->buf + r->pos);
    r->pos += 8;
    return true;
}

static uint32_t rd_filename(struct wire_buf *r, char out[FSA_NAMELEN + 1])
{
    uint32_t flen = 0;
    if (!rd_u32(r, &flen))
        return FSA_ERR_IO;
    if (flen > FSA_NAMELEN)
        return FSA_ERR_NAMETOOLONG;
    uint32_t padded = (flen + 3U) & ~3U;
    if (r->len - r->pos < padded)
        return FSA_ERR_IO;
    memcpy(out, r->buf + r->pos, flen);
    out[flen] = '\0';
    r->pos += padded;
    if (memchr(out, '/', flen) != NULL || flen == 0)
        return FSA_ERR_IO;
    return FSA_OK;
}

struct fsa_sattr {
    uint64_t size;
    uint32_t mode;
    uint32_t ctime_sec;
    uint32_t ctime_usec;
};

static bool rd_sattr(struct wire_buf *r, struct fsa_sattr *sa)
{
    return rd_u64(r, &sa->size) &&
           rd_u32(r, &sa->mode) &&
           rd_u32(r, &sa->ctime_sec) &&
           rd_u32(r, &sa->ctime_usec);
}

static bool wr_u32(struct wire_buf *w, uint32_t v)
{
    if (w->cap - w->pos < 4)
        return false;
    put_le32(w->buf + w->pos, v);
    w->pos += 4;
    return true;
}

static bool wr_fattr_from_stat(struct wire_buf *w, const struct stat *st)
{
    if (w->cap - w->pos < 24)
        return false;
    uint8_t *p = w->buf + w->pos;
    uint32_t ftype = FSA_TYPE_OTHER;
    if (S_ISREG(st->st_mode))
        ftype = FSA_TYPE_REG;
    else if (S_ISDIR(st->st_mode))
        ftype = FSA_TYPE_DIR;

    put_le64(p + 0, (uint64_t)st->st_size);
    put_le32(p + 8, (uint32_t)(st->st_mode & 0700U));
    put_le32(p + 12, (uint32_t)st->st_ctime);
    put_le32(p + 16, 0U);
    put_le32(p + 20, ftype);
    w->pos += 24;
    return true;
}

static bool wr_filename(struct wire_buf *w, const char *name)
{
    size_t flen = strlen(name);
    size_t padded = (flen + 3U) & ~3U;
    if (w->cap - w->pos < 4 + padded)
        return false;
    put_le32(w->buf + w->pos, (uint32_t)flen);
    w->pos += 4;
    memcpy(w->buf + w->pos, name, flen);
    if (padded > flen)
        memset(w->buf + w->pos + flen, 0x01, padded - flen);
    w->pos += padded;
    return true;
}

static uint32_t apply_sattr(const char *path, const struct fsa_sattr *sa,
                            struct stat *st_out)
{
    struct stat st;

    if (sa->mode != FSA_IGNORE_U32) {
        if (chmod(path, (mode_t)(sa->mode & 0700U)) < 0)
            return errno_to_fsa(errno);
    }
    if (stat(path, &st) < 0)
        return errno_to_fsa(errno);

    if (S_ISREG(st.st_mode) && sa->size != FSA_IGNORE_U64) {
        if (truncate(path, (off_t)sa->size) < 0)
            return errno_to_fsa(errno);
    }
    if (sa->ctime_sec != FSA_IGNORE_U32) {
        struct utimbuf ut;
        ut.actime = (time_t)sa->ctime_sec;
        ut.modtime = (time_t)sa->ctime_sec;
        if (utime(path, &ut) < 0)
            return errno_to_fsa(errno);
    }
    if (stat(path, st_out) < 0)
        return errno_to_fsa(errno);
    return FSA_OK;
}

static uint32_t write_file_atomic(const char *path, uint64_t offset,
                                  const uint8_t *data, uint32_t datalen)
{
    struct stat st;
    if (stat(path, &st) < 0)
        return errno_to_fsa(errno);
    if (S_ISDIR(st.st_mode))
        return FSA_ERR_ISDIR;

    int src_fd = open(path, O_RDONLY);
    if (src_fd < 0)
        return errno_to_fsa(errno);

    int tmp_fd = open(g_atomic_path, O_WRONLY | O_CREAT | O_TRUNC,
                      (st.st_mode & 0777) ? (st.st_mode & 0777) : 0600);
    if (tmp_fd < 0) {
        int e = errno;
        close(src_fd);
        return errno_to_fsa(e);
    }

    /* Copy existing file contents into atomic temp file */
    uint8_t copybuf[16384];
    for (;;) {
        ssize_t r = read(src_fd, copybuf, sizeof(copybuf));
        if (r < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            close(src_fd);
            close(tmp_fd);
            unlink(g_atomic_path);
            return errno_to_fsa(e);
        }
        if (r == 0)
            break;
        size_t off = 0;
        while (off < (size_t)r) {
            ssize_t w = write(tmp_fd, copybuf + off, (size_t)r - off);
            if (w < 0) {
                if (errno == EINTR)
                    continue;
                int e = errno;
                close(src_fd);
                close(tmp_fd);
                unlink(g_atomic_path);
                return errno_to_fsa(e);
            }
            off += (size_t)w;
        }
    }
    close(src_fd);

    if (lseek(tmp_fd, (off_t)offset, SEEK_SET) < 0) {
        int e = errno;
        close(tmp_fd);
        unlink(g_atomic_path);
        return errno_to_fsa(e);
    }

    size_t written = 0;
    while (written < datalen) {
        ssize_t w = write(tmp_fd, data + written, datalen - written);
        if (w < 0) {
            if (errno == EINTR)
                continue;
            int e = errno;
            close(tmp_fd);
            unlink(g_atomic_path);
            return errno_to_fsa(e);
        }
        written += (size_t)w;
    }

    fsync(tmp_fd);
    if (close(tmp_fd) < 0) {
        int e = errno;
        unlink(g_atomic_path);
        return errno_to_fsa(e);
    }

    if (rename(g_atomic_path, path) < 0) {
        int e = errno;
        unlink(g_atomic_path);
        return errno_to_fsa(e);
    }
    return FSA_OK;
}

static void handle_request(uint32_t proc, struct wire_buf *req, struct wire_buf *rsp)
{
    uint32_t st_code = FSA_OK;
    struct stat st;

    switch (proc) {
    case FSA_PROC_NULL:
        log_msg(2, "PROC_NULL");
        return;

    case FSA_PROC_GETATTR: {
        uint32_t h;
        if (!rd_u32(req, &h)) { st_code = FSA_ERR_IO; goto err_only; }
        const char *p = handle_lookup(h);
        if (!p) { st_code = FSA_ERR_STALE; goto err_only; }
        if (stat(p, &st) < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        log_msg(1, "GETATTR h=%u (%s) -> size=%llu", h, p, (unsigned long long)st.st_size);
        wr_u32(rsp, FSA_OK);
        wr_fattr_from_stat(rsp, &st);
        return;
    }

    case FSA_PROC_SETATTR: {
        uint32_t h;
        struct fsa_sattr sa;
        if (!rd_u32(req, &h) || !rd_sattr(req, &sa)) { st_code = FSA_ERR_IO; goto err_only; }
        const char *p = handle_lookup(h);
        if (!p) { st_code = FSA_ERR_STALE; goto err_only; }
        if (g_readonly) { st_code = FSA_ERR_ACCESS; goto err_only; }
        st_code = apply_sattr(p, &sa, &st);
        log_msg(1, "SETATTR h=%u (%s) -> %s", h, p, status_name(st_code));
        if (st_code != FSA_OK) goto err_only;
        wr_u32(rsp, FSA_OK);
        wr_fattr_from_stat(rsp, &st);
        return;
    }

    case FSA_PROC_ROOT: {
        if (stat(g_rootdir, &st) < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        uint32_t h = handle_get_or_add(g_rootdir);
        if (!h) { st_code = FSA_ERR_IO; goto err_only; }
        log_msg(1, "ROOT -> h=%u (%s)", h, g_rootdir);
        wr_u32(rsp, FSA_OK);
        wr_u32(rsp, h);
        wr_fattr_from_stat(rsp, &st);
        return;
    }

    case FSA_PROC_LOOKUP: {
        uint32_t dir_h;
        char name[FSA_NAMELEN + 1];
        if (!rd_u32(req, &dir_h)) { st_code = FSA_ERR_IO; goto err_only; }
        st_code = rd_filename(req, name);
        if (st_code != FSA_OK) goto err_only;
        const char *dir = handle_lookup(dir_h);
        if (!dir) { st_code = FSA_ERR_STALE; goto err_only; }
        char child[PATH_MAX];
        st_code = build_child_path(dir, name, true, child);
        if (st_code != FSA_OK) {
            log_msg(1, "LOOKUP h=%u + '%s' -> %s", dir_h, name, status_name(st_code));
            goto err_only;
        }
        if (stat(child, &st) < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        uint32_t h = handle_get_or_add(child);
        if (!h) { st_code = FSA_ERR_IO; goto err_only; }
        log_msg(1, "LOOKUP h=%u + '%s' -> h=%u (%s, sz=%llu)",
                dir_h, name, h, child, (unsigned long long)st.st_size);
        wr_u32(rsp, FSA_OK);
        wr_u32(rsp, h);
        wr_fattr_from_stat(rsp, &st);
        return;
    }

    case FSA_PROC_READ: {
        uint32_t h, count;
        uint64_t offset;
        if (!rd_u32(req, &h) || !rd_u64(req, &offset) || !rd_u32(req, &count)) {
            st_code = FSA_ERR_IO;
            goto err_only;
        }
        if (count > FSA_MAX_PAYLOAD - 36U) {
            st_code = FSA_ERR_IO;
            goto err_only;
        }
        const char *p = handle_lookup(h);
        if (!p) { st_code = FSA_ERR_STALE; goto err_only; }
        int fd = open(p, O_RDONLY);
        if (fd < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        if (fstat(fd, &st) < 0) {
            st_code = errno_to_fsa(errno);
            close(fd);
            goto err_only;
        }
        if (S_ISDIR(st.st_mode)) {
            close(fd);
            st_code = FSA_ERR_ISDIR;
            goto err_only;
        }
        if (lseek(fd, (off_t)offset, SEEK_SET) < 0) {
            st_code = errno_to_fsa(errno);
            close(fd);
            goto err_only;
        }
        /* Reserve 32 bytes: status(4) + fattr(24) + datalen(4) */
        uint8_t *hdr = rsp->buf + rsp->pos;
        uint8_t *dst = hdr + 32;
        uint32_t total = 0;
        while (total < count) {
            ssize_t r = read(fd, dst + total, count - total);
            if (r < 0) {
                if (errno == EINTR) continue;
                st_code = errno_to_fsa(errno);
                close(fd);
                goto err_only;
            }
            if (r == 0)
                break;
            total += (uint32_t)r;
        }
        close(fd);
        if (stat(p, &st) < 0) { st_code = errno_to_fsa(errno); goto err_only; }

        wr_u32(rsp, FSA_OK);
        wr_fattr_from_stat(rsp, &st);
        wr_u32(rsp, total);
        rsp->pos += total;
        uint32_t padded = (total + 3U) & ~3U;
        if (padded > total) {
            memset(rsp->buf + rsp->pos, 0x01, padded - total);
            rsp->pos += (padded - total);
        }
        log_msg(1, "READ h=%u (%s) off=%llu req=%u -> got=%u",
                h, p, (unsigned long long)offset, count, total);
        return;
    }

    case FSA_PROC_WRITE: {
        uint32_t h, datalen;
        uint64_t offset;
        if (!rd_u32(req, &h) || !rd_u64(req, &offset) || !rd_u32(req, &datalen)) {
            st_code = FSA_ERR_IO;
            goto err_only;
        }
        if (req->len - req->pos < datalen) {
            st_code = FSA_ERR_IO;
            goto err_only;
        }
        const uint8_t *data = req->buf + req->pos;
        const char *p = handle_lookup(h);
        if (!p) { st_code = FSA_ERR_STALE; goto err_only; }
        if (g_readonly) { st_code = FSA_ERR_ACCESS; goto err_only; }
        st_code = write_file_atomic(p, offset, data, datalen);
        log_msg(1, "WRITE h=%u (%s) off=%llu len=%u -> %s",
                h, p, (unsigned long long)offset, datalen, status_name(st_code));
        if (st_code != FSA_OK) goto err_only;
        if (stat(p, &st) < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        wr_u32(rsp, FSA_OK);
        wr_fattr_from_stat(rsp, &st);
        return;
    }

    case FSA_PROC_CREATE: {
        uint32_t dir_h;
        char name[FSA_NAMELEN + 1];
        struct fsa_sattr sa;
        if (!rd_u32(req, &dir_h)) { st_code = FSA_ERR_IO; goto err_only; }
        st_code = rd_filename(req, name);
        if (st_code != FSA_OK) goto err_only;
        if (!rd_sattr(req, &sa)) { st_code = FSA_ERR_IO; goto err_only; }
        const char *dir = handle_lookup(dir_h);
        if (!dir) { st_code = FSA_ERR_STALE; goto err_only; }
        if (g_readonly) { st_code = FSA_ERR_ACCESS; goto err_only; }
        char child[PATH_MAX];
        st_code = build_child_path(dir, name, false, child);
        if (st_code != FSA_OK) goto err_only;

        mode_t mode = (sa.mode != FSA_IGNORE_U32) ? (mode_t)(sa.mode & 0700U) : 0600;
        int fd = open(child, O_WRONLY | O_CREAT | O_TRUNC, mode);
        if (fd < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        close(fd);

        st_code = apply_sattr(child, &sa, &st);
        if (st_code != FSA_OK) goto err_only;
        char resolved[PATH_MAX];
        if (!realpath(child, resolved) || !path_within_root(resolved)) {
            st_code = FSA_ERR_IO;
            goto err_only;
        }
        uint32_t h = handle_get_or_add(resolved);
        if (!h) { st_code = FSA_ERR_IO; goto err_only; }
        log_msg(1, "CREATE h=%u + '%s' -> h=%u (%s)", dir_h, name, h, resolved);
        wr_u32(rsp, FSA_OK);
        wr_u32(rsp, h);
        wr_fattr_from_stat(rsp, &st);
        return;
    }

    case FSA_PROC_REMOVE: {
        uint32_t dir_h;
        char name[FSA_NAMELEN + 1];
        if (!rd_u32(req, &dir_h)) { st_code = FSA_ERR_IO; goto err_only; }
        st_code = rd_filename(req, name);
        if (st_code != FSA_OK) goto err_only;
        const char *dir = handle_lookup(dir_h);
        if (!dir) { st_code = FSA_ERR_STALE; goto err_only; }
        if (g_readonly) { st_code = FSA_ERR_ACCESS; goto err_only; }
        char child[PATH_MAX];
        st_code = build_child_path(dir, name, true, child);
        if (st_code != FSA_OK) goto err_only;
        if (unlink(child) < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        handle_remove_path(child);
        log_msg(1, "REMOVE h=%u + '%s' -> OK", dir_h, name);
        wr_u32(rsp, FSA_OK);
        return;
    }

    case FSA_PROC_RENAME: {
        uint32_t from_h, to_h;
        char from_name[FSA_NAMELEN + 1], to_name[FSA_NAMELEN + 1];
        if (!rd_u32(req, &from_h)) { st_code = FSA_ERR_IO; goto err_only; }
        st_code = rd_filename(req, from_name);
        if (st_code != FSA_OK) goto err_only;
        if (!rd_u32(req, &to_h)) { st_code = FSA_ERR_IO; goto err_only; }
        st_code = rd_filename(req, to_name);
        if (st_code != FSA_OK) goto err_only;
        const char *from_dir = handle_lookup(from_h);
        const char *to_dir = handle_lookup(to_h);
        if (!from_dir || !to_dir) { st_code = FSA_ERR_STALE; goto err_only; }
        if (g_readonly) { st_code = FSA_ERR_ACCESS; goto err_only; }
        char from_path[PATH_MAX], to_path[PATH_MAX];
        st_code = build_child_path(from_dir, from_name, true, from_path);
        if (st_code != FSA_OK) goto err_only;
        st_code = build_child_path(to_dir, to_name, false, to_path);
        if (st_code != FSA_OK) goto err_only;
        if (rename(from_path, to_path) < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        handle_rename_prefix(from_path, to_path);
        log_msg(1, "RENAME %s -> %s", from_path, to_path);
        wr_u32(rsp, FSA_OK);
        return;
    }

    case FSA_PROC_MKDIR: {
        uint32_t dir_h;
        char name[FSA_NAMELEN + 1];
        struct fsa_sattr sa;
        if (!rd_u32(req, &dir_h)) { st_code = FSA_ERR_IO; goto err_only; }
        st_code = rd_filename(req, name);
        if (st_code != FSA_OK) goto err_only;
        if (!rd_sattr(req, &sa)) { st_code = FSA_ERR_IO; goto err_only; }
        const char *dir = handle_lookup(dir_h);
        if (!dir) { st_code = FSA_ERR_STALE; goto err_only; }
        if (g_readonly) { st_code = FSA_ERR_ACCESS; goto err_only; }
        char child[PATH_MAX];
        st_code = build_child_path(dir, name, false, child);
        if (st_code != FSA_OK) goto err_only;
        mode_t mode = (sa.mode != FSA_IGNORE_U32) ? (mode_t)(sa.mode & 0700U) : 0700;
        if (mkdir(child, mode) < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        sa.size = FSA_IGNORE_U64;
        st_code = apply_sattr(child, &sa, &st);
        if (st_code != FSA_OK) goto err_only;
        char resolved[PATH_MAX];
        if (!realpath(child, resolved) || !path_within_root(resolved)) {
            st_code = FSA_ERR_IO;
            goto err_only;
        }
        uint32_t h = handle_get_or_add(resolved);
        if (!h) { st_code = FSA_ERR_IO; goto err_only; }
        log_msg(1, "MKDIR h=%u + '%s' -> h=%u (%s)", dir_h, name, h, resolved);
        wr_u32(rsp, FSA_OK);
        wr_u32(rsp, h);
        wr_fattr_from_stat(rsp, &st);
        return;
    }

    case FSA_PROC_RMDIR: {
        uint32_t dir_h;
        char name[FSA_NAMELEN + 1];
        if (!rd_u32(req, &dir_h)) { st_code = FSA_ERR_IO; goto err_only; }
        st_code = rd_filename(req, name);
        if (st_code != FSA_OK) goto err_only;
        const char *dir = handle_lookup(dir_h);
        if (!dir) { st_code = FSA_ERR_STALE; goto err_only; }
        if (g_readonly) { st_code = FSA_ERR_ACCESS; goto err_only; }
        char child[PATH_MAX];
        st_code = build_child_path(dir, name, true, child);
        if (st_code != FSA_OK) goto err_only;
        if (rmdir(child) < 0) { st_code = errno_to_fsa(errno); goto err_only; }
        handle_remove_path(child);
        log_msg(1, "RMDIR h=%u + '%s' -> OK", dir_h, name);
        wr_u32(rsp, FSA_OK);
        return;
    }

    case FSA_PROC_READDIR: {
        uint32_t dir_h, cookie, count;
        if (!rd_u32(req, &dir_h) || !rd_u32(req, &cookie) || !rd_u32(req, &count)) {
            st_code = FSA_ERR_IO;
            goto err_only;
        }
        if (count < 24U) { st_code = FSA_ERR_IO; goto err_only; }
        const char *dir = handle_lookup(dir_h);
        if (!dir) { st_code = FSA_ERR_STALE; goto err_only; }

        DIR *d = opendir(dir);
        if (!d) { st_code = errno_to_fsa(errno); goto err_only; }

        size_t budget = count;
        if (budget > rsp->cap - 8)
            budget = rsp->cap - 8;

        wr_u32(rsp, FSA_OK);

        uint32_t entry_idx = 0;
        size_t used = 0;
        uint8_t *last_cookie_ptr = NULL;
        bool reached_eof = false;
        bool added_any = false;

        for (;;) {
            errno = 0;
            struct dirent *de = readdir(d);
            if (!de) {
                if (errno != 0) {
                    st_code = errno_to_fsa(errno);
                    closedir(d);
                    rsp->pos = 0;
                    goto err_only;
                }
                reached_eof = true;
                break;
            }
            if (entry_idx >= cookie) {
                size_t flen = strlen(de->d_name);
                if (flen <= FSA_NAMELEN) {
                    size_t need = 12U + ((flen + 3U) & ~3U);
                    if (used + need > budget) {
                        /* Buffer full; leave reached_eof = false */
                        break;
                    }
                    wr_u32(rsp, 1U); /* entry present */
                    wr_filename(rsp, de->d_name);
                    last_cookie_ptr = rsp->buf + rsp->pos;
                    wr_u32(rsp, entry_idx + 1U);
                    used += need;
                    added_any = true;
                }
            }
            entry_idx++;
        }
        closedir(d);

        if (entry_idx < cookie) {
            rsp->pos = 0;
            st_code = FSA_ERR_NOENT;
            goto err_only;
        }
        if (reached_eof && last_cookie_ptr)
            put_le32(last_cookie_ptr, FSA_COOKIE_LAST);

        wr_u32(rsp, 0U); /* end of entry list */
        log_msg(1, "READDIR h=%u (%s) cookie=%u count=%u -> added=%d eof=%d",
                dir_h, dir, cookie, count, (int)added_any, (int)reached_eof);
        return;
    }

    case FSA_PROC_POWERCTRL: {
        uint32_t restart = 0;
        rd_u32(req, &restart);
        log_msg(0, "POWERCTRL restart=%u", restart);
        return;
    }

    default:
        st_code = FSA_ERR_IO;
        goto err_only;
    }

err_only:
    rsp->pos = 0;
    wr_u32(rsp, st_code);
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [-r rootdir] [-d /dev/rpc] [-R] [-v] [-b]\n"
        "  -r rootdir  Directory to serve over FSA RPC (default: /modemfs)\n"
        "  -d device   SHRM RPC char device (default: /dev/rpc)\n"
        "  -R          Read-only mode (reject writes/creates/deletes)\n"
        "  -v          Increase log verbosity (repeat for more)\n"
        "  -b          Daemonize (run in background)\n",
        prog);
}

int main(int argc, char **argv)
{
    const char *root_arg = "/modemfs";
    const char *dev_path = "/dev/rpc";
    bool background = false;
    int opt;

    while ((opt = getopt(argc, argv, "r:d:Rvbh")) != -1) {
        switch (opt) {
        case 'r': root_arg = optarg; break;
        case 'd': dev_path = optarg; break;
        case 'R': g_readonly = true; break;
        case 'v': g_verbose++; break;
        case 'b': background = true; break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 1;
        }
    }

    if (!realpath(root_arg, g_rootdir)) {
        fprintf(stderr, "u8500-msa: realpath('%s') failed: %s\n",
                root_arg, strerror(errno));
        return 1;
    }
    g_rootdir_len = strlen(g_rootdir);
    if (snprintf(g_atomic_path, sizeof(g_atomic_path), "%s/.msa_write_atomic.file",
                 g_rootdir) >= (int)sizeof(g_atomic_path)) {
        fprintf(stderr, "u8500-msa: rootdir path too long\n");
        return 1;
    }

    if (background && daemon(0, 0) < 0) {
        perror("u8500-msa: daemon");
        return 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    uint8_t *rx_buf = malloc(FSA_MAX_PACKET);
    uint8_t *tx_buf = malloc(FSA_MAX_PACKET);
    if (!rx_buf || !tx_buf) {
        fprintf(stderr, "u8500-msa: out of memory\n");
        return 1;
    }

    log_msg(0, "serving root='%s' on %s (%s)",
            g_rootdir, dev_path, g_readonly ? "read-only" : "read-write");

    while (!g_stop) {
        int fd = open(dev_path, O_RDWR);
        if (fd < 0) {
            log_msg(0, "waiting for %s (%s)...", dev_path, strerror(errno));
            usleep(200000);
            continue;
        }
        log_msg(0, "opened %s (fd=%d)", dev_path, fd);

        while (!g_stop) {
            struct pollfd pfd = { .fd = fd, .events = POLLIN };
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
                log_msg(0, "%s hangup/err (revents=0x%x), reopening", dev_path, pfd.revents);
                break;
            }

            ssize_t n = read(fd, rx_buf, FSA_MAX_PACKET);
            if (n < 0) {
                if (errno == EINTR || errno == EAGAIN)
                    continue;
                log_msg(0, "read error: %s, reopening", strerror(errno));
                break;
            }
            if (n == 0) {
                log_msg(0, "EOF on %s, reopening", dev_path);
                break;
            }
            if ((size_t)n < FSA_HDR_SIZE) {
                log_msg(0, "short packet (%zd bytes), ignoring", n);
                continue;
            }

            uint32_t w0 = get_le32(rx_buf + 0);
            uint32_t w1 = get_le32(rx_buf + 4);
            uint32_t pay_words = w0 & 0x3fffffU;
            uint32_t tx_id     = w0 >> 22;
            uint32_t proc      = w1 & 0xffffU;
            uint32_t lib       = w1 >> 16;
            size_t pay_bytes   = (size_t)pay_words * 4U;

            if (lib != FSA_LIBRARY_ID || proc > FSA_PROC_MAX ||
                pay_bytes > (size_t)n - FSA_HDR_SIZE) {
                log_msg(0, "invalid header: lib=%u proc=%u words=%u n=%zd",
                        lib, proc, pay_words, n);
                continue;
            }

            log_msg(2, "RX tx=%u proc=%u (%s) payload=%zuB",
                    tx_id, proc, proc_name(proc), pay_bytes);

            struct wire_buf req = {
                .buf = rx_buf + FSA_HDR_SIZE,
                .cap = pay_bytes,
                .len = pay_bytes,
                .pos = 0,
            };
            struct wire_buf rsp = {
                .buf = tx_buf + FSA_HDR_SIZE,
                .cap = FSA_MAX_PAYLOAD,
                .len = 0,
                .pos = 0,
            };

            handle_request(proc, &req, &rsp);

            /* Pad payload to 4-byte boundary if needed */
            while (rsp.pos & 3U)
                rsp.buf[rsp.pos++] = 0x01;

            uint32_t rsp_words = (uint32_t)(rsp.pos / 4U);
            put_le32(tx_buf + 0, (rsp_words & 0x3fffffU) | (tx_id << 22));
            put_le32(tx_buf + 4, (proc & 0xffffU) | (FSA_LIBRARY_ID << 16));

            size_t total_tx = FSA_HDR_SIZE + rsp.pos;
            ssize_t wn = write(fd, tx_buf, total_tx);
            if (wn != (ssize_t)total_tx) {
                log_msg(0, "write error (%zd/%zu): %s",
                        wn, total_tx, strerror(errno));
                break;
            }
            log_msg(2, "TX tx=%u proc=%u (%s) payload=%zuB",
                    tx_id, proc, proc_name(proc), rsp.pos);
        }

        close(fd);
        if (!g_stop)
            usleep(200000);
    }

    for (size_t i = 0; i < g_handles_cnt; i++)
        free(g_handles[i].path);
    free(g_handles);
    free(rx_buf);
    free(tx_buf);
    return 0;
}

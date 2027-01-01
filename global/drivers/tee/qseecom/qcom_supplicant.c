/*
 * Qualcomm QSEECom supplicant for OLSON Widevine playback.
 *
 * Runs as a standalone privileged supplicant on /dev/teepriv0 using the
 * mainline TEE supplicant ioctls (TEE_IOC_SUPPL_RECV / TEE_IOC_SUPPL_SEND).
 * Handles the QSEECom listener requests used by the Widevine TA:
 *   - GPFS file service (listener id 0x7000), RAM-backed with optional
 *     tmpfs persistence via WV_QCOM_GPFS_DIR and read-only seeding from
 *     /mnt/persist/data.
 *   - Raw RPMB frame forwarding (listener id 0x2000) through the UFS BSG
 *     device; only the _Alt record at 0xb8 is writable.
 * Unknown listener IDs receive an error response.
 *
 * Usage: qcom-supplicant [tee-priv-device]  (default /dev/teepriv0, or
 *        override with WV_TEE_PRIV_PATH)
 */
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <linux/bsg.h>
#include <linux/tee.h>
#ifndef TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INPUT	8
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT	9
#define TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_INOUT	10
#endif
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef SG_IO
#define SG_IO 0x2285
#endif

#define WV_LST_GPFS      0x7000
#define WV_LST_RPMB      0x2000
#define WV_LST_BUF       0x7e000

static int g_bsg_fd = -1;

static void put32le(uint8_t *p, uint32_t v)
{
	memcpy(p, &v, sizeof(v));
}

static void put64le(uint8_t *p, uint64_t v)
{
	for (int i = 0; i < 8; i++)
		p[i] = (uint8_t)(v >> (i * 8));
}

static int wv_qcom_debug(void)
{
	static int cached = -1;
	if (cached < 0) {
		const char *e = getenv("WV_QCOM_DEBUG");
		cached = (e && *e && strcmp(e, "0") != 0) ? 1 : 0;
	}
	return cached;
}

#define WV_DBG(fmt, ...) do { \
	if (wv_qcom_debug()) \
		fprintf(stderr, "qcom-supplicant: " fmt, ##__VA_ARGS__); \
} while (0)

static uint32_t get32le(const uint8_t *p)
{
	uint32_t v;
	memcpy(&v, p, sizeof(v));
	return v;
}

static void wv_copy_path(const uint8_t *p, char *out, size_t outsz)
{
	size_t n = strnlen((const char *)p, 255);
	if (outsz == 0)
		return;
	if (n >= outsz)
		n = outsz - 1;
	memcpy(out, p, n);
	out[n] = '\0';
}

/* ---- In-RAM GPFS object store (read-only seed from /mnt/persist) ---- */
#define WV_GPFS_MAX_OBJ 16
#define WV_GPFS_OBJ_SZ  0x80000

struct wv_gpfs_obj {
	int used;
	char path[256];
	uint32_t len;
	uint8_t data[WV_GPFS_OBJ_SZ];
};

static struct wv_gpfs_obj g_wv_objs[WV_GPFS_MAX_OBJ];
static pthread_mutex_t g_wv_obj_lock = PTHREAD_MUTEX_INITIALIZER;

/*
 * Optional RAM-backed persistence for the emulated GPFS store across helper
 * processes within one boot: WV_QCOM_GPFS_DIR=/tmp/wv_qcom_gpfs.  TEE caches
 * its GPFS marker/directory in TEE memory, so a second process in the same
 * boot needs the same objects; /tmp is tmpfs and never touches persist.
 * Without this variable, objects live only in this process's RAM.
 */
static const char *wv_gpfs_runtime_dir(void)
{
	const char *d = getenv("WV_QCOM_GPFS_DIR");
	return (d && *d) ? d : NULL;
}

static int wv_gpfs_runtime_path(const char *path, char *out, size_t outsz)
{
	const char *dir = wv_gpfs_runtime_dir();
	int n;

	if (!dir || !path || !*path || path[0] == '/' ||
	    strstr(path, ".."))
		return -1;
	n = snprintf(out, outsz, "%s/%s", dir, path);
	if (n < 0 || (size_t)n >= outsz)
		return -1;
	return 0;
}

static int wv_mkdir_parents(const char *full)
{
	char tmp[512];
	char *p;
	size_t len = strlen(full);

	if (len >= sizeof(tmp))
		return -1;
	memcpy(tmp, full, len + 1);
	for (p = tmp + 1; *p; p++) {
		if (*p != '/')
			continue;
		*p = '\0';
		if (mkdir(tmp, 0755) < 0 && errno != EEXIST &&
		    errno != ENOENT)
			return -1;
		*p = '/';
	}
	return 0;
}

static int wv_gpfs_load_file(const char *full, uint8_t *out, uint32_t cap,
			     uint32_t *out_len)
{
	int fd;
	ssize_t r;

	fd = open(full, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	r = read(fd, out, cap);
	close(fd);
	if (r < 0)
		return -1;
	*out_len = (uint32_t)r;
	return 0;
}

static int wv_gpfs_load_persist(const char *path, uint8_t *out, uint32_t cap,
				uint32_t *out_len)
{
	char full[512];
	int n;

	if (!path || !*path || path[0] == '/' || strstr(path, ".."))
		return -1;
	if (wv_gpfs_runtime_path(path, full, sizeof(full)) == 0 &&
	    wv_gpfs_load_file(full, out, cap, out_len) == 0)
		return 0;
	n = snprintf(full, sizeof(full), "/mnt/persist/data/%s", path);
	if (n < 0 || (size_t)n >= sizeof(full))
		return -1;
	return wv_gpfs_load_file(full, out, cap, out_len);
}

static int wv_gpfs_persist_write(const char *path,
				 const struct wv_gpfs_obj *o)
{
	char full[512];
	int fd;
	uint32_t done = 0;

	if (wv_gpfs_runtime_path(path, full, sizeof(full)) < 0)
		return -1;
	if (wv_mkdir_parents(full) < 0)
		return -1;
	fd = open(full, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	while (done < o->len) {
		ssize_t n = write(fd, o->data + done, o->len - done);
		if (n <= 0) {
			close(fd);
			return -1;
		}
		done += (uint32_t)n;
	}
	close(fd);
	return 0;
}

static int wv_gpfs_persist_remove(const char *path)
{
	char full[512];

	if (wv_gpfs_runtime_path(path, full, sizeof(full)) < 0)
		return -1;
	return unlink(full) == 0 ? 0 : -1;
}

static int wv_gpfs_persist_rename(const char *from, const char *to)
{
	char ffull[512], tfull[512];

	if (wv_gpfs_runtime_path(from, ffull, sizeof(ffull)) < 0 ||
	    wv_gpfs_runtime_path(to, tfull, sizeof(tfull)) < 0)
		return -1;
	if (wv_mkdir_parents(tfull) < 0)
		return -1;
	return rename(ffull, tfull) == 0 ? 0 : -1;
}

static struct wv_gpfs_obj *wv_gpfs_find(const char *path)
{
	int i;
	for (i = 0; i < WV_GPFS_MAX_OBJ; i++)
		if (g_wv_objs[i].used && !strcmp(g_wv_objs[i].path, path))
			return &g_wv_objs[i];
	return NULL;
}

static struct wv_gpfs_obj *wv_gpfs_get_or_create(const char *path)
{
	struct wv_gpfs_obj *o;
	int i;

	o = wv_gpfs_find(path);
	if (o)
		return o;
	if (strlen(path) >= sizeof(g_wv_objs[0].path))
		return NULL;
	for (i = 0; i < WV_GPFS_MAX_OBJ; i++) {
		if (!g_wv_objs[i].used) {
			g_wv_objs[i].used = 1;
			snprintf(g_wv_objs[i].path, sizeof(g_wv_objs[i].path),
				 "%s", path);
			g_wv_objs[i].len = 0;
			return &g_wv_objs[i];
		}
	}
	return NULL;
}

static void wv_handle_gpfs(const uint8_t *req, uint8_t *rsp)
{
	uint32_t cmd = get32le(req);
	char path[256], to[256];

	wv_copy_path(req + 4, path, sizeof(path));
	if (strncmp(path, "/persist/data/", 14) == 0)
		memmove(path, path + 14, strlen(path + 14) + 1);
	WV_DBG("gpfs cmd=%u path=\"%s\"\n", cmd, path);

	if (cmd == 12) { /* QS_GPFS_VERSION */
		put32le(rsp, cmd);
		put32le(rsp + 4, 2); /* version */
		put32le(rsp + 8, 0); /* error */
		return;
	}

	if (cmd == 0 || cmd == 4 || cmd == 8) { /* READ / DATA_READ / PERSIST_READ */
		int32_t off = (int32_t)get32le(req + 0x104);
		uint32_t cnt = get32le(req + 0x108);
		struct wv_gpfs_obj *o;
		int32_t err = 0;
		uint32_t got = 0;

		pthread_mutex_lock(&g_wv_obj_lock);
		o = wv_gpfs_find(path);
		if (!o) {
			static uint8_t tmp[WV_GPFS_OBJ_SZ];
			uint32_t tl = 0;
			if (wv_gpfs_load_persist(path, tmp, sizeof(tmp), &tl) == 0) {
				o = wv_gpfs_get_or_create(path);
				if (o) {
					memcpy(o->data, tmp, tl);
					o->len = tl;
				}
			}
		}
		if (!o)
			err = 2; /* ENOENT */
		else if (off < 0)
			err = 22;
		else if ((uint32_t)off < o->len) {
			got = o->len - (uint32_t)off;
			if (got > cnt)
				got = cnt;
			if (got > WV_LST_BUF - 12)
				got = WV_LST_BUF - 12;
			memcpy(rsp + 12, o->data + off, got);
		}
		pthread_mutex_unlock(&g_wv_obj_lock);
		put32le(rsp, cmd);
		put32le(rsp + 4, (uint32_t)err);
		put32le(rsp + 8, got);
		WV_DBG("  read off=%d cnt=%u -> err=%d got=%u len=%u\n",
		       off, cnt, err, got, o ? o->len : 0);
		return;
	}

	if (cmd == 1 || cmd == 5 || cmd == 9) { /* WRITE / DATA_WRITE / PERSIST_WRITE */
		int32_t off = (int32_t)get32le(req + 0x104);
		uint32_t cnt = get32le(req + 0x108);
		uint32_t backup = get32le(req + 0x10c);
		const uint8_t *data = req + 0x110;
		struct wv_gpfs_obj *o = NULL;
		int32_t err = 0;

		if (cnt > WV_LST_BUF - 0x110) {
			WV_DBG("  write too large cnt=%u max=%u\n",
			       cnt, (uint32_t)(WV_LST_BUF - 0x110));
			err = 22;
			cnt = 0;
		}
		pthread_mutex_lock(&g_wv_obj_lock);
		if (!err) {
			o = wv_gpfs_find(path);
			if (!o) {
				static uint8_t tmp[WV_GPFS_OBJ_SZ];
				uint32_t tl = 0;
				if (wv_gpfs_load_persist(path, tmp, sizeof(tmp),
							 &tl) == 0) {
					o = wv_gpfs_get_or_create(path);
					if (o) {
						memcpy(o->data, tmp, tl);
						o->len = tl;
					}
				}
			}
			if (!o)
				o = wv_gpfs_get_or_create(path);
			if (!o)
				err = 28; /* ENOSPC */
			else if (off < 0 ||
				 (uint32_t)off + cnt > WV_GPFS_OBJ_SZ)
				err = 27;
			else {
				if (backup && o->len > 0) {
					char bakpath[300];
					struct wv_gpfs_obj *b;
					snprintf(bakpath, sizeof(bakpath),
						 "%s.bak", path);
					b = wv_gpfs_find(bakpath);
					if (!b)
						b = wv_gpfs_get_or_create(bakpath);
					if (b) {
						memcpy(b->data, o->data, o->len);
						b->len = o->len;
						wv_gpfs_persist_write(bakpath, b);
					}
				}
				if ((uint32_t)off > o->len) {
					memset(o->data + o->len, 0,
					       (uint32_t)off - o->len);
					o->len = (uint32_t)off;
				}
				if ((uint32_t)off + cnt > o->len)
					o->len = (uint32_t)off + cnt;
				memcpy(o->data + off, data, cnt);
				wv_gpfs_persist_write(path, o);
			}
		}
		pthread_mutex_unlock(&g_wv_obj_lock);
		put32le(rsp, cmd);
		put32le(rsp + 4, (uint32_t)err);
		put32le(rsp + 8, err ? 0 : cnt);
		WV_DBG("  write off=%d cnt=%u backup=%u -> err=%d len=%u\n",
		       off, cnt, backup, err, o ? o->len : 0);
		return;
	}

	if (cmd == 2 || cmd == 6 || cmd == 10) { /* REMOVE */
		struct wv_gpfs_obj *o;
		int32_t err = 0;

		pthread_mutex_lock(&g_wv_obj_lock);
		o = wv_gpfs_find(path);
		if (!o) {
			if (wv_gpfs_persist_remove(path) != 0)
				err = 2;
		} else {
			o->used = 0;
			wv_gpfs_persist_remove(path);
		}
		pthread_mutex_unlock(&g_wv_obj_lock);
		put32le(rsp, cmd);
		put32le(rsp + 4, (uint32_t)err);
		WV_DBG("  remove -> err=%d\n", err);
		return;
	}

	if (cmd == 3 || cmd == 7 || cmd == 11) { /* RENAME */
		struct wv_gpfs_obj *o;
		int32_t err = 0;

		wv_copy_path(req + 4 + 256, to, sizeof(to));
		if (strncmp(to, "/persist/data/", 14) == 0)
			memmove(to, to + 14, strlen(to + 14) + 1);
		pthread_mutex_lock(&g_wv_obj_lock);
		o = wv_gpfs_find(path);
		if (!o) {
			if (wv_gpfs_persist_rename(path, to) != 0)
				err = 2;
		} else if (strlen(to) >= sizeof(g_wv_objs[0].path))
			err = 36; /* ENAMETOOLONG */
		else {
			snprintf(o->path, sizeof(o->path), "%s", to);
			wv_gpfs_persist_rename(path, to);
		}
		pthread_mutex_unlock(&g_wv_obj_lock);
		put32le(rsp, cmd);
		put32le(rsp + 4, (uint32_t)err);
		WV_DBG("  rename to=\"%s\" -> err=%d\n", to, err);
		return;
	}

	put32le(rsp, cmd);
	put32le(rsp + 4, 22);
	put32le(rsp + 8, 0);
	WV_DBG("  unsupported gpfs cmd=%u\n", cmd);
}

/* ---- RPMB forwarding to UFS BSG (SECURITY PROTOCOL OUT/IN) ---- */
static int wv_sg_io(const uint8_t *cdb, uint32_t cdb_len,
		    const void *dout, uint32_t dout_len,
		    void *din, uint32_t din_len)
{
	struct sg_io_v4 h = {0};
	uint8_t sense[96] = {0};
	int r;

	if (g_bsg_fd < 0)
		return -1;
	h.guard = 'Q';
	h.protocol = BSG_PROTOCOL_SCSI;
	h.subprotocol = BSG_SUB_PROTOCOL_SCSI_CMD;
	h.request_len = cdb_len;
	h.request = (uint64_t)(uintptr_t)cdb;
	h.max_response_len = sizeof(sense);
	h.response = (uint64_t)(uintptr_t)sense;
	h.dout_xfer_len = dout_len;
	h.dout_xferp = dout ? (uint64_t)(uintptr_t)dout : 0;
	h.din_xfer_len = din_len;
	h.din_xferp = din ? (uint64_t)(uintptr_t)din : 0;
	h.timeout = 10000;
	r = ioctl(g_bsg_fd, SG_IO, &h);
	if (r < 0)
		return -1;
	if (h.driver_status || h.transport_status || h.device_status)
		return -2;
	return 0;
}

static void wv_rpmb_clear_ua(void)
{
	uint8_t cdb[6] = {0x03, 0, 0, 0, 18, 0};
	uint8_t sense[18];
	wv_sg_io(cdb, sizeof(cdb), NULL, 0, sense, sizeof(sense));
}

static int wv_sg_io_cdb(uint8_t op, uint32_t len, const void *out, void *in,
			uint32_t in_len)
{
	uint8_t cdb[12] = {0};
	int r;

	cdb[0] = op;
	cdb[1] = 0xEC;
	cdb[2] = 0x00;
	cdb[3] = 0x01;
	cdb[6] = (len >> 24) & 0xff;
	cdb[7] = (len >> 16) & 0xff;
	cdb[8] = (len >> 8) & 0xff;
	cdb[9] = len & 0xff;
	r = wv_sg_io(cdb, sizeof(cdb), out, out ? len : 0, in,
		     in ? in_len : 0);
	if (r < 0) {
		wv_rpmb_clear_ua();
		r = wv_sg_io(cdb, sizeof(cdb), out, out ? len : 0, in,
			     in ? in_len : 0);
	}
	return r;
}

static int wv_rpmb_read_frames(const uint8_t *req_frames, uint32_t num_sec,
			       uint8_t *out, uint32_t out_cap,
			       uint32_t *out_len)
{
	uint32_t max_blk = 0x40;
	uint32_t chunks = (num_sec + max_blk - 1) / max_blk;
	uint32_t done = 0, idx;

	if (chunks < 1)
		chunks = 1;
	for (idx = 0; idx < chunks; idx++) {
		uint32_t chunk_sec = num_sec - idx * max_blk;
		const uint8_t *in_frame = req_frames + idx * 512;
		uint8_t cdb_out[12] = {0xB5, 0xEC, 0x00, 0x01, 0, 0, 0, 0,
				       0x02, 0, 0, 0};
		uint8_t cdb_in[12];
		uint32_t rsp_bytes;

		if (chunk_sec > max_blk)
			chunk_sec = max_blk;
		rsp_bytes = chunk_sec * 512;
		if (done + rsp_bytes > out_cap)
			return -1;
		if (wv_sg_io(cdb_out, sizeof(cdb_out), in_frame, 512, NULL, 0)) {
			wv_rpmb_clear_ua();
			if (wv_sg_io(cdb_out, sizeof(cdb_out), in_frame, 512,
				     NULL, 0))
				return -2;
		}
		memset(cdb_in, 0, sizeof(cdb_in));
		cdb_in[0] = 0xA2;
		cdb_in[1] = 0xEC;
		cdb_in[2] = 0x00;
		cdb_in[3] = 0x01;
		cdb_in[6] = (rsp_bytes >> 24) & 0xff;
		cdb_in[7] = (rsp_bytes >> 16) & 0xff;
		cdb_in[8] = (rsp_bytes >> 8) & 0xff;
		cdb_in[9] = rsp_bytes & 0xff;
		if (wv_sg_io(cdb_in, sizeof(cdb_in), NULL, 0, out + done,
			     rsp_bytes)) {
			wv_rpmb_clear_ua();
			if (wv_sg_io(cdb_in, sizeof(cdb_in), NULL, 0,
				     out + done, rsp_bytes))
				return -3;
		}
		done += rsp_bytes;
	}
	*out_len = done;
	return 0;
}

static int wv_rpmb_write_frames(const uint8_t *frames, uint32_t nframes,
				uint8_t *resp)
{
	uint8_t result_req[512];
	int r;
	uint32_t wc;
	uint16_t addr, bcnt, res, rt;

	memset(result_req, 0, sizeof(result_req));
	result_req[510] = 0x00;
	result_req[511] = 0x05; /* RPMB_RESULT_READ */
	WV_DBG("rpmb WRITE nframes=%u len=%u\n", nframes, nframes * 512);

	r = wv_sg_io_cdb(0xB5, nframes * 512, frames, NULL, 0);
	if (r < 0)
		return r;
	r = wv_sg_io_cdb(0xB5, 512, result_req, NULL, 0);
	if (r < 0)
		return r;
	r = wv_sg_io_cdb(0xA2, 512, NULL, resp, 512);
	if (r < 0)
		return r;

	wc = ((uint32_t)resp[500] << 24) | ((uint32_t)resp[501] << 16) |
	     ((uint32_t)resp[502] << 8) | resp[503];
	addr = ((uint16_t)resp[504] << 8) | resp[505];
	bcnt = ((uint16_t)resp[506] << 8) | resp[507];
	res = ((uint16_t)resp[508] << 8) | resp[509];
	rt = ((uint16_t)resp[510] << 8) | resp[511];
	WV_DBG("rpmb WRITE resp wc=%u addr=%#x bc=%u res=%#x rt=%#x\n",
	       wc, addr, bcnt, res, rt);
	return res == 0 ? 0 : -1;
}

static void wv_handle_rpmb(const uint8_t *req, uint8_t *rsp)
{
	uint32_t cmd = get32le(req);
	uint32_t a = get32le(req + 4);
	uint32_t b = get32le(req + 8);
	uint32_t off = get32le(req + 12);

	if (cmd == 0x101) { /* INIT */
		uint64_t size_512 = 0x8000;
		uint32_t max_blk = 0x40, dev = 9;
		WV_DBG("rpmb INIT sub=%u\n", a);
		if (a == 1) {
			put32le(rsp, cmd);
			put32le(rsp + 4, 1);
			put64le(rsp + 8, size_512);
			put32le(rsp + 16, max_blk);
		} else if (a == 0) {
			put32le(rsp, cmd);
			put32le(rsp + 4, 0);
			put32le(rsp + 8, (uint32_t)size_512);
			put32le(rsp + 12, max_blk);
			put32le(rsp + 16, dev);
		} else {
			put32le(rsp, cmd);
			put32le(rsp + 4, 0);
			put64le(rsp + 8, size_512);
			put32le(rsp + 16, max_blk);
			put32le(rsp + 20, dev);
		}
		return;
	}

	if (cmd == 0x102) { /* AUTH/READ */
		uint32_t num_sec = a;
		uint32_t chunks = (num_sec + 0x3f) / 0x40;
		uint32_t rlen = 0;
		int rr = -1;

		if (chunks < 1)
			chunks = 1;
		if (off >= 20 && off + chunks * 512 <= WV_LST_BUF &&
		    num_sec && 20 + num_sec * 512 <= WV_LST_BUF)
			rr = wv_rpmb_read_frames(req + off, num_sec, rsp + 20,
						 WV_LST_BUF - 20, &rlen);
		if (rr == 0) {
			WV_DBG("rpmb READ num=%u off=%u -> ok len=%u\n",
			       num_sec, off, rlen);
			put32le(rsp, cmd);
			put32le(rsp + 4, 0);
			put32le(rsp + 8, rlen);
			put32le(rsp + 12, 20);
		} else {
			WV_DBG("rpmb READ num=%u off=%u -> err %d\n",
			       num_sec, off, rr);
			put32le(rsp, cmd);
			put32le(rsp + 4, 0xffffffffu);
			put32le(rsp + 8, 0);
			put32le(rsp + 12, 20);
		}
		return;
	}

	if (cmd == 0x103) { /* AUTH/WRITE */
		uint32_t nframes = b / 512;
		uint32_t i;
		int ok = 1, wr = -1;

		if (nframes == 0)
			nframes = a;
		if (off < 20 || nframes == 0 ||
		    off + nframes * 512 > WV_LST_BUF)
			ok = 0;
		if (ok) {
			for (i = 0; i < nframes; i++) {
				const uint8_t *fr = req + off + i * 512;
				uint16_t addr = ((uint16_t)fr[504] << 8) |
						fr[505];
				int allow_fp = getenv("WV_ALLOW_FP_RPMB") &&
					strcmp(getenv("WV_ALLOW_FP_RPMB"), "0") != 0;
				if (addr != 0xb8 && addr != 0x3c0 &&
				    !(allow_fp && addr == 0x98)) {
					ok = 0;
					fprintf(stderr,
						"qcom-supplicant: refusing RPMB write to addr %#x (only _Alt @0xb8/0x3c0 allowed%s)\n",
						addr, allow_fp ? " + FP @0x98" : "");
					break;
				}
			}
		}
		if (ok)
			wr = wv_rpmb_write_frames(req + off, nframes,
						  rsp + 20);
		if (wr >= 0) {
			WV_DBG("rpmb WRITE nframes=%u -> ok\n", nframes);
			put32le(rsp, cmd);
			put32le(rsp + 4, 0);
			put32le(rsp + 8, 512);
			put32le(rsp + 12, 20);
		} else {
			WV_DBG("rpmb WRITE nframes=%u -> err %d\n", nframes, wr);
			put32le(rsp, cmd);
			put32le(rsp + 4, 0xffffffffu);
			put32le(rsp + 8, 0);
			put32le(rsp + 12, 20);
		}
		return;
	}

	WV_DBG("rpmb unsupported cmd=%#x a=%u b=%u off=%u\n", cmd, a, b, off);
	put32le(rsp, cmd);
	put32le(rsp + 4, 0xffffffffu);
	put32le(rsp + 8, 0);
	put32le(rsp + 12, 20);
}

static int serve_once(int fd)
{
	static uint8_t req[WV_LST_BUF];
	static uint8_t rsp[WV_LST_BUF];
	uint8_t rbuf[256];
	struct tee_iocl_supp_recv_arg *ra = (void *)rbuf;
	struct tee_ioctl_buf_data bd;
	uint32_t sid;
	int r;

	memset(rbuf, 0, sizeof(rbuf));
	memset(req, 0, sizeof(req));
	ra->num_params = 1;
	ra->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT;
	ra->params[0].a = (uint64_t)(uintptr_t)req;
	ra->params[0].b = sizeof(req);
	bd.buf_ptr = (uint64_t)(uintptr_t)rbuf;
	bd.buf_len = sizeof(*ra) + sizeof(struct tee_ioctl_param);
	r = ioctl(fd, TEE_IOC_SUPPL_RECV, &bd);
	if (r < 0) {
		if (errno == EINTR)
			return 0;
		fprintf(stderr, "qcom-supplicant: SUPPL_RECV failed: %s\n",
			strerror(errno));
		return -1;
	}
	sid = ra->func;
	memset(rsp, 0, sizeof(rsp));
	if (sid == WV_LST_GPFS)
		wv_handle_gpfs(req, rsp);
	else if (sid == WV_LST_RPMB)
		wv_handle_rpmb(req, rsp);
	else {
		uint32_t cmd = get32le(req);
		WV_DBG("unsupported listener id=%#x cmd=%#x\n", sid, cmd);
		put32le(rsp, cmd);
		put32le(rsp + 4, 0xffffffffu);
		put32le(rsp + 8, 0);
	}

	{
		uint8_t sbuf[256];
		struct tee_iocl_supp_send_arg *sa = (void *)sbuf;
		struct tee_ioctl_buf_data sbd;

		memset(sbuf, 0, sizeof(sbuf));
		sa->ret = 0;
		sa->num_params = 1;
		sa->params[0].attr = TEE_IOCTL_PARAM_ATTR_TYPE_UBUF_OUTPUT;
		sa->params[0].a = (uint64_t)(uintptr_t)rsp;
		sa->params[0].b = sizeof(rsp);
		sbd.buf_ptr = (uint64_t)(uintptr_t)sbuf;
		sbd.buf_len = sizeof(*sa) + sizeof(struct tee_ioctl_param);
		if (ioctl(fd, TEE_IOC_SUPPL_SEND, &sbd) < 0) {
			fprintf(stderr, "qcom-supplicant: SUPPL_SEND failed: %s\n",
				strerror(errno));
			return -1;
		}
	}
	return 0;
}

int main(int argc, char **argv)
{
	const char *path;
	const char *gpfs_dir;
	int fd;

	path = argc > 1 ? argv[1] : getenv("WV_TEE_PRIV_PATH");
	if (!path || !*path)
		path = "/dev/teepriv0";
	gpfs_dir = getenv("WV_QCOM_GPFS_DIR");
	if (gpfs_dir && *gpfs_dir)
		mkdir(gpfs_dir, 0755);

	g_bsg_fd = open("/dev/bsg/0:0:0:49476", O_RDWR | O_CLOEXEC);
	if (g_bsg_fd < 0)
		g_bsg_fd = open("/dev/bsg/ufs-bsg0", O_RDWR | O_CLOEXEC);
	if (g_bsg_fd < 0) {
		fprintf(stderr,
			"qcom-supplicant: warning: cannot open RPMB BSG device: %s\n",
			strerror(errno));
	} else {
		wv_rpmb_clear_ua();
	}

	fd = open(path, O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		fprintf(stderr, "qcom-supplicant: cannot open %s: %s\n",
			path, strerror(errno));
		return 1;
	}
	fprintf(stderr, "qcom-supplicant: serving %s (gpfs=%s, bsg=%s)\n",
		path, (gpfs_dir && *gpfs_dir) ? gpfs_dir : "in-memory",
		g_bsg_fd >= 0 ? "ok" : "missing");

	while (serve_once(fd) == 0)
		;
	close(fd);
	if (g_bsg_fd >= 0)
		close(g_bsg_fd);
	return 1;
}

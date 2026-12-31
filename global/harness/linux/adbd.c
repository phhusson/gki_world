// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal unauthenticated adbd for the gki_world initramfs.
 *
 * Speaks just enough of the ADB wire protocol over a FunctionFS gadget
 * (see the "ffs.adb" function created by init.c) for the stock host
 * tools: `adb shell`, `adb exec-out` and `adb push`/`adb pull`.
 *
 * Deliberately much smaller than AOSP adbd: no AUTH (we answer CNXN
 * directly), no forwarding, no screencopy.  The ACM shell and the
 * host heartbeat in init.c remain the recovery path; if this daemon
 * dies, only adb stops working.
 *
 * Services: shell (v1 raw/pty and v2), exec: (raw), sync: (v1),
 * tcpip: (enable a TCP listener for wireless adb).
 * Unknown services are refused with CLSE.
 *
 * Besides the FunctionFS transport, the same packet/service engine
 * can run as a TCP listener (`gkiw-adbd --tcp [port]`).  It listens on
 * the port from /run/adbd-tcp.port (written by the `tcpip:` service),
 * else from the local opt-in marker /etc/gkiw/adb-tcp (default 5555
 * when the marker is empty), else stays idle.  The TCP transport is a
 * separate process from the USB FunctionFS instance so unplugging USB
 * (FFS_DISABLE) never disturbs an active wireless session.
 *
 * For host-side testing without a gadget, set GKIW_ADBD_FDS="a,b,c"
 * to pass already-open ep0/ep1/ep2 fds (e.g. socketpairs) and
 * GKIW_ADBD_SHELL=/bin/sh to override the shell binary.
 */

#define _GNU_SOURCE

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pty.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>

#define MAX_PAYLOAD_ADVERTISE (256 * 1024)
#define MAX_PAYLOAD_HARD (1024 * 1024)
#define CHUNK (32 * 1024)
#define MAX_SERVICES 8
#define MAX_DEST_LEN 8192
#define SYNC_MAXPATH 8192

#define FFS_DIR_DEFAULT "/dev/usb-ffs/adb"
#define TCP_CONTROL_PATH "/run/adbd-tcp.port"
#define TCP_MARKER_PATH "/etc/gkiw/adb-tcp"
#define TCP_DEFAULT_PORT 5555

/* ADB packet commands, as little-endian fourccs on the wire. */
#define PKT_CNXN 0x4e584e43u /* 'CNXN' */
#define PKT_AUTH 0x48545541u /* 'AUTH' */
#define PKT_OPEN 0x4e45504fu /* 'OPEN' */
#define PKT_OKAY 0x59414b4fu /* 'OKAY' */
#define PKT_CLSE 0x45534c43u /* 'CLSE' */
#define PKT_WRTE 0x45545257u /* 'WRTE' */

/* Sync protocol ids. */
#define SYNC_OKAY 0x59414b4fu
#define SYNC_FAIL 0x4c494146u
#define SYNC_STAT 0x54415453u
#define SYNC_LIST 0x5453494cu
#define SYNC_DENT 0x544e4544u
#define SYNC_SEND 0x444e4553u
#define SYNC_RECV 0x56434552u
#define SYNC_DATA 0x41544144u
#define SYNC_DONE 0x454e4f44u
#define SYNC_QUIT 0x54495551u

/* Shell v2 packet ids. */
enum {
	SH_OUT_STDIN = 0,
	SH_OUT_STDOUT = 1,
	SH_OUT_STDERR = 2,
	SH_OUT_EXIT = 3,
	SH_OUT_CLOSE_STDIO = 4,
	SH_OUT_WINDOWSIZE = 5,
};

static int adbd_log_fd = -1;
static int adbd_kmsg_fd = -1;
static int adbd_kmsg_disabled = -1;

static void logmsg(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int len;

	va_start(ap, fmt);
	len = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (len <= 0)
		return;
	if (len >= (int)sizeof(buf))
		len = sizeof(buf) - 1;

	/*
	 * Log to /adbd.log (or GKIW_ADBD_LOG_PATH) and /dev/kmsg (unless
	 * GKIW_ADBD_NO_KMSG=1). Keep call sites sparse: per-packet logging
	 * stalls the loop.
	 */
	if (adbd_log_fd < 0) {
		const char *path = getenv("GKIW_ADBD_LOG_PATH");

		if (!path || !*path)
			path = "/adbd.log";
		adbd_log_fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
	}
	if (adbd_log_fd >= 0) {
		ssize_t ignored = write(adbd_log_fd, buf, len);

		(void)ignored;
	}
	if (adbd_kmsg_disabled < 0) {
		const char *v = getenv("GKIW_ADBD_NO_KMSG");

		adbd_kmsg_disabled = (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
	}
	if (!adbd_kmsg_disabled) {
		/* Mirror to the kernel log so the ACM console `dmesg`
		 * command shows adbd's view when adb itself is down.
		 * Nonblocking: never let logging stall the main loop. */
		if (adbd_kmsg_fd < 0)
			adbd_kmsg_fd = open("/dev/kmsg",
					    O_WRONLY | O_NONBLOCK | O_CLOEXEC);
		if (adbd_kmsg_fd >= 0) {
			ssize_t ignored = write(adbd_kmsg_fd, buf, len);

			(void)ignored;
		}
	}
}

static void put_le16(unsigned char *p, uint16_t v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
}

static void put_le32(unsigned char *p, uint32_t v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

static uint32_t get_le32(const unsigned char *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ADB wire data_checksum is the simple byte-sum of the payload
 * (verified on the wire: host CNXN data_checksum=0x5b44 is the
 * sum, not CRC32; a CRC32 here made adbd reject every CNXN/OPEN
 * as "bad checksum" and the transport dropped after CNXN). */
static uint32_t payload_cksum(const unsigned char *p, size_t len)
{
	uint32_t sum = 0;

	while (len--)
		sum += *p++;
	return sum;
}

static int write_all(int fd, const void *buf, size_t len)
{
	const unsigned char *p = buf;

	while (len) {
		ssize_t n = write(fd, p, len);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (n == 0)
			return -1;
		p += n;
		len -= n;
	}
	return 0;
}

static void set_nonblock(int fd, bool on)
{
	int flags = fcntl(fd, F_GETFL, 0);

	if (flags < 0)
		return;
	if (on)
		flags |= O_NONBLOCK;
	else
		flags &= ~O_NONBLOCK;
	fcntl(fd, F_SETFL, flags);
}

/* ------------------------------------------------------------------ */
/* FunctionFS setup                                                    */
/* ------------------------------------------------------------------ */

static int ep0_fd = -1, ep_out_fd = -1, ep_in_fd = -1;
static int ep_pipe[2] = { -1, -1 };
static bool ext_fds;	/* ep fds provided by the caller (tests) */
static bool ep_broken;	/* a write to ep_in or read of ep_out failed */
static bool enabled;	/* FUNCTIONFS_ENABLE seen / TCP client active */
static bool got_cnx;
static uint32_t peer_max_payload = 4096;
static uint32_t next_local_id = 1;

/* TCP transport mode (`gkiw-adbd --tcp`). */
static bool tcp_mode;
static int tcp_listen_fd = -1;
static int tcp_client_fd = -1;
static int tcp_arg_port;
static int tcp_bound_port;
static time_t tcp_retry_at;

static char ep_out_path[256], ep_in_path[256], ep0_path[256];

/*
 * Reader-thread <-> main-thread synchronisation.
 *
 * ep_rx_gen is bumped by transport_reset() before it drains
 * ep_pipe; the reader thread tags each chunk with the generation
 * it was read under and drops any bytes that straddle a reset.
 * Without this, bytes the reader had already consumed from ep_out
 * (or was just about to write) land in the pipe *after* the reset
 * drain and the main loop reassembles them mid-packet: observed
 * as "bad checksum" storms mixing two packets after rapid
 * exec-out churn, with the transport never converging.
 * ep_pipe writes are non-blocking and serialised with the reset
 * drain by ep_pipe_lock, so the reader can neither block while
 * holding the lock nor feed stale bytes past a drain.
 * ep_fd_lock serialises ep_out/ep_in open/close between the
 * reader thread and the main thread (ensure_eps_open is called
 * from both).
 */
static volatile unsigned int ep_rx_gen;
/* Resync carry-over tail; protected by ep_pipe_lock. */
static unsigned char ep_hold[24];
static size_t ep_hold_len;
/* Set on every transport reset: the reader scans incoming bytes
 * for the next plausible packet header (resync) instead of
 * forwarding them blindly, so stale bytes still queued in the
 * endpoint at reset time cannot splice the new stream. */
static volatile bool ep_rx_resync;
/* CNXN stall watchdog: if the endpoint is enabled but no packet
 * bytes arrive for a few seconds (reader stuck in a read that
 * never completes, observed at enumeration when the host's
 * first CNXN transfers race gadget enable), force a transport
 * reset so we re-send our banner and the host re-sends CNXN,
 * instead of wedging until the host gives up offline. */
static time_t ep_enabled_at;
static time_t ep_last_rx;

static pthread_mutex_t ep_fd_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ep_enable_cond = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t ep_pipe_lock = PTHREAD_MUTEX_INITIALIZER;

static void ensure_eps_open(void)
{
	if (ext_fds)
		return;
	pthread_mutex_lock(&ep_fd_lock);
	if (ep_out_fd < 0) {
		ep_out_fd = open(ep_out_path, O_RDONLY | O_NONBLOCK);
		if (ep_out_fd < 0)
			logmsg("open %s: %s\n", ep_out_path, strerror(errno));
	}
	if (ep_in_fd < 0) {
		ep_in_fd = open(ep_in_path, O_WRONLY | O_NONBLOCK);
		/* ep_in stays nonblocking: send_packet polls with a timeout. */
		if (ep_in_fd < 0)
			logmsg("open %s: %s\n", ep_in_path, strerror(errno));
	}
	pthread_mutex_unlock(&ep_fd_lock);
}

/*
 * FFS synchronous reads queue a URB and wait for completion regardless
 * of O_NONBLOCK (and epfiles have no .poll), so a blocking reader thread
 * forwards ep_out bytes into ep_pipe for the main loop to poll.
 */
/* True if p starts exactly on an ADB packet boundary (used to
 * rescue a fresh post-reset CNXN chunk that straddled a reset). */
static bool looks_like_packet_start(const unsigned char *p, size_t len)
{
	uint32_t cmd;

	if (len < 24)
		return false;
	cmd = get_le32(p);
	switch (cmd) {
	case PKT_CNXN:
	case PKT_AUTH:
	case PKT_OPEN:
	case PKT_OKAY:
	case PKT_CLSE:
	case PKT_WRTE:
		break;
	default:
		return false;
	}
	if (get_le32(p + 20) != ~cmd)
		return false;
	return get_le32(p + 12) <= MAX_PAYLOAD_ADVERTISE;
}

/*
 * Single reader thread: read a transfer, then (under
 * ep_pipe_lock) resync-scan and forward it to the pipe the
 * main loop polls.  Note: a host transfer arriving in the
 * turnaround window between one read returning and the next
 * being queued can still be dropped by the musb/FFS layer
 * (observed as spliced packets: OPEN header followed directly
 * by the next OPEN header, payload lost).  Multi-threaded
 * variants (producer/consumer ring, dual readers) were tried
 * and measured worse (CNXN ordering stalls); the generation
 * drop + resync scan below bounds the damage to the affected
 * packet and lets the transport converge on the next header
 * instead of wedging until the host restarts.
 */
static void *ep_reader_main(void *arg)
{
	unsigned char buf[8192 + 24];

	(void)arg;
	for (;;) {
		ssize_t n;
		int fd;
		unsigned int gen;
		unsigned char *data;
		size_t total;

		pthread_mutex_lock(&ep_fd_lock);
		while (!enabled && !ext_fds)
			pthread_cond_wait(&ep_enable_cond, &ep_fd_lock);
		fd = ep_out_fd;
		pthread_mutex_unlock(&ep_fd_lock);
		if (fd < 0) {
			ensure_eps_open();
			pthread_mutex_lock(&ep_fd_lock);
			fd = ep_out_fd;
			pthread_mutex_unlock(&ep_fd_lock);
			if (fd < 0) {
				usleep(50000);
				continue;
			}
		}
		gen = __atomic_load_n(&ep_rx_gen, __ATOMIC_ACQUIRE);
		/* Leave 24B headroom so a carried resync tail can be
		 * prepended in the same buffer under ep_pipe_lock. */
		n = read(fd, buf + 24, sizeof(buf) - 24);
		if (n > 0) {
			size_t off = 0;

			pthread_mutex_lock(&ep_pipe_lock);
			if (ep_hold_len) {
				memmove(buf + ep_hold_len, buf + 24, (size_t)n);
				memcpy(buf, ep_hold, ep_hold_len);
				total = ep_hold_len + (size_t)n;
				data = buf;
			} else {
				total = (size_t)n;
				data = buf + 24;
			}
			ep_hold_len = 0;
			if (ep_rx_resync || gen != __atomic_load_n(&ep_rx_gen,
								   __ATOMIC_ACQUIRE)) {
				/* Post-reset resync: stale bytes may still
				 * be queued in the endpoint, and a chunk
				 * read may straddle the reset.  Scan for
				 * the next plausible packet header and
				 * forward from there; drop everything
				 * before it.  A header straddling chunks
				 * is carried over in ep_hold[]. */
				size_t cand;

				for (cand = 0; cand + 24 <= total; cand++) {
					if (looks_like_packet_start(data + cand,
								    total - cand))
						break;
				}
				if (cand + 24 > total) {
					size_t keep = total < 23 ? total : 23;

					memcpy(ep_hold, data + total - keep, keep);
					ep_hold_len = keep;
					pthread_mutex_unlock(&ep_pipe_lock);
					continue;
				}
				if (cand) {
					logmsg("reader: resync dropped %zu stale bytes\n",
					       cand);
					memmove(data, data + cand, total - cand);
					total -= cand;
				}
				ep_rx_resync = false;
				gen = __atomic_load_n(&ep_rx_gen,
						      __ATOMIC_ACQUIRE);
			}
			while (off < total) {
				ssize_t w;

				if (gen != __atomic_load_n(&ep_rx_gen,
							   __ATOMIC_ACQUIRE)) {
					logmsg("reader: drop %zu stale bytes at reset\n",
					       total - off);
					ep_rx_resync = true;
					off = total;
					break;
				}
				/* ep_pipe write end is O_NONBLOCK: this
				 * never sleeps while holding the lock. */
				w = write(ep_pipe[1], data + off, total - off);
				if (w > 0) {
					off += w;
					continue;
				}
				if (w < 0 && errno == EINTR)
					continue;
				if (w < 0 && (errno == EAGAIN ||
					      errno == EWOULDBLOCK)) {
					pthread_mutex_unlock(&ep_pipe_lock);
					usleep(1000);
					pthread_mutex_lock(&ep_pipe_lock);
					continue;
				}
				logmsg("reader: pipe write error %s, drop %zu\n",
				       strerror(errno), total - off);
				break;	/* real error: drop the chunk */
			}
			pthread_mutex_unlock(&ep_pipe_lock);
			continue;
		}
		if (n < 0 && errno == EINTR)
			continue;
		/* Read failed (notably every read before
		 * FUNCTIONFS_ENABLE, and any transfer on a stale
		 * description): close and reopen on the next loop
		 * pass.  Empirically a fresh ep_out description
		 * also unsticks reads that would otherwise stall
		 * on a reused fd after a short packet. */
		pthread_mutex_lock(&ep_pipe_lock);
		ep_hold_len = 0;	/* stream interrupted: drop carried tail */
		pthread_mutex_unlock(&ep_pipe_lock);
		pthread_mutex_lock(&ep_fd_lock);
		if (ep_out_fd == fd) {
			close(fd);
			ep_out_fd = -1;
		}
		pthread_mutex_unlock(&ep_fd_lock);
		usleep(50000);
	}
	return NULL;
}

/*
 * Descriptors: FUNCTIONFS_DESCRIPTORS_MAGIC_V2 header with FS, HS and SS
 * sets (interface + bulk OUT ep1 + bulk IN ep2, plus SS endpoint companion
 * descriptors for USB 3.x UDCs), then the strings.
 */
static int write_descriptors(void)
{
	static unsigned char descs[12 + 12 + 2 * (9 + 7 + 7) + (9 + 7 + 6 + 7 + 6)];
	static const char iface_name[] = "ADB Interface";
	static unsigned char strs[16 + 2 + sizeof(iface_name)];
	size_t off = 0;
	int rates[3] = { 64, 512, 1024 }; /* FS, HS, SS wMaxPacketSize */
	int i;

	put_le32(descs + off, 3);			/* magic V2 */
	off += 4;
	put_le32(descs + off, sizeof(descs));		/* length */
	off += 4;
	put_le32(descs + off, 1 | 2 | 4);		/* HAS_FS | HAS_HS | HAS_SS */
	off += 4;
	put_le32(descs + off, 3);			/* fs_count */
	off += 4;
	put_le32(descs + off, 3);			/* hs_count */
	off += 4;
	put_le32(descs + off, 5);			/* ss_count */
	off += 4;

	for (i = 0; i < 3; i++) {
		/* interface descriptor */
		descs[off++] = 9;
		descs[off++] = 4;	/* USB_DT_INTERFACE */
		descs[off++] = 0;	/* bInterfaceNumber */
		descs[off++] = 0;	/* bAlternateSetting */
		descs[off++] = 2;	/* bNumEndpoints */
		descs[off++] = 0xff;	/* bInterfaceClass: vendor */
		descs[off++] = 0x42;	/* bInterfaceSubClass: adb */
		descs[off++] = 0x01;	/* bInterfaceProtocol */
		descs[off++] = 1;	/* iInterface */
		/* OUT endpoint (ep1) */
		descs[off++] = 7;
		descs[off++] = 5;	/* USB_DT_ENDPOINT */
		descs[off++] = 0x01;
		descs[off++] = 2;	/* bulk */
		put_le16(descs + off, rates[i]);
		off += 2;
		descs[off++] = 0;
		if (i == 2) {
			/* SS endpoint companion (ep1) */
			descs[off++] = 6;
			descs[off++] = 0x30;	/* USB_DT_SS_ENDPOINT_COMP */
			descs[off++] = 0;	/* bMaxBurst */
			descs[off++] = 0;	/* bmAttributes */
			put_le16(descs + off, 0);
			off += 2;
		}
		/* IN endpoint (ep2) */
		descs[off++] = 7;
		descs[off++] = 5;
		descs[off++] = 0x82;
		descs[off++] = 2;
		put_le16(descs + off, rates[i]);
		off += 2;
		descs[off++] = 0;
		if (i == 2) {
			/* SS endpoint companion (ep2) */
			descs[off++] = 6;
			descs[off++] = 0x30;	/* USB_DT_SS_ENDPOINT_COMP */
			descs[off++] = 0;	/* bMaxBurst */
			descs[off++] = 0;	/* bmAttributes */
			put_le16(descs + off, 0);
			off += 2;
		}
	}

	put_le32(strs, 2);				/* strings magic */
	put_le32(strs + 4, sizeof(strs));
	put_le32(strs + 8, 1);				/* str_count */
	put_le32(strs + 12, 1);				/* lang_count */
	/* language headers follow: code is after the 16-byte header */
	put_le16(strs + 16, 0x0409);
	memcpy(strs + 18, iface_name, sizeof(iface_name));

	if (write_all(ep0_fd, descs, sizeof(descs)) < 0) {
		logmsg("write descriptors: %s\n", strerror(errno));
		return -1;
	}
	if (write_all(ep0_fd, strs, sizeof(strs)) < 0) {
		logmsg("write strings: %s\n", strerror(errno));
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* Packet I/O                                                          */
/* ------------------------------------------------------------------ */

static unsigned char rx_packet[24 + MAX_PAYLOAD_ADVERTISE];
static size_t rx_have;
static uint32_t rx_cmd, rx_arg0, rx_arg1, rx_len;
static bool rx_got_header;

/*
 * USB write deadline enforcement.
 *
 * FFS data endpoints have no .poll op (only ep0 does), so poll()
 * on ep_in always reports ready instantly.  Worse, a synchronous
 * FFS write() does not return EAGAIN when the host stops
 * draining: the kernel queues one URB and sleeps in
 * wait_for_completion_interruptible() until the host reads it
 * or the endpoint is disabled.  A poll()+deadline loop in
 * userspace therefore never regains control — the main loop
 * wedges inside write() forever (no ep0 events, no input, no
 * heartbeats; observed under concurrent exec-out load).
 *
 * Fix: a watchdog thread owns the current packet deadline and,
 * on expiry, sends SIGUSR1 to the main thread.  The handler is
 * installed without SA_RESTART, so the blocked FFS write
 * returns -EINTR (the kernel dequeues the URB) and the caller
 * marks the transport broken.  The 50 ms tick also bounds the
 * EAGAIN/poll busy case on socketpair-style fds.
 */
#define EP_WRITE_TIMEOUT_SEC 5

static pthread_t ep_wr_main_thread;
static pthread_mutex_t ep_wr_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ep_wr_cond;
static bool ep_wr_active;
static struct timespec ep_wr_deadline;

static bool ts_reached(const struct timespec *a, const struct timespec *b)
{
	return a->tv_sec > b->tv_sec ||
	       (a->tv_sec == b->tv_sec && a->tv_nsec >= b->tv_nsec);
}

static void ep_wr_timeout_sig(int sig)
{
	(void)sig;
}

static void *ep_wr_watchdog_main(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&ep_wr_lock);
	for (;;) {
		struct timespec now, dl;

		while (!ep_wr_active)
			pthread_cond_wait(&ep_wr_cond, &ep_wr_lock);

		dl = ep_wr_deadline;
		pthread_cond_timedwait(&ep_wr_cond, &ep_wr_lock, &dl);
		clock_gettime(CLOCK_MONOTONIC, &now);
		if (ep_wr_active && ts_reached(&now, &ep_wr_deadline)) {
			/* Disarm until ep_wr_begin() sets a new deadline,
			 * avoiding a spin if the main thread takes a moment
			 * to notice EINTR. */
			ep_wr_active = false;
			pthread_mutex_unlock(&ep_wr_lock);
			pthread_kill(ep_wr_main_thread, SIGUSR1);
			pthread_mutex_lock(&ep_wr_lock);
		}
	}
	pthread_mutex_unlock(&ep_wr_lock);
	return NULL;
}

static void ep_wr_begin(const struct timespec *deadline)
{
	pthread_mutex_lock(&ep_wr_lock);
	ep_wr_deadline = *deadline;
	ep_wr_active = true;
	pthread_cond_signal(&ep_wr_cond);
	pthread_mutex_unlock(&ep_wr_lock);
}

static void ep_wr_end(void)
{
	pthread_mutex_lock(&ep_wr_lock);
	ep_wr_active = false;
	pthread_mutex_unlock(&ep_wr_lock);
}

static int ep_write_all(int fd, const unsigned char *buf, size_t len,
			const struct timespec *deadline)
{
	size_t off = 0;
	int ret = 0;

	ep_wr_begin(deadline);
	while (off < len) {
		struct pollfd p = { .fd = fd, .events = POLLOUT };
		struct timespec now;
		ssize_t n;

		clock_gettime(CLOCK_MONOTONIC, &now);
		if (ts_reached(&now, deadline)) {
			logmsg("usb write deadline (%zu/%zu)\n", off, len);
			errno = ETIMEDOUT;
			ret = -1;
			break;
		}
		/* FFS poll() always says ready; this only bounds the
		 * socketpair/test-fd case.  The write below is what
		 * the watchdog signal interrupts on real FFS. */
		if (poll(&p, 1, 100) < 0 && errno != EINTR) {
			ret = -1;
			break;
		}
		n = write(fd, buf + off, len - off);
		if (n < 0) {
			if (errno == EINTR) {
				/* Watchdog interrupt (or another
				 * signal): loop re-checks the deadline. */
				continue;
			}
			if (errno == EAGAIN || errno == EWOULDBLOCK) {
				usleep(10000);
				continue;
			}
			ret = -1;
			break;
		}
		if (n == 0) {
			usleep(10000);
			continue;
		}
		off += n;
	}
	ep_wr_end();
	return ret;
}

static int send_packet(uint32_t cmd, uint32_t arg0, uint32_t arg1,
		       const void *payload, uint32_t len)
{
	unsigned char hdr[24];
	const unsigned char *p = payload;
	uint32_t cksum;
	struct timespec deadline;

	if (ep_in_fd < 0 || ep_broken)
		return -1;
	cksum = payload_cksum(p, len);

	put_le32(hdr, cmd);
	put_le32(hdr + 4, arg0);
	put_le32(hdr + 8, arg1);
	put_le32(hdr + 12, len);
	put_le32(hdr + 16, cksum);
	put_le32(hdr + 20, ~cmd);

	/* One deadline for header+payload: a stalled host must not
	 * stack a fresh timeout per fragment. */
	clock_gettime(CLOCK_MONOTONIC, &deadline);
	deadline.tv_sec += EP_WRITE_TIMEOUT_SEC;
	if (ep_write_all(ep_in_fd, hdr, sizeof(hdr), &deadline) ||
	    (len && ep_write_all(ep_in_fd, p, len, &deadline))) {
		logmsg("usb write len %u: %s\n", len, strerror(errno));
		ep_broken = true;
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* TCP listener                                                        */
/* ------------------------------------------------------------------ */

static void transport_reset(bool link_down);

static int tcp_read_port_file(const char *path, int empty_default)
{
	char buf[32];
	char *end;
	ssize_t n;
	long v;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n < 0)
		return -2;
	buf[n] = '\0';
	{
		char *p = buf;

		while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')
			p++;
		if (!*p)
			return empty_default;
		errno = 0;
		v = strtol(p, &end, 10);
		if (errno || end == p || v < 0 || v > 65535)
			return -2;
	}
	return (int)v;
}

static const char *tcp_control_path(void)
{
	const char *p = getenv("GKIW_ADBD_TCP_CONTROL");

	return (p && *p) ? p : TCP_CONTROL_PATH;
}

static volatile sig_atomic_t tcp_recheck;
static int tcp_inotify_fd = -1;
static int sig_pipe[2] = { -1, -1 };

static void wake_sig_pipe(void)
{
	if (sig_pipe[1] >= 0) {
		char b = 1;
		ssize_t r = write(sig_pipe[1], &b, 1);
		(void)r;
	}
}

static void tcp_recheck_sig(int sig)
{
	(void)sig;
	tcp_recheck = 1;
	wake_sig_pipe();
}

static void child_exit_sig(int sig)
{
	(void)sig;
	wake_sig_pipe();
}

static void tcp_pid_path(char *buf, size_t sz)
{
	snprintf(buf, sz, "%s.pid", tcp_control_path());
}

static void tcp_write_pid(void)
{
	char path[160], buf[32];
	int fd, n;

	mkdir("/run", 0755);
	tcp_pid_path(path, sizeof(path));
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return;
	n = snprintf(buf, sizeof(buf), "%d\n", (int)getpid());
	if (write(fd, buf, (size_t)n) < 0) {
		/* best-effort */
	}
	close(fd);
}

static void tcp_notify_daemon(void)
{
	char path[160], buf[32];
	ssize_t n;
	long pid;
	int fd;

	tcp_pid_path(path, sizeof(path));
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return;
	buf[n] = '\0';
	pid = strtol(buf, NULL, 10);
	if (pid > 1)
		kill((pid_t)pid, SIGUSR2);
}

static void tcp_init_inotify(void)
{
	char dir[160];
	const char *path = tcp_control_path();
	const char *slash = strrchr(path, '/');
	int fd;

	fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	if (fd < 0)
		return;
	if (slash && slash > path) {
		size_t len = (size_t)(slash - path);

		if (len >= sizeof(dir))
			len = sizeof(dir) - 1;
		memcpy(dir, path, len);
		dir[len] = '\0';
	} else {
		strcpy(dir, ".");
	}
	mkdir(dir, 0755);
	if (inotify_add_watch(fd, dir, IN_MOVED_TO | IN_CLOSE_WRITE |
				       IN_CREATE | IN_DELETE) < 0) {
		close(fd);
		return;
	}
	tcp_inotify_fd = fd;
}

static int tcp_desired_port(void)
{
	int p;

	/* A tcpip:<port> (or usb:) request overrides the boot marker. */
	p = tcp_read_port_file(tcp_control_path(), -2);
	if (p >= 0)
		return p;
	if (tcp_arg_port > 0)
		return tcp_arg_port;
	p = tcp_read_port_file(TCP_MARKER_PATH, TCP_DEFAULT_PORT);
	if (p >= 0)
		return p;
	return 0;
}

static void tcp_write_control_port(int port)
{
	char buf[32];
	char tmp[128];
	const char *path = tcp_control_path();
	int n, fd;

	if (port < 0)
		return;
	mkdir("/run", 0755);
	snprintf(tmp, sizeof(tmp), "%s.%d.tmp", path, (int)getpid());
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0) {
		logmsg("tcp: cannot write %s: %s\n", tmp, strerror(errno));
		return;
	}
	n = snprintf(buf, sizeof(buf), "%d\n", port);
	if (write(fd, buf, n) != n)
		logmsg("tcp: write %s failed: %s\n", tmp, strerror(errno));
	close(fd);
	if (rename(tmp, path))
		logmsg("tcp: rename %s: %s\n", path, strerror(errno));
	else
		tcp_notify_daemon();
}

static int tcp_open_listener(int port)
{
	struct sockaddr_in sa;
	int fd, one = 1;

	fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		logmsg("tcp: socket: %s\n", strerror(errno));
		return -1;
	}
	setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_ANY);
	sa.sin_port = htons((uint16_t)port);
	if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		logmsg("tcp: bind port %d: %s\n", port, strerror(errno));
		close(fd);
		return -1;
	}
	if (listen(fd, 4) < 0) {
		logmsg("tcp: listen: %s\n", strerror(errno));
		close(fd);
		return -1;
	}
	set_nonblock(fd, true);
	logmsg("tcp: listening on port %d\n", port);
	return fd;
}

static void tcp_update_listener(void)
{
	static time_t last_check;
	time_t now = time(NULL);
	bool force = tcp_recheck != 0;
	int want, nfd;

	tcp_recheck = 0;
	if (!force && now == last_check && (!tcp_retry_at || now < tcp_retry_at))
		return;
	last_check = now;
	want = tcp_desired_port();
	if (want == tcp_bound_port) {
		tcp_retry_at = 0;
		return;
	}
	if (!force && now < tcp_retry_at)
		return;
	if (want <= 0) {
		if (tcp_client_fd >= 0)
			transport_reset(false);
		if (tcp_listen_fd >= 0)
			close(tcp_listen_fd);
		tcp_listen_fd = -1;
		tcp_bound_port = 0;
		tcp_retry_at = 0;
		logmsg("tcp: listener disabled\n");
		return;
	}
	/* Bind the new port before dropping the old listener. */
	nfd = tcp_open_listener(want);
	if (nfd < 0) {
		tcp_retry_at = now + 5;
		return;
	}
	if (tcp_listen_fd >= 0)
		close(tcp_listen_fd);
	tcp_listen_fd = nfd;
	tcp_bound_port = want;
	tcp_retry_at = 0;
}

static void tcp_accept_clients(void)
{
	for (;;) {
		struct sockaddr_in peer;
		socklen_t plen = sizeof(peer);
		int fd = accept4(tcp_listen_fd, (struct sockaddr *)&peer,
				 &plen, SOCK_NONBLOCK | SOCK_CLOEXEC);

		if (fd < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EAGAIN || errno == EWOULDBLOCK)
				break;
			logmsg("tcp: accept: %s\n", strerror(errno));
			break;
		}
		if (tcp_client_fd >= 0) {
			logmsg("tcp: rejecting extra client\n");
			close(fd);
			continue;
		}
		transport_reset(false);
		tcp_client_fd = fd;
		ep_out_fd = ep_in_fd = fd;
		{
			int one = 1;

			setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one,
				   sizeof(one));
		}
		enabled = true;
		ep_enabled_at = time(NULL);
		ep_last_rx = ep_enabled_at;
		logmsg("tcp: client connected from %s:%u\n",
		       inet_ntoa(peer.sin_addr), (unsigned)ntohs(peer.sin_port));
	}
}

/* ------------------------------------------------------------------ */
/* Services                                                            */
/* ------------------------------------------------------------------ */

enum svc_kind {
	SVC_SHELL,
	SVC_EXEC,
	SVC_SYNC,
};

enum sync_state {
	SYNC_REQ,	/* waiting for id+len */
	SYNC_SEND_HDR,	/* waiting for DATA/DONE frame header */
	SYNC_SEND_DATA,	/* streaming DATA payload into the file */
};

struct service {
	bool used;
	bool closing;		/* we sent CLSE, waiting for the peer's */
	enum svc_kind kind;
	uint32_t local_id, remote_id;

	/* shell/exec child */
	pid_t pid;
	bool child_exited;
	int exit_status;
	int fd_in;		/* write to child (may == fd_out) */
	int fd_out;		/* read from child */
	int fd_err;		/* read from child stderr, -1 = merged */
	bool out_eof, err_eof;
	time_t eof_since;	/* first EOF seen (for the kill timeout) */
	bool v2;
	bool is_pty;
	unsigned char *inbuf;	/* host -> daemon queue (front consumed) */
	size_t in_len, in_cap;
	/* v2 inbound frame parser */
	int v2_state;		/* 0 = header, 1 = body */
	int v2_cmd;
	uint32_t v2_remaining;
	bool stdin_closed;

	/* sync */
	enum sync_state sync_state;
	int sync_fd;
	uint32_t sync_data_remaining;
};

static struct service services[MAX_SERVICES];

static struct service *find_service_by_local(uint32_t local_id)
{
	int i;

	for (i = 0; i < MAX_SERVICES; i++)
		if (services[i].used && services[i].local_id == local_id)
			return &services[i];
	return NULL;
}

static int svc_send_wrte(struct service *svc, const void *payload, uint32_t len)
{
	int ret;

	ret = send_packet(PKT_WRTE, svc->local_id, svc->remote_id,
			  payload, len);
	return ret;
}

static void svc_append(struct service *svc, const unsigned char *data, size_t len)
{
	if (svc->in_len + len > svc->in_cap) {
		size_t cap = svc->in_cap ? svc->in_cap : 8192;

		while (cap < svc->in_len + len)
			cap *= 2;
		svc->inbuf = realloc(svc->inbuf, cap);
		if (!svc->inbuf) {
			logmsg("oom queueing %zu bytes\n", len);
			return;
		}
		svc->in_cap = cap;
	}
	memcpy(svc->inbuf + svc->in_len, data, len);
	svc->in_len += len;
}

static void svc_consume(struct service *svc, size_t n)
{
	if (n > svc->in_len)
		n = svc->in_len;
	memmove(svc->inbuf, svc->inbuf + n, svc->in_len - n);
	svc->in_len -= n;
}

/* Flush queued host input to the child stdin.  Returns bytes written. */
static ssize_t svc_flush_child(struct service *svc)
{
	ssize_t n;

	if (svc->fd_in < 0 || svc->stdin_closed || !svc->in_len)
		return 0;
	n = write(svc->fd_in, svc->inbuf, svc->in_len);
	if (n < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return 0;
		/* EIO on a dead pty: drop the input */
		if (errno == EIO) {
			svc->in_len = 0;
			return 0;
		}
		return -1;
	}
	svc_consume(svc, n);
	return n;
}

static void kill_child(struct service *svc)
{
	if (svc->pid > 0 && !svc->child_exited) {
		kill(svc->pid, SIGKILL);
		if (waitpid(svc->pid, NULL, WNOHANG) == 0) {
			/* reap properly; SIGKILL makes this quick */
			waitpid(svc->pid, NULL, 0);
		}
		svc->child_exited = true;
		svc->pid = -1;
	}
}

static void destroy_service(struct service *svc)
{
	if (svc->used)
		logmsg("destroy svc kind=%d id=%u pid=%d out_eof=%d child_exited=%d\n", svc->kind, svc->local_id, (int)svc->pid, svc->out_eof, svc->child_exited);
	if (!svc->used)
		return;
	kill_child(svc);
	if (svc->fd_out >= 0 && svc->fd_out != svc->fd_in)
		close(svc->fd_out);
	if (svc->fd_err >= 0)
		close(svc->fd_err);
	if (svc->fd_in >= 0)
		close(svc->fd_in);
	free(svc->inbuf);
	if (svc->sync_fd >= 0)
		close(svc->sync_fd);
	memset(svc, 0, sizeof(*svc));
	svc->fd_in = svc->fd_out = svc->fd_err = svc->sync_fd = -1;
	svc->pid = -1;
}

static void send_cnx(void);

static void transport_reset(bool link_down)
{
	int i;
	bool was_enabled = enabled;

	/* Invalidate reader-thread chunks read under the old
	 * generation *before* draining the pipe, so no pre-reset
	 * bytes can be forwarded into the new stream (see the
	 * ep_rx_gen comment at its definition). */
	__atomic_add_fetch(&ep_rx_gen, 1, __ATOMIC_SEQ_CST);
	ep_rx_resync = true;
	ep_last_rx = time(NULL);

	for (i = 0; i < MAX_SERVICES; i++)
		destroy_service(&services[i]);
	got_cnx = false;
	rx_have = 0;
	rx_got_header = false;
	peer_max_payload = 4096;
	if (tcp_mode) {
		if (tcp_client_fd >= 0)
			close(tcp_client_fd);
		tcp_client_fd = -1;
		ep_out_fd = ep_in_fd = -1;
		enabled = false;
		ep_broken = false;
		return;
	}
	if (!ext_fds) {
		pthread_mutex_lock(&ep_fd_lock);
		if (ep_in_fd >= 0)
			close(ep_in_fd);
		ep_in_fd = -1;
		pthread_mutex_unlock(&ep_fd_lock);
		/* ep_out_fd stays open: the reader thread owns it.  Drop any
		 * pipe bytes buffered before the reset.  Serialised
		 * with the reader's writes by ep_pipe_lock; the reader
		 * rechecks ep_rx_gen under the same lock, so bytes it
		 * writes after this drain belong to the new stream. */
		if (ep_pipe[0] >= 0) {
			unsigned char dump[4096];

			pthread_mutex_lock(&ep_pipe_lock);
			while (read(ep_pipe[0], dump, sizeof(dump)) > 0)
				;
			pthread_mutex_unlock(&ep_pipe_lock);
		}
	}
	/*
	 * Local errors (write timeout, bad packet) do not disable
	 * the gadget function: the host may reconnect without a new
	 * SET_INTERFACE, so no fresh FUNCTIONFS_ENABLE will arrive.
	 * Keep listening on ep_out (reader thread owns it) and
	 * reopen ep_in on the same still-enabled endpoint; the
	 * host's next CNXN re-establishes the session.  Only an
	 * ep0 DISABLE/UNBIND means the link is really down.
	 */
	if (link_down) {
		enabled = false;
	} else {
		enabled = was_enabled;
		if (!ext_fds && enabled)
			ensure_eps_open();
	}
	ep_broken = false;
	/*
	 * The host sent its CNXN long ago (possibly into the pipe
	 * we just drained) and will not re-send it on this transport
	 * connection.  Re-announce ourselves so the host's reader
	 * sees a valid packet and re-handshakes; if it was mid-way
	 * through the aborted packet it will checksum-fail, drop
	 * the transport and reconnect, which also converges here.
	 */
	if (!link_down && was_enabled && !ext_fds && ep_in_fd >= 0) {
		logmsg("transport reset: re-sending CNXN\n");
		send_cnx();
	}
}

/* ------------------------------------------------------------------ */
/* Child spawning (shell / exec)                                       */
/* ------------------------------------------------------------------ */

static void close_fds_above(int maxkeep)
{
	int fd, maxfd = sysconf(_SC_OPEN_MAX);

	if (maxfd < 0 || maxfd > 65536)
		maxfd = 65536;
	for (fd = maxkeep + 1; fd < maxfd; fd++)
		close(fd);
}

static void set_child_env(const char *term)
{
	setenv("PATH", "/bin:/usr/bin:/sbin:/usr/sbin", 1);
	setenv("HOME", "/", 1);
	setenv("USER", "root", 1);
	setenv("LOGNAME", "root", 1);
	setenv("SHELL", "/bin/sh", 1);
	if (term && *term)
		setenv("TERM", term, 1);
	else if (!getenv("TERM"))
		setenv("TERM", "xterm", 1);
}

/* Runs in the child.  mode: 0 = interactive sh, 1 = sh -c cmd */
static void exec_the_shell(int mode, const char *cmd)
{
	const char *env_shell = getenv("GKIW_ADBD_SHELL");
	int lfd = open("/adbd.log", O_WRONLY | O_CREAT | O_APPEND, 0644);

	if (lfd >= 0) {
		char b[128];
		int n = snprintf(b, sizeof(b), "child: exec mode=%d cmd='%s'\n",
				 mode, cmd ? cmd : "");

		if (n > 0) {
			ssize_t ignored;

			if (n >= (int)sizeof(b))
				n = sizeof(b) - 1;
			ignored = write(lfd, b, n);
			(void)ignored;
		}
		close(lfd);
	}

	if (env_shell && *env_shell) {
		if (mode)
			execl(env_shell, "sh", "-c", cmd, (char *)NULL);
		else
			execl(env_shell, "sh", (char *)NULL);
	}
	if (mode)
		execl("/bin/busybox", "busybox", "sh", "-c", cmd, (char *)NULL);
	else
		execl("/bin/busybox", "busybox", "sh", "-i", (char *)NULL);
	if (mode)
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
	else
		execl("/bin/sh", "sh", "-i", (char *)NULL);
	if (mode)
		execl("/usr/bin/busybox", "busybox", "sh", "-c", cmd,
		      (char *)NULL);
	else
		execl("/usr/bin/busybox", "busybox", "sh", "-i", (char *)NULL);
	_exit(127);
}

/*
 * Spawn the shell child.  pty!=0: one pty fd for stdio.
 * !pty: socketpair for stdin/stdout; separate_pair!=0 also gives a
 * socketpair for stderr.  Returns 0 on success.
 */
static int spawn_child(struct service *svc, bool pty, bool separate_err,
		       bool interactive, const char *cmd, const char *term)
{
	int mode = interactive ? 0 : 1;

	if (pty) {
		struct winsize ws;
		char *slave_name;
		int master, slave;
		pid_t pid;

		master = posix_openpt(O_RDWR | O_NOCTTY);
		if (master < 0)
			return -1;
		if (grantpt(master) || unlockpt(master)) {
			close(master);
			return -1;
		}
		slave_name = ptsname(master);
		slave = open(slave_name, O_RDWR | O_NOCTTY);
		if (slave < 0) {
			close(master);
			return -1;
		}
		memset(&ws, 0, sizeof(ws));
		ws.ws_row = 24;
		ws.ws_col = 80;
		ioctl(master, TIOCSWINSZ, &ws);

		pid = fork();
		if (pid == 0) {
			close(master);
			setsid();
			ioctl(slave, TIOCSCTTY, 0);
			dup2(slave, 0);
			dup2(slave, 1);
			dup2(slave, 2);
			close_fds_above(2);
			set_child_env(term);
			exec_the_shell(mode, cmd);
		}
		close(slave);
		if (pid < 0) {
			close(master);
			return -1;
		}
		set_nonblock(master, true);
		logmsg("spawned pty pid=%d fd=%d\n", pid, master);
		svc->pid = pid;
		svc->fd_in = svc->fd_out = master;
		svc->fd_err = -1;
		svc->is_pty = true;
		return 0;
	}

	{
		int sv[2], se[2] = { -1, -1 };
		pid_t pid;

		if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv))
			return -1;
		if (separate_err && socketpair(AF_UNIX, SOCK_STREAM, 0, se)) {
			close(sv[0]);
			close(sv[1]);
			return -1;
		}
		pid = fork();
		if (pid == 0) {
			setsid();
			dup2(sv[1], 0);
			dup2(sv[1], 1);
			dup2(se[1] >= 0 ? se[1] : sv[1], 2);
			close_fds_above(2);
			set_child_env(term);
			exec_the_shell(mode, cmd);
		}
		close(sv[1]);
		if (se[1] >= 0)
			close(se[1]);
		if (pid < 0) {
			close(sv[0]);
			if (se[0] >= 0)
				close(se[0]);
			return -1;
		}
		set_nonblock(sv[0], true);
		logmsg("spawned pid=%d fd_out=%d\n", pid, sv[0]);
		svc->pid = pid;
		svc->fd_in = svc->fd_out = sv[0];
		svc->fd_err = se[0];
		svc->is_pty = false;
		return 0;
	}
}

/* Send child output to the host, v2-framed if needed. */
static void svc_child_output(struct service *svc, int is_err,
			     const unsigned char *data, uint32_t len)
{
	static unsigned char frame[5 + CHUNK];
	uint32_t off;

	if (!svc->v2) {
		svc_send_wrte(svc, data, len);
		return;
	}
	off = 0;
	while (off < len) {
		uint32_t n = len - off;

		if (n > CHUNK)
			n = CHUNK;
		frame[0] = is_err ? SH_OUT_STDERR : SH_OUT_STDOUT;
		put_le32(frame + 1, n);
		memcpy(frame + 5, data + off, n);
		if (svc_send_wrte(svc, frame, 5 + n))
			return;
		off += n;
	}
}

/* Close a shell/exec stream: EXIT frame in v2, then CLSE. */
static void finish_service(struct service *svc)
{
	bool alive = svc->used;

	if (svc->v2 && svc->kind == SVC_SHELL) {
		unsigned char payload[5 + 4];

		payload[0] = SH_OUT_EXIT;
		put_le32(payload + 1, 4);
		put_le32(payload + 5, (uint32_t)svc->exit_status);
		svc_send_wrte(svc, payload, sizeof(payload));
	}
	if (alive && !svc->closing) {
		send_packet(PKT_CLSE, svc->local_id, svc->remote_id, NULL, 0);
		svc->closing = true;
	}
	/* The peer replies CLSE; destroy now, children are rewritten
	 * by kill_child inside destroy_service. */
	destroy_service(svc);
}

/*
 * Feed queued host input into the service.  For shell/exec this
 * forwards to the child (after v2 de-framing); for sync it runs the
 * sync state machine.  Returns false if the service was destroyed.
 */
static bool process_service_input(struct service *svc)
{
	if (svc->kind == SVC_SYNC) {
		/* handled by sync_machine below via include order */
		return true;
	}
	if (!svc->v2) {
		svc_flush_child(svc);
		return svc->used;
	}
	/* v2 framing: [id byte][le32 len][payload] */
	for (;;) {
		if (svc->v2_state == 0) {
			if (svc->in_len < 5)
				return svc->used;
			svc->v2_cmd = svc->inbuf[0];
			svc->v2_remaining = get_le32(svc->inbuf + 1);
			svc_consume(svc, 5);
			svc->v2_state = 1;
			continue;
		}
		if (svc->v2_cmd == SH_OUT_STDIN) {
			size_t n = svc->v2_remaining < svc->in_len ?
				   svc->v2_remaining : svc->in_len;

			if (n) {
				ssize_t w = svc->fd_in >= 0 && !svc->stdin_closed ?
					    write(svc->fd_in, svc->inbuf, n) : (ssize_t)n;

				if (w < 0) {
					if (errno != EAGAIN && errno != EINTR)
						w = n; /* drop on EIO etc. */
					else
						return svc->used; /* retry when writable */
				}
				svc_consume(svc, w);
				svc->v2_remaining -= w;
			}
			if (svc->v2_remaining)
				return svc->used;
			svc->v2_state = 0;
			continue;
		}
		if (svc->v2_cmd == SH_OUT_WINDOWSIZE) {
			char text[64];
			struct winsize ws;
			int rows, cols, xpix, ypix;

			if (svc->in_len < svc->v2_remaining)
				return svc->used;
			if (svc->v2_remaining >= sizeof(text))
				svc->v2_remaining = sizeof(text) - 1;
			memcpy(text, svc->inbuf, svc->v2_remaining);
			text[svc->v2_remaining] = '\0';
			svc_consume(svc, svc->v2_remaining);
			svc->v2_remaining = 0;
			svc->v2_state = 0;
			if (sscanf(text, "%d,%d,%d,%d", &rows, &cols,
				   &xpix, &ypix) == 4 && svc->fd_out >= 0) {
				memset(&ws, 0, sizeof(ws));
				ws.ws_row = rows;
				ws.ws_col = cols;
				ws.ws_xpixel = xpix;
				ws.ws_ypixel = ypix;
				ioctl(svc->fd_out, TIOCSWINSZ, &ws);
			}
			continue;
		}
		/* CLOSE_STDIO and anything else: discard the payload. */
		if (svc->v2_cmd == SH_OUT_CLOSE_STDIO && !svc->stdin_closed) {
			svc->stdin_closed = true;
			if (svc->fd_out >= 0 && !svc->is_pty)
				shutdown(svc->fd_out, SHUT_WR);
		}
		{
			size_t n = svc->v2_remaining < svc->in_len ?
				   svc->v2_remaining : svc->in_len;

			svc_consume(svc, n);
			svc->v2_remaining -= n;
			if (svc->v2_remaining)
				return svc->used;
			svc->v2_state = 0;
		}
	}
}

/* ------------------------------------------------------------------ */
/* Sync service                                                        */
/* ------------------------------------------------------------------ */

static void sync_status(struct service *svc, uint32_t id, const char *msg)
{
	unsigned char payload[8 + 512];
	uint32_t msglen = msg ? strlen(msg) : 0;

	if (msglen > 500)
		msglen = 500;
	put_le32(payload, id);
	put_le32(payload + 4, msglen);
	if (msglen)
		memcpy(payload + 8, msg, msglen);
	svc_send_wrte(svc, payload, 8 + msglen);
}

static void sync_fail_close(struct service *svc, const char *msg)
{
	logmsg("sync: %s\n", msg);
	sync_status(svc, SYNC_FAIL, msg);
	send_packet(PKT_CLSE, svc->local_id, svc->remote_id, NULL, 0);
	destroy_service(svc);
}

/* Process sync input.  Returns false if the service was destroyed. */
static bool sync_machine(struct service *svc)
{
	static unsigned char chunkbuf[8 + CHUNK];

	for (;;) {
		if (svc->sync_state == SYNC_REQ) {
			uint32_t id, len;
			char path[SYNC_MAXPATH + 1];

			if (svc->in_len < 8)
				return true;
			id = get_le32(svc->inbuf);
			len = get_le32(svc->inbuf + 4);
			if (len > SYNC_MAXPATH) {
				sync_fail_close(svc, "path too long");
				return false;
			}
			if (svc->in_len < 8 + len)
				return true;
			memcpy(path, svc->inbuf + 8, len);
			path[len] = '\0';
			svc_consume(svc, 8 + len);

			if (id == SYNC_QUIT) {
				send_packet(PKT_CLSE, svc->local_id,
					    svc->remote_id, NULL, 0);
				destroy_service(svc);
				return false;
			} else if (id == SYNC_STAT) {
				struct stat st;
				unsigned char reply[16];

				memset(reply, 0, sizeof(reply));
				put_le32(reply, SYNC_STAT);
				if (!lstat(path, &st)) {
					put_le32(reply + 4, (uint32_t)st.st_mode);
					put_le32(reply + 8, (uint32_t)st.st_size);
					put_le32(reply + 12, (uint32_t)st.st_mtime);
				}
				svc_send_wrte(svc, reply, sizeof(reply));
			} else if (id == SYNC_LIST) {
				unsigned char reply[20 + 256];
				struct dirent *de;
				DIR *dir = opendir(path[0] ? path : ".");

				if (dir) {
					while ((de = readdir(dir)) != NULL) {
						struct stat st;
						char full[SYNC_MAXPATH + 256];
						size_t nlen;

						if (!strcmp(de->d_name, ".") ||
						    !strcmp(de->d_name, ".."))
							continue;
						if (path[0] && strcmp(path, "."))
							snprintf(full, sizeof(full),
								 "%.*s/%s",
								 SYNC_MAXPATH - 1,
								 path, de->d_name);
						else
							snprintf(full, sizeof(full), "%s", de->d_name);
						if (lstat(full, &st))
							memset(&st, 0, sizeof(st));
						nlen = strlen(de->d_name);
						if (nlen >= 256)
							continue;
						put_le32(reply, SYNC_DENT);
						put_le32(reply + 4, (uint32_t)st.st_mode);
						put_le32(reply + 8, (uint32_t)st.st_size);
						put_le32(reply + 12, (uint32_t)st.st_mtime);
						put_le32(reply + 16, nlen);
						memcpy(reply + 20, de->d_name, nlen);
						svc_send_wrte(svc, reply, 20 + nlen);
						if (ep_broken)
							break;
					}
					closedir(dir);
				}
				put_le32(reply, SYNC_DONE);
				put_le32(reply + 4, 0);
				svc_send_wrte(svc, reply, 8);
			} else if (id == SYNC_SEND) {
				char *comma = strrchr(path, ',');
				unsigned long mode = 0644;
				int fd;

				if (comma && comma[1]) {
					*comma = '\0';
					mode = strtoul(comma + 1, NULL, 10);
				}
				fd = open(path, O_WRONLY | O_CREAT | O_TRUNC,
					  0644);
				if (fd < 0) {
					char msg[256];

					snprintf(msg, sizeof(msg),
						 "cannot create %.180s: %.48s",
						 path, strerror(errno));
					sync_fail_close(svc, msg);
					return false;
				}
				fchmod(fd, mode & 07777);
				svc->sync_fd = fd;
				svc->sync_state = SYNC_SEND_HDR;
			} else if (id == SYNC_RECV) {
				struct stat st;
				int fd = open(path, O_RDONLY);
				uint32_t done_time = 0;

				if (fd < 0 || fstat(fd, &st) || S_ISDIR(st.st_mode)) {
					char msg[256];

					snprintf(msg, sizeof(msg),
						 "cannot open %.180s: %.48s", path,
						 fd < 0 ? strerror(errno) :
						 "is a directory");
					if (fd >= 0)
						close(fd);
					sync_fail_close(svc, msg);
					return false;
				}
				done_time = (uint32_t)st.st_mtime;
				for (;;) {
					ssize_t n = read(fd, chunkbuf + 8, CHUNK);

					if (n < 0) {
						if (errno == EINTR)
							continue;
						break;
					}
					if (n == 0)
						break;
					put_le32(chunkbuf, SYNC_DATA);
					put_le32(chunkbuf + 4, n);
					svc_send_wrte(svc, chunkbuf, 8 + n);
					if (ep_broken)
						break;
				}
				close(fd);
				put_le32(chunkbuf, SYNC_DONE);
				put_le32(chunkbuf + 4, done_time);
				svc_send_wrte(svc, chunkbuf, 8);
				if (ep_broken)
					return svc->used;
			} else {
				sync_fail_close(svc, "unknown sync request");
				return false;
			}
			continue;
		}

		if (svc->sync_state == SYNC_SEND_HDR) {
			uint32_t id, len;

			if (svc->in_len < 8)
				return true;
			id = get_le32(svc->inbuf);
			len = get_le32(svc->inbuf + 4);
			if (id == SYNC_DATA) {
				svc_consume(svc, 8);
				svc->sync_data_remaining = len;
				svc->sync_state = SYNC_SEND_DATA;
				continue;
			}
			if (id == SYNC_DONE) {
				struct timespec times[2];

				svc_consume(svc, 8);
				if (len) {
					times[0].tv_sec = len;
					times[0].tv_nsec = 0;
					times[1] = times[0];
					futimens(svc->sync_fd, times);
				}
				close(svc->sync_fd);
				svc->sync_fd = -1;
				svc->sync_state = SYNC_REQ;
				sync_status(svc, SYNC_OKAY, NULL);
				continue;
			}
			sync_fail_close(svc, "expected DATA/DONE");
			return false;
		}

		/* SYNC_SEND_DATA */
		if (!svc->in_len)
			return true;
		{
			size_t n = svc->sync_data_remaining < svc->in_len ?
				   svc->sync_data_remaining : svc->in_len;
			ssize_t w = write(svc->sync_fd, svc->inbuf, n);

			if (w < 0) {
				if (errno == EINTR)
					continue;
				sync_fail_close(svc, "write failed");
				return false;
			}
			svc_consume(svc, w);
			svc->sync_data_remaining -= w;
			if (!svc->sync_data_remaining)
				svc->sync_state = SYNC_SEND_HDR;
		}
	}
}

/* ------------------------------------------------------------------ */
/* Service creation from OPEN                                          */
/* ------------------------------------------------------------------ */

static struct service *alloc_service(void)
{
	int i;

	for (i = 0; i < MAX_SERVICES; i++) {
		if (!services[i].used) {
			memset(&services[i], 0, sizeof(services[i]));
			services[i].used = true;
			services[i].fd_in = services[i].fd_out =
				services[i].fd_err = services[i].sync_fd = -1;
			services[i].pid = -1;
			services[i].local_id = next_local_id++;
			logmsg("alloc svc slot %d id=%u\n", i, services[i].local_id);
			return &services[i];
		}
	}
	return NULL;
}

static struct service *open_service(const char *dest, uint32_t remote_id)
{
	struct service *svc = alloc_service();

	if (!svc)
		return NULL;
	svc->remote_id = remote_id;

	if (!strncmp(dest, "tcpip:", 6)) {
		char *end = NULL;
		char cmd[128];
		long port = strtol(dest + 6, &end, 10);

		if (dest[6] && end && !*end && port >= 1 && port <= 65535) {
			tcp_write_control_port((int)port);
			snprintf(cmd, sizeof(cmd),
				 "echo 'restarting in TCP mode port: %ld'",
				 port);
			svc->kind = SVC_EXEC;
			if (spawn_child(svc, false, false, false, cmd, NULL)) {
				logmsg("tcpip spawn failed: %s\n",
				       strerror(errno));
				destroy_service(svc);
				return NULL;
			}
			logmsg("open tcpip: %ld\n", port);
			return svc;
		}
		destroy_service(svc);
		return NULL;
	}
	if (!strcmp(dest, "usb:") || !strcmp(dest, "usb")) {
		tcp_write_control_port(0);
		svc->kind = SVC_EXEC;
		if (spawn_child(svc, false, false, false,
				"echo 'restarting in USB mode'", NULL)) {
			logmsg("usb service spawn failed: %s\n",
			       strerror(errno));
			destroy_service(svc);
			return NULL;
		}
		logmsg("open usb service\n");
		return svc;
	}

	if (!strcmp(dest, "sync:")) {
		svc->kind = SVC_SYNC;
		svc->sync_state = SYNC_REQ;
		logmsg("open sync\n");
		return svc;
	}

	if (!strncmp(dest, "exec:", 5)) {
		const char *cmd = dest + 5;

		svc->kind = SVC_EXEC;
		if (spawn_child(svc, false, false, false, cmd, NULL)) {
			logmsg("exec spawn failed: %s\n", strerror(errno));
			destroy_service(svc);
			return NULL;
		}
		logmsg("open exec: %s\n", cmd);
		return svc;
	}

	if (!strncmp(dest, "logcat", 6) &&
	    (dest[6] == '\0' || dest[6] == ':' || dest[6] == ' ')) {
		/* adb logcat: stream the kernel log (-d = dump and exit). */
		const char *cmd = strstr(dest, "-d") ? "dmesg" : "cat /dev/kmsg";

		svc->kind = SVC_EXEC;
		if (spawn_child(svc, false, false, false, cmd, NULL)) {
			logmsg("logcat spawn failed: %s\n", strerror(errno));
			destroy_service(svc);
			return NULL;
		}
		logmsg("open logcat: %s\n", cmd);
		return svc;
	}

	if (!strncmp(dest, "shell", 5) &&
	    (dest[5] == '\0' || dest[5] == ':' || dest[5] == ',')) {
		char buf[MAX_DEST_LEN + 1];
		char *cmd, *p, *term = NULL;
		bool want_pty = false, want_raw = false;

		snprintf(buf, sizeof(buf), "%s", dest);
		svc->kind = SVC_SHELL;

		/* "[,tokens]:command" */
		cmd = strchr(buf, ':');
		if (cmd) {
			*cmd++ = '\0';
		} else {
			cmd = (char *)"";
		}
		p = buf + 5; /* skip "shell" */
		while (p && *p == ',') {
			char *comma = strchr(p + 1, ',');
			size_t tlen = comma ? (size_t)(comma - (p + 1)) :
					      strlen(p + 1);
			char tok[128];

			if (tlen >= sizeof(tok))
				tlen = sizeof(tok) - 1;
			memcpy(tok, p + 1, tlen);
			tok[tlen] = '\0';
			if (!strcmp(tok, "v2"))
				svc->v2 = true;
			else if (!strcmp(tok, "pty"))
				want_pty = true;
			else if (!strcmp(tok, "raw"))
				want_raw = true;
			else if (!strncmp(tok, "TERM=", 5))
				term = strdup(tok + 5);
			p = comma;
		}

		{
			bool interactive = (cmd[0] == '\0');
			bool pty = want_pty ||
				   (!want_raw && interactive);

			if (spawn_child(svc, pty, svc->v2 && !pty,
					interactive, cmd, term)) {
				logmsg("shell spawn failed: %s\n",
				       strerror(errno));
				free(term);
				destroy_service(svc);
				return NULL;
			}
		}
		free(term);
		logmsg("open shell v2=%d pty=%d cmd='%s'\n", svc->v2,
		       svc->is_pty, cmd);
		return svc;
	}

	destroy_service(svc);
	return NULL;
}

/* ------------------------------------------------------------------ */
/* Packet dispatch                                                     */
/* ------------------------------------------------------------------ */

static int read_dt_raw(const char *suffix, char *buf, size_t size)
{
	static const char *roots[] = {
		"/proc/device-tree/",
		"/sys/firmware/devicetree/base/",
	};
	unsigned int i;

	for (i = 0; i < sizeof(roots) / sizeof(roots[0]); i++) {
		char path[256];
		int fd, n;

		snprintf(path, sizeof(path), "%s%s", roots[i], suffix);
		fd = open(path, O_RDONLY);
		if (fd < 0)
			continue;
		n = read(fd, buf, size - 1);
		close(fd);
		if (n > 0) {
			buf[n] = '\0';
			return n;
		}
	}
	return -1;
}

/*
 * ADB CNXN properties cannot contain ';', NUL or newlines.  Board tokens
 * are restricted to [A-Za-z0-9._-]; the model may keep spaces (adb host
 * displays them as underscores).
 */
static void sanitize_prop(const char *src, char *dst, size_t size,
			  bool allow_space)
{
	size_t out = 0;

	for (; *src && out + 1 < size; src++) {
		unsigned char c = (unsigned char)*src;

		if (!c)
			break;
		if (allow_space) {
			if (c == ';' || c == '\n' || c == '\r' || c == '\t')
				c = ' ';
			if (c < 0x20 || c > 0x7e)
				c = '_';
			if (c == ' ' && (out == 0 || dst[out - 1] == ' '))
				continue;
		} else if (!isalnum(c) && c != '.' && c != '_' && c != '-') {
			c = '_';
		}
		dst[out++] = (char)c;
	}
	while (out > 0 && (allow_space ? dst[out - 1] == ' ' :
			   dst[out - 1] == '_'))
		out--;
	dst[out] = '\0';
}

static void board_strings(char *product, size_t product_size,
			  char *device, size_t device_size,
			  char *model, size_t model_size,
			  char *manufacturer, size_t manufacturer_size)
{
	const char *v;
	char raw[1024];

	product[0] = device[0] = model[0] = manufacturer[0] = '\0';

	if ((v = getenv("GKIW_ADBD_PRODUCT")) && *v)
		sanitize_prop(v, product, product_size, false);
	if ((v = getenv("GKIW_ADBD_DEVICE")) && *v)
		sanitize_prop(v, device, device_size, false);
	if ((v = getenv("GKIW_ADBD_MODEL")) && *v)
		sanitize_prop(v, model, model_size, true);
	if ((v = getenv("GKIW_ADBD_MANUFACTURER")) && *v)
		sanitize_prop(v, manufacturer, manufacturer_size, false);

	if (!product[0] || !device[0] || !manufacturer[0]) {
		if (read_dt_raw("compatible", raw, sizeof(raw)) > 0) {
			char *comma = strchr(raw, ',');
			char *board = raw;

			if (comma) {
				*comma = '\0';
				board = comma + 1;
				if (!manufacturer[0])
					sanitize_prop(raw, manufacturer,
						      manufacturer_size, false);
			}
			if (!product[0])
				sanitize_prop(board, product, product_size,
					      false);
			if (!device[0])
				sanitize_prop(board, device, device_size,
					      false);
		}
	}
	if (!model[0] && read_dt_raw("model", raw, sizeof(raw)) > 0)
		sanitize_prop(raw, model, model_size, true);

	if (!product[0] && device[0])
		snprintf(product, product_size, "%s", device);
	if (!device[0] && product[0])
		snprintf(device, device_size, "%s", product);
	if (!product[0])
		snprintf(product, product_size, "gkiw");
	if (!device[0])
		snprintf(device, device_size, "gkiw");
	if (!model[0])
		snprintf(model, model_size, "gki_world Linux");
	if (!manufacturer[0])
		snprintf(manufacturer, manufacturer_size, "gki_world");
}

static void send_cnx(void)
{
	static char banner[1024];
	char product[128], device[128], model[128], manufacturer[128];
	const char *serial = getenv("GKIW_ADBD_SERIAL");

	if (serial && !*serial)
		serial = NULL;
	board_strings(product, sizeof(product), device, sizeof(device),
		      model, sizeof(model), manufacturer, sizeof(manufacturer));
	snprintf(banner, sizeof(banner),
		     "device::ro.product.name=%s;"
		     "ro.product.model=%s;"
		     "ro.product.device=%s;"
		     "ro.product.manufacturer=%s;"
		     "ro.debuggable=1;"
		     "features=shell_v2,cmd,logcat;",
		     product, model, device, manufacturer);
	if (serial) {
		size_t len = strlen(banner);

		snprintf(banner + len, sizeof(banner) - len,
			 "ro.serialno=%s;", serial);
	}
	got_cnx = true;
	send_packet(PKT_CNXN, 0x01000000, MAX_PAYLOAD_ADVERTISE,
		    banner, strlen(banner) + 1);
}

static void handle_packet(uint32_t cmd, uint32_t arg0, uint32_t arg1,
			  const unsigned char *payload, uint32_t len)
{
	struct service *svc;

	/*
	 * No auto-stamp here: the watchdog heartbeat is driven only by
	 * the explicit host pet loop (`adb exec-out /bin/pet-wdt`), so
	 * losing the host (unplug, server death) reliably stops stamps
	 * and lets init's watchdog_daemon reboot the device.
	 */
	if (cmd == PKT_CNXN) {
		int i;

		/* A fresh CNXN means the previous session is gone. */
		for (i = 0; i < MAX_SERVICES; i++)
			destroy_service(&services[i]);
		peer_max_payload = arg1;
		if (peer_max_payload < 4096)
			peer_max_payload = 4096;
		if (peer_max_payload > MAX_PAYLOAD_HARD)
			peer_max_payload = MAX_PAYLOAD_HARD;
		logmsg("CNXN version=%08x max=%u\n", arg0, peer_max_payload);
		send_cnx();
		return;
	}
	if (cmd == PKT_AUTH || cmd == PKT_OKAY) {
		/* unauthenticated daemon; host flow-control acks ignored */
		return;
	}
	if (!got_cnx)
		return;

	switch (cmd) {
	case PKT_OPEN: {
		char dest[MAX_DEST_LEN + 1];
		uint32_t n = len;

		if (n > MAX_DEST_LEN)
			n = MAX_DEST_LEN;
		memcpy(dest, payload, n);
		dest[n] = '\0';

		svc = open_service(dest, arg0);
		if (!svc) {
			logmsg("open rejected: %s\n", dest);
			send_packet(PKT_CLSE, 0, arg0, NULL, 0);
			return;
		}
		send_packet(PKT_OKAY, svc->local_id, arg0, NULL, 0);
		break;
	}
	case PKT_WRTE: {
		bool is_sync;

		svc = find_service_by_local(arg1);
		if (!svc) {
			send_packet(PKT_CLSE, 0, arg0, NULL, 0);
			return;
		}
		svc_append(svc, payload, len);
		is_sync = svc->kind == SVC_SYNC;
		/* OKAY before processing: a sync RECV runs a whole
		 * transfer below, and the host must not be waiting on
		 * this OKAY to read the DATA that follows.  If the
		 * processing destroys the service (QUIT, FAIL) it
		 * sends its own CLSE. */
		send_packet(PKT_OKAY, svc->local_id, arg0, NULL, 0);
		if (ep_broken)
			return;	/* transport reset at top of main loop */
		if (is_sync)
			sync_machine(svc);
		else
			process_service_input(svc);
		break;
	}
	case PKT_CLSE:
		svc = find_service_by_local(arg1);
		if (svc) {
			if (!svc->closing)
				send_packet(PKT_CLSE, svc->local_id, arg0,
					    NULL, 0);
			destroy_service(svc);
		}
		break;
	default:
		logmsg("unknown packet cmd %08x\n", cmd);
		break;
	}
}

/* ------------------------------------------------------------------ */
/* ep0 events                                                          */
/* ------------------------------------------------------------------ */

/* struct usb_functionfs_event: 8-byte setup union, then type, 3 pad. */
#define FFS_EVENT_SIZE 12
enum {
	FFS_BIND = 0,
	FFS_UNBIND = 1,
	FFS_ENABLE = 2,
	FFS_DISABLE = 3,
	FFS_SETUP = 4,
	FFS_SUSPEND = 5,
	FFS_RESUME = 6,
};

static void handle_ep0_events(const unsigned char *buf, ssize_t len)
{
	ssize_t off;

	for (off = 0; off + FFS_EVENT_SIZE <= len; off += FFS_EVENT_SIZE) {
		int type = buf[off + 8];

		switch (type) {
		case FFS_ENABLE:
			logmsg("enabled\n");
			pthread_mutex_lock(&ep_fd_lock);
			enabled = true;
			pthread_cond_broadcast(&ep_enable_cond);
			pthread_mutex_unlock(&ep_fd_lock);
			ep_enabled_at = time(NULL);
			ep_last_rx = ep_enabled_at;
			ensure_eps_open();
			break;
		case FFS_DISABLE:
		case FFS_UNBIND:
			logmsg("disabled\n");
			transport_reset(true);
			break;
		default:
			break;
		}
	}
}

/* ------------------------------------------------------------------ */
/* Main loop                                                           */
/* ------------------------------------------------------------------ */

static void reap_children(void)
{
	int status;
	pid_t pid;

	while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
		int i;

		for (i = 0; i < MAX_SERVICES; i++) {
			struct service *svc = &services[i];

			if (svc->used && svc->pid == pid) {
				svc->child_exited = true;
				svc->pid = -1;
				if (WIFEXITED(status))
					svc->exit_status = WEXITSTATUS(status);
				else if (WIFSIGNALED(status))
					svc->exit_status = 128 + WTERMSIG(status);
				else
					svc->exit_status = 1;
			}
		}
	}
}

static void check_service_done(struct service *svc)
{
	bool out_done = svc->out_eof;
	bool err_done = svc->fd_err < 0 || svc->err_eof;

	if (!out_done || !err_done)
		return;
	if (!svc->eof_since)
		svc->eof_since = time(NULL);
	if (svc->child_exited) {
		finish_service(svc);
		return;
	}
	/* Child closed its stdio but is still running: bounded wait. */
	if (time(NULL) - svc->eof_since >= 2) {
		logmsg("killing stuck child pid %d\n", (int)svc->pid);
		kill_child(svc);
		svc->exit_status = 137;
		finish_service(svc);
	}
}

static unsigned char io_buf[CHUNK];

int main(int argc, char **argv)
{
	const char *ffs_dir = getenv("GKIW_FFS_DIR");
	const char *ext = getenv("GKIW_ADBD_FDS");
	int ready_fd = -1;
	int i;

	if (argc > 1 && !strcmp(argv[1], "--tcp")) {
		tcp_mode = true;
		if (argc > 2)
			tcp_arg_port = atoi(argv[2]);
	} else if (argc > 1) {
		ready_fd = atoi(argv[1]);
	}

	signal(SIGPIPE, SIG_IGN);
	signal(SIGHUP, SIG_IGN);

	/* USB write watchdog: SIGUSR1 (no SA_RESTART) interrupts a
	 * main-thread FFS write blocked on a non-draining host; the
	 * watchdog thread sends it when the packet deadline passes.
	 * Must be installed before the watchdog thread starts. */
	ep_wr_main_thread = pthread_self();
	if (pipe2(sig_pipe, O_NONBLOCK | O_CLOEXEC) < 0)
		sig_pipe[0] = sig_pipe[1] = -1;
	{
		struct sigaction sa;
		sigset_t set;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = ep_wr_timeout_sig;
		sigemptyset(&sa.sa_mask);
		sa.sa_flags = 0;	/* no SA_RESTART: break syscalls */
		sigaction(SIGUSR1, &sa, NULL);
		sa.sa_handler = tcp_recheck_sig;
		sigaction(SIGUSR2, &sa, NULL);
		sa.sa_handler = child_exit_sig;
		sigaction(SIGCHLD, &sa, NULL);
		sigemptyset(&set);
		sigaddset(&set, SIGUSR1);
		sigaddset(&set, SIGUSR2);
		sigaddset(&set, SIGCHLD);
		pthread_sigmask(SIG_UNBLOCK, &set, NULL);
	}
	{
		pthread_condattr_t attr;
		pthread_t tid;

		pthread_condattr_init(&attr);
		pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
		pthread_cond_init(&ep_wr_cond, &attr);
		pthread_condattr_destroy(&attr);

		if (pthread_create(&tid, NULL, ep_wr_watchdog_main, NULL) == 0)
			pthread_detach(tid);
		else
			logmsg("usb write watchdog thread unavailable\n");
	}

	for (i = 0; i < MAX_SERVICES; i++) {
		services[i].fd_in = services[i].fd_out =
			services[i].fd_err = services[i].sync_fd = -1;
		services[i].pid = -1;
	}

	if (tcp_mode) {
		/* No FunctionFS here: this process only owns the TCP
		 * listener so unplugging USB cannot tear down a live
		 * wireless session. */
		ext_fds = true;
		enabled = false;
		ep0_fd = ep_out_fd = ep_in_fd = -1;
		tcp_write_pid();
		tcp_init_inotify();
		tcp_recheck = 1;
		tcp_update_listener();
		logmsg("ready tcp (serial=%s)\n",
		       getenv("GKIW_ADBD_SERIAL") ?
		       getenv("GKIW_ADBD_SERIAL") : "?");
	} else {
		if (!ffs_dir || !*ffs_dir)
			ffs_dir = FFS_DIR_DEFAULT;
		snprintf(ep0_path, sizeof(ep0_path), "%s/ep0", ffs_dir);
		snprintf(ep_out_path, sizeof(ep_out_path), "%s/ep1", ffs_dir);
		snprintf(ep_in_path, sizeof(ep_in_path), "%s/ep2", ffs_dir);

		if (ext && *ext) {
			int a, b, c;

			if (sscanf(ext, "%d,%d,%d", &a, &b, &c) != 3) {
				logmsg("bad GKIW_ADBD_FDS: %s\n", ext);
				return 1;
			}
			ext_fds = true;
			ep0_fd = a;
			ep_out_fd = b;
			ep_in_fd = c;
		} else {
			ep0_fd = open(ep0_path, O_RDWR);
			if (ep0_fd < 0) {
				logmsg("open %s: %s\n", ep0_path,
				       strerror(errno));
				return 1;
			}
		}

		if (write_descriptors()) {
			logmsg("cannot initialise functionfs, exiting\n");
			return 1;
		}
		set_nonblock(ep0_fd, true);
		if (ext_fds) {
			set_nonblock(ep_out_fd, true);
			set_nonblock(ep_in_fd, true);
		} else {
			/* Pre-open endpoints while FFS_ACTIVE; the host's
			 * SET_INTERFACE completes against these. */
			ensure_eps_open();
			if (pipe2(ep_pipe, O_NONBLOCK) == 0) {
				pthread_t tid;

				/* Both ends stay non-blocking: the reader must
				 * never sleep in write() while holding
				 * ep_pipe_lock (reset drain serialisation);
				 * it retries on EAGAIN, rechecking ep_rx_gen. */
				if (pthread_create(&tid, NULL, ep_reader_main,
						   NULL) == 0)
					pthread_detach(tid);
			}
		}
		enabled = false; /* until FUNCTIONFS_ENABLE arrives */

		/* Tell init it may bind the UDC now. */
		if (ready_fd > 2) {
			unsigned char byte = 1;

			if (write(ready_fd, &byte, 1) < 0)
				logmsg("ready signal: %s\n", strerror(errno));
			close(ready_fd);
		}
		logmsg("ready (serial=%s)\n",
		       getenv("GKIW_ADBD_SERIAL") ?
		       getenv("GKIW_ADBD_SERIAL") : "?");
	}

	for (;;) {
		struct pollfd pfds[6 + MAX_SERVICES * 3];
		struct service *svcmap[sizeof(pfds) / sizeof(pfds[0])];
		int nfds = 0, pfd_ep0 = -1, pfd_epout = -1, pfd_listen = -1;
		int pfd_inotify = -1, pfd_sig = -1;
		int ret, j;

		memset(svcmap, 0, sizeof(svcmap));

		reap_children();
		if (tcp_mode)
			tcp_update_listener();
		if (ep_broken)
			transport_reset(false);
		if (enabled && !got_cnx) {
			time_t now = time(NULL);

			if (now - ep_enabled_at > 3 &&
			    now - ep_last_rx > 3) {
				if (tcp_mode) {
					logmsg("tcp: no CNXN from host, sending banner\n");
					send_cnx();
				} else {
					logmsg("CNXN stall: forcing transport reset\n");
					transport_reset(false);
				}
			}
		}
		if (!tcp_mode && enabled && !ext_fds &&
		    (ep_out_fd < 0 || ep_in_fd < 0))
			ensure_eps_open();

		if (!tcp_mode) {
			pfds[nfds].fd = ep0_fd;
			pfds[nfds].events = POLLIN;
			pfd_ep0 = nfds++;
			pfds[pfd_ep0].revents = 0;
		}
		if (tcp_mode && tcp_listen_fd >= 0) {
			pfds[nfds].fd = tcp_listen_fd;
			pfds[nfds].events = POLLIN;
			pfd_listen = nfds++;
			pfds[pfd_listen].revents = 0;
		}
		if (tcp_mode && tcp_inotify_fd >= 0) {
			pfds[nfds].fd = tcp_inotify_fd;
			pfds[nfds].events = POLLIN;
			pfd_inotify = nfds++;
			pfds[pfd_inotify].revents = 0;
		}
		if (sig_pipe[0] >= 0) {
			pfds[nfds].fd = sig_pipe[0];
			pfds[nfds].events = POLLIN;
			pfd_sig = nfds++;
			pfds[pfd_sig].revents = 0;
		}

		if (enabled && (ext_fds ? ep_out_fd >= 0 : ep_pipe[0] >= 0)) {
			pfds[nfds].fd = ext_fds ? ep_out_fd : ep_pipe[0];
			pfds[nfds].events = POLLIN;
			pfd_epout = nfds++;
		}

		for (i = 0; i < MAX_SERVICES; i++) {
			struct service *svc = &services[i];
			int want_in = 0, want_out = 0, want_err = 0;

			svcmap[nfds] = NULL;
			if (!svc->used)
				continue;
			if (svc->kind == SVC_SYNC)
				continue;
			if (svc->fd_out >= 0 && !svc->out_eof)
				want_in = 1;
			if (svc->fd_err >= 0 && !svc->err_eof)
				want_err = 1;
			if (svc->in_len && svc->fd_in >= 0 && !svc->stdin_closed)
				want_out = 1;
			/* fd_in == fd_out for the children spawned here
			 * (pty master or socketpair), so one entry covers
			 * both directions; stderr gets its own if split. */
			if (svc->fd_out >= 0 && (want_in || want_out)) {
				pfds[nfds].fd = svc->fd_out;
				pfds[nfds].events = (want_in ? POLLIN : 0) |
						    (want_out ? POLLOUT : 0);
				svcmap[nfds] = svc;
				nfds++;
			}
			if (want_err && svc->fd_err >= 0 &&
			    svc->fd_err != svc->fd_out) {
				pfds[nfds].fd = svc->fd_err;
				pfds[nfds].events = POLLIN;
				svcmap[nfds] = svc;
				nfds++;
			}
		}

		/* Sleep indefinitely when idle: USB wakes on ep0/ep_pipe/
		 * service fds/SIGCHLD; TCP wakes on listen/client/inotify/
		 * SIGUSR2 (or a slow 30 s fallback if CONFIG_INOTIFY_USER is
		 * unavailable).  Short timeouts apply only while waiting for
		 * CNXN, retrying a failed bind, or reaping an EOF child. */
		{
			int poll_ms = -1;

			if (enabled && !got_cnx)
				poll_ms = 1000;
			else if (!tcp_mode && enabled && !ext_fds &&
				 (ep_out_fd < 0 || ep_in_fd < 0))
				poll_ms = 1000;
			else if (tcp_mode && tcp_retry_at > 0)
				poll_ms = 5000;
			else if (tcp_mode && tcp_inotify_fd < 0)
				poll_ms = 30000;

			for (i = 0; i < MAX_SERVICES; i++) {
				if (!services[i].used || services[i].kind == SVC_SYNC)
					continue;
				if (services[i].child_exited) {
					poll_ms = 0;
					break;
				}
				if (services[i].pid > 0 &&
				    (services[i].out_eof || services[i].err_eof)) {
					poll_ms = 50;
				}
			}
			ret = poll(pfds, nfds, poll_ms);
		}
		if (ret < 0) {
			if (errno == EINTR)
				continue;
			logmsg("poll: %s\n", strerror(errno));
			continue;
		}

		/* Signal wakeup pipe (SIGCHLD / SIGUSR2) */
		if (pfd_sig >= 0 && (pfds[pfd_sig].revents & POLLIN)) {
			char sbuf[64];

			while (read(sig_pipe[0], sbuf, sizeof(sbuf)) > 0) {
				/* drain */
			}
		}

		/* TCP control-file watch */
		if (pfd_inotify >= 0 &&
		    (pfds[pfd_inotify].revents & POLLIN)) {
			char ibuf[512];

			while (read(tcp_inotify_fd, ibuf, sizeof(ibuf)) > 0) {
				/* drain */
			}
			tcp_recheck = 1;
		}

		/* TCP listener */
		if (pfd_listen >= 0 &&
		    (pfds[pfd_listen].revents & POLLIN))
			tcp_accept_clients();

		/* ep0 events */
		if (pfd_ep0 >= 0 && (pfds[pfd_ep0].revents & POLLIN)) {
			unsigned char evbuf[FFS_EVENT_SIZE * 16];

			for (;;) {
				ssize_t n = read(ep0_fd, evbuf, sizeof(evbuf));

				if (n > 0) {
					handle_ep0_events(evbuf, n);
					if (n < (ssize_t)sizeof(evbuf))
						break;
					continue;
				}
				if (n < 0 && errno == EINTR)
					continue;
				break; /* EAGAIN or error */
			}
		}

		/* transport input */
		if (enabled && pfd_epout >= 0 &&
		    (pfds[pfd_epout].revents & (POLLIN | POLLHUP | POLLERR))) {
			bool dead = (pfds[pfd_epout].revents & (POLLHUP | POLLERR)) &&
				    !(pfds[pfd_epout].revents & POLLIN);

			for (;;) {
				size_t want;
				ssize_t n;

				if (dead)
					break;
				if (!rx_got_header)
					want = 24 - rx_have;
				else
					want = 24 + rx_len - rx_have;
				n = read(ext_fds ? ep_out_fd : ep_pipe[0],
					 rx_packet + rx_have, want);
				if (n < 0) {
					if (errno == EINTR)
						continue;
					if (errno == EAGAIN || errno == EWOULDBLOCK)
						break;
					logmsg("ep1 read: %s\n",
					       strerror(errno));
					dead = true;
					break;
				}
				if (n == 0) {
					dead = true;
					break;
				}
				rx_have += n;
				ep_last_rx = time(NULL);
				if (!rx_got_header && rx_have == 24) {
					rx_cmd = get_le32(rx_packet);
					rx_arg0 = get_le32(rx_packet + 4);
					rx_arg1 = get_le32(rx_packet + 8);
					rx_len = get_le32(rx_packet + 12);
					if (get_le32(rx_packet + 20) != ~rx_cmd ||
					    rx_len > MAX_PAYLOAD_ADVERTISE) {
						logmsg("bad packet cmd=%08x len=%u\n",
						       rx_cmd, rx_len);
						dead = true;
						break;
					}
					rx_got_header = true;
				}
				if (rx_got_header && rx_have == 24 + rx_len) {
					if (payload_cksum(rx_packet + 24, rx_len) !=
					    get_le32(rx_packet + 16)) {
						size_t dn = 24 + rx_len, di;
						char hex[200];
						size_t ho = 0;

						for (di = 0; di < dn && di < 64; di++)
							ho += snprintf(hex + ho, sizeof(hex) - ho,
								       "%02x ", rx_packet[di]);
						logmsg("bad checksum cmd=%08x len=%u calc=%08x exp=%08x hex=%s\n",
						       rx_cmd, rx_len,
						       payload_cksum(rx_packet + 24, rx_len),
						       get_le32(rx_packet + 16), hex);
						dead = true;
						break;
					}
					handle_packet(rx_cmd, rx_arg0, rx_arg1,
						      rx_packet + 24, rx_len);
					rx_have = 0;
					rx_got_header = false;
					if (ep_broken)
						break;
				}
			}
			if (dead)
				transport_reset(false);
		}

		/* service fds */
		for (j = 0; j < nfds; j++) {
			struct service *svc = svcmap[j];
			short rev = pfds[j].revents;
			bool is_err_fd;

			if (!svc || !svc->used || !rev)
				continue;
			is_err_fd = svc->fd_err >= 0 &&
				    pfds[j].fd == svc->fd_err &&
				    svc->fd_err != svc->fd_out;
			if (rev & POLLOUT) {
				process_service_input(svc);
				if (!svc->used)
					continue;
				if (!svc->v2)
					svc_flush_child(svc);
			}
			if (rev & (POLLIN | POLLHUP | POLLERR)) {
				ssize_t n = read(pfds[j].fd, io_buf, sizeof(io_buf));

				if (n > 0) {
					svc_child_output(svc, is_err_fd,
							 io_buf, n);
					if (ep_broken)
						break;	/* reset next loop pass */
				} else if (n == 0 ||
					   (n < 0 && errno != EAGAIN &&
					    errno != EINTR && errno != EWOULDBLOCK)) {
					/* pty EOF surfaces as EIO */
					if (is_err_fd)
						svc->err_eof = true;
					else
						svc->out_eof = true;
				}
			}
		}

		/* reap-based completion (fds may EOF before waitpid) */
		reap_children();
		for (i = 0; i < MAX_SERVICES; i++) {
			struct service *svc = &services[i];

			if (!svc->used || svc->kind == SVC_SYNC)
				continue;
			/* A dead child with unread output still in the
			 * pipe: give the read side a few loops via eof
			 * flags only — POLLHUP drives out_eof above. */
			if (svc->child_exited && !svc->out_eof &&
			    svc->fd_out >= 0) {
				/* try one more read */
				ssize_t n = read(svc->fd_out, io_buf,
						 sizeof(io_buf));

				if (n > 0)
					svc_child_output(svc, 0, io_buf, n);
				else if (n == 0 ||
					 (n < 0 && errno != EAGAIN &&
					  errno != EINTR))
					svc->out_eof = true;
			}
			if (svc->used)
				check_service_done(svc);
		}
	}
}

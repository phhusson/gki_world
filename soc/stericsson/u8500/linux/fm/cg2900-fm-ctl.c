// SPDX-License-Identifier: GPL-2.0-only
/*
 * Standalone ST-Ericsson CG2900 PG2 FM Radio tuner, RDS decoder, and
 * MSP0 I2S -> AB8500 Headset audio bridge for NovaThor U8500 (Xperia U).
 *
 * Uses:
 *  - /dev/cg2900_fm (CG2900 UART H:4 channel 0x08, multiplexed by btcg2900)
 *  - AF_BLUETOOTH HCI raw socket on hci0 (HCIDEVUP + PG2 audio stream VS cmds)
 *  - /dev/snd/pcmC0D2c (DB8500 MSP0 I2S slave capture from CG2900 PORT_0_I2S)
 *  - /dev/snd/pcmC0D0p + /dev/snd/controlC0 (optional live playback to headset)
 */

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <sound/asound.h>

/* Minimal Bluetooth HCI definitions (no external libbluetooth dependency) */
#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH		31
#endif
#define BTPROTO_HCI		1
#define HCIDEVUP		_IOW('H', 201, int)
#define HCI_FILTER		2
#define HCI_COMMAND_PKT		0x01
#define HCI_EVENT_PKT		0x04
#define EVT_CMD_COMPLETE	0x0E

struct sockaddr_hci {
	unsigned short hci_family;
	unsigned short hci_dev;
	unsigned short hci_channel;
};

struct hci_filter {
	uint32_t type_mask;
	uint32_t event_mask[2];
	uint16_t opcode;
};

/* CG2900 FM H:4 channel 0x08 protocol constants */
#define FM_CATENA_OPCODE		0xFE
#define FM_WRITE			0x00
#define FM_EVENT			0x01
#define FM_EVENT_ID			0x15
#define FM_FN_ENABLE			0x00
#define FM_FN_DISABLE			0x01
#define FM_FN_RESET			0x02
#define FM_FN_WRITE_CMD			0x10
#define FM_FN_FW_DOWNLOAD		0x30

/* CG2900 FM command IDs */
#define CMD_GEN_GOTO_MODE		0x0041
#define CMD_GEN_GOTO_STANDBY		0x0061
#define CMD_GEN_GOTO_POWERDOWN		0x0081
#define CMD_GEN_GET_VERSION		0x00C1
#define CMD_GEN_POWERUP			0x0141
#define CMD_AUP_SET_VOLUME		0x0022
#define CMD_AUP_SET_MUTE		0x0062
#define CMD_AUP_EXT_SET_MODE		0x0162
#define CMD_AUP_EXT_SET_CTRL		0x0182
#define CMD_AUP_EXT_SET_MUTE		0x01E2
#define CMD_FMR_TN_SET_BAND		0x0023
#define CMD_FMR_TN_SET_GRID		0x0043
#define CMD_FMR_RP_GET_STATE		0x0063
#define CMD_FMR_RP_GET_RSSI		0x0083
#define CMD_FMR_RP_SET_DEEMPHASIS	0x00C3
#define CMD_FMR_RP_STEREO_SET_MODE	0x0123
#define CMD_FMR_RP_STEREO_BLENDING_RSSI	0x0143
#define CMD_FMR_DP_SET_CONTROL		0x02A3
#define CMD_FMR_DP_BUFFER_GET_GROUP	0x0303
#define CMD_FMR_DP_BUFFER_GET_COUNT	0x0323
#define CMD_FMR_DP_BUFFER_SET_SIZE	0x0343
#define CMD_FMR_DP_SET_GROUP_REJ	0x0543
#define CMD_FMR_DP_BUFFER_SET_THRESH	0x06C3
#define CMD_FMR_SP_TUNE_GET_CHANNEL	0x03A3
#define CMD_FMR_SP_TUNE_SET_CHANNEL	0x03C3
#define CMD_FMR_SET_ANTENNA		0x0663

/* CG2900 FM interrupt bits */
#define IRPT_OP_SUCCEEDED		0x0001
#define IRPT_OP_FAILED			0x0002
#define IRPT_RX_BUFFERFULL		0x0008
#define IRPT_WARM_BOOT_READY		0x4000
#define IRPT_COLD_BOOT_READY		0x8000

/* CG2900 PG2 HCI VS audio routing opcodes */
#define CG2900_MC_VS_PORT_CONFIG	0xFD64
#define CG2900_MC_VS_CREATE_STREAM	0xFD66
#define CG2900_MC_VS_DELETE_STREAM	0xFD67
#define CG2900_MC_VS_STREAM_CONTROL	0xFD68
#define CG2900_MC_PORT_I2S		0x01
#define CG2900_MC_PORT_FM_RX_1		0x08

static volatile sig_atomic_t g_stop = 0;
static bool g_verbose = false;

static void on_sig(int s)
{
	(void)s;
	g_stop = 1;
}

static int hci_open_and_up(void)
{
	int s = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
	if (s < 0) {
		perror("socket(AF_BLUETOOTH)");
		return -1;
	}
	if (ioctl(s, HCIDEVUP, 0) < 0 && errno != EALREADY) {
		perror("ioctl(HCIDEVUP, 0)");
		close(s);
		return -1;
	}
	struct sockaddr_hci addr = {
		.hci_family = AF_BLUETOOTH,
		.hci_dev = 0,
		.hci_channel = 0,
	};
	if (bind(s, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		perror("bind(hci0)");
		close(s);
		return -1;
	}
	struct hci_filter flt;
	memset(&flt, 0, sizeof(flt));
	flt.type_mask = (1u << HCI_EVENT_PKT);
	flt.event_mask[0] = (1u << EVT_CMD_COMPLETE);
	if (setsockopt(s, 0 /* SOL_HCI */, HCI_FILTER, &flt, sizeof(flt)) < 0) {
		perror("setsockopt(HCI_FILTER)");
		close(s);
		return -1;
	}
	return s;
}

static int hci_send_vs(int hci_fd, uint16_t opcode, const uint8_t *params, uint8_t plen)
{
	uint8_t tx[260];
	tx[0] = HCI_COMMAND_PKT;
	tx[1] = opcode & 0xFF;
	tx[2] = opcode >> 8;
	tx[3] = plen;
	if (plen)
		memcpy(tx + 4, params, plen);

	if (write(hci_fd, tx, 4 + plen) != 4 + plen) {
		perror("hci write");
		return -1;
	}

	struct pollfd pfd = { .fd = hci_fd, .events = POLLIN };
	for (int tries = 0; tries < 20; tries++) {
		int r = poll(&pfd, 1, 1000);
		if (r <= 0)
			return -ETIMEDOUT;
		uint8_t rx[260];
		ssize_t n = read(hci_fd, rx, sizeof(rx));
		if (n < 7 || rx[0] != HCI_EVENT_PKT || rx[1] != EVT_CMD_COMPLETE)
			continue;
		uint16_t rop = rx[4] | ((uint16_t)rx[5] << 8);
		if (rop != opcode)
			continue;
		uint8_t st = rx[6];
		uint8_t vs_err = (n >= 8) ? rx[7] : 0;
		if (g_verbose)
			printf("  HCI VS 0x%04x -> status=0x%02x vs_err=0x%02x (len=%zd)\n",
			       opcode, st, vs_err, n);
		if (st != 0 || vs_err != 0) {
			fprintf(stderr, "HCI VS 0x%04x failed: status=0x%02x vs_err=0x%02x\n",
				opcode, st, vs_err);
			return -EIO;
		}
		return 0;
	}
	return -ETIMEDOUT;
}

static uint16_t g_pending_irq = 0;

static int fm_read_pkt(int fd, uint8_t *buf, size_t max, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN };
	int r = poll(&pfd, 1, timeout_ms);
	if (r <= 0)
		return r == 0 ? -ETIMEDOUT : -errno;
	ssize_t n = read(fd, buf, max);
	if (n < 0)
		return -errno;
	if (g_verbose) {
		printf("  FM RX (%zd):", n);
		for (ssize_t i = 0; i < n && i < 24; i++)
			printf(" %02x", buf[i]);
		printf("\n");
	}
	return (int)n;
}

static int fm_wait_resp(int fd, uint8_t expect_fn, uint16_t expect_cmd,
			uint16_t *out_nparams, uint16_t *out_params, int timeout_ms)
{
	uint8_t rx[270];
	struct timespec ts0, ts1;
	clock_gettime(CLOCK_MONOTONIC, &ts0);

	while (1) {
		clock_gettime(CLOCK_MONOTONIC, &ts1);
		int elapsed = (int)((ts1.tv_sec - ts0.tv_sec) * 1000 +
				    (ts1.tv_nsec - ts0.tv_nsec) / 1000000);
		int rem = timeout_ms - elapsed;
		if (rem <= 0)
			return -ETIMEDOUT;

		int n = fm_read_pkt(fd, rx, sizeof(rx), rem);
		if (n < 0)
			return n;
		if (n < 5)
			continue;

		/* rx[0] = param_len, payload starts at rx[1] */
		uint8_t *p = rx + 1;
		int plen = rx[0];
		if (plen >= 6 && p[0] == 0x00 && p[1] == FM_CATENA_OPCODE &&
		    p[2] == FM_EVENT && p[3] == FM_EVENT_ID) {
			uint16_t irq = p[4] | ((uint16_t)p[5] << 8);
			g_pending_irq |= irq;
			if (g_verbose)
				printf("  FM IRQ: 0x%04x (acc=0x%04x)\n", irq, g_pending_irq);
			continue;
		}
		if (plen >= 5 && p[0] == 0x00 && p[1] == FM_CATENA_OPCODE &&
		    p[2] == FM_WRITE) {
			uint8_t st = p[3];
			uint8_t fn = p[4];
			if (st != 0) {
				fprintf(stderr, "FM cmd fn=0x%02x status=0x%02x\n", fn, st);
				return -EIO;
			}
			if (fn != expect_fn)
				continue;
			if (fn == FM_FN_WRITE_CMD && plen >= 7) {
				uint16_t cid = ((uint16_t)p[6] << 5) | (p[5] >> 3);
				uint16_t np = p[5] & 0x07;
				if (expect_cmd && cid != expect_cmd)
					continue;
				if (out_nparams)
					*out_nparams = np;
				if (out_params) {
					for (uint16_t i = 0; i < np && 7 + 2 * i + 1 < plen; i++)
						out_params[i] = p[7 + 2 * i] |
								((uint16_t)p[7 + 2 * i + 1] << 8);
				}
			}
			return 0;
		}
	}
}

static int fm_wait_irq(int fd, uint16_t mask, int timeout_ms)
{
	uint8_t rx[270];
	struct timespec ts0, ts1;
	clock_gettime(CLOCK_MONOTONIC, &ts0);

	while (1) {
		if (g_pending_irq & mask) {
			uint16_t hit = g_pending_irq & mask;
			g_pending_irq &= ~mask;
			return hit;
		}
		clock_gettime(CLOCK_MONOTONIC, &ts1);
		int elapsed = (int)((ts1.tv_sec - ts0.tv_sec) * 1000 +
				    (ts1.tv_nsec - ts0.tv_nsec) / 1000000);
		int rem = timeout_ms - elapsed;
		if (rem <= 0)
			return -ETIMEDOUT;

		int n = fm_read_pkt(fd, rx, sizeof(rx), rem);
		if (n < 0)
			return n;
		if (n >= 7) {
			uint8_t *p = rx + 1;
			if (p[0] == 0x00 && p[1] == FM_CATENA_OPCODE &&
			    p[2] == FM_EVENT && p[3] == FM_EVENT_ID) {
				uint16_t irq = p[4] | ((uint16_t)p[5] << 8);
				g_pending_irq |= irq;
				if (g_verbose)
					printf("  FM IRQ: 0x%04x\n", irq);
			}
		}
	}
}

static int fm_send_simple(int fd, uint8_t fn)
{
	uint8_t tx[4] = { 3, FM_CATENA_OPCODE, FM_WRITE, fn };
	if (write(fd, tx, sizeof(tx)) != sizeof(tx))
		return -errno;
	return fm_wait_resp(fd, fn, 0, NULL, NULL, 3000);
}

static int fm_cmd(int fd, uint16_t cmd_id, uint16_t nparams, const uint16_t *params,
		  uint16_t *out_nparams, uint16_t *out_params, uint16_t wait_irq_mask)
{
	uint8_t tx[260];
	uint16_t total = 6 + nparams * 2;
	tx[0] = (uint8_t)(5 + nparams * 2);
	tx[1] = FM_CATENA_OPCODE;
	tx[2] = FM_WRITE;
	tx[3] = FM_FN_WRITE_CMD;
	tx[4] = (uint8_t)(((cmd_id << 3) & 0xFF) | (nparams & 0x07));
	tx[5] = (uint8_t)(cmd_id >> 5);
	for (uint16_t i = 0; i < nparams; i++) {
		tx[6 + 2 * i] = params[i] & 0xFF;
		tx[6 + 2 * i + 1] = params[i] >> 8;
	}
	if (wait_irq_mask)
		g_pending_irq &= ~wait_irq_mask;
	if (write(fd, tx, total) != total)
		return -errno;
	int err = fm_wait_resp(fd, FM_FN_WRITE_CMD, cmd_id, out_nparams, out_params, 3000);
	if (err < 0)
		return err;
	if (wait_irq_mask) {
		int irq = fm_wait_irq(fd, wait_irq_mask | IRPT_OP_FAILED, 5000);
		if (irq < 0)
			return irq;
		if (irq & IRPT_OP_FAILED)
			return -EIO;
	}
	return 0;
}

static int fm_upload_fw(int fd, const char *path)
{
	int f = open(path, O_RDONLY);
	if (f < 0) {
		fprintf(stderr, "open %s: %s\n", path, strerror(errno));
		return -errno;
	}
	struct stat st;
	if (fstat(f, &st) < 0) {
		close(f);
		return -errno;
	}
	uint8_t *buf = malloc(st.st_size);
	if (!buf) {
		close(f);
		return -ENOMEM;
	}
	ssize_t got = read(f, buf, st.st_size);
	close(f);
	if (got != st.st_size) {
		free(buf);
		return -EIO;
	}

	const size_t chunk_max = 254 - 4; /* ST_WRITE_FILE_BLK_SIZE - 4 = 250 */
	size_t off = 0;
	uint8_t blk_id = 0;
	uint8_t tx[260];

	while (off < (size_t)got) {
		size_t chunk = (size_t)got - off;
		if (chunk > chunk_max)
			chunk = chunk_max;
		tx[0] = (uint8_t)(chunk + 4);
		tx[1] = FM_CATENA_OPCODE;
		tx[2] = FM_WRITE;
		tx[3] = FM_FN_FW_DOWNLOAD;
		tx[4] = blk_id;
		memcpy(tx + 5, buf + off, chunk);
		if (write(fd, tx, chunk + 5) != (ssize_t)(chunk + 5)) {
			free(buf);
			return -errno;
		}
		int err = fm_wait_resp(fd, FM_FN_FW_DOWNLOAD, 0, NULL, NULL, 3000);
		if (err < 0) {
			fprintf(stderr, "FW upload failed on %s blk %u: %d\n", path, blk_id, err);
			free(buf);
			return err;
		}
		off += chunk;
		blk_id++;
	}
	free(buf);
	printf("Uploaded %s (%zd bytes, %u blocks)\n", path, got,
	       (unsigned)((got + chunk_max - 1) / chunk_max));
	return 0;
}

static int fm_tune(int fd, uint32_t freq_khz)
{
	uint16_t ch = (uint16_t)((freq_khz - 87500) / 50);
	return fm_cmd(fd, CMD_FMR_SP_TUNE_SET_CHANNEL, 1, &ch, NULL, NULL, IRPT_OP_SUCCEEDED);
}

static int fm_get_rssi_stereo(int fd, uint16_t *rssi, uint16_t *stereo)
{
	uint16_t np = 0, p[8] = {0};
	int err = fm_cmd(fd, CMD_FMR_RP_GET_RSSI, 0, NULL, &np, p, 0);
	if (err < 0)
		return err;
	*rssi = p[0];
	memset(p, 0, sizeof(p));
	err = fm_cmd(fd, CMD_FMR_RP_GET_STATE, 0, NULL, &np, p, 0);
	if (err < 0)
		return err;
	*stereo = p[1];
	return 0;
}

static void fm_poll_rds(int fd, int seconds)
{
	uint16_t p;
	p = 16; fm_cmd(fd, CMD_FMR_DP_BUFFER_SET_SIZE, 1, &p, NULL, NULL, 0);
	p = 4;  fm_cmd(fd, CMD_FMR_DP_BUFFER_SET_THRESH, 1, &p, NULL, NULL, 0);
	p = 0;  fm_cmd(fd, CMD_FMR_DP_SET_GROUP_REJ, 1, &p, NULL, NULL, 0);
	p = 1;  fm_cmd(fd, CMD_FMR_DP_SET_CONTROL, 1, &p, NULL, NULL, 0);

	char ps[9] = "        ";
	char rt[65];
	memset(rt, ' ', 64);
	rt[64] = '\0';
	uint16_t pi = 0;
	int pty = -1;
	int groups_rx = 0;

	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);

	while (!g_stop) {
		clock_gettime(CLOCK_MONOTONIC, &t1);
		if ((t1.tv_sec - t0.tv_sec) >= seconds)
			break;
		usleep(200000);
		uint16_t np = 0, cnt = 0;
		if (fm_cmd(fd, CMD_FMR_DP_BUFFER_GET_COUNT, 0, NULL, &np, &cnt, 0) < 0)
			continue;
		if (cnt > 16)
			cnt = 16;
		for (uint16_t i = 0; i < cnt; i++) {
			uint16_t g[8] = {0};
			if (fm_cmd(fd, CMD_FMR_DP_BUFFER_GET_GROUP, 0, NULL, &np, g, 0) < 0)
				break;
			groups_rx++;
			uint16_t bA = g[0], bB = g[1], bC = g[2], bD = g[3];
			uint8_t stA = g[4] & 0xFF, stB = g[4] >> 8;
			uint8_t stC = g[5] & 0xFF, stD = g[5] >> 8;
			if ((stA & 0x03) == 0 && bA)
				pi = bA;
			if ((stB & 0x03) != 0)
				continue;
			int gtype = (bB >> 12) & 0xF;
			int ver = (bB >> 11) & 1;
			pty = (bB >> 5) & 0x1F;
			if (gtype == 0 && (stD & 0x03) == 0) {
				int seg = bB & 3;
				char c1 = (bD >> 8) & 0xFF, c2 = bD & 0xFF;
				if (c1 >= 0x20 && c1 < 0x7F) ps[seg * 2] = c1;
				if (c2 >= 0x20 && c2 < 0x7F) ps[seg * 2 + 1] = c2;
			} else if (gtype == 2) {
				int seg = bB & 0xF;
				if (ver == 0) {
					if ((stC & 0x03) == 0) {
						char c1 = (bC >> 8) & 0xFF, c2 = bC & 0xFF;
						if (c1 >= 0x20 && c1 < 0x7F) rt[seg * 4 + 0] = c1;
						if (c2 >= 0x20 && c2 < 0x7F) rt[seg * 4 + 1] = c2;
					}
					if ((stD & 0x03) == 0) {
						char c3 = (bD >> 8) & 0xFF, c4 = bD & 0xFF;
						if (c3 >= 0x20 && c3 < 0x7F) rt[seg * 4 + 2] = c3;
						if (c4 >= 0x20 && c4 < 0x7F) rt[seg * 4 + 3] = c4;
					}
				}
			}
		}
	}
	/* Trim trailing spaces from RT */
	int rlen = 64;
	while (rlen > 0 && rt[rlen - 1] == ' ') rlen--;
	rt[rlen] = '\0';
	printf("RDS (%d groups): PI=0x%04X PTY=%d PS=\"%s\" RT=\"%s\"\n",
	       groups_rx, pi, pty, ps, rt);
}

/* ALSA helpers (raw kernel ioctl, no libasound dependency) */
static int ctl_set_by_name(int cfd, const char *name, const char *enum_val, long int_val, bool is_enum)
{
	struct snd_ctl_elem_list list;
	memset(&list, 0, sizeof(list));
	if (ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0)
		return -1;
	struct snd_ctl_elem_id *pids = calloc(list.count, sizeof(*pids));
	list.space = list.count;
	list.pids = pids;
	if (ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_LIST, &list) < 0) {
		free(pids);
		return -1;
	}
	int rc = -ENOENT;
	for (unsigned i = 0; i < list.used; i++) {
		if (strcmp((const char *)pids[i].name, name) != 0)
			continue;
		struct snd_ctl_elem_info info;
		memset(&info, 0, sizeof(info));
		info.id = pids[i];
		if (ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) < 0)
			break;
		struct snd_ctl_elem_value val;
		memset(&val, 0, sizeof(val));
		val.id = pids[i];
		if (is_enum) {
			int found = -1;
			for (unsigned e = 0; e < info.value.enumerated.items; e++) {
				info.value.enumerated.item = e;
				if (ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_INFO, &info) == 0 &&
				    strcmp(info.value.enumerated.name, enum_val) == 0) {
					found = (int)e;
					break;
				}
			}
			if (found < 0)
				break;
			for (unsigned c = 0; c < info.count; c++)
				val.value.enumerated.item[c] = found;
		} else {
			for (unsigned c = 0; c < info.count; c++)
				val.value.integer.value[c] = int_val;
		}
		rc = ioctl(cfd, SNDRV_CTL_IOCTL_ELEM_WRITE, &val);
		break;
	}
	free(pids);
	return rc;
}

static int setup_ab8500_fm_playback(bool enable, bool speaker)
{
	int cfd = open("/dev/snd/controlC0", O_RDWR);
	if (cfd < 0) {
		perror("/dev/snd/controlC0");
		return -1;
	}
	if (enable) {
		if (speaker) {
			ctl_set_by_name(cfd, "Digital Interface DA 3 From Slot Map", "SLOT24", 0, true);
			ctl_set_by_name(cfd, "Digital Interface DA 4 From Slot Map", "SLOT25", 0, true);
			ctl_set_by_name(cfd, "IHF Left Source", "Audio Path", 0, true);
			ctl_set_by_name(cfd, "IHF Right Source", "Audio Path", 0, true);
			ctl_set_by_name(cfd, "IHF Left", NULL, 1, false);
			ctl_set_by_name(cfd, "IHF Right", NULL, 1, false);
			ctl_set_by_name(cfd, "IHF Master Volume", NULL, 52, false);
			ctl_set_by_name(cfd, "IF1 Speaker Playback Switch", NULL, 1, false);
		} else {
			ctl_set_by_name(cfd, "Digital Interface DA 1 From Slot Map", "SLOT24", 0, true);
			ctl_set_by_name(cfd, "Digital Interface DA 2 From Slot Map", "SLOT25", 0, true);
			ctl_set_by_name(cfd, "Headset Source", "Audio Path", 0, true);
			ctl_set_by_name(cfd, "Headset Left", NULL, 1, false);
			ctl_set_by_name(cfd, "Headset Right", NULL, 1, false);
			ctl_set_by_name(cfd, "Headset Master Volume", NULL, 54, false);
			ctl_set_by_name(cfd, "Headset Digital Volume", NULL, 1, false);
			ctl_set_by_name(cfd, "Headset Volume", NULL, 13, false);
			ctl_set_by_name(cfd, "IF1 Headset Playback Switch", NULL, 1, false);
		}
	} else {
		ctl_set_by_name(cfd, "IF1 Headset Playback Switch", NULL, 0, false);
		ctl_set_by_name(cfd, "IF1 Speaker Playback Switch", NULL, 0, false);
		ctl_set_by_name(cfd, "Digital Interface DA 1 From Slot Map", "SLOT9", 0, true);
		ctl_set_by_name(cfd, "Digital Interface DA 2 From Slot Map", "SLOT11", 0, true);
	}
	close(cfd);
	return 0;
}

static int start_cg2900_fm_i2s_stream(int fm_fd, int hci_fd)
{
	uint16_t p;
	/* 1. FM External SRC: PARALLEL mode (2), CONV_UP (0) for 48 kHz */
	p = 2;
	if (fm_cmd(fm_fd, CMD_AUP_EXT_SET_MODE, 1, &p, NULL, NULL, 0) < 0)
		return -1;
	p = 0;
	if (fm_cmd(fm_fd, CMD_AUP_EXT_SET_CTRL, 1, &p, NULL, NULL, 0) < 0)
		return -1;

	/* 2. PG2 VS_Port_Config: PORT_I2S (0x01) — SLAVE to AB8500 IF1 master
	 *    role=SLAVE(1) | half_period=16(1)<<4 = 0x11
	 *    channels=BOTH(3) | srate=48k(4)<<4   = 0x43
	 *    wordlen=16(1)                        = 0x01
	 */
	uint8_t i2s_cfg[4] = { CG2900_MC_PORT_I2S, 0x11, 0x43, 0x01 };
	if (hci_send_vs(hci_fd, CG2900_MC_VS_PORT_CONFIG, i2s_cfg, sizeof(i2s_cfg)) < 0)
		return -1;

	/* 3. PG2 VS_Port_Config: PORT_FM_RX_1 (0x08), srate = 48k(3) << 4 = 0x30 */
	uint8_t fm_cfg[2] = { CG2900_MC_PORT_FM_RX_1, 0x30 };
	if (hci_send_vs(hci_fd, CG2900_MC_VS_PORT_CONFIG, fm_cfg, sizeof(fm_cfg)) < 0)
		return -1;

	/* 4. PG2 VS_Create_Stream: id=0, in=FM_RX_1(0x08), out=I2S(0x01), order=0 */
	uint8_t create_cfg[4] = { 0x00, CG2900_MC_PORT_FM_RX_1, CG2900_MC_PORT_I2S, 0x00 };
	if (hci_send_vs(hci_fd, CG2900_MC_VS_CREATE_STREAM, create_cfg, sizeof(create_cfg)) < 0)
		return -1;

	/* 5. PG2 VS_Stream_Control: cmd=START(0), n_streams=1, stream[0]=0 */
	uint8_t start_cfg[3] = { 0x00, 0x01, 0x00 };
	if (hci_send_vs(hci_fd, CG2900_MC_VS_STREAM_CONTROL, start_cfg, sizeof(start_cfg)) < 0)
		return -1;

	printf("CG2900 PG2 I2S slave stream started (FM_RX_1 -> PORT_0_I2S -> AB8500 IF1 @ 48 kHz)\n");
	return 0;
}

static void stop_cg2900_fm_i2s_stream(int hci_fd)
{
	uint8_t stop_cfg[3] = { 0x01, 0x01, 0x00 };
	hci_send_vs(hci_fd, CG2900_MC_VS_STREAM_CONTROL, stop_cfg, sizeof(stop_cfg));
	uint8_t del_cfg[1] = { 0x00 };
	hci_send_vs(hci_fd, CG2900_MC_VS_DELETE_STREAM, del_cfg, sizeof(del_cfg));
}

static int run_audio_playback(int seconds, bool speaker)
{
	if (setup_ab8500_fm_playback(true, speaker) < 0)
		return -1;
	printf("AB8500 IF1 -> %s hardware FM playback active for %ds (Ctrl-C to stop)...\n",
	       speaker ? "Loudspeaker" : "3.5mm Headset", seconds);
	fflush(stdout);
	for (int i = 0; i < seconds * 10 && !g_stop; i++)
		usleep(100000);
	setup_ab8500_fm_playback(false, speaker);
	return 0;
}

int main(int argc, char **argv)
{
	const char *fwdir = "/mnt/sys/etc/firmware";
	bool do_scan = false;
	bool use_speaker = false;
	uint32_t freq_khz = 0;
	int rds_secs = 0;
	int play_secs = 0;
	int scan_step = 100;

	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--fwdir") && i + 1 < argc) fwdir = argv[++i];
		else if (!strcmp(argv[i], "--scan")) do_scan = true;
		else if (!strcmp(argv[i], "--step") && i + 1 < argc) scan_step = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--freq") && i + 1 < argc) freq_khz = (uint32_t)atoi(argv[++i]);
		else if (!strcmp(argv[i], "--rds") && i + 1 < argc) rds_secs = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--play") && i + 1 < argc) play_secs = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--speaker")) use_speaker = true;
		else if (!strcmp(argv[i], "-v")) g_verbose = true;
		else {
			fprintf(stderr, "Usage: %s [--fwdir DIR] [--scan [--step 100|200]] [--freq KHZ] [--rds SECS] [--play SECS [--speaker]] [-v]\n", argv[0]);
			return 1;
		}
	}

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);

	int hci_fd = hci_open_and_up();
	if (hci_fd < 0)
		return 1;

	int fm_fd = open("/dev/cg2900_fm", O_RDWR);
	if (fm_fd < 0) {
		perror("open(/dev/cg2900_fm)");
		close(hci_fd);
		return 1;
	}

	/* 1. Enable FM IP */
	if (fm_send_simple(fm_fd, FM_FN_ENABLE) < 0) {
		fprintf(stderr, "FM_FN_ENABLE failed\n");
		return 1;
	}
	printf("CG2900 FM IP enabled\n");

	/* 2. Upload PG2 FM coefficients & program */
	const char *fws[4] = {
		"R2c.2_SoC2v06_BT_src_coeff_1.1.fw",
		"R2c.2_SoC2v06_EXT_src_coeff_1.1.fw",
		"R2c.2_SoC2v06_Cobra_FM_SOC2_coef.fw",
		"R2c.2_SoC2v06_Cobra_FM_SOC2_prog.fw",
	};
	for (int i = 0; i < 4; i++) {
		char path[256];
		snprintf(path, sizeof(path), "%s/%s", fwdir, fws[i]);
		if (fm_upload_fw(fm_fd, path) < 0)
			return 1;
	}

	/* 3. Power up & enter RX mode */
	if (fm_cmd(fm_fd, CMD_GEN_POWERUP, 0, NULL, NULL, NULL,
		   IRPT_OP_SUCCEEDED | IRPT_WARM_BOOT_READY | IRPT_COLD_BOOT_READY) < 0) {
		fprintf(stderr, "CMD_GEN_POWERUP failed\n");
		return 1;
	}
	uint16_t np = 0, ver[8] = {0};
	if (fm_cmd(fm_fd, CMD_GEN_GET_VERSION, 0, NULL, &np, ver, 0) == 0)
		printf("FM version (%u words): %04x %04x %04x %04x\n", np, ver[0], ver[1], ver[2], ver[3]);

	uint16_t p;
	p = 0; /* IDLE */
	if (fm_cmd(fm_fd, CMD_GEN_GOTO_MODE, 1, &p, NULL, NULL, IRPT_OP_SUCCEEDED) < 0) {
		fprintf(stderr, "GOTO_MODE(IDLE) failed\n");
		return 1;
	}
	p = 1; /* RX */
	if (fm_cmd(fm_fd, CMD_GEN_GOTO_MODE, 1, &p, NULL, NULL, IRPT_OP_SUCCEEDED) < 0) {
		fprintf(stderr, "GOTO_MODE(RX) failed\n");
		return 1;
	}
	p = 1; /* WIRED antenna (3.5mm headset shield) */
	fm_cmd(fm_fd, CMD_FMR_SET_ANTENNA, 1, &p, NULL, NULL, IRPT_OP_SUCCEEDED);
	p = 1; /* 100 kHz grid */
	fm_cmd(fm_fd, CMD_FMR_TN_SET_GRID, 1, &p, NULL, NULL, 0);
	uint16_t band_p[3] = { 0, 0, 760 }; /* EU/US 87.5-108 MHz */
	fm_cmd(fm_fd, CMD_FMR_TN_SET_BAND, 3, band_p, NULL, NULL, 0);
	p = 1; /* 50 us EU deemphasis */
	fm_cmd(fm_fd, CMD_FMR_RP_SET_DEEMPHASIS, 1, &p, NULL, NULL, 0);
	p = 2; /* Stereo blending */
	fm_cmd(fm_fd, CMD_FMR_RP_STEREO_SET_MODE, 1, &p, NULL, NULL, 0);
	uint16_t blend_p[2] = { 0x0005, 0x0100 };
	fm_cmd(fm_fd, CMD_FMR_RP_STEREO_BLENDING_RSSI, 2, blend_p, NULL, NULL, 0);
	p = 0x7FFF; /* 100% volume */
	fm_cmd(fm_fd, CMD_AUP_SET_VOLUME, 1, &p, NULL, NULL, 0);
	uint16_t mute_p[2] = { 0x0000, 0x0001 };
	fm_cmd(fm_fd, CMD_AUP_SET_MUTE, 2, mute_p, NULL, NULL, IRPT_OP_SUCCEEDED);
	p = 0x0000;
	fm_cmd(fm_fd, CMD_AUP_EXT_SET_MUTE, 1, &p, NULL, NULL, 0);

	uint32_t best_freq = 0;
	uint16_t best_rssi = 0;

	if (do_scan) {
		printf("Scanning FM 87.5..108.0 MHz (step %d kHz)...\n", scan_step);
		for (uint32_t f = 87500; f <= 108000 && !g_stop; f += scan_step) {
			if (fm_tune(fm_fd, f) < 0)
				continue;
			usleep(25000);
			uint16_t rssi = 0, st = 0;
			if (fm_get_rssi_stereo(fm_fd, &rssi, &st) == 0) {
				if (rssi > best_rssi) {
					best_rssi = rssi;
					best_freq = f;
				}
				if (rssi >= 0x0100 || st)
					printf("  %6.2f MHz : RSSI=0x%04x (%u) %s\n",
					       f / 1000.0, rssi, rssi, st ? "STEREO" : "mono");
			}
		}
		printf("Strongest station: %.2f MHz (RSSI=0x%04x / %u)\n",
		       best_freq / 1000.0, best_rssi, best_rssi);
	}

	if (!freq_khz && best_freq)
		freq_khz = best_freq;

	if (freq_khz) {
		if (fm_tune(fm_fd, freq_khz) < 0) {
			fprintf(stderr, "Tune %.2f MHz failed\n", freq_khz / 1000.0);
			return 1;
		}
		usleep(100000);
		uint16_t rssi = 0, st = 0;
		fm_get_rssi_stereo(fm_fd, &rssi, &st);
		printf("Tuned %.2f MHz: RSSI=0x%04x (%u) %s\n",
		       freq_khz / 1000.0, rssi, rssi, st ? "STEREO" : "mono");

		if (rds_secs > 0)
			fm_poll_rds(fm_fd, rds_secs);

		if (play_secs > 0) {
			if (start_cg2900_fm_i2s_stream(fm_fd, hci_fd) == 0) {
				run_audio_playback(play_secs, use_speaker);
				stop_cg2900_fm_i2s_stream(hci_fd);
			}
		}
	}

	/* Clean shutdown of FM IP */
	fm_send_simple(fm_fd, FM_FN_DISABLE);
	close(fm_fd);
	close(hci_fd);
	return 0;
}

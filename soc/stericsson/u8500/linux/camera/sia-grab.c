#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define LINUX
#define __ARM_LINUX
#include "cmioctl.h"
#include <cm/engine/api/channel_engine.h>

#define REPO "/lib/firmware/u8500-sva"
#define REPO_FALLBACK "/system/usr/share/nmf/repository/mmdsp_8500_v2"
#define FRAME_PHYS 0x0b000000u
#define FRAME_W 640
#define FRAME_H 480
#define FRAME_SIZE (FRAME_W * FRAME_H * 2)

static void *load_file(const char *path, size_t *out_sz)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0 && strncmp(path, REPO "/", sizeof(REPO)) == 0) {
		char alt[512];
		snprintf(alt, sizeof(alt), "%s/%s", REPO_FALLBACK, path + sizeof(REPO));
		fd = open(alt, O_RDONLY);
	}
	if (fd < 0) {
		fprintf(stderr, "open %s failed: %s\n", path, strerror(errno));
		return NULL;
	}
	struct stat st;
	if (fstat(fd, &st) < 0) {
		close(fd);
		return NULL;
	}
	void *buf = malloc(st.st_size);
	if (!buf) {
		close(fd);
		return NULL;
	}
	ssize_t n = read(fd, buf, st.st_size);
	close(fd);
	if (n != st.st_size) {
		free(buf);
		return NULL;
	}
	*out_sz = (size_t)st.st_size;
	return buf;
}

static int ch_fd = -1;
static volatile int got_grab_event = 0;
static volatile int stop_reader = 0;

static void *channel_reader(void *arg)
{
	(void)arg;
	uint8_t buf[512];
	while (!stop_reader) {
		ssize_t n = read(ch_fd, buf, sizeof(buf));
		if (n <= 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		t_os_message *m = (t_os_message *)buf;
		if (m->type == MSG_INTERFACE) {
			uint16_t *p = (uint16_t *)m->data.itf.params;
			size_t nwords = 0;
			size_t hdr = (size_t)((uint8_t *)m->data.itf.params - buf);
			if ((size_t)n > hdr)
				nwords = ((size_t)n - hdr) / 2;
			printf("[MPC->HOST] THIS=0x%lx method=%lu nwords=%zu:",
			       (unsigned long)m->data.itf.THIS,
			       (unsigned long)m->data.itf.methodIndex, nwords);
			for (size_t i = 0; i < nwords && i < 12; i++)
				printf(" 0x%04x", p[i]);
			printf("\n");
			if (m->data.itf.THIS == 0x2001)
				got_grab_event++;
		} else if (m->type == MSG_SERVICE) {
			printf("[SERVICE] type=%lu panicReason=%d core=%d info1=0x%lx info2=0x%lx\n",
			       (unsigned long)m->data.srv.type,
			       m->data.srv.data.panic.panicReason,
			       m->data.srv.data.panic.info.mpc.coreid,
			       (unsigned long)m->data.srv.data.panic.info.mpc.panicInfo1,
			       (unsigned long)m->data.srv.data.panic.info.mpc.panicInfo2);
		}
	}
	return NULL;
}

static void write_sysfs(const char *path, const char *val)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) {
		fprintf(stderr, "open %s failed: %s\n", path, strerror(errno));
		return;
	}
	ssize_t n = write(fd, val, strlen(val));
	if (n < 0)
		fprintf(stderr, "write %s failed: %s\n", path, strerror(errno));
	close(fd);
}

static int push_comp(int ctrl_fd, const char *name, const char *path)
{
	size_t sz = 0;
	void *data = load_file(path, &sz);
	if (!data)
		return -1;
	CM_PushComponent_t p = { .in = { .name = name, .data = data, .size = sz } };
	int rc = ioctl(ctrl_fd, CM_PUSHCOMPONENT, &p);
	free(data);
	printf("PushComponent(%s, %zu): rc=%d err=%d\n", name, sz, rc, p.out.error);
	return (rc == 0 && (p.out.error == 0 || p.out.error == -16)) ? 0 : -1;
}

static size_t check_frame(uint8_t *fbuf)
{
	size_t changed = 0;
	for (size_t i = 0; i < FRAME_SIZE; i++) {
		if (fbuf[i] != 0xa5)
			changed++;
	}
	return changed;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	const char *out_path = (argc > 1) ? argv[1] : "/frame.uyvy";

	int ctrl_fd = open("/dev/cm_control", O_RDWR);
	ch_fd = open("/dev/cm_channel", O_RDWR);
	int mem_fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (ctrl_fd < 0 || ch_fd < 0 || mem_fd < 0) {
		perror("open devices");
		return 1;
	}

	/* Print PRCMU SIA/BML clock regs */
	volatile uint32_t *prcmu = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, mem_fd, 0x80157000);
	if (prcmu != MAP_FAILED) {
		printf("PRCM_SIAMMDSPCLK_MGT(0x00c)=0x%08x PRCM_BMLCLK_MGT(0x04c)=0x%08x\n",
		       prcmu[0x00c / 4], prcmu[0x04c / 4]);
	}

	pthread_t tid;
	pthread_create(&tid, NULL, channel_reader, NULL);

	/* 1. Power on MT9V115 via runtime PM (VANA 1.2V ON, sensor in LP-11 NOT streaming yet!) */
	printf("Powering on MT9V115 (VANA 1.2V ON, LP-11 idle)...\n");
	write_sysfs("/sys/bus/i2c/devices/5-003d/power/control", "on\n");
	usleep(100000);

	/* 2. Push Executive Engine & create SIA domain */
	push_comp(ctrl_fd, "hybrid_hsem", REPO "/hybrid_hsem.elf4nmf");

	t_cm_domain_memory dom_mem = {
		.coreId = SIA_CORE_ID,
		.esramCode = { 0, 0x10000 },
		.esramData = { 0, 0x20000 },
		.sdramCode = { 0, 0x100000 },
		.sdramData = { 0, 0x200000 },
	};
	CM_CreateMemoryDomain_t cdom = { .in = { .domain = &dom_mem, .client = NMF_CURRENT_CLIENT } };
	int rc = ioctl(ctrl_fd, CM_CREATEMEMORYDOMAIN, &cdom);
	printf("CreateMemoryDomain(SIA): rc=%d err=%d dom=%u\n", rc, cdom.out.error, cdom.out.handle);
	if (rc < 0 || cdom.out.error != 0)
		return 1;
	t_cm_domain_id dom = cdom.out.handle;

	/* 3. Instantiate ext_ispctl & ext_grab */
	size_t sz_isp = 0, sz_grab = 0;
	void *elf_isp = load_file(REPO "/ext_ispctl.elf4nmf", &sz_isp);
	void *elf_grab = load_file(REPO "/ext_grab.elf4nmf", &sz_grab);
	if (!elf_isp || !elf_grab)
		return 1;

	CM_InstantiateComponent_t inst_isp = {
		.in = { "ext_ispctl", dom, NMF_SCHED_NORMAL, "ext_ispctl", elf_isp, sz_isp }
	};
	rc = ioctl(ctrl_fd, CM_INSTANTIATECOMPONENT, &inst_isp);
	printf("Instantiate(ext_ispctl): rc=%d err=%d\n", rc, inst_isp.out.error);

	CM_InstantiateComponent_t inst_grab = {
		.in = { "ext_grab", dom, NMF_SCHED_NORMAL, "ext_grab", elf_grab, sz_grab }
	};
	rc = ioctl(ctrl_fd, CM_INSTANTIATECOMPONENT, &inst_grab);
	printf("Instantiate(ext_grab): rc=%d err=%d\n", rc, inst_grab.out.error);

	if (prcmu != MAP_FAILED) {
		printf("After SIA boot: PRCM_SIAMMDSPCLK_MGT=0x%08x PRCM_BMLCLK_MGT=0x%08x\n",
		       prcmu[0x00c / 4], prcmu[0x04c / 4]);
	}

	/* 4. Bind Host <-> MPC */
	size_t sz_sk_cfg = 0, sz_sk_icmd = 0, sz_sk_grab = 0, sz_st_isp = 0, sz_st_grab = 0;
	void *sk_cfg = load_file(REPO "/_sk/ext_ispctl/api/cfg.elf4nmf", &sz_sk_cfg);
	void *sk_icmd = load_file(REPO "/_sk/ext_ispctl/api/cmd.elf4nmf", &sz_sk_icmd);
	void *sk_grab = load_file(REPO "/_sk/ext_grab/api/cmd.elf4nmf", &sz_sk_grab);
	void *st_isp = load_file(REPO "/_st/ext_ispctl/api/alert.elf4nmf", &sz_st_isp);
	void *st_grab = load_file(REPO "/_st/ext_grab/api/alert.elf4nmf", &sz_st_grab);

	CM_BindComponentFromCMCore_t b_ispcfg = {
		.in = { inst_isp.out.component, "iConfigure", 8, CM_MM_MPC_SDRAM24, sk_cfg, sz_sk_cfg }
	};
	ioctl(ctrl_fd, CM_BINDCOMPONENTFROMCMCORE, &b_ispcfg);

	CM_BindComponentFromCMCore_t b_ispcmd = {
		.in = { inst_isp.out.component, "iCommand", 8, CM_MM_MPC_SDRAM24, sk_icmd, sz_sk_icmd }
	};
	ioctl(ctrl_fd, CM_BINDCOMPONENTFROMCMCORE, &b_ispcmd);

	CM_BindComponentFromCMCore_t b_grabcmd = {
		.in = { inst_grab.out.component, "iCommand", 8, CM_MM_MPC_SDRAM24, sk_grab, sz_sk_grab }
	};
	ioctl(ctrl_fd, CM_BINDCOMPONENTFROMCMCORE, &b_grabcmd);

	CM_BindComponentToCMCore_t b_ispalert = {
		.in = { inst_isp.out.component, "iAlert[0]", 8, 0x1001, st_isp, sz_st_isp }
	};
	ioctl(ch_fd, CM_BINDCOMPONENTTOCMCORE, &b_ispalert);

	CM_BindComponentToCMCore_t b_grabalert = {
		.in = { inst_grab.out.component, "iAlert[0]", 8, 0x2001, st_grab, sz_st_grab }
	};
	ioctl(ch_fd, CM_BINDCOMPONENTTOCMCORE, &b_grabalert);

	printf("Binds: ispcfg=%d ispcmd=%d grabcmd=%d ispalert=%d grabalert=%d\n",
	       b_ispcfg.out.error, b_ispcmd.out.error, b_grabcmd.out.error,
	       b_ispalert.out.error, b_grabalert.out.error);

	/* 5. Start components */
	CM_StartComponent_t st1 = { .in = { inst_isp.out.component } };
	CM_StartComponent_t st2 = { .in = { inst_grab.out.component } };
	ioctl(ctrl_fd, CM_STARTCOMPONENT, &st1);
	ioctl(ctrl_fd, CM_STARTCOMPONENT, &st2);
	printf("Starts: ext_ispctl=%d ext_grab=%d\n", st1.out.error, st2.out.error);

	if (prcmu != MAP_FAILED) {
		printf("After StartComponent: SIAMMDSP=0x%08x BML=0x%08x IPI2C=0x%08x\n",
		       prcmu[0x00c / 4], prcmu[0x04c / 4], prcmu[0x068 / 4]);
	}

	/* Keep debug_mode=0 (real HW mode! setDebug(1) enables fake 0xdead/0x1337 sim mode!) */

	/* Subscribe to all alerts on both components */
	uint16_t isub[6] = { 0xffff, 0xffff, 0xffff, 0xffff, 0xffff, 0x0000 };
	CM_PushEventWithSize_t ev_isub = { .in = { b_ispcmd.out.host2mpcId, (t_event_params_handle)isub, sizeof(isub), 1 } };
	ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev_isub);

	uint16_t gsub[5] = { 0xffff, 0xffff, 0xffff, 0xffff, 0x0000 };
	CM_PushEventWithSize_t ev_gsub = { .in = { b_grabcmd.out.host2mpcId, (t_event_params_handle)gsub, sizeof(gsub), 2 } };
	ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev_gsub);

	/* Test round-trip callback: ext_ispctl.iCommand::readPageElement(0x0000, client=0) */
	uint16_t rpe[2] = { 0x0000, 0x0000 };
	CM_PushEventWithSize_t ev_rpe = { .in = { b_ispcmd.out.host2mpcId, (t_event_params_handle)rpe, sizeof(rpe), 0 } };
	ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev_rpe);
	printf("Pushed readPageElement test (err=%d), waiting 200ms...\n", ev_rpe.out.error);
	usleep(200000);

	/* 6. Configure Secondary CSI-2 interface while VANA=1.2V ON and sensor is in LP-11! */
	uint16_t sec_cfg[23];
	memset(sec_cfg, 0, sizeof(sec_cfg));
	sec_cfg[0] = 1;       /* CSI interface */
	sec_cfg[8] = 0;       /* 1 data lane */
	sec_cfg[9] = 4000 / 178; /* 22 */
	sec_cfg[10] = 24;     /* D-PHY v0.81b */
	sec_cfg[14] = 0x1e;   /* DT0 = YUV422 8-bit */
	sec_cfg[15] = 0x10;   /* DT1 */
	sec_cfg[16] = 0x10;   /* DT2 */
	sec_cfg[17] = 0x08;
	sec_cfg[18] = 0x08;
	sec_cfg[19] = 0x08;
	sec_cfg[20] = 1;      /* enable */
	CM_PushEventWithSize_t ev_cfg = { .in = { b_ispcfg.out.host2mpcId, (t_event_params_handle)sec_cfg, sizeof(sec_cfg), 1 } };
	ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev_cfg);
	printf("Push(Secondary_Interface_Configuration while LP-11): err=%d\n", ev_cfg.out.error);
	usleep(500000);
	/* Verify SIA MMDSP is still responsive after Secondary_Interface_Configuration! */
	ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev_rpe);
	printf("Post-cfg readPageElement probe: err=%d\n", ev_rpe.out.error);
	usleep(200000);

	/* 7. Prepare frame buffer at 0x0b000000 */
	uint8_t *fbuf = mmap(NULL, FRAME_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, mem_fd, FRAME_PHYS);
	if (fbuf == MAP_FAILED) {
		perror("mmap frame buffer");
		goto cleanup;
	}

	/* Arm ext_grab pipe=4 (GRAB_PIPE_ID_3 / CAM!) FIRST, THEN start MT9V115 LP-11 -> HS! */
	memset(fbuf, 0xa5, FRAME_SIZE);
	got_grab_event = 0;
	{
		uint32_t pipe_id = 4;
		uint16_t g[26];
		memset(g, 0, sizeof(g));
		g[0] = (uint16_t)(pipe_id & 0xffff);
		g[1] = (uint16_t)(pipe_id >> 16);
		g[2] = 0; g[3] = 0;                  /* GRBFMT_YUV422_RASTER_INTERLEAVED */
		g[4] = FRAME_W; g[5] = FRAME_H;
		g[8] = FRAME_W; g[9] = FRAME_H;
		g[10] = (uint16_t)(FRAME_PHYS & 0xffff);
		g[11] = (uint16_t)(FRAME_PHYS >> 16);
		g[14] = 1;                           /* disable_grab_cache = 1 */
		g[22] = (uint16_t)(FRAME_SIZE & 0xffff);
		g[23] = (uint16_t)(FRAME_SIZE >> 16);

		CM_PushEventWithSize_t ev_exec = {
			.in = { b_grabcmd.out.host2mpcId, (t_event_params_handle)g, sizeof(g), 1 }
		};
		ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev_exec);
		printf("Push(ext_grab.execute pipe=4 BEFORE stream start): err=%d\n", ev_exec.out.error);
	}
	usleep(100000);
	printf("Starting MT9V115 streaming (LP-11 -> HS)...\n");
	write_sysfs("/sys/bus/i2c/devices/5-003d/stream", "1\n");

	for (int i = 0; i < 40; i++) {
		usleep(100000);
		if (got_grab_event >= 1)
			break;
	}
	size_t ch0 = check_frame(fbuf);
	printf("  pipe=4 (armed before stream) -> grab_events=%d changed=%zu / %u (first 16:",
	       got_grab_event, ch0, FRAME_SIZE);
	for (int i = 0; i < 16; i++)
		printf(" %02x", fbuf[i]);
	printf(")\n");

	if (ch0 > 0) {
		/* Grab a 2nd & 3rd frame too so AE/AWB settles! */
		for (int f = 1; f <= 3; f++) {
			got_grab_event = 0;
			uint16_t g[26];
			memset(g, 0, sizeof(g));
			g[0] = 4;
			g[4] = FRAME_W; g[5] = FRAME_H;
			g[8] = FRAME_W; g[9] = FRAME_H;
			g[10] = (uint16_t)(FRAME_PHYS & 0xffff);
			g[11] = (uint16_t)(FRAME_PHYS >> 16);
			g[14] = 1;
			g[22] = (uint16_t)(FRAME_SIZE & 0xffff);
			g[23] = (uint16_t)(FRAME_SIZE >> 16);
			CM_PushEventWithSize_t ev_exec = {
				.in = { b_grabcmd.out.host2mpcId, (t_event_params_handle)g, sizeof(g), 1 }
			};
			usleep(150000);
			ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev_exec);
			for (int i = 0; i < 20; i++) {
				usleep(50000);
				if (got_grab_event >= 1)
					break;
			}
			printf("  settled frame %d -> grab_events=%d changed=%zu\n", f, got_grab_event, check_frame(fbuf));
		}
		int ofd = open(out_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
		if (ofd >= 0) {
			ssize_t wn = write(ofd, fbuf, FRAME_SIZE);
			close(ofd);
			printf("SAVED %zd bytes to %s!\n", wn, out_path);
		} else {
			perror(out_path);
		}
		goto done_grab;
	}

	/* If first shot didn't catch it, retry pipe=4 while already streaming */
	{
		uint32_t pipe_id = 4;
		uint16_t ab[3] = { (uint16_t)pipe_id, 0, 0 };
		CM_PushEventWithSize_t ev_ab = {
			.in = { b_grabcmd.out.host2mpcId, (t_event_params_handle)ab, sizeof(ab), 0 }
		};
		ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev_ab);
		usleep(50000);

		memset(fbuf, 0xa5, FRAME_SIZE);
		got_grab_event = 0;
		uint16_t g[26];
		memset(g, 0, sizeof(g));
		g[0] = 4;
		g[4] = FRAME_W; g[5] = FRAME_H;
		g[8] = FRAME_W; g[9] = FRAME_H;
		g[10] = (uint16_t)(FRAME_PHYS & 0xffff);
		g[11] = (uint16_t)(FRAME_PHYS >> 16);
		g[14] = 1;
		g[22] = (uint16_t)(FRAME_SIZE & 0xffff);
		g[23] = (uint16_t)(FRAME_SIZE >> 16);
		CM_PushEventWithSize_t ev_exec = {
			.in = { b_grabcmd.out.host2mpcId, (t_event_params_handle)g, sizeof(g), 1 }
		};
		ioctl(ctrl_fd, CM_PUSHEVENTWITHSIZE, &ev_exec);
		for (int i = 0; i < 30; i++) {
			usleep(100000);
			if (got_grab_event >= 1)
				break;
		}
		size_t ch = check_frame(fbuf);
		printf("  pipe=4 (retry while streaming) -> grab_events=%d changed=%zu / %u (first 16:",
		       got_grab_event, ch, FRAME_SIZE);
		for (int i = 0; i < 16; i++)
			printf(" %02x", fbuf[i]);
		printf(")\n");
		if (ch > 0) {
			int ofd = open(out_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
			if (ofd >= 0) {
				ssize_t wn = write(ofd, fbuf, FRAME_SIZE);
				close(ofd);
				printf("SAVED %zd bytes to %s!\n", wn, out_path);
			} else {
				perror(out_path);
			}
		}
	}

done_grab:
	write_sysfs("/sys/bus/i2c/devices/5-003d/stream", "0\n");
	write_sysfs("/sys/bus/i2c/devices/5-003d/power/control", "auto\n");
	munmap(fbuf, FRAME_SIZE);

cleanup:
	stop_reader = 1;
	ioctl(ch_fd, CM_FLUSHCHANNEL);
	pthread_join(tid, NULL);
	if (prcmu != MAP_FAILED)
		munmap((void *)prcmu, 0x1000);
	close(ch_fd);
	close(ctrl_fd);
	close(mem_fd);
	return 0;
}

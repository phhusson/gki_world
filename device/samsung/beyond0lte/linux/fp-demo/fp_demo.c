// SPDX-License-Identifier: GPL-2.0-only
/*
 * EGIS ET523 FINGER trustlet demo for the Galaxy S10e (beyond0lte).
 *
 * Talks to the deployed stock FINGER trustlet through the stock
 * libbauthtzcommon.so / libteecl.so / tzdev stack.  The calibration blob is
 * /tmp/calib.dat (22084 bytes, pulled from the stock GSI userdata
 * /data/vendor/biometrics/meta/calib.dat).  The demo mirrors the stock
 * HAL/service sequence: prepare (cmd1 62/41/42/7/0), power-cycle around
 * Control_OP 83/84, then BAuth enroll (cmd2/3/4) or identify (cmd5/6/7).
 *
 * Usage:
 *   fp_demo selftest [--calib PATH]
 *   fp_demo enroll [-u USER] [-b BIOINDEX] [-s STOREPATH]
 *                  [--template OUT] [--meta OUT] [--timeout SEC]
 *   fp_demo identify -t TEMPLATE [-m META] [-u USER] [-s STOREPATH]
 *                    [--timeout SEC]
 */
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

int BAuth_Open(void *a, int b);
int BAuth_Close(void);
int BAuth_SessionOpen(int type);
int BAuth_SessionClose(void);
int BAuth_Type_Check(uint32_t *arg);
int BAuth_Prepare(uint32_t *op, void *in, uint32_t inlen, void *out,
		  uint32_t *outlen, uint32_t *outword);
int BAuth_Control_OP(uint32_t *op, char *str, void *buf, uint32_t len,
		     void *out, uint32_t *outlen);
int BAuth_Enroll_Init(uint32_t *op, char *userid, uint32_t userid_len,
		      uint32_t bioindex, uint32_t *out, uint32_t arg5,
		      char *storepath);
int BAuth_Enroll_Do(uint32_t *op, void *outbuf, uint32_t *outlen,
		    uint32_t *out3, uint32_t *out4, uint32_t *out5);
int BAuth_Enroll_Final(uint32_t *op, void *buf, uint32_t *outword);
int BAuth_Identify_Init(uint32_t *op, char *uid, uint32_t uidlen,
			void *tpl, uint32_t tpllen, void *meta, uint32_t metalen,
			uint32_t *index, void *outbuf, uint32_t *outlen,
			void *userinfo, char *storepath);
int BAuth_Identify_Do(uint32_t *op, void *out1, uint32_t *inout2,
		      void *outbuf, uint32_t *outlen, uint32_t *out5,
		      void *userinfo);
int BAuth_Identify_Final(uint32_t *op, void *buf, uint32_t *outword);

#define CALIB_DEFAULT	"/tmp/calib.dat"
#define STORE_DEFAULT	"/data/vendor/biometrics/ta/dta"
#define USER_DEFAULT	"User_0"
#define TPL_MAX		0x3d400
#define META_MAX	0xa000
#define FINAL_BUF_SIZE	0x10a010

static const char *store_path = STORE_DEFAULT;
static const char *user_id = USER_DEFAULT;
static uint8_t *calib_buf;
static uint32_t calib_len;

static long long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int load_file(const char *path, uint8_t *buf, uint32_t max, uint32_t *len)
{
	int fd = open(path, O_RDONLY);
	ssize_t n;

	if (fd < 0) {
		fprintf(stderr, "open %s failed\n", path);
		return -1;
	}
	n = read(fd, buf, max);
	close(fd);
	if (n < 0) {
		fprintf(stderr, "read %s failed\n", path);
		return -1;
	}
	*len = (uint32_t)n;
	return 0;
}

static int save_file(const char *path, const void *buf, uint32_t len)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	const uint8_t *p = buf;
	uint32_t done = 0;

	if (fd < 0) {
		fprintf(stderr, "open %s failed\n", path);
		return -1;
	}
	while (done < len) {
		ssize_t n = write(fd, p + done, len - done);

		if (n <= 0) {
			fprintf(stderr, "write %s failed\n", path);
			close(fd);
			return -1;
		}
		done += (uint32_t)n;
	}
	close(fd);
	printf("saved %s (%u bytes)\n", path, len);
	return 0;
}

static void fp_power(int on)
{
	int fd = open("/proc/fpdevctrl", O_WRONLY);
	char c = on ? '1' : '0';

	if (fd >= 0) {
		write(fd, &c, 1);
		close(fd);
	}
}

static int ctrl_op(uint32_t op, const char *str, void *buf, uint32_t len,
		   void *out, uint32_t *outlen, const char *tag)
{
	uint32_t opv = op;
	int r = BAuth_Control_OP(&opv, (char *)str, buf, len, out, outlen);

	if (outlen)
		printf("Control_OP %s (%u): ret=%d out_op=%u len=%u\n",
		       tag, op, r, opv, *outlen);
	else
		printf("Control_OP %s (%u): ret=%d out_op=%u\n",
		       tag, op, r, opv);
	return r;
}

static int load_calib(const char *path)
{
	uint8_t *buf = calloc(1, 0x10000);

	if (!buf)
		return -1;
	calib_buf = buf;
	if (load_file(path, calib_buf, 0x10000, &calib_len))
		return -1;
	printf("calibration: %s (%u bytes)\n", path, calib_len);
	return 0;
}

static int wait_drdy_low(long long deadline_ms)
{
	int fd = open("/dev/mem", O_RDONLY | O_SYNC);
	volatile uint32_t *p;
	uint32_t val;

	if (fd < 0)
		return -1;
	p = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, fd, 0x15850000);
	if (p == MAP_FAILED) {
		close(fd);
		return -1;
	}
	while (now_ms() < deadline_ms) {
		val = p[0x24 / 4];
		if (!(val & (1u << 3))) {
			printf("DRDY low (gpa1=%#x)\n", val);
			munmap((void *)p, 0x1000);
			close(fd);
			return 0;
		}
		usleep(1000);
	}
	munmap((void *)p, 0x1000);
	close(fd);
	return 1;
}

static void fp_power_cycle(uint32_t wait_ms)
{
	if (!wait_ms)
		wait_ms = 15;
	if (wait_ms > 2000)
		wait_ms = 2000;
	if (ctrl_op(83, NULL, NULL, 0, NULL, NULL, "power-off"))
		printf("warning: Control_OP 83 failed\n");
	fp_power(0);
	usleep(wait_ms * 1000);
	fp_power(1);
	if (ctrl_op(84, NULL, NULL, 0, NULL, NULL, "power-on"))
		printf("warning: Control_OP 84 failed\n");
}

static int handle_op(uint32_t op, uint32_t out5, long long deadline)
{
	if (op == 62) {
		fp_power_cycle(out5);
		return 0;
	}
	if (op == 7) {
		usleep((out5 ? out5 : 100) * 1000);
		return 0;
	}
	if (op == 4) {
		int w = wait_drdy_low(deadline);

		if (w < 0) {
			usleep(20000);
			return 0;
		}
		return w;
	}
	if (op == 5 || op == 6 || op == 41 || op == 42 || op == 51)
		return 0;
	usleep(10000);
	return 0;
}

static int prepare_trustlet(uint32_t type_arg)
{
	uint8_t *out = calloc(1, 0xa000);
	uint32_t op, outlen, word, ty;
	int r;

	if (!out)
		return -1;

	ty = type_arg;
	r = BAuth_Type_Check(&ty);
	printf("Type_Check(%u): ret=%d sensor_type=%u\n", type_arg, r, ty);
	if (r) {
		free(out);
		return r;
	}

	/*
	 * Mirror FPBAuthService::common_prepare: pass *op = 1 on each call
	 * (with calib_buf loaded) and service returned opcodes until op == 0.
	 */
	for (int i = 0; i < 16; i++) {
		op = 1;
		outlen = 0;
		word = 0;
		r = BAuth_Prepare(&op, calib_buf, calib_len, out,
				  &outlen, &word);
		printf("Prepare[%d]: ret=%d op=%u len=%u word=%u\n",
		       i, r, op, outlen, word);
		if (r) {
			free(out);
			return r;
		}
		if (op == 0)
			break;
		if (op == 62)
			fp_power_cycle(word ? word : 15);
		else if (op == 7)
			usleep((word ? word : 100) * 1000);
	}

	free(out);
	return 0;
}

static int common_open(void)
{
	int r = BAuth_Open(NULL, 0);

	printf("BAuth_Open: %d\n", r);
	if (r)
		return r;
	r = BAuth_SessionOpen(3);
	printf("BAuth_SessionOpen(3): %d\n", r);
	return r;
}

static void common_close(void)
{
	printf("BAuth_SessionClose: %d\n", BAuth_SessionClose());
	printf("BAuth_Close: %d\n", BAuth_Close());
}

static int cmd_selftest(uint32_t type_arg)
{
	uint32_t iop = 0, ilen = 0, idx = 0xffffffff;
	uint8_t *iout = calloc(1, 0x1000);
	uint8_t *dobuf = calloc(1, TPL_MAX);
	uint8_t userinfo[128] = {0};
	uint32_t out3[3], out4, out5, dolen, eop;
	int r;

	if (common_open())
		return 1;
	r = prepare_trustlet(type_arg);
	if (r)
		goto out;

	/* Non-touch sanity check: enroll init and first state transitions. */
	eop = 1;
	r = BAuth_Enroll_Init(&eop, (char *)user_id, strlen(user_id), 1,
			      &out3[0], 7, (char *)store_path);
	printf("Enroll_Init: ret=%d op=%u bio=%u\n", r, eop, out3[0]);
	if (!r) {
		for (int i = 0; i < 4; i++) {
			uint32_t dop = 1;

			memset(out3, 0, sizeof(out3));
			out4 = out5 = dolen = 0;
			r = BAuth_Enroll_Do(&dop, dobuf, &dolen, out3,
					    &out4, &out5);
			printf("Enroll_Do[%d]: ret=%d op=%u "
			       "len=%u out3=%u,%u,%u out4=%#x out5=%u\n",
			       i, r, dop, dolen, out3[0], out3[1],
			       out3[2], out4, out5);
			if (r || dop == 0 || dop == 4)
				break;
			if (dop == 62)
				fp_power_cycle(out5);
			else
				usleep(10000);
		}
	}

	/* Empty Identify_Init is the stock way to reset identify state. */
	memset(iout, 0, 0x1000);
	memset(userinfo, 0, sizeof(userinfo));
	iop = 0;
	ilen = 0;
	idx = 0xffffffff;
	r = BAuth_Identify_Init(&iop, NULL, 0, NULL, 0, NULL, 0, &idx,
				iout, &ilen, userinfo, (char *)store_path);
	printf("Identify_Init(empty): ret=%d op=%u len=%u index=%d\n",
	       r, iop, ilen, (int32_t)idx);
out:
	free(dobuf);
	free(iout);
	common_close();
	return r ? 1 : 0;
}

static int cmd_enroll(uint32_t bioindex, long timeout_s,
		      const char *tpl_out, const char *meta_out)
{
	uint8_t *dobuf = calloc(1, TPL_MAX + 0x20);
	uint8_t *meta = calloc(1, META_MAX);
	uint8_t *final = calloc(1, FINAL_BUF_SIZE);
	uint32_t out3[3], out4, out5, dolen = 0, op = 1, outword = 0;
	uint32_t meta_len = META_MAX, final_len = 0, progress = 0;
	long long deadline;
	int r = 0, enrolled = 0, saved_tpl = 0, saved_meta = 0;

	if (!dobuf || !meta || !final)
		return 1;
	if (common_open())
		goto fail;
	if (prepare_trustlet(4))
		goto fail;

	printf("Touch the fingerprint sensor now (timeout %ld s)...\n",
	       timeout_s);
	deadline = now_ms() + timeout_s * 1000LL;

	/*
	 * Mirror FPBAuthService::enroll:
	 *   for each touch until out3[0] == 100:
	 *     Enroll_Init(*op = 1)
	 *     Enroll_Do(*op = 1) loop until op == 0 or error
	 *     if out3[0] == 100: done (template is in dobuf)
	 *     Enroll_Final(*op = 1) loop (finger-lift / re-arm) until op == 0
	 */
	while (!enrolled && now_ms() < deadline) {
		op = 1;
		memset(out3, 0, sizeof(out3));
		out4 = out5 = 0;
		r = BAuth_Enroll_Init(&op, (char *)user_id, strlen(user_id),
				      bioindex, &out3[0], 7,
				      (char *)store_path);
		printf("Enroll_Init(user=%s bio=%u): ret=%d op=%u out=%u\n",
		       user_id, bioindex, r, op, out3[0]);
		if (r)
			goto fail;

		while (now_ms() < deadline) {
			uint32_t dop = 1;

			memset(out3, 0, sizeof(out3));
			out4 = out5 = dolen = 0;
			r = BAuth_Enroll_Do(&dop, dobuf, &dolen, out3,
					    &out4, &out5);
			printf("Enroll_Do: ret=%d op=%u len=%u "
			       "out3=%u,%u,%u out4=%#x out5=%u\n",
			       r, dop, dolen, out3[0], out3[1], out3[2],
			       out4, out5);
			op = dop;
			if (r || op == 0)
				break;
			if (handle_op(op, out5, deadline) > 0)
				goto timed_out;
		}

		if (r == 0 && op == 0 && out3[0] == 100) {
			enrolled = 1;
			progress = 100;
			printf(">>> ENROLL COMPLETE: 100%% (template %u bytes) <<<\n",
			       dolen);
			break;
		}

		if ((r == 0 && op == 0) || r == 38 || r == 39 || r == 41) {
			if (r == 0) {
				progress = out3[0];
				printf(">>> Progress: %u%% (count=%u) — lift finger, then touch again <<<\n",
				       out3[0], out3[1]);
			} else {
				printf(">>> Capture retry (ret=%d, out4=%#x, progress=%u%%) — lift finger, then touch again <<<\n",
				       r, out4, progress);
			}

			/* Finger-lift / re-arm loop via BAuth_Enroll_Final. */
			while (now_ms() < deadline) {
				uint32_t fop = 1;

				memset(final, 0, FINAL_BUF_SIZE);
				outword = 0;
				r = BAuth_Enroll_Final(&fop, final, &outword);
				printf("Enroll_Final: ret=%d op=%u outword=%u\n",
				       r, fop, outword);
				if (r || fop == 0)
					break;
				if (handle_op(fop, outword, deadline) > 0)
					goto timed_out;
			}
			continue;
		}

		fprintf(stderr, "Enroll_Do failed: %d (out4=%#x)\n", r, out4);
		goto fail;
	}

timed_out:
	if (!enrolled) {
		fprintf(stderr, "enroll timed out at progress=%u%% op=%u\n",
			progress, op);
		goto fail;
	}

	if (dolen > TPL_MAX)
		dolen = TPL_MAX;
	if (dolen && tpl_out) {
		if (!save_file(tpl_out, dobuf, dolen))
			saved_tpl = 1;
	}

	/*
	 * The stock service fetches template metadata with Control_OP(45,
	 * userid, NULL, 0, meta_buf, &meta_len) and stores it as type 3.
	 */
	meta_len = META_MAX;
	if (ctrl_op(45, user_id, NULL, 0, meta, &meta_len, "get-metadata")) {
		fprintf(stderr, "warning: metadata fetch failed\n");
	} else {
		printf("metadata length: %u\n", meta_len);
		if (meta_len && meta_out) {
			if (!save_file(meta_out, meta, meta_len))
				saved_meta = 1;
		}
		/* Best-effort metadata finalize/notify, matching stock. */
		(void)ctrl_op(46, user_id, meta, meta_len, final, &final_len,
			      "metadata-final");
	}

	/* Finalize sensor state after 100% completion. */
	for (int i = 0; i < 16; i++) {
		uint32_t fop = 1;

		memset(final, 0, FINAL_BUF_SIZE);
		outword = 0;
		r = BAuth_Enroll_Final(&fop, final, &outword);
		final_len = *(uint32_t *)(final + 0x10a008);
		printf("Enroll_Final(done): ret=%d op=%u outword=%u hdr=%u,%u "
		       "payload_len=%u\n", r, fop, outword,
		       ((uint32_t *)final)[0], ((uint32_t *)final)[1],
		       final_len);
		if (r || fop == 0)
			break;
		if (fop == 62)
			fp_power_cycle(outword);
		else if (fop == 7)
			usleep((outword ? outword : 100) * 1000);
	}

	if (tpl_out && !saved_tpl)
		fprintf(stderr, "warning: no template saved\n");
	if (meta_out && !saved_meta)
		fprintf(stderr, "warning: no metadata saved\n");
	common_close();
	return (saved_tpl || !tpl_out) && (saved_meta || !meta_out) ? 0 : 1;
fail:
	common_close();
	return 1;
}

static int cmd_identify(const char *tpl_path, const char *meta_path,
			long timeout_s)
{
	uint8_t *tpl = calloc(1, TPL_MAX);
	uint8_t *meta = calloc(1, META_MAX);
	uint8_t *out = calloc(1, TPL_MAX + 0x20);
	uint8_t *final = calloc(1, FINAL_BUF_SIZE);
	uint8_t userinfo[128] = {0};
	uint32_t tpl_len = 0, meta_len = 0, op, outlen, idx, out5 = 0;
	uint32_t out1[4] = {0}, inout2 = 0, outword = 0, final_len = 0;
	long long deadline;
	int r, last_op = -1;

	if (!tpl || !meta || !out || !final)
		return 1;
	if (load_file(tpl_path, tpl, TPL_MAX, &tpl_len))
		goto fail;
	{
		int nonzero = 0;

		for (uint32_t j = 0; j < tpl_len; j++) {
			if (tpl[j]) {
				nonzero = 1;
				break;
			}
		}
		if (!tpl_len || !nonzero) {
			fprintf(stderr, "invalid empty/zero template: %s\n",
				tpl_path);
			goto fail;
		}
	}
	printf("template: %s (%u bytes)\n", tpl_path, tpl_len);
	if (meta_path) {
		if (load_file(meta_path, meta, META_MAX, &meta_len))
			goto fail;
		printf("metadata: %s (%u bytes)\n", meta_path, meta_len);
	}
	if (meta_len > 0x400) {
		printf("warning: truncating metadata to 1024 bytes "
		       "(Identify_Init limit)\n");
		meta_len = 0x400;
	}
	if (common_open())
		goto fail;
	if (prepare_trustlet(4))
		goto fail;

	/*
	 * Do NOT call Identify_Init(empty) first: in the TA, Identify_Init(empty)
	 * transitions the identify state from idle (0x7fffffff) to active-empty (1),
	 * causing the subsequent Identify_Init(template) to fail with FPLOG 050502 1
	 * and skip loading the template. Mirror FPBAuthService::identify directly.
	 */
	memset(out, 0, TPL_MAX + 0x20);
	memset(userinfo, 0, sizeof(userinfo));
	/*
	 * Setting hw_auth_token_t.version (userinfo[0]) != 0 tells the TA
	 * (ta.dis 0xd764 -> 0xdce8) to skip Android Keymaster HAT HMAC signing
	 * on match instead of failing with ret=29 when no Keymaster key is loaded.
	 */
	userinfo[0] = 0xff;
	op = 1;
	outlen = 0;
	idx = 0;
	r = BAuth_Identify_Init(&op, (char *)user_id, strlen(user_id),
				tpl, tpl_len, meta, meta_len, &idx, out,
				&outlen, userinfo, (char *)store_path);
	printf("Identify_Init(template): ret=%d op=%u len=%u index=%d\n",
	       r, op, outlen, (int32_t)idx);
	if (r)
		goto fail;

	printf("Touch the fingerprint sensor now (timeout %ld s)...\n",
	       timeout_s);
	deadline = now_ms() + timeout_s * 1000LL;
	op = 1;
	while (now_ms() < deadline) {
		uint32_t dop = 1; /* stock ALWAYS passes 1 (libbauthserver 0x50618) */

		memset(out1, 0, sizeof(out1));
		inout2 = 0;
		outlen = 0;
		out5 = 0;
		r = BAuth_Identify_Do(&dop, out1, &inout2, out, &outlen,
				      &out5, userinfo);
		printf("Identify_Do: ret=%d op=%u out1=%u,%u "
		       "event=%u len=%u out5=%u\n", r, dop,
		       out1[0], out1[1], inout2, outlen, out5);
		op = dop;
		if (r == 32) {
			printf(">>> NO MATCH (ret=32) <<<\n");
			break;
		}
		if (r) {
			fprintf(stderr, "Identify_Do failed: %d (event=%#x)\n",
				r, inout2);
			goto fail;
		}
		if (op == 0 || out1[0] || out1[1]) {
			printf(">>> MATCH! out1=%u,%u len=%u <<<\n",
			       out1[0], out1[1], outlen);
			break;
		}
		if (handle_op(op, out5, deadline) > 0)
			break;
	}
	printf("identify loop ended at ret=%d op=%u out1=%u,%u\n",
	       r, op, out1[0], out1[1]);
	if (r == 0 && op != 0 && !out1[0] && !out1[1]) {
		fprintf(stderr, "identify timed out without a touch\n");
		goto fail;
	}

	/* Stock calls Control_OP(46) before Identify_Final. */
	{
		uint32_t meta_out_len = META_MAX;

		(void)ctrl_op(46, user_id, meta, meta_len, final,
			      &meta_out_len, "identify-notify");
	}
	{
		int id_ret = r;

		for (int i = 0; i < 16; i++) {
			uint32_t fop = 1;

			memset(final, 0, FINAL_BUF_SIZE);
			outword = 0;
			r = BAuth_Identify_Final(&fop, final, &outword);
			final_len = *(uint32_t *)(final + 0x10a008);
			printf("Identify_Final: ret=%d op=%u outword=%u hdr=%u,%u "
			       "payload_len=%u\n", r, fop, outword,
			       ((uint32_t *)final)[0], ((uint32_t *)final)[1],
			       final_len);
			if (r || fop == 0)
				break;
			if (handle_op(fop, outword, deadline) > 0)
				break;
		}
		if (final_len && final_len <= META_MAX) {
			printf("final payload first bytes:");
			for (uint32_t i = 0; i < final_len && i < 32; i++)
				printf(" %02x", final[8 + i]);
			printf("\n");
		}
		common_close();
		return (id_ret || r) ? 1 : 0;
	}
fail:
	common_close();
	return 1;
}

static uint32_t parse_u32(const char *s)
{
	uint32_t v = 0;

	if (!s)
		return 0;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		s += 2;
		while (*s) {
			int c = *s++;
			v <<= 4;
			if (c >= '0' && c <= '9')
				v += c - '0';
			else if (c >= 'a' && c <= 'f')
				v += c - 'a' + 10;
			else if (c >= 'A' && c <= 'F')
				v += c - 'A' + 10;
			else
				break;
		}
	} else {
		while (*s >= '0' && *s <= '9')
			v = v * 10 + (*s++ - '0');
	}
	return v;
}

static long parse_long(const char *s)
{
	long v = 0;
	int neg = 0;

	if (!s)
		return 0;
	if (*s == '-') {
		neg = 1;
		s++;
	}
	v = (long)parse_u32(s);
	return neg ? -v : v;
}

static void usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  fp_demo selftest [--calib PATH] [--type N]\n"
		"  fp_demo enroll [-u USER] [-b BIOINDEX] [-s STOREPATH]\n"
		"                  [--template OUT] [--meta OUT] [--timeout SEC]\n"
		"  fp_demo identify -t TEMPLATE [-m META] [-u USER]\n"
		"                    [-s STOREPATH] [--timeout SEC]\n");
}

int main(int argc, char **argv)
{
	const char *calib_path = CALIB_DEFAULT;
	const char *tpl = NULL, *meta = NULL;
	const char *tpl_out = NULL, *meta_out = NULL;
	long timeout_s = 30;
	uint32_t bioindex = 1, type_arg = 4;
	const char *cmd;
	int i;

	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2) {
		usage();
		return 2;
	}
	cmd = argv[1];
	for (i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "-u") && i + 1 < argc)
			user_id = argv[++i];
		else if (!strcmp(argv[i], "-s") && i + 1 < argc)
			store_path = argv[++i];
		else if (!strcmp(argv[i], "-b") && i + 1 < argc)
			bioindex = parse_u32(argv[++i]);
		else if (!strcmp(argv[i], "--calib") && i + 1 < argc)
			calib_path = argv[++i];
		else if (!strcmp(argv[i], "--type") && i + 1 < argc)
			type_arg = parse_u32(argv[++i]);
		else if (!strcmp(argv[i], "-t") && i + 1 < argc)
			tpl = argv[++i];
		else if (!strcmp(argv[i], "-m") && i + 1 < argc)
			meta = argv[++i];
		else if (!strcmp(argv[i], "--template") && i + 1 < argc)
			tpl_out = argv[++i];
		else if (!strcmp(argv[i], "--meta") && i + 1 < argc)
			meta_out = argv[++i];
		else if (!strcmp(argv[i], "--timeout") && i + 1 < argc)
			timeout_s = parse_long(argv[++i]);
		else {
			fprintf(stderr, "unknown option: %s\n", argv[i]);
			usage();
			return 2;
		}
	}

	if (load_calib(calib_path))
		return 1;
	if (!strcmp(cmd, "selftest"))
		return cmd_selftest(type_arg);
	if (!strcmp(cmd, "enroll"))
		return cmd_enroll(bioindex, timeout_s, tpl_out, meta_out);
	if (!strcmp(cmd, "identify")) {
		if (!tpl) {
			fprintf(stderr, "identify needs -t TEMPLATE\n");
			usage();
			return 2;
		}
		return cmd_identify(tpl, meta, timeout_s);
	}
	usage();
	return 2;
}

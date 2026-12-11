/* Freestanding ARM harness: load the prelinked vendor libvcodecdrv.so,
 * install logging stubs for the H264_HAL register helpers, and call the
 * vendor open/bitstream-fetch sequence in order.
 */
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long u64;

#include "/tmp/vcodec-syms.h"
#ifndef VENDOR_BASE
#error "generate /tmp/vcodec-syms.h first"
#endif

#define REG_SYS     0x30000000u
#define REG_MISC    0x30045000u
#define REG_VLD     0x30040000u
#define REG_VLDTOP  0x30040800u
#define REG_MC      0x30041000u
#define REG_AVCVLD  0x30042000u
#define REG_AVCMV   0x30043000u
#define REG_PP      0x30044000u

#define CTX         0x31000000u
#define BUFINFO     0x31100000u
#define BUF         0x31200000u
#define PREDINFO    0x31300000u
#define ARG1        0x31400000u
#define ARG2        0x31500000u
#define RELOCBUF    0x32000000u
#define RELOC_MAX   0x100000u

static inline long sc6(long n, long a, long b, long c, long d, long e, long f)
{
	register long r7 asm("r7") = n;
	register long r0 asm("r0") = a;
	register long r1 asm("r1") = b;
	register long r2 asm("r2") = c;
	register long r3 asm("r3") = d;
	register long r4 asm("r4") = e;
	register long r5 asm("r5") = f;
	asm volatile("svc 0" : "+r"(r0)
		     : "r"(r7), "r"(r1), "r"(r2), "r"(r3), "r"(r4), "r"(r5)
		     : "memory");
	return r0;
}

static void sys_exit(int code) { sc6(1, code, 0, 0, 0, 0, 0); for (;;) {} }
static long sys_write(int fd, const void *p, u32 n) { return sc6(4, fd, (long)p, n, 0, 0, 0); }
static long sys_read(int fd, void *p, u32 n) { return sc6(3, fd, (long)p, n, 0, 0, 0); }
static long sys_open(const char *p, int fl, int mode) { return sc6(5, (long)p, fl, mode, 0, 0, 0); }
static long sys_close(int fd) { return sc6(6, fd, 0, 0, 0, 0, 0); }
static void *sys_mmap2(void *addr, u32 len, int prot, int flags, int fd, u32 off)
{
	return (void *)sc6(192, (long)addr, len, prot, flags, fd, off >> 12);
}
static long sys_mprotect(void *addr, u32 len, int prot) { return sc6(125, (long)addr, len, prot, 0, 0, 0); }

static u32 slen(const char *s) { u32 n = 0; while (s[n]) n++; return n; }
static int streq(const char *a, const char *b)
{
	while (*a && *a == *b) { a++; b++; }
	return *a == *b;
}
static void put(const char *s) { sys_write(1, s, slen(s)); }
static void puthex(u32 v)
{
	char b[11]; int i = 10; b[10] = 0;
	do { b[--i] = "0123456789abcdef"[v & 15]; v >>= 4; } while (v);
	put(&b[i]);
}

static void *memcpy_(void *d, const void *s, u32 n)
{
	u8 *dd = d; const u8 *ss = s;
	while (n--) *dd++ = *ss++;
	return d;
}
static void *memset_(void *d, int c, u32 n)
{
	u8 *dd = d;
	while (n--) *dd++ = (u8)c;
	return d;
}
static void *memmove_(void *d, const void *s, u32 n)
{
	u8 *dd = d; const u8 *ss = s;
	if (dd < ss) { while (n--) *dd++ = *ss++; }
	else { dd += n; ss += n; while (n--) *--dd = *--ss; }
	return d;
}

static u32 read_file(const char *path, void *dst, u32 max)
{
	long fd = sys_open(path, 0, 0);
	if (fd < 0) return 0xffffffffu;
	u32 tot = 0;
	for (;;) {
		long n = sys_read((int)fd, (u8 *)dst + tot, max - tot);
		if (n <= 0) break;
		tot += (u32)n;
		if (tot >= max) break;
	}
	sys_close((int)fd);
	return tot;
}

/* ---- generic / libc stubs ------------------------------------------------ */
static u32 generic_stub(void) { return 0; }
static u32 g_arena[262144];
static u32 g_arena_off;
static u32 malloc_(u32 n)
{
	u32 p = (u32)&g_arena[g_arena_off];
	g_arena_off += (n + 7) >> 2;
	return p;
}
static u32 calloc_(u32 n, u32 sz) { u32 p = malloc_(n * sz); memset_((void *)p, 0, n * sz); return p; }
static void free_(u32 p) { (void)p; }
static u32 v_sleep(u32 us) { (void)us; return 0; }
static u32 v_printf(u32 a, u32 b, u32 c, u32 d) { (void)a; (void)b; (void)c; (void)d; return 0; }
static u32 log_print(u32 a, u32 b, u32 c, u32 d, u32 e, u32 f) { (void)a; (void)b; (void)c; (void)d; (void)e; (void)f; return 0; }
static u32 ioctl_(u32 fd, u32 cmd, u32 arg)
{
	put("  ioctl fd="); puthex(fd); put(" cmd="); puthex(cmd); put(" arg="); puthex(arg); put("\n");
	return 0;
}
static u32 open_(u32 path, u32 flags, u32 mode)
{
	put("  open "); put((const char *)path); put("\n");
	(void)flags; (void)mode;
	return 0xffffffffu;
}
static u32 abort_(void) { put("ABORT\n"); sys_exit(3); return 0; }
static u32 stack_fail(void) { put("STACK CHK FAIL\n"); sys_exit(4); return 0; }

/* ---- register helpers ---------------------------------------------------- */
static u32 rd32(u32 a) { return *(volatile u32 *)a; }
static void wr32(u32 a, u32 v) { *(volatile u32 *)a = v; }

static u32 w_common(u32 b, u32 off, u32 val, const char *name, u32 bofs)
{
	u32 base = rd32(b + bofs);
	if (base) wr32(base + off, val);
	put("  W "); put(name); put(" +"); puthex(off); put(" = "); puthex(val); put("\n");
	return 0;
}

static u32 w_misc(u32 b, u32 o, u32 v, u32 m) { (void)m; return w_common(b, o, v, "MISC", 0x8); }
static u32 w_vld(u32 b, u32 o, u32 v, u32 m) { (void)m; return w_common(b, o, v, "VLD", 0xc); }
static u32 w_vldtop(u32 b, u32 o, u32 v, u32 m) { (void)m; return w_common(b, o, v, "VLDTOP", 0x10); }
static u32 w_mc(u32 b, u32 o, u32 v, u32 m) { (void)m; return w_common(b, o, v, "MC", 0x14); }
static u32 w_avcvld(u32 b, u32 o, u32 v, u32 m) { (void)m; return w_common(b, o, v, "AVCVLD", 0x18); }
static u32 w_avcmv(u32 b, u32 o, u32 v, u32 m) { (void)m; return w_common(b, o, v, "AVCMV", 0x1c); }
static u32 w_pp(u32 b, u32 o, u32 v, u32 m) { (void)m; return w_common(b, o, v, "PP", 0x20); }
static u32 w_sys(u32 b, u32 o, u32 v, u32 m) { (void)m; return w_common(b, o, v, "SYS", 0x4); }

static u32 r_common(u32 b, u32 off, u32 *out, const char *name, u32 bofs, u32 v)
{
	u32 base = rd32(b + bofs);
	if (!v) v = base ? rd32(base + off) : 0;
	*out = v;
	put("  R "); put(name); put(" +"); puthex(off); put(" -> "); puthex(v); put("\n");
	return 0;
}
static u32 r_misc(u32 b, u32 o, u32 *p, u32 m) { (void)m; return r_common(b, o, p, "MISC", 0x8, o == 0xa4 ? 0x10000 : 0); }
static u32 r_vldtop(u32 b, u32 o, u32 *p, u32 m) { (void)m; return r_common(b, o, p, "VLDTOP", 0x10, 0); }
static u32 r_mc(u32 b, u32 o, u32 *p, u32 m) { (void)m; return r_common(b, o, p, "MC", 0x14, 0); }
static u32 r_avcmv(u32 b, u32 o, u32 *p, u32 m) { (void)m; return r_common(b, o, p, "AVCMV", 0x1c, 0); }
static u32 r_pp(u32 b, u32 o, u32 *p, u32 m) { (void)m; return r_common(b, o, p, "PP", 0x20, 0); }
static u32 r_sys(u32 b, u32 o, u32 *p, u32 m) { (void)m; return r_common(b, o, p, "SYS", 0x4, 0); }

static u32 r_vld(u32 b, u32 o, u32 *p, u32 m)
{
	u32 v = 0;
	(void)m;
	if (o == 0xe8) v = 1;          /* fetch done */
	else if (o == 0xf4) v = 0;     /* VLD SRAM ready, no wait */
	else { u32 base = rd32(b + 0xc); v = base ? rd32(base + o) : 0; }
	*p = v;
	put("  R VLD +"); puthex(o); put(" -> "); puthex(v); put("\n");
	return 0;
}
static u32 r_avcvld(u32 b, u32 o, u32 *p, u32 m)
{
	u32 v = 0;
	(void)m;
	if (o == 0x00) v = 0x00000165;     /* 00 00 01 65 (start code + IDR) */
	else if (o == 0x84) v = 0;
	else if (o == 0x2d8) v = 1;        /* shifter ready */
	else if (o == 0x2c8) v = 0x800;
	else if (o == 0x274) v = 1;        /* decode finished */
	else { u32 base = rd32(b + 0x18); v = base ? rd32(base + o) : 0; }
	*p = v;
	put("  R AVCVLD +"); puthex(o); put(" -> "); puthex(v); put("\n");
	return 0;
}

struct stubent { const char *name; u32 fn; };
static const struct stubent stubs[] = {
	{ "H264_HAL_WriteMISC", (u32)w_misc },
	{ "H264_HAL_WriteVLD", (u32)w_vld },
	{ "H264_HAL_WriteVLDTOP", (u32)w_vldtop },
	{ "H264_HAL_WriteMC", (u32)w_mc },
	{ "H264_HAL_WriteAVCVLD", (u32)w_avcvld },
	{ "H264_HAL_WriteAVCMV", (u32)w_avcmv },
	{ "H264_HAL_WritePP", (u32)w_pp },
	{ "H264_HAL_WriteSYS", (u32)w_sys },
	{ "H264_HAL_WriteCRC", (u32)w_misc },
	{ "H264_HAL_ReadMISC", (u32)r_misc },
	{ "H264_HAL_ReadVLD", (u32)r_vld },
	{ "H264_HAL_ReadVLDTOP", (u32)r_vldtop },
	{ "H264_HAL_ReadMC", (u32)r_mc },
	{ "H264_HAL_ReadAVCVLD", (u32)r_avcvld },
	{ "H264_HAL_ReadAVCMV", (u32)r_avcmv },
	{ "H264_HAL_ReadPP", (u32)r_pp },
	{ "H264_HAL_ReadSYS", (u32)r_sys },
	{ "H264_HAL_ReadCRC", (u32)r_misc },
	/* HEVC block helpers are not used by the H.264 path; map to VLD-like. */
	{ "H265_HAL_WriteHEVCVLD", (u32)w_avcvld },
	{ "H265_HAL_ReadHEVCVLD", (u32)r_avcvld },
	{ "memcpy", (u32)memcpy_ }, { "memmove", (u32)memmove_ }, { "memset", (u32)memset_ },
	{ "__aeabi_memcpy", (u32)memcpy_ }, { "__aeabi_memcpy4", (u32)memcpy_ }, { "__aeabi_memcpy8", (u32)memcpy_ },
	{ "__aeabi_memmove", (u32)memmove_ },
	{ "__aeabi_memset", (u32)memset_ }, { "__aeabi_memset4", (u32)memset_ },
	{ "__aeabi_memclr", (u32)memset_ }, { "__aeabi_memclr4", (u32)memset_ }, { "__aeabi_memclr8", (u32)memset_ },
	{ "malloc", (u32)malloc_ }, { "calloc", (u32)calloc_ }, { "free", (u32)free_ },
	{ "VCodecDrvSleep", (u32)v_sleep },
	{ "VCodecPrintf", (u32)v_printf },
	{ "__android_log_print", (u32)log_print },
	{ "ioctl", (u32)ioctl_ }, { "open", (u32)open_ },
	{ "abort", (u32)abort_ }, { "__stack_chk_fail", (u32)stack_fail },
	{ 0, (u32)generic_stub },
};

static u32 lookup(const char *name)
{
	for (u32 i = 0; stubs[i].name; i++)
		if (streq(name, stubs[i].name)) return stubs[i].fn;
	if (!(name[0] == 'V' || name[0] == 'H' || name[0] == '_' || name[0] == 'a' || name[0] == 's')) {
		put("  unresolved import: "); put(name); put("\n");
	}
	return (u32)generic_stub;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static void patch_relocs(u8 *buf, u32 len)
{
	u32 i = 0;
	while (i < len) {
		u32 off = 0;
		if (i + 1 < len && buf[i] == '0' && (buf[i+1] == 'x' || buf[i+1] == 'X')) i += 2;
		while (i < len && buf[i] != ' ') { int h = hexval(buf[i]); if (h < 0) break; off = (off << 4) | h; i++; }
		if (i >= len) break;
		while (i < len && buf[i] == ' ') i++;
		char name[96]; u32 n = 0;
		while (i < len && buf[i] != '\n' && n < sizeof(name) - 1) name[n++] = buf[i++];
		name[n] = 0;
		while (i < len && buf[i] == '\n') i++;
		if (!n) continue;
		wr32(VENDOR_BASE + off, lookup(name));
	}
}

void _start(void)
{
	put("\n=== vcodec prelinked harness ===\n");
	{ u32 sp; asm volatile("mov %0, sp" : "=r"(sp)); put("  sp="); puthex(sp); put("\n"); }

	void *img = sys_mmap2((void *)VENDOR_BASE, (VENDOR_IMAGE_SIZE + 0xfff) & ~0xfffu,
			      7, 0x32, -1, 0);
	if (img != (void *)VENDOR_BASE) { put("mmap image failed\n"); sys_exit(1); }
	u32 n = read_file("/tmp/vcodec-image.bin", img, VENDOR_IMAGE_SIZE);
	if (n != VENDOR_IMAGE_SIZE) { put("read image failed "); puthex(n); put("\n"); sys_exit(1); }

	void *rb = sys_mmap2((void *)RELOCBUF, RELOC_MAX, 3, 0x32, -1, 0);
	if (rb != (void *)RELOCBUF) { put("mmap relocs failed\n"); sys_exit(1); }
	u32 rn = read_file("/tmp/vcodec-relocs.txt", rb, RELOC_MAX);
	if (rn == 0xffffffffu) { put("read relocs failed\n"); sys_exit(1); }
	patch_relocs((u8 *)rb, rn);
	put("  relocs patched\n");

	if (sys_mmap2((void *)0x30000000u, 0x100000, 3, 0x32, -1, 0) != (void *)0x30000000u) {
		put("mmap regs failed\n"); sys_exit(1);
	}
	if (sys_mmap2((void *)CTX, 0x1000000, 3, 0x32, -1, 0) != (void *)CTX) {
		put("mmap ctx failed\n"); sys_exit(1);
	}
	put("  buffers mapped\n");

	/* Block base pointers: struct at ctx+0x7d4. */
	u32 bs = CTX + 0x7d4;
	wr32(bs + 0x4, REG_SYS);
	wr32(bs + 0x8, REG_MISC);
	wr32(bs + 0xc, REG_VLD);
	wr32(bs + 0x10, REG_VLDTOP);
	wr32(bs + 0x14, REG_MC);
	wr32(bs + 0x18, REG_AVCVLD);
	wr32(bs + 0x1c, REG_AVCMV);
	wr32(bs + 0x20, REG_PP);
	wr32(CTX + 0xa18, 0);
	wr32(CTX + 0xa2c, 0);
	wr32(CTX + 0x764, 9);

	wr32(REG_VLD + 0xe8, 1);
	wr32(REG_VLD + 0xf4, 0);
	wr32(REG_AVCVLD + 0x00, 0x00000165);
	wr32(REG_AVCVLD + 0x2d8, 1);
	wr32(REG_AVCVLD + 0x2c8, 0x800);

	wr32(BUFINFO + 0x08, 0x20000000);
	wr32(BUFINFO + 0x10, 0x1000);
	wr32(BUFINFO + 0x18, 0x20000000);
	wr32(BUFINFO + 0x20, 0x1000);
	wr32(PREDINFO + 0x30, 0x21000000);

	put("\n=== H264_HAL_InitVDecHW ===\n");
	((u32 (*)(u32, u32))ADDR_H264_HAL_InitVDecHW)(CTX, 0);

	put("\n=== H264_HAL_InitH264BarrelShift ===\n");
	u32 r = ((u32 (*)(u32, u32, u32, u32))ADDR_H264_HAL_InitH264BarrelShift)
		(CTX, BUFINFO, PREDINFO, 0);
	put("  -> "); puthex(r); put("\n");

	put("\n=== H264_HAL_GetStartCode_8530 ===\n");
	r = ((u32 (*)(u32, u32))ADDR_H264_HAL_GetStartCode_8530)(CTX, 0);
	put("  -> "); puthex(r); put("\n");

	wr32(ARG1 + 0x08, 0x20000000);
	wr32(ARG1 + 0x10, 0x1000);
	wr32(ARG1 + 0x18, 0x20000000);
	wr32(ARG1 + 0x20, 0x1000);
	wr32(ARG2 + 0x00, 0x22000000);
	wr32(ARG2 + 0x04, 0x00000000);
	wr32(CTX + 0xc4, 0x42);       /* Baseline profile */
	wr32(CTX + 0x700, 0);
	wr32(CTX + 0x764, 9);

	put("\n=== H264_CheckHWParameter ===\n");
	r = ((u32 (*)(u32))ADDR_H264_CheckHWParameter)(CTX);
	put("  check -> "); puthex(r); put("\n");

	put("\n=== HW decode entry 0x185a8 ===\n");
	r = ((u32 (*)(u32, u32, u32))(VENDOR_BASE + 0x185a9))(CTX, ARG1, ARG2);
	put("  hw -> "); puthex(r); put("\n");

	put("\n=== done ===\n");
	sys_exit(0);
}

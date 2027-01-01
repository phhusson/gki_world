/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal UEFI -> bare-metal U-Boot chainloader for ARM64 (ThinkPad T14s Gen 6).
 *
 * - Logs CurrentEL, GOP framebuffer and largest conventional RAM region to ConOut
 * - Allocates page-aligned memory for embedded u-boot-nodtb.bin and DTB
 * - Patches /chosen/framebuffer (simple-framebuffer) from UEFI GOP so U-Boot's
 *   VIDEO_SIMPLE gets an immediate screen console
 * - Patches /memory@80000000 if its size is 0
 * - Exits UEFI boot services and jumps to U-Boot with x0 = dtb
 */

#include <stdint.h>
#include <stddef.h>

typedef uint64_t efi_status_t;
typedef uint64_t efi_uintn_t;
typedef void *efi_handle_t;
typedef uint16_t efi_char16_t;
typedef uint64_t efi_phys_addr_t;

#define EFI_SUCCESS		0ULL
#define EFI_BUFFER_TOO_SMALL	(0x8000000000000000ULL | 5ULL)

#define EFI_ALLOCATE_ANY_PAGES	0
#define EFI_LOADER_CODE		1
#define EFI_LOADER_DATA		2
#define EFI_CONVENTIONAL_MEMORY	7

typedef struct {
	uint32_t data1;
	uint16_t data2;
	uint16_t data3;
	uint8_t  data4[8];
} efi_guid_t;

typedef struct {
	uint64_t signature;
	uint32_t revision;
	uint32_t header_size;
	uint32_t crc32;
	uint32_t reserved;
} efi_table_hdr_t;

typedef struct {
	uint32_t type;
	uint32_t pad;
	efi_phys_addr_t physical_start;
	uint64_t virtual_start;
	uint64_t number_of_pages;
	uint64_t attribute;
} efi_memory_desc_t;

typedef struct efi_simple_text_out efi_simple_text_out_t;
struct efi_simple_text_out {
	void *reset;
	efi_status_t (*output_string)(efi_simple_text_out_t *this,
				      efi_char16_t *string);
};

typedef struct {
	efi_table_hdr_t hdr;
	void *raise_tpl;
	void *restore_tpl;
	efi_status_t (*allocate_pages)(int type, int mem_type,
				       efi_uintn_t pages,
				       efi_phys_addr_t *memory);
	efi_status_t (*free_pages)(efi_phys_addr_t memory, efi_uintn_t pages);
	efi_status_t (*get_memory_map)(efi_uintn_t *map_size,
				       efi_memory_desc_t *map,
				       efi_uintn_t *map_key,
				       efi_uintn_t *desc_size,
				       uint32_t *desc_ver);
	efi_status_t (*allocate_pool)(int pool_type, efi_uintn_t size,
				      void **buf);
	efi_status_t (*free_pool)(void *buf);
	void *create_event;
	void *set_timer;
	void *wait_for_event;
	void *signal_event;
	void *close_event;
	void *check_event;
	void *install_protocol_interface;
	void *reinstall_protocol_interface;
	void *uninstall_protocol_interface;
	void *handle_protocol;
	void *reserved;
	void *register_protocol_notify;
	void *locate_handle;
	void *locate_device_path;
	void *install_configuration_table;
	void *load_image;
	void *start_image;
	void *exit;
	void *unload_image;
	efi_status_t (*exit_boot_services)(efi_handle_t image_handle,
					   efi_uintn_t map_key);
	void *get_next_monotonic_count;
	efi_status_t (*stall)(efi_uintn_t microseconds);
	void *set_watchdog_timer;
	void *connect_controller;
	void *disconnect_controller;
	void *open_protocol;
	void *close_protocol;
	void *open_protocol_information;
	void *protocols_per_handle;
	void *locate_handle_buffer;
	efi_status_t (*locate_protocol)(const efi_guid_t *protocol,
					void *registration,
					void **interface);
} efi_boot_services_t;

typedef struct {
	efi_guid_t vendor_guid;
	void *vendor_table;
} efi_config_table_t;

typedef struct {
	efi_table_hdr_t hdr;
	efi_char16_t *firmware_vendor;
	uint32_t firmware_revision;
	efi_handle_t console_in_handle;
	void *con_in;
	efi_handle_t console_out_handle;
	efi_simple_text_out_t *con_out;
	efi_handle_t stderr_handle;
	efi_simple_text_out_t *std_err;
	void *runtime_services;
	efi_boot_services_t *boot_services;
	efi_uintn_t number_of_table_entries;
	efi_config_table_t *configuration_table;
} efi_system_table_t;

typedef struct __attribute__((packed)) {
	char signature[8];
	uint8_t checksum;
	char oem_id[6];
	uint8_t revision;
	uint32_t rsdt_address;
	uint32_t length;
	uint64_t xsdt_address;
	uint8_t ext_checksum;
	uint8_t reserved[3];
} acpi_rsdp_t;

typedef struct __attribute__((packed)) {
	char signature[4];
	uint32_t length;
	uint8_t revision;
	uint8_t checksum;
	char oem_id[6];
	char oem_table_id[8];
	uint32_t oem_revision;
	uint32_t creator_id;
	uint32_t creator_revision;
} acpi_sdt_hdr_t;

/* 8868e871-e4f1-11d3-bc22-0080c73c8881 */
static const efi_guid_t acpi20_guid = {
	0x8868e871, 0xe4f1, 0x11d3,
	{ 0xbc, 0x22, 0x00, 0x80, 0xc7, 0x3c, 0x88, 0x81 }
};

static int guid_eq(const efi_guid_t *a, const efi_guid_t *b)
{
	int i;

	if (a->data1 != b->data1 || a->data2 != b->data2 || a->data3 != b->data3)
		return 0;
	for (i = 0; i < 8; i++)
		if (a->data4[i] != b->data4[i])
			return 0;
	return 1;
}

typedef struct {
	uint32_t red_mask;
	uint32_t green_mask;
	uint32_t blue_mask;
	uint32_t reserved_mask;
} efi_pixel_bitmask_t;

typedef struct {
	uint32_t version;
	uint32_t horizontal_resolution;
	uint32_t vertical_resolution;
	uint32_t pixel_format;
	efi_pixel_bitmask_t pixel_info;
	uint32_t pixels_per_scan_line;
} efi_gop_mode_info_t;

typedef struct {
	uint32_t max_mode;
	uint32_t mode;
	efi_gop_mode_info_t *info;
	efi_uintn_t size_of_info;
	efi_phys_addr_t frame_buffer_base;
	efi_uintn_t frame_buffer_size;
} efi_gop_mode_t;

typedef struct {
	void *query_mode;
	void *set_mode;
	void *blt;
	efi_gop_mode_t *mode;
} efi_gop_t;

/* 9042a9de-23dc-4a38-96fb-7aded080516a */
static const efi_guid_t gop_guid = {
	0x9042a9de, 0x23dc, 0x4a38,
	{ 0x96, 0xfb, 0x7a, 0xde, 0xd0, 0x80, 0x51, 0x6a }
};

extern uint8_t uboot_payload_start[];
extern uint8_t uboot_payload_end[];
extern uint8_t dtb_payload_start[];
extern uint8_t dtb_payload_end[];

extern void jump_to_uboot(uint64_t entry, uint64_t dtb, uint64_t entry_len,
			  uint64_t fb_base);

static void put_ascii(efi_simple_text_out_t *out, const char *s)
{
	efi_char16_t buf[2];

	buf[1] = 0;
	while (*s) {
		if (*s == '\n') {
			buf[0] = '\r';
			out->output_string(out, buf);
		}
		buf[0] = (uint8_t)*s++;
		out->output_string(out, buf);
	}
}

static void put_hex64(efi_simple_text_out_t *out, uint64_t v)
{
	char hex[19];
	int i;

	hex[0] = '0';
	hex[1] = 'x';
	for (i = 0; i < 16; i++) {
		uint8_t d = (v >> ((15 - i) * 4)) & 0xf;
		hex[2 + i] = (d < 10) ? ('0' + d) : ('a' + d - 10);
	}
	hex[18] = '\0';
	put_ascii(out, hex);
}

static void put_dec(efi_simple_text_out_t *out, uint64_t v)
{
	char buf[24];
	int i = 0;

	if (!v) {
		put_ascii(out, "0");
		return;
	}
	while (v && i < 23) {
		buf[i++] = '0' + (v % 10);
		v /= 10;
	}
	while (i > 0) {
		char c[2] = { buf[--i], '\0' };
		put_ascii(out, c);
	}
}

static void mem_copy(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;

	while (n--)
		*d++ = *s++;
}

static void mem_move(void *dst, const void *src, size_t n)
{
	uint8_t *d = dst;
	const uint8_t *s = src;

	if (d < s) {
		while (n--)
			*d++ = *s++;
	} else if (d > s) {
		d += n;
		s += n;
		while (n--)
			*--d = *--s;
	}
}

static size_t str_len(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	return n;
}

static int str_eq(const char *a, const char *b)
{
	while (*a && *b) {
		if (*a != *b)
			return 0;
		a++;
		b++;
	}
	return *a == *b;
}

/* ---------- Minimal big-endian FDT helper ---------- */

#define FDT_MAGIC	0xd00dfeedU
#define FDT_BEGIN_NODE	1U
#define FDT_END_NODE	2U
#define FDT_PROP	3U
#define FDT_NOP		4U
#define FDT_END		9U

struct fdt_hdr {
	uint32_t magic;
	uint32_t totalsize;
	uint32_t off_dt_struct;
	uint32_t off_dt_strings;
	uint32_t off_mem_rsvmap;
	uint32_t version;
	uint32_t last_comp_version;
	uint32_t boot_cpuid_phys;
	uint32_t size_dt_strings;
	uint32_t size_dt_struct;
};

static inline uint32_t be32(uint32_t x)
{
	return __builtin_bswap32(x);
}

static inline uint32_t fdt_u32(const void *p)
{
	const uint8_t *b = p;

	return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
	       ((uint32_t)b[2] << 8)  | (uint32_t)b[3];
}

static inline void fdt_put_u32(void *p, uint32_t v)
{
	uint8_t *b = p;

	b[0] = (v >> 24) & 0xff;
	b[1] = (v >> 16) & 0xff;
	b[2] = (v >> 8)  & 0xff;
	b[3] = v & 0xff;
}

static inline size_t align4(size_t n)
{
	return (n + 3U) & ~3U;
}

static int fdt_splice_struct(uint8_t *dtb, size_t max_size, size_t off,
			     size_t old_len, size_t new_len)
{
	uint32_t totalsize = fdt_u32(dtb + 4);
	uint32_t off_struct = fdt_u32(dtb + 8);
	uint32_t off_strings = fdt_u32(dtb + 12);
	uint32_t size_struct = fdt_u32(dtb + 36);
	int64_t delta = (int64_t)new_len - (int64_t)old_len;

	if ((int64_t)totalsize + delta > (int64_t)max_size)
		return -1;

	mem_move(dtb + off_struct + off + new_len,
		 dtb + off_struct + off + old_len,
		 (off_strings - (off_struct + off + old_len)) +
		 fdt_u32(dtb + 32));

	fdt_put_u32(dtb + 4, (uint32_t)((int64_t)totalsize + delta));
	fdt_put_u32(dtb + 12, (uint32_t)((int64_t)off_strings + delta));
	fdt_put_u32(dtb + 36, (uint32_t)((int64_t)size_struct + delta));
	return 0;
}

static int fdt_get_or_add_str(uint8_t *dtb, size_t max_size,
			      const char *name, uint32_t *out_off)
{
	uint32_t off_strings = fdt_u32(dtb + 12);
	uint32_t size_strings = fdt_u32(dtb + 32);
	uint32_t totalsize = fdt_u32(dtb + 4);
	size_t pos = 0;
	size_t nlen = str_len(name) + 1;

	while (pos < size_strings) {
		const char *s = (const char *)(dtb + off_strings + pos);
		if (str_eq(s, name)) {
			*out_off = (uint32_t)pos;
			return 0;
		}
		pos += str_len(s) + 1;
	}
	if (totalsize + nlen > max_size)
		return -1;
	mem_copy(dtb + off_strings + size_strings, name, nlen);
	*out_off = size_strings;
	fdt_put_u32(dtb + 32, size_strings + (uint32_t)nlen);
	fdt_put_u32(dtb + 4, totalsize + (uint32_t)nlen);
	return 0;
}

static int fdt_append_prop(uint8_t *dtb, size_t max_size, size_t *cur,
			   const char *name, const void *val, size_t len)
{
	uint32_t nameoff;
	size_t plen = align4(len);
	size_t chunk = 12 + plen;
	uint8_t *p;
	uint32_t off_struct;

	if (fdt_get_or_add_str(dtb, max_size, name, &nameoff) < 0)
		return -1;
	if (fdt_splice_struct(dtb, max_size, *cur, 0, chunk) < 0)
		return -1;

	off_struct = fdt_u32(dtb + 8);
	p = dtb + off_struct + *cur;
	fdt_put_u32(p, FDT_PROP);
	fdt_put_u32(p + 4, (uint32_t)len);
	fdt_put_u32(p + 8, nameoff);
	if (len)
		mem_copy(p + 12, val, len);
	while (len < plen)
		p[12 + len++] = 0;
	*cur += chunk;
	return 0;
}

/*
 * Find direct child node named `target` under root `/` and return its
 * struct-offset right after the node name (inside the node body).
 */
static int fdt_find_root_child(const uint8_t *dtb, const char *target,
			       size_t *out_off)
{
	uint32_t off_struct = fdt_u32(dtb + 8);
	uint32_t size_struct = fdt_u32(dtb + 36);
	const uint8_t *s = dtb + off_struct;
	size_t pos = 0;
	int depth = 0;

	while (pos + 4 <= size_struct) {
		uint32_t tag = fdt_u32(s + pos);
		pos += 4;
		if (tag == FDT_BEGIN_NODE) {
			const char *name = (const char *)(s + pos);
			pos += align4(str_len(name) + 1);
			depth++;
			if (depth == 2 && str_eq(name, target)) {
				*out_off = pos;
				return 0;
			}
		} else if (tag == FDT_END_NODE) {
			depth--;
		} else if (tag == FDT_PROP) {
			uint32_t len = fdt_u32(s + pos);
			pos += 8 + align4(len);
		} else if (tag == FDT_END) {
			break;
		}
	}
	return -1;
}

static void fdt_patch_memory_size(uint8_t *dtb, uint64_t base, uint64_t size)
{
	size_t off;
	uint32_t off_struct = fdt_u32(dtb + 8);
	uint32_t size_struct = fdt_u32(dtb + 36);
	uint32_t off_strings = fdt_u32(dtb + 12);
	uint8_t *s = dtb + off_struct;

	if (fdt_find_root_child(dtb, "memory@80000000", &off) < 0)
		return;

	while (off + 4 <= size_struct) {
		uint32_t tag = fdt_u32(s + off);
		off += 4;
		if (tag == FDT_PROP) {
			uint32_t len = fdt_u32(s + off);
			uint32_t nameoff = fdt_u32(s + off + 4);
			const char *pname = (const char *)(dtb + off_strings + nameoff);
			if (str_eq(pname, "reg") && len == 16) {
				uint64_t cur_size = ((uint64_t)fdt_u32(s + off + 16) << 32) |
						    fdt_u32(s + off + 20);
				if (cur_size == 0) {
					fdt_put_u32(s + off + 8,  (uint32_t)(base >> 32));
					fdt_put_u32(s + off + 12, (uint32_t)(base & 0xffffffff));
					fdt_put_u32(s + off + 16, (uint32_t)(size >> 32));
					fdt_put_u32(s + off + 20, (uint32_t)(size & 0xffffffff));
				}
				return;
			}
			off += 8 + align4(len);
		} else {
			break;
		}
	}
}

static int fdt_add_simplefb(uint8_t *dtb, size_t max_size,
			    uint64_t fb_base, uint64_t fb_size,
			    uint32_t width, uint32_t height,
			    uint32_t stride, const char *format)
{
	size_t off;
	uint32_t off_struct;
	uint8_t *p;
	uint32_t reg[4];
	uint32_t val;

	if (fdt_u32(dtb) != FDT_MAGIC)
		return -1;

	/* Find /chosen or insert it right after root node's opening props. */
	if (fdt_find_root_child(dtb, "chosen", &off) < 0) {
		/* Insert before the first FDT_END_NODE at root end. */
		uint32_t size_struct = fdt_u32(dtb + 36);
		size_t pos = size_struct;

		/* Find trailing FDT_END (4 bytes) + root FDT_END_NODE (4 bytes). */
		if (pos < 8)
			return -1;
		off = pos - 8;
		if (fdt_splice_struct(dtb, max_size, off, 0, 4 + 8 + 4) < 0)
			return -1;
		off_struct = fdt_u32(dtb + 8);
		p = dtb + off_struct + off;
		fdt_put_u32(p, FDT_BEGIN_NODE);
		mem_copy(p + 4, "chosen\0\0", 8);
		fdt_put_u32(p + 12, FDT_END_NODE);
		off += 12;
	}

	/*
	 * Ensure /chosen has #address-cells = <2>, #size-cells = <2>, ranges;
	 * so simplefb.c's dev_read_addr_size() translates the 64-bit reg cleanly.
	 */
	{
		uint32_t cells = be32(2);

		if (fdt_append_prop(dtb, max_size, &off, "#address-cells",
				    &cells, 4) < 0)
			return -1;
		if (fdt_append_prop(dtb, max_size, &off, "#size-cells",
				    &cells, 4) < 0)
			return -1;
		if (fdt_append_prop(dtb, max_size, &off, "ranges",
				    NULL, 0) < 0)
			return -1;
	}

	/* Insert framebuffer child node inside /chosen */
	{
		const char *fbname = "framebuffer";
		size_t nlen = align4(str_len(fbname) + 1);
		size_t hdr_len = 4 + nlen;

		if (fdt_splice_struct(dtb, max_size, off, 0, hdr_len + 4) < 0)
			return -1;
		off_struct = fdt_u32(dtb + 8);
		p = dtb + off_struct + off;
		fdt_put_u32(p, FDT_BEGIN_NODE);
		mem_copy(p + 4, fbname, str_len(fbname) + 1);
		off += hdr_len;
		fdt_put_u32(dtb + off_struct + off, FDT_END_NODE);
	}

	if (fdt_append_prop(dtb, max_size, &off, "compatible",
			    "simple-framebuffer", 19) < 0)
		return -1;

	reg[0] = be32((uint32_t)(fb_base >> 32));
	reg[1] = be32((uint32_t)(fb_base & 0xffffffff));
	reg[2] = be32((uint32_t)(fb_size >> 32));
	reg[3] = be32((uint32_t)(fb_size & 0xffffffff));
	if (fdt_append_prop(dtb, max_size, &off, "reg", reg, sizeof(reg)) < 0)
		return -1;

	val = be32(width);
	if (fdt_append_prop(dtb, max_size, &off, "width", &val, 4) < 0)
		return -1;

	val = be32(height);
	if (fdt_append_prop(dtb, max_size, &off, "height", &val, 4) < 0)
		return -1;

	val = be32(stride);
	if (fdt_append_prop(dtb, max_size, &off, "stride", &val, 4) < 0)
		return -1;

	if (fdt_append_prop(dtb, max_size, &off, "format",
			    format, str_len(format) + 1) < 0)
		return -1;

	if (fdt_append_prop(dtb, max_size, &off, "status", "okay", 5) < 0)
		return -1;

	return 0;
}

static uint64_t read_current_el(void)
{
	uint64_t el;

	__asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
	return (el >> 2) & 3;
}

efi_status_t efi_main(efi_handle_t image_handle, efi_system_table_t *st)
{
	efi_simple_text_out_t *out = st->con_out;
	efi_boot_services_t *bs = st->boot_services;
	efi_gop_t *gop = NULL;
	efi_status_t status;
	efi_phys_addr_t uboot_addr = 0;
	efi_phys_addr_t dtb_addr = 0;
	size_t uboot_len = (size_t)(uboot_payload_end - uboot_payload_start);
	size_t dtb_len = (size_t)(dtb_payload_end - dtb_payload_start);
	/*
	 * Allocate at least the ARM64 Image header's image_size (which includes
	 * BSS + CONFIG_SYS_INIT_SP_BSS_OFFSET initial stack) plus 2 MiB headroom.
	 * On T14s Gen 6, u-boot-nodtb.bin is ~0x16cca0 but image_size is ~0x2c1098.
	 */
	size_t uboot_img_size = *(const uint64_t *)(uboot_payload_start + 16);
	size_t uboot_alloc = (uboot_img_size > uboot_len ? uboot_img_size : uboot_len) + 0x200000;
	size_t uboot_pages = (uboot_alloc + 0xfff) >> 12;
	size_t dtb_max = (dtb_len + 0x10000 + 0xfff) & ~0xfffULL;
	size_t dtb_pages = dtb_max >> 12;
	efi_uintn_t map_size = 0, map_key = 0, desc_size = 0;
	uint32_t desc_ver = 0;
	efi_memory_desc_t *map = NULL;
	efi_phys_addr_t fb_base = 0;
	uint64_t best_ram_base = 0, best_ram_size = 0;
	int scanned = 0;
	int attempt;

	put_ascii(out, "\ngki_world UEFI -> U-Boot stub [v48] (ThinkPad T14s Gen 6, X1E78100)\n");
	put_ascii(out, "CurrentEL: ");
	put_dec(out, read_current_el());
	put_ascii(out, "\nU-Boot payload: ");
	put_hex64(out, uboot_len);
	put_ascii(out, "  alloc: ");
	put_hex64(out, uboot_pages << 12);
	put_ascii(out, "\nDTB payload size: ");
	put_hex64(out, dtb_len);
	put_ascii(out, "\n");

	/* Allocate pages for U-Boot and patched DTB */
	status = bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_CODE,
				    uboot_pages, &uboot_addr);
	if (status != EFI_SUCCESS) {
		put_ascii(out, "ERROR: allocate_pages(uboot) failed: ");
		put_hex64(out, status);
		put_ascii(out, "\n");
		bs->stall(10000000);
		return status;
	}
	mem_copy((void *)uboot_addr, uboot_payload_start, uboot_len);
	{
		uint8_t *z = (uint8_t *)uboot_addr + uboot_len;
		size_t zn = (uboot_pages << 12) - uboot_len;
		while (zn--)
			*z++ = 0;
	}

	status = bs->allocate_pages(EFI_ALLOCATE_ANY_PAGES, EFI_LOADER_DATA,
				    dtb_pages, &dtb_addr);
	if (status != EFI_SUCCESS) {
		put_ascii(out, "ERROR: allocate_pages(dtb) failed: ");
		put_hex64(out, status);
		put_ascii(out, "\n");
		bs->stall(10000000);
		return status;
	}
	mem_copy((void *)dtb_addr, dtb_payload_start, dtb_len);

	put_ascii(out, "U-Boot @ ");
	put_hex64(out, uboot_addr);
	put_ascii(out, "  DTB @ ");
	put_hex64(out, dtb_addr);
	put_ascii(out, "\nuboot[0]=");
	put_hex64(out, *(const uint32_t *)uboot_addr);
	put_ascii(out, "  uboot[0x60]=");
	put_hex64(out, *(const uint32_t *)(uboot_addr + 0x60));
	put_ascii(out, "\n");

	/* Query GOP framebuffer and inject simple-framebuffer into DTB */
	status = bs->locate_protocol(&gop_guid, NULL, (void **)&gop);
	if (status == EFI_SUCCESS && gop && gop->mode && gop->mode->info) {
		efi_gop_mode_t *m = gop->mode;
		efi_gop_mode_info_t *i = m->info;
		const char *fmt = (i->pixel_format == 0) ? "x8b8g8r8" : "x8r8g8b8";
		uint32_t stride = i->pixels_per_scan_line * 4;
		fb_base = m->frame_buffer_base;

		put_ascii(out, "GOP fb @ ");
		put_hex64(out, m->frame_buffer_base);
		put_ascii(out, " ");
		put_dec(out, i->horizontal_resolution);
		put_ascii(out, "x");
		put_dec(out, i->vertical_resolution);
		put_ascii(out, " stride=");
		put_dec(out, stride);
		put_ascii(out, " fmt=");
		put_ascii(out, fmt);
		put_ascii(out, "\n");

		if (fdt_add_simplefb((uint8_t *)dtb_addr, dtb_max,
				     m->frame_buffer_base,
				     (uint64_t)m->frame_buffer_size,
				     i->horizontal_resolution,
				     i->vertical_resolution,
				     stride, fmt) == 0) {
			put_ascii(out, "Patched /chosen/framebuffer OK\n");
		} else {
			put_ascii(out, "WARN: failed to patch simple-framebuffer\n");
		}
	} else {
		put_ascii(out, "WARN: GOP not available\n");
	}

	/*
	 * Copy key ACPI tables (DSDT, IORT, SSDT, FACP, APIC, CSRT, PPTT) into
	 * low mapped DRAM @ 0xae100000 (right after ramoops@ae000000) so U-Boot
	 * can read them via `oem pstore` without faulting on unmapped UEFI memory.
	 */
	{
		efi_uintn_t ti;
		const acpi_rsdp_t *rsdp = NULL;
		uint64_t copy_cur = 0xae100000ULL;
		uint64_t copy_end = 0xae200000ULL;

		for (ti = 0; ti < st->number_of_table_entries; ti++) {
			if (guid_eq(&st->configuration_table[ti].vendor_guid, &acpi20_guid)) {
				rsdp = (const acpi_rsdp_t *)st->configuration_table[ti].vendor_table;
				break;
			}
		}
		if (rsdp && rsdp->xsdt_address) {
			const acpi_sdt_hdr_t *xsdt = (const acpi_sdt_hdr_t *)(uintptr_t)rsdp->xsdt_address;
			uint32_t entries = (xsdt->length > sizeof(*xsdt)) ?
					   ((xsdt->length - sizeof(*xsdt)) / 8) : 0;
			const uint64_t *ptrs = (const uint64_t *)((const uint8_t *)xsdt + sizeof(*xsdt));
			uint32_t recs[64 * 4];
			uint32_t nrecs = 0;
			uint32_t k;
			size_t choff;

			for (k = 0; k < entries && nrecs < 62; k++) {
				uint64_t taddr = ptrs[k];
				const acpi_sdt_hdr_t *h;
				uint64_t out_addr;
				uint32_t is_facp;

				if (!taddr)
					continue;
				h = (const acpi_sdt_hdr_t *)(uintptr_t)taddr;
				out_addr = taddr;
				is_facp = (h->signature[0] == 'F' && h->signature[1] == 'A' &&
					   h->signature[2] == 'C' && h->signature[3] == 'P');
				if (h->length <= (copy_end - copy_cur) &&
				    (is_facp ||
				     (h->signature[0] == 'I' && h->signature[1] == 'O' &&
				      h->signature[2] == 'R' && h->signature[3] == 'T') ||
				     (h->signature[0] == 'S' && h->signature[1] == 'S' &&
				      h->signature[2] == 'D' && h->signature[3] == 'T') ||
				     (h->signature[0] == 'A' && h->signature[1] == 'P' &&
				      h->signature[2] == 'I' && h->signature[3] == 'C'))) {
					mem_copy((void *)(uintptr_t)copy_cur, h, h->length);
					out_addr = copy_cur;
					copy_cur = (copy_cur + h->length + 15ULL) & ~15ULL;
				}
				recs[nrecs * 4 + 0] = be32(*(const uint32_t *)h->signature);
				recs[nrecs * 4 + 1] = be32((uint32_t)(out_addr >> 32));
				recs[nrecs * 4 + 2] = be32((uint32_t)(out_addr & 0xffffffff));
				recs[nrecs * 4 + 3] = be32(h->length);
				nrecs++;

				if (is_facp && nrecs < 63) {
					uint64_t dsdt_addr = 0;

					if (h->length >= 148)
						dsdt_addr = *(const uint64_t *)((const uint8_t *)h + 140);
					if (!dsdt_addr && h->length >= 44)
						dsdt_addr = *(const uint32_t *)((const uint8_t *)h + 40);
					if (dsdt_addr) {
						const acpi_sdt_hdr_t *dh = (const acpi_sdt_hdr_t *)(uintptr_t)dsdt_addr;
						uint64_t dsdt_out = dsdt_addr;

						if (dh->length <= (copy_end - copy_cur)) {
							mem_copy((void *)(uintptr_t)copy_cur, dh, dh->length);
							dsdt_out = copy_cur;
							copy_cur = (copy_cur + dh->length + 15ULL) & ~15ULL;
						}
						recs[nrecs * 4 + 0] = be32(*(const uint32_t *)dh->signature);
						recs[nrecs * 4 + 1] = be32((uint32_t)(dsdt_out >> 32));
						recs[nrecs * 4 + 2] = be32((uint32_t)(dsdt_out & 0xffffffff));
						recs[nrecs * 4 + 3] = be32(dh->length);
						nrecs++;
					}
				}
			}
			if (nrecs && fdt_find_root_child((uint8_t *)dtb_addr, "chosen", &choff) == 0) {
				fdt_append_prop((uint8_t *)dtb_addr, dtb_max, &choff,
						"gkiw-acpi", recs, nrecs * 16);
				put_ascii(out, "Copied ACPI tables -> 0xae100000.. ");
				put_hex64(out, copy_cur);
				put_ascii(out, " (entries=");
				put_dec(out, nrecs);
				put_ascii(out, ")\n");
			}
		}
	}

	/* Get memory map, find largest conventional RAM region, exit boot services */
	for (attempt = 0; attempt < 5; attempt++) {
		status = bs->get_memory_map(&map_size, map, &map_key,
					    &desc_size, &desc_ver);
		if (status == EFI_BUFFER_TOO_SMALL) {
			if (map)
				bs->free_pool(map);
			map_size += 4096;
			status = bs->allocate_pool(EFI_LOADER_DATA, map_size,
						   (void **)&map);
			if (status != EFI_SUCCESS) {
				put_ascii(out, "ERROR: allocate_pool(mmap) failed\n");
				bs->stall(10000000);
				return status;
			}
			continue;
		}
		if (status != EFI_SUCCESS) {
			put_ascii(out, "ERROR: get_memory_map failed: ");
			put_hex64(out, status);
			put_ascii(out, "\n");
			bs->stall(10000000);
			return status;
		}

		/* Only scan & patch on first valid map read */
		if (!scanned && desc_size >= sizeof(efi_memory_desc_t)) {
			efi_uintn_t off;
			int printed = 0;

			uint64_t banks[64];
			int nbanks = 0;
			int j;

			scanned = 1;
			put_ascii(out, "RAM regions (conv >= 64MiB):\n");
			for (off = 0; off + desc_size <= map_size; off += desc_size) {
				efi_memory_desc_t *d =
					(efi_memory_desc_t *)((uint8_t *)map + off);
				uint64_t sz = d->number_of_pages << 12;

				if (d->type != EFI_CONVENTIONAL_MEMORY)
					continue;
				if (sz >= 0x1000000ULL && nbanks < 32) {
					banks[nbanks * 2] = d->physical_start;
					banks[nbanks * 2 + 1] = sz;
					nbanks++;
				}
				if (sz >= 0x4000000ULL && printed < 8) {
					put_ascii(out, "  ");
					put_hex64(out, d->physical_start);
					put_ascii(out, " + ");
					put_hex64(out, sz);
					put_ascii(out, "\n");
					printed++;
				}
				/*
				 * Prefer the largest conventional RAM bank in the
				 * low 32-bit DRAM window (>= 0x80000000, < 4 GiB)
				 * where Qualcomm U-Boot is loaded. Never patch base 0!
				 */
				if (d->physical_start >= 0x80000000ULL &&
				    d->physical_start < 0x100000000ULL &&
				    sz > best_ram_size) {
					best_ram_base = d->physical_start;
					best_ram_size = sz;
				}
			}
			/* Store full conventional RAM map in /chosen/gkiw-memmap for U-Boot inspection */
			{
				size_t choff;

				if (fdt_find_root_child((uint8_t *)dtb_addr, "chosen", &choff) == 0) {
					uint32_t be_banks[64];

					for (j = 0; j < nbanks * 2; j++)
						be_banks[j] = be32((uint32_t)(banks[j] >> 32));
					/* Store pairs of (base_hi, base_lo, size_hi, size_lo) */
					{
						uint32_t quads[128];

						for (j = 0; j < nbanks; j++) {
							quads[j * 4 + 0] = be32((uint32_t)(banks[j * 2] >> 32));
							quads[j * 4 + 1] = be32((uint32_t)(banks[j * 2] & 0xffffffff));
							quads[j * 4 + 2] = be32((uint32_t)(banks[j * 2 + 1] >> 32));
							quads[j * 4 + 3] = be32((uint32_t)(banks[j * 2 + 1] & 0xffffffff));
						}
						fdt_append_prop((uint8_t *)dtb_addr, dtb_max, &choff,
								"gkiw-memmap", quads, nbanks * 16);
					}
					(void)be_banks;
				}
			}
			put_ascii(out, "Chosen /memory: ");
			put_hex64(out, best_ram_base);
			put_ascii(out, " size=");
			put_hex64(out, best_ram_size);
			put_ascii(out, "\nCalling ExitBootServices() and jumping to U-Boot...\n");

			if (best_ram_base >= 0x80000000ULL && best_ram_size >= 0x10000000ULL)
				fdt_patch_memory_size((uint8_t *)dtb_addr,
						      best_ram_base,
						      best_ram_size);

			bs->stall(3000000);
			/* Re-fetch map_key after ConOut writes */
			continue;
		}

		status = bs->exit_boot_services(image_handle, map_key);
		if (status == EFI_SUCCESS)
			break;
	}

	if (status != EFI_SUCCESS) {
		put_ascii(out, "ERROR: ExitBootServices failed: ");
		put_hex64(out, status);
		put_ascii(out, "\n");
		bs->stall(10000000);
		return status;
	}

	jump_to_uboot(uboot_addr, dtb_addr, uboot_pages << 12, fb_base);
	return EFI_SUCCESS;
}

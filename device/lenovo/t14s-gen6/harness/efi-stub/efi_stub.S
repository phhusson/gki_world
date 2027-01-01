/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Minimal ARM64 PE/COFF EFI Application header and payload handoff
 * for booting bare-metal U-Boot from Qualcomm UEFI firmware.
 */

	.section .text.head, "ax"
	.globl ImageBase
ImageBase:
	.short	0x5a4d				/* 'MZ' */
	.skip	54
	.long	0x644d5241			/* 'ARM\x64' */
	.long	pe_header - ImageBase		/* e_lfanew */

pe_header:
	.long	0x00004550			/* 'PE\0\0' */

coff_header:
	.short	0xaa64				/* IMAGE_FILE_MACHINE_ARM64 */
	.short	3				/* NumberOfSections */
	.long	0				/* TimeDateStamp */
	.long	0				/* PointerToSymbolTable */
	.long	0				/* NumberOfSymbols */
	.short	section_table - optional_header	/* SizeOfOptionalHeader */
	/* EXECUTABLE | LINE_NUMS_STRIPPED | LOCAL_SYMS_STRIPPED | LARGE_ADDRESS_AWARE | DEBUG_STRIPPED */
	.short	0x022e

optional_header:
	.short	0x020b				/* PE32+ */
	.byte	0x02				/* MajorLinkerVersion */
	.byte	0x14				/* MinorLinkerVersion */
	.long	_text_size			/* SizeOfCode */
	.long	_data_raw_size			/* SizeOfInitializedData */
	.long	_bss_size			/* SizeOfUninitializedData */
	.long	_start - ImageBase		/* AddressOfEntryPoint */
	.long	_start - ImageBase		/* BaseOfCode */

extra_header_fields:
	.quad	0				/* ImageBase */
	.long	0x1000				/* SectionAlignment */
	.long	0x200				/* FileAlignment */
	.short	0				/* MajorOperatingSystemVersion */
	.short	0				/* MinorOperatingSystemVersion */
	.short	0				/* MajorImageVersion */
	.short	0				/* MinorImageVersion */
	.short	0				/* MajorSubsystemVersion */
	.short	0				/* MinorSubsystemVersion */
	.long	0				/* Win32VersionValue */
	.long	_edata - ImageBase		/* SizeOfImage */
	.long	_start - ImageBase		/* SizeOfHeaders */
	.long	0				/* CheckSum */
	.short	10				/* IMAGE_SUBSYSTEM_EFI_APPLICATION */
	.short	0x0100				/* NX_COMPAT */
	.quad	0				/* SizeOfStackReserve */
	.quad	0				/* SizeOfStackCommit */
	.quad	0				/* SizeOfHeapReserve */
	.quad	0				/* SizeOfHeapCommit */
	.long	0				/* LoaderFlags */
	.long	6				/* NumberOfRvaAndSizes */

	.quad	0				/* ExportTable */
	.quad	0				/* ImportTable */
	.quad	0				/* ResourceTable */
	.quad	0				/* ExceptionTable */
	.quad	0				/* CertificationTable */
	.quad	0				/* BaseRelocationTable */

section_table:
	/* .reloc (dummy, required by some UEFI loaders) */
	.ascii	".reloc\0\0"
	.long	0
	.long	0
	.long	0
	.long	0
	.long	0
	.long	0
	.short	0
	.short	0
	.long	0x42000040			/* READ | DISCARDABLE | INITIALIZED_DATA */

	/* .text */
	.ascii	".text\0\0\0"
	.long	_text_size			/* VirtualSize */
	.long	_start - ImageBase		/* VirtualAddress */
	.long	_text_size			/* SizeOfRawData */
	.long	_start - ImageBase		/* PointerToRawData */
	.long	0
	.long	0
	.short	0
	.short	0
	.long	0x60000020			/* READ | EXECUTE | CODE */

	/* .data */
	.ascii	".data\0\0\0"
	.long	_data_size			/* VirtualSize */
	.long	_data - ImageBase		/* VirtualAddress */
	.long	_data_raw_size			/* SizeOfRawData */
	.long	_data - ImageBase		/* PointerToRawData */
	.long	0
	.long	0
	.short	0
	.short	0
	.long	0xc0000040			/* READ | WRITE | INITIALIZED_DATA */

	.section .text.entry, "ax"
	.align	12
	.globl	_start
_start:
	/* EFI ABI: x0 = ImageHandle, x1 = SystemTable */
	stp	x29, x30, [sp, #-16]!
	mov	x29, sp

	/* Zero BSS */
	adrp	x2, __bss_start
	add	x2, x2, :lo12:__bss_start
	adrp	x3, __bss_end
	add	x3, x3, :lo12:__bss_end
1:	cmp	x2, x3
	b.hs	2f
	str	xzr, [x2], #8
	b	1b
2:
	bl	efi_main
	ldp	x29, x30, [sp], #16
	ret

/*
 * void jump_to_uboot(uint64_t entry, uint64_t dtb, uint64_t entry_len,
 *                    uint64_t fb_base)
 *
 * Cleans D-cache for U-Boot and DTB, disables interrupts and MMU/D-cache
 * at EL1 (or EL2), invalidates I-cache, and branches to U-Boot with the
 * ARM64 Linux boot protocol: x0 = dtb, x1 = x2 = x3 = 0.
 *
 * If fb_base != 0, paints a small colored progress strip at the top-left of
 * the GOP framebuffer (blue before MMU off, green after MMU off).
 */
	.globl	jump_to_uboot
jump_to_uboot:
	msr	daifset, #0xf

	/* Save entry (x19), dtb (x20), fb_base (x21) */
	mov	x19, x0
	mov	x20, x1
	mov	x21, x3

	/* Clean + invalidate D-cache for U-Boot payload range */
	add	x4, x19, x2
	bic	x3, x19, #63
3:	dc	civac, x3
	add	x3, x3, #64
	cmp	x3, x4
	b.lo	3b

	/* Clean + invalidate D-cache for 256 KiB covering DTB */
	bic	x3, x20, #63
	add	x4, x3, #0x40000
4:	dc	civac, x3
	add	x3, x3, #64
	cmp	x3, x4
	b.lo	4b

	dsb	sy

	/* Blue strip (0x0000ff): ExitBootServices + cache clean done */
	cbz	x21, 7f
	movz	w7, #0x00ff
	mov	x8, x21
	mov	x9, #4096
8:	str	w7, [x8], #4
	subs	x9, x9, #1
	b.ne	8b
	dc	civac, x21
	dsb	sy
7:
	/* Turn off MMU and D-cache at current exception level (EL1 or EL2) */
	mrs	x5, CurrentEL
	lsr	x5, x5, #2
	cmp	x5, #2
	b.eq	5f

	/* EL1 */
	mrs	x6, sctlr_el1
	bic	x6, x6, #(1 << 0)		/* M: MMU off */
	bic	x6, x6, #(1 << 2)		/* C: D-cache off */
	bic	x6, x6, #(1 << 12)		/* I: I-cache off */
	msr	sctlr_el1, x6
	isb
	b	6f

5:	/* EL2 */
	mrs	x6, sctlr_el2
	bic	x6, x6, #(1 << 0)		/* M: MMU off */
	bic	x6, x6, #(1 << 2)		/* C: D-cache off */
	bic	x6, x6, #(1 << 12)		/* I: I-cache off */
	msr	sctlr_el2, x6
	isb

6:	ic	iallu
	dsb	sy
	isb

	/* Green strip (0x00ff00): MMU/D-cache/I-cache off, jumping to U-Boot */
	cbz	x21, 9f
	movz	w7, #0xff00
	add	x8, x21, #0x10000
	mov	x9, #4096
10:	str	w7, [x8], #4
	subs	x9, x9, #1
	b.ne	10b
	dsb	sy
9:
	/* Minimal EL1 exception handler: ESR barcode at slot 5 */
	adrp	x10, stub_vectors
	add	x10, x10, :lo12:stub_vectors
	msr	vbar_el1, x10
	isb

	mov	x0, x20				/* x0 = DTB */
	mov	x1, xzr
	mov	x2, xzr
	mov	x3, xzr
	br	x19

/*
 * Minimal EL1 exception vectors (2 KiB aligned).
 * On fault: draw a 32-bit ESR_EL1 barcode at slot 5 (0xe4050000).
 */
	.section .text.vectors, "ax"
	.align	11
stub_vectors:
	/* Current EL with SP0 */
	b	stub_fault
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	/* Current EL with SPx */
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	/* Lower EL AArch64 */
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	/* Lower EL AArch32 */
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault
	.align	7
	b	stub_fault

stub_fault:
	add	x10, x21, #0x50000		/* slot 5 */
	/* Leading 64-pixel YELLOW marker */
	movz	w11, #0xff00
	movk	w11, #0x00ff, lsl #16
	mov	x12, #64
20:	str	w11, [x10], #4
	subs	x12, x12, #1
	b.ne	20b

	/* Read ESR_EL1 and draw bits 31..0 (16 px each = 512 px total) */
	mrs	x13, esr_el1
	mov	x14, #32
21:	lsr	w15, w13, #31
	lsl	w13, w13, #1
	tst	w15, #1
	movz	w11, #0x0000
	movk	w11, #0x00ff, lsl #16		/* RED = 0 */
	beq	22f
	movz	w11, #0xffff
	movk	w11, #0x00ff, lsl #16		/* WHITE = 1 */
22:	mov	x12, #16
23:	str	w11, [x10], #4
	subs	x12, x12, #1
	b.ne	23b
	subs	x14, x14, #1
	b.ne	21b
	dsb	sy
24:	wfi
	b	24b

/*
 * Embedded payloads: u-boot-nodtb.bin and DTB.
 * Linked into .data so they are copied verbatim into the PE/COFF file.
 */
	.section .data.payload, "aw"
	.align	12
	.globl	uboot_payload_start
	.globl	uboot_payload_end
uboot_payload_start:
	.incbin	UBOOT_PAYLOAD_BIN
uboot_payload_end:

	.align	12
	.globl	dtb_payload_start
	.globl	dtb_payload_end
dtb_payload_start:
	.incbin	DTB_PAYLOAD_BIN
dtb_payload_end:

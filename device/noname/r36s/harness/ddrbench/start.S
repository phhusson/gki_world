/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Bare-metal PMUSRAM DDR power bench entry stub for R36S (RK3326 / PX30).
 *
 * Loaded at DRAM 0x00000000 via MaskROM 0x0472 (usbboot.py --no-bl31).
 * Relocates itself to internal PMUSRAM (0xff020000), runs ddrbench_main()
 * with zero DRAM instruction/stack traffic, then copies the appended
 * BL31 + U-Boot wrapper from 0x00002000 -> 0x00000000 and chainloads it.
 */

.section .text.boot, "ax"
.global _start
_start:
	adr	x19, _start

	/* Reset GIC-400 active/pending/enable state (MaskROM leaves SPI 62 active) */
	ldr	x0, =0xff131000
	str	wzr, [x0]
	mov	w1, #-1
	add	x2, x0, #0x180
	add	x3, x0, #0x280
	add	x4, x0, #0x380
	mov	w5, #5
1:	str	w1, [x2], #4
	str	w1, [x3], #4
	str	w1, [x4], #4
	subs	w5, w5, #1
	b.ne	1b
	ldr	x0, =0xff132000
	str	wzr, [x0]
	str	wzr, [x0, #0xd0]
	str	wzr, [x0, #0xe0]

	/* Clear FW_DDR_CON (0xff534040) */
	ldr	x0, =0xff534040
	str	wzr, [x0]

	/* Copy payload from DRAM (x19) to PMUSRAM (0xff020000) */
	ldr	x0, =0xff020000
	ldr	x1, =_sram_end
	sub	x2, x1, x0
	mov	x3, x19
	mov	x4, x0
2:	cbz	x2, 3f
	ldr	x5, [x3], #8
	str	x5, [x4], #8
	subs	x2, x2, #8
	b.hi	2b
3:
	/* Jump into PMUSRAM copy */
	ldr	x0, =trampoline
	dsb	sy
	ic	iallu
	dsb	sy
	isb
	br	x0

trampoline:
	ldr	x0, =0xff023ff0
	mov	sp, x0

	bl	ddrbench_main

	/* Move appended BL31+U-Boot wrapper from 0x00002000 -> 0x00000000 (1 MiB) */
	mov	x0, #0x0000
	mov	x1, #0x2000
	mov	x2, #0x100000
4:	ldr	x3, [x1], #8
	str	x3, [x0], #8
	subs	x2, x2, #8
	b.ne	4b

	/* Jump into EL3_LOADER_STUB @ 0x00000000 */
	mov	x0, #0x0000
	dsb	sy
	ic	iallu
	dsb	sy
	isb
	br	x0

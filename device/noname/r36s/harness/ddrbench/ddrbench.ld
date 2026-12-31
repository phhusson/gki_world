/* SPDX-License-Identifier: GPL-2.0-only */
ENTRY(_start)
SECTIONS {
	. = 0xff020000;
	.text : {
		*(.text.boot)
		*(.text*)
	}
	.rodata : { *(.rodata*) }
	.data : { *(.data*) }
	. = ALIGN(16);
	_bss_start = .;
	.bss : { *(.bss*) *(COMMON) }
	_bss_end = .;
	_sram_end = .;
}

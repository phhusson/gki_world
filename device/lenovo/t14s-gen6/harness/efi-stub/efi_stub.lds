/* SPDX-License-Identifier: GPL-2.0-only */
OUTPUT_FORMAT("elf64-littleaarch64", "elf64-littleaarch64", "elf64-littleaarch64")
OUTPUT_ARCH(aarch64)
ENTRY(_start)

SECTIONS
{
	. = 0x0;
	.text.head : {
		*(.text.head)
	}

	. = ALIGN(4096);
	_start = .;
	.text : {
		*(.text.entry)
		*(.text .text.*)
		. = ALIGN(2048);
		*(.text.vectors)
	}
	. = ALIGN(512);
	_etext = .;
	_text_size = _etext - _start;

	. = ALIGN(4096);
	_data = .;
	.rodata : {
		*(.rodata .rodata.*)
	}
	.data : {
		*(.data .data.*)
	}
	. = ALIGN(4096);
	_edata_raw = .;
	_data_raw_size = _edata_raw - _data;
	__bss_start = .;
	.bss : {
		*(.bss .bss.* COMMON)
	}
	. = ALIGN(4096);
	__bss_end = .;
	_edata = .;
	_data_size = _edata - _data;
	_bss_size = __bss_end - __bss_start;

	/DISCARD/ : {
		*(.eh_frame*)
		*(.comment)
		*(.note*)
		*(.rela*)
		*(.dynsym)
		*(.dynstr)
		*(.dynamic)
		*(.hash)
		*(.gnu.hash)
		*(.got*)
	}
}

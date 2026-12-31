ENTRY(sweep_entry)
SECTIONS {
  . = 0x0900C000;
  .text : {
    *(.text.entry)
    *(.text*)
    *(.rodata*)
  }
  .data : { *(.data*) }
  .bss  : { *(.bss*) *(COMMON) }
  /DISCARD/ : { *(.ARM.exidx*) *(.comment*) *(.note*) }
}

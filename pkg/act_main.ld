ENTRY(act_main)
SECTIONS {
  . = 0;
  .text : { KEEP(*(.text.act_main)) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) }
  /DISCARD/ : { *(.bss .bss.*) *(.comment) *(.note*) *(.eh_frame*) }
}

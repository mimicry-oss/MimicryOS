/* pkg/unpack_main.ld — 解包进程的链接脚本 */
ENTRY(unpack_main)
SECTIONS {
  . = 0;
  .text : { KEEP(*(.text.unpack_main)) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) }
  /DISCARD/ : { *(.bss .bss.*) *(.comment) *(.note*) *(.eh_frame*) }
}

/* pkg/vf_main.ld — 验证进程的链接脚本 */
ENTRY(vf_main)
SECTIONS {
  . = 0;
  .text : { KEEP(*(.text.vf_main)) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) }
  /DISCARD/ : { *(.bss .bss.*) *(.comment) *(.note*) *(.eh_frame*) }
}

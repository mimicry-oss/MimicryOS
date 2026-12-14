/* pkg/dl_main.ld — 下载进程的链接脚本
 * 平坦二进制, 位置无关, 入口位于最前, 不依赖 .bss。 */
ENTRY(dl_main)
SECTIONS {
  . = 0;
  .text : { KEEP(*(.text.dl_main)) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) }
  /DISCARD/ : { *(.bss .bss.*) *(.comment) *(.note*) *(.eh_frame*) }
}

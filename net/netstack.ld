/* net/netstack.ld — 协议栈服务进程的链接脚本
 * 网络规范 §8: 平坦二进制, 位置无关, 入口位于最前, 不依赖 .bss。
 * 各段必须紧邻: objcopy -O binary 会把地址空洞一并写进产物。 */
ENTRY(netstack_main)
SECTIONS {
  . = 0;
  .text : { KEEP(*(.text.netstack_main)) *(.text .text.*) }
  .rodata : { *(.rodata .rodata.*) }
  .data : { *(.data .data.*) }
  /DISCARD/ : { *(.bss .bss.*) *(.comment) *(.note*) *(.eh_frame*) }
}

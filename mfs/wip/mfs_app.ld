/* mfs_app.ld — ring3 MFS 平铺镜像布局
 * .text 固定在 0x700000（规范装载约定：入口位于 .text 最前）
 * .bss 放到 0x740000，由内核在 spawn 前清零（平铺镜像不含 bss）
 */
ENTRY(_start)
SECTIONS
{
  . = 0x600000;
  .text   : { *(.text._start) *(.text*) }
  .rodata : { *(.rodata*) }
  .data   : { *(.data*) }

  . = 0x740000;
  .bss    : { *(.bss*) *(COMMON) }

  /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) *(.rela*) }
}

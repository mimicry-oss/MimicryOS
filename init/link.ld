ENTRY(_start)
SECTIONS {
  . = 0;
  .text : { KEEP(*(.text._start)) *(.text*) *(.text.panic_abort*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  /DISCARD/ : { *(.bss*) *(.comment) *(.note*) *(.eh_frame*) }
}
/* no_std panic shim 别名 (rustc 1.75 hash 固定; rustc 升级需同步) */
/* panic_abort 别名到 abort 路径 (rust_begin_unwind), 供 core 的
 * panic_* 内部函数引用 (新增 SPAWN/TERMINATE 解析代码引用了它们) */
PROVIDE(panic_abort = _RNvCs6dWlJzLIJ2Z_7___rustc17rust_begin_unwind);
PROVIDE(_RNvNtCsk98VXWMbhXt_4core9panicking18panic_bounds_check = panic_abort);
PROVIDE(_RNvNtCsk98VXWMbhXt_4core9panicking18panic_nounwind_fmt = panic_abort);
PROVIDE(_RNvNtCsk98VXWMbhXt_4core9panicking30panic_null_pointer_dereference = panic_abort);
PROVIDE(_RNvNtNtCsk98VXWMbhXt_4core9panicking11panic_const24panic_const_add_overflow = panic_abort);
PROVIDE(_RNvNtNtCsk98VXWMbhXt_4core9panicking11panic_const24panic_const_sub_overflow = panic_abort);

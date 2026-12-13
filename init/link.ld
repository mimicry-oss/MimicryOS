ENTRY(_start)
SECTIONS {
  . = 0;
  .text : { KEEP(*(.text._start)) *(.text*) *(.text.panic_abort*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  /DISCARD/ : { *(.bss*) *(.comment) *(.note*) *(.eh_frame*) }
}
/* no_std panic shim 别名 (rustc 1.75 hash 固定; rustc 升级需同步) */
PROVIDE(_RNvNtCsk98VXWMbhXt_4core9panicking18panic_bounds_check = panic_abort);
PROVIDE(_RNvNtCsk98VXWMbhXt_4core9panicking18panic_nounwind_fmt = panic_abort);
PROVIDE(_RNvNtCsk98VXWMbhXt_4core9panicking30panic_null_pointer_dereference = panic_abort);
PROVIDE(_RNvNtNtCsk98VXWMbhXt_4core9panicking11panic_const24panic_const_add_overflow = panic_abort);
PROVIDE(_RNvNtNtCsk98VXWMbhXt_4core9panicking11panic_const24panic_const_sub_overflow = panic_abort);

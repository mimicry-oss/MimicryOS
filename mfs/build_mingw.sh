#!/bin/sh
# 主机侧 mingw 交叉构建 MFS 规范形态（复刻 build_msvc.bat 的等价流程）
# cl /Za /kernel /GS- /Gs9999999 /Zl /O1 /Gy → link /FIXED /BASE:0x400000
#   /ENTRY:mfs_main /SUBSYSTEM:NATIVE /NODEFAULTLIB /MERGE:.rdata=.text
# → extract_text.py 提取 .text 为平坦二进制
set -eu
CC=${CC:-x86_64-w64-mingw32-gcc}
CFLAGS=${CFLAGS:--std=gnu99 -ffreestanding -fno-stack-protector -fomit-frame-pointer -O1 -Wall -Wextra}
cd "$(dirname "$0")"

rm -f *.obj mfs.exe mfs.bin mfs_merged.exe
$CC $CFLAGS -c chkstk_stub.S -o chkstk_stub.o
$CC $CFLAGS -c mfs_win.c    -o mfs_win.o
$CC $CFLAGS -c mfs_base.c   -o mfs_base.o
$CC $CFLAGS -c mfs_tree.c   -o mfs_tree.o
$CC $CFLAGS -c mfs_ops.c    -o mfs_ops.o
$CC $CFLAGS -c mfs_log.c    -o mfs_log.o
$CC $CFLAGS -c mfs_compact.c -o mfs_compact.o
$CC $CFLAGS -c mfs_ipc.c    -o mfs_ipc.o
$CC $CFLAGS -c mfs_mkmfs.c  -o mfs_mkmfs.o

# 链接: /FIXED /BASE:0x400000 /ENTRY:mfs_main /SUBSYSTEM:NATIVE /NODEFAULTLIB
# .rdata 合并进 .text 用链接脚本 (MSVC /MERGE:.rdata=.text 的等价物)
cat > merge.ld <<'EOF'
SECTIONS
{
  . = 0x401000;
  .text : { *(.text*) *(.rdata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) }
}
EOF
$CC -nostdlib -Wl,-T,merge.ld -Wl,--entry,mfs_main \
    -Wl,--image-base,0x400000 -Wl,--subsystem,1 \
    -o mfs.exe chkstk_stub.o mfs_win.o mfs_base.o mfs_tree.o mfs_ops.o \
       mfs_log.o mfs_compact.o mfs_ipc.o mfs_mkmfs.o

python3 extract_text.py mfs.exe mfs.bin
rm -f merge.ld
echo "mfs.bin bytes=$(stat -c %s mfs.bin)"

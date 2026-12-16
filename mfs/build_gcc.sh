#!/bin/sh
# build_gcc.sh — Linux GCC 构建 MFS 平坦二进制 (89 轮起替代 MSVC 产物)
#
# 背景: MSVC 编译的 mfs.bin 在 guest 内路径类 IPC (OPEN/MKDIR/CLOSE)
# 一律返回 -22 EINVAL (宿主机 GCC 同源码同请求全部正确; 金丝雀
# CLOSE(fd=0) guest=-22 vs 宿主=-9; 字节级对账网关转发无损)。
# GCC 构建在 guest 完整工作 (自检 + IPC + 四进程链)。
# 差异机制未定位 (MSVC /Za /kernel /O1 代码生成), 记录于
# docs/1.0-SPEC-AUDIT.md。规范 §5.1 工具链约定偏离已在该文档声明,
# §17 允许核心用任意编译器编译测试。
#
# 产物: mfs.bin (平坦二进制) + layout.bin (24B: entry_va, data_va, data_len)
set -eu
cd "$(dirname "$0")"

CC=${CC:-x86_64-linux-gnu-gcc}
LD=${LD:-x86_64-linux-gnu-ld}
OBJCOPY=${OBJCOPY:-x86_64-linux-gnu-objcopy}
NM=${NM:-x86_64-linux-gnu-nm}
CFLAGS="-std=gnu99 -ffreestanding -fno-stack-protector -fomit-frame-pointer
 -O1 -mno-red-zone -I. -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -Wno-unknown-pragmas"

rm -f /tmp/mfs_gcc_*.o mfs_gcc.bin mfs_gcc.elf

# mfs_win.c 含 MSVC 专用语法 (__declspec/__int64), 构建时替换
sed -e 's/__declspec(allocate("\.text"))//' \
    -e 's/__int64/long long/g' mfs_win.c > /tmp/mfs_win_gcc.c

$CC $CFLAGS -c /tmp/mfs_win_gcc.c -o /tmp/mfs_gcc_win.o
for s in mfs_base mfs_tree mfs_ops mfs_log mfs_compact mfs_ipc mfs_mkmfs; do
    $CC $CFLAGS -c $s.c -o /tmp/mfs_gcc_$s.o
done

# 平坦布局: .text@0x401000 (入口 mfs_main), .rodata/.data 随后, .bss 不入 blob
cat > /tmp/mfs_gcc.ld <<'EOF'
SECTIONS
{
  . = 0x401000;
  .text   : { *(.text*) }
  .rodata : { *(.rodata*) }
  .data   : { *(.data*) }
  .bss    : { *(.bss*) *(COMMON) }
}
EOF

$LD -nostdlib -T /tmp/mfs_gcc.ld -e mfs_main -o mfs_gcc.elf \
    /tmp/mfs_gcc_win.o /tmp/mfs_gcc_mfs_base.o /tmp/mfs_gcc_mfs_tree.o \
    /tmp/mfs_gcc_mfs_ops.o /tmp/mfs_gcc_mfs_log.o /tmp/mfs_gcc_mfs_compact.o \
    /tmp/mfs_gcc_mfs_ipc.o /tmp/mfs_gcc_mfs_mkmfs.o

$OBJCOPY -O binary mfs_gcc.elf mfs.bin

# layout.bin: (mfs_main 地址, .bss 起始, .bss 大小) — 内核装载时清零 .bss
ENTRY=$($NM mfs_gcc.elf | awk '$3 == "mfs_main" { print "0x" $1 }')
BSS_VA=$(objdump -h mfs_gcc.elf | awk '$2 == ".bss" { print "0x" $4 }')
BSS_SZ=$(objdump -h mfs_gcc.elf | awk '$2 == ".bss" { print "0x" $3 }')
python3 - "$ENTRY" "$BSS_VA" "$BSS_SZ" <<'PY'
import struct, sys
entry, va, sz = (int(a, 16) for a in sys.argv[1:4])
open('layout.bin', 'wb').write(struct.pack('<QQQ', entry, va, sz))
PY

rm -f /tmp/mfs_gcc_*.o mfs_gcc.elf /tmp/mfs_win_gcc.c /tmp/mfs_gcc.ld
echo "mfs.bin bytes=$(stat -c %s mfs.bin) entry=$ENTRY bss=$BSS_VA+$BSS_SZ"

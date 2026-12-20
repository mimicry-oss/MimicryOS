#!/bin/sh
# 构建 ring3 MFS 平铺镜像（规范 5.2 装载约定：固定基址、代码在 .text 最前）
# 产物 mfs_app.bin 由内核 include_bytes! 打包，装载到 0x700000，入口即 _start。
set -eu
CC=${CC:-gcc}

CFLAGS="-std=c99 -O2 -Wall -Wextra -ffreestanding -fno-stack-protector -fno-pic -fno-pie -mno-red-zone -mgeneral-regs-only -no-pie -D_FORTIFY_SOURCE=0 -U_FORTIFY_SOURCE"
CORE="mfs_base.c mfs_tree.c mfs_ops.c mfs_log.c mfs_compact.c mfs_mkmfs.c"

$CC $CFLAGS -nostdlib -Wl,-T,mfs_app.ld \
    mfs_ring3.c $CORE -o mfs_app.elf
objcopy -O binary mfs_app.elf mfs_app.bin
ls -l mfs_app.bin | awk '{print "mfs_app.bin bytes:", $5}'

#!/bin/sh
# 包管理器下载进程 (Ring3) 的平坦二进制构建。
# 包管理器规范 §3: 下载进程只负责取回数据, 不写 store。
set -eu
cd "$(dirname "$0")"
CC=${CC:-x86_64-linux-gnu-gcc}
OBJCOPY=${OBJCOPY:-x86_64-linux-gnu-objcopy}
OUT=${1:-dl_main.bin}
CFLAGS="-std=gnu99 -O1 -Wall -Wextra -fno-stack-protector -fno-builtin -ffunction-sections -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0"

$CC $CFLAGS -c dl_main.c -o /tmp/dl_main.o
$CC $CFLAGS -nostdlib -static -no-pie -Wl,-T,dl_main.ld \
    -o dl_main.elf /tmp/dl_main.o
$OBJCOPY -O binary dl_main.elf "$OUT"
echo "$OUT $(stat -c%s "$OUT") bytes"

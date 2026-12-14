#!/bin/sh
# 包管理器解包进程 (Ring3) 的平坦二进制构建。
set -eu
cd "$(dirname "$0")"
CC=${CC:-x86_64-linux-gnu-gcc}
OBJCOPY=${OBJCOPY:-x86_64-linux-gnu-objcopy}
OUT=${1:-unpack_main.bin}
CFLAGS="-std=gnu99 -O1 -Wall -Wextra -fno-stack-protector -fno-builtin -ffunction-sections -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0"

$CC $CFLAGS -c unpack_main.c -o /tmp/unpack_main.o
$CC $CFLAGS -nostdlib -static -no-pie -Wl,-T,unpack_main.ld \
    -o unpack_main.elf /tmp/unpack_main.o
$OBJCOPY -O binary unpack_main.elf "$OUT"
echo "$OUT $(stat -c%s "$OUT") bytes"

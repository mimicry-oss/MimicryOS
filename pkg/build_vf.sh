#!/bin/sh
# 包管理器验证进程 (Ring3) 的平坦二进制构建。
# 包管理器规范 §3: 验证进程只校验签名与哈希。
set -eu
cd "$(dirname "$0")"
CC=${CC:-x86_64-linux-gnu-gcc}
OBJCOPY=${OBJCOPY:-x86_64-linux-gnu-objcopy}
OUT=${1:-vf_main.bin}
CFLAGS="-std=gnu99 -O1 -Wall -Wextra -fno-stack-protector -fno-builtin -ffunction-sections -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0"

$CC $CFLAGS -c vf_main.c -o /tmp/vf_main.o
$CC $CFLAGS -nostdlib -static -no-pie -Wl,-T,vf_main.ld \
    -o vf_main.elf /tmp/vf_main.o
$OBJCOPY -O binary vf_main.elf "$OUT"
echo "$OUT $(stat -c%s "$OUT") bytes"

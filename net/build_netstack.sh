#!/bin/sh
# 协议栈服务进程 (Ring3) 的平坦二进制构建。
# 网络规范 §8: 平坦二进制装到 0x400000, 位置无关, 入口结束调 SYS_EXIT(60),
# 不依赖 .bss, 缓冲区来自 SYS_BRK。
set -eu
cd "$(dirname "$0")"
CC=${CC:-x86_64-linux-gnu-gcc}
OBJCOPY=${OBJCOPY:-x86_64-linux-gnu-objcopy}
OUT=${1:-netstack.bin}
CFLAGS="-std=gnu99 -O1 -Wall -Wextra -fno-stack-protector -fno-builtin -ffunction-sections -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0"

$CC $CFLAGS -c frame.c      -o /tmp/ns_frame.o
$CC $CFLAGS -c eth.c        -o /tmp/ns_eth.o
$CC $CFLAGS -c tcp.c        -o /tmp/ns_tcp.o
$CC $CFLAGS -c dns.c        -o /tmp/ns_dns.o
$CC $CFLAGS -c stack.c      -o /tmp/ns_stack.o
$CC $CFLAGS -c netstack_main.c -o /tmp/ns_main.o
$CC $CFLAGS -nostdlib -static -no-pie -Wl,-T,netstack.ld \
    -o netstack.elf \
    /tmp/ns_main.o /tmp/ns_stack.o /tmp/ns_dns.o /tmp/ns_tcp.o /tmp/ns_eth.o /tmp/ns_frame.o
$OBJCOPY -O binary netstack.elf "$OUT"
echo "$OUT $(stat -c%s "$OUT") bytes"

#!/bin/sh
# init/build.sh — init 状态机 M0 主机测试（规范附录 A）
set -eu
CC=${CC:-gcc}
CFLAGS=${CFLAGS:--std=c99 -O1 -g -Wall -Wextra -Wpedantic}

echo "== MimicryOS init M0 主机测试 =="
$CC $CFLAGS init.c test_init.c -o test_init
./test_init
echo "✅ INIT M0 HOST TESTS PASS"

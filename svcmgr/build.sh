#!/bin/sh
# svcmgr/build.sh — 服务管理器状态机 M0 主机测试（规范附录 A）
set -eu
CC=${CC:-gcc}
CFLAGS=${CFLAGS:--std=c99 -O1 -g -Wall -Wextra -Wpedantic}

echo "== MimicryOS svcmgr M0 主机测试 =="
$CC $CFLAGS svcmgr.c test_svcmgr.c -o test_svcmgr
./test_svcmgr
echo "✅ SVCMGR M0 HOST TESTS PASS"

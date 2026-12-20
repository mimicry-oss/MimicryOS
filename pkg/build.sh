#!/bin/sh
# pkg/build.sh — 包管理器 M0 主机侧回归（规范附录 A）
# 依赖 OpenSSL 3.x（Ed25519/SHA-256）；store 用主机目录模拟，不需要内核。
set -eu
CC=${CC:-gcc}
CFLAGS=${CFLAGS:--std=c99 -O1 -g -Wall -Wextra -Wpedantic}
LIBS=${LIBS:--lcrypto}

echo "== MimicryOS 包管理器 M0 主机测试 =="

echo "-- 哈希与输入寻址 --"
$CC $CFLAGS hash.c test_hash.c $LIBS -o test_hash
./test_hash

echo "-- Ed25519 签名验证 --"
$CC $CFLAGS sign.c test_sign.c $LIBS -o test_sign
./test_sign

echo "-- 确定性归档 --"
$CC $CFLAGS archive.c hash.c test_archive.c $LIBS -o test_archive
./test_archive

echo "-- 清单防回滚与世代 --"
$CC $CFLAGS gen.c test_gen.c -o test_gen
./test_gen

echo "✅ PKG M0 HOST TESTS PASS"

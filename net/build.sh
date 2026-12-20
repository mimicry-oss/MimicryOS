#!/bin/sh
# net/build.sh — M0 主机侧协议栈回归（规范附录 A）
# 所有测试只需 gcc，不需要内核、网卡或 QEMU。
set -eu
CC=${CC:-gcc}
CFLAGS=${CFLAGS:--std=c99 -O1 -g -Wall -Wextra -Wpedantic}

echo "== MimicryOS 网络协议栈 M0 主机测试 =="

echo "-- 帧通道分片/重组 --"
$CC $CFLAGS frame.c test_frame.c -o test_frame
./test_frame

echo "-- 以太网/ARP/IPv4/ICMP/UDP --"
$CC $CFLAGS eth.c test_eth.c -o test_eth
./test_eth

echo "-- TCP 客户端 --"
$CC $CFLAGS eth.c tcp.c test_tcp.c -o test_tcp
./test_tcp

echo "-- DNS --"
$CC $CFLAGS dns.c test_dns.c -o test_dns
./test_dns

echo "-- 统一协议栈（ARP/ping/DNS 环回） --"
$CC $CFLAGS frame.c eth.c tcp.c dns.c stack.c test_stack.c -o test_stack
./test_stack

echo "-- HTTP GET 端到端（DNS→TCP→GET→响应） --"
$CC $CFLAGS frame.c eth.c tcp.c dns.c stack.c test_http.c -o test_http
./test_http

echo "✅ M0 HOST TESTS PASS"

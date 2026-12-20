#!/bin/sh
# 主机侧增量构建与回归；CC/CFLAGS 可由调用者覆盖。
set -eu
CC=${CC:-clang}
CFLAGS=${CFLAGS:--std=c99 -O1 -g -Wall -Wextra -Wpedantic}
LDFLAGS=${LDFLAGS:-}

$CC $CFLAGS -c mfs_base.c -o mfs_base.o
$CC $CFLAGS -c mfs_tree.c -o mfs_tree.o
$CC $CFLAGS -c mfs_ops.c -o mfs_ops.o
$CC $CFLAGS -c mfs_log.c -o mfs_log.o
$CC $CFLAGS -c mfs_compact.c -o mfs_compact.o
$CC $CFLAGS -c mfs_ipc.c -o mfs_ipc.o
$CC $CFLAGS -c mfs_mkmfs.c -o mfs_mkmfs.o
$CC $CFLAGS test_base.c mfs_tree.o mfs_base.o -o test_base $LDFLAGS
$CC $CFLAGS test_tree.c mfs_tree.o mfs_base.o -o test_tree $LDFLAGS
$CC $CFLAGS test_ops.c mfs_ops.o mfs_tree.o mfs_base.o -o test_ops $LDFLAGS
CORE="mfs_ipc.o mfs_log.o mfs_compact.o mfs_mkmfs.o mfs_ops.o mfs_tree.o mfs_base.o"
$CC $CFLAGS test_log.c $CORE -o test_log $LDFLAGS
$CC $CFLAGS test_power.c $CORE -o test_power $LDFLAGS
$CC $CFLAGS test_space.c $CORE -o test_space $LDFLAGS
$CC $CFLAGS test_gc.c $CORE -o test_gc $LDFLAGS
$CC $CFLAGS test_corrupt.c $CORE -o test_corrupt $LDFLAGS
$CC $CFLAGS test_ipc.c $CORE -o test_ipc $LDFLAGS
$CC $CFLAGS -DMFS_MKMFS_MAIN mfs_mkmfs.c mfs_tree.o mfs_base.o -o mkmfs $LDFLAGS
$CC $CFLAGS snapcmd.c test_snapcmd.c -o test_snapcmd $LDFLAGS
./test_base
./test_tree
./test_ops
./test_log
./test_power
./test_space
./test_gc
./test_corrupt
./test_ipc
./test_snapcmd
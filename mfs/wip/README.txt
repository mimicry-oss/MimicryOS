MFS ring3 端口层实验（WIP，未合入构建）

内容：mfs_ring3.c（入口/系统调用/分配器/块设备回调）、build_ring3.sh（平铺构建）、
mfs_app.ld（0x600000 代码 + 0x740000 .bss）。

已验证：主机侧 MFS 引擎 9 组回归全绿；镜像可编译成 40KB 平铺二进制并装入内存。

未通：ring3 任务能 spawn 成功（探针确认），但入口第一条指令未被执行
（-d int 捕获 cpl=3 的 #PF，IP=0x23 = SS 选择子，指向 iretq 帧错位，
非应用自身逻辑）。下一步应对比 userland*/uapp 的帧构造差异，或改为
内核线程内跑 MFS 自测以绕开帧问题。

接入方式（若通过验证）：Makefile 增加 mfs/mfs_app.bin 规则，
rust_kernel 用 include_bytes! 打包并在 rust_tasks_init 首个 spawn 装载。

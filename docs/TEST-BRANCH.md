# MimicryOS — test 分支说明（Rust 微内核线）

朋友你好。这条分支是在你的内核（C/asm，BOOTBOOT 引导）之上，
用**纯 Rust** 铺的微内核层：能力、IPC、抢占调度、Ring3 用户态、
文件系统、ELF 装载。你的 main 分支代码一行没动，只在 kernel.c 挂了
四个钩子（共 6 行），全部带 `[test]` 注释可搜。

## 分工原则（不变）

- main 上**已写好的**模块：引导、控制台、堆、文件系统、Shell——一律
  不重写，只调用、只共存；对本分支必须触碰的少数几行，全部带
  `[test]` 注释、全部是加法或等义替换（全程累计只替换过 3 行）。
- 同方向**正在写**的部分以原作者为准，不搞双线实现。
- **尚未开工**的部分由本分支推进；语言不限（Rust/C/汇编皆可），
  以与既有模块共存、不破坏原作者结构为准。

> 本文件是唯一的分支状态文档（早期根目录同名说明已并入此处）；
> 模块契约与内存布局见 `docs/design.md`；构建问题见根目录 `BUILD.md`。

## 一分钟看懂

开机后屏幕是活的系统状态面板，每一行证明一条子系统链路：

| 屏幕位置 | 内容 | 证明的链路 |
|---|---|---|
| 右上角 | 三位数跳动 | PIT 100Hz 中断活着 |
| 行 6/7 | 两计数器 | 内核线程 + 抢占调度 |
| 行 8 左 | `V:012` 递增 | 任务A→共享内存(VMO)→任务B 零拷贝读 |
| 行 8 右 | `N:023` 递增 | 任务B 调度心跳（变红=异常指示灯）|
| 行 9 | 白色数字 | 用户写文件→内核存→内核读 全链路 |
| 行 11 | 绿色 `ELF OK` | tmpfs 装载的 ELF 程序在 ring3 跑 |
| 行 12 | 青色 `VFS 004 OK` | 用户态 VFS 翻译器 RPC（IPC 往返）|
| 行 13 | 青色字符 | 键盘→shell→队列→ring3 回显（打字试试）|
| 行 14 | 绿色 `SPAWN OK` | 被 spawn 的进程自己画的 |
| 行 15 | `S:007` | 运行时 spawn 的槽号（死槽复用）|
| 行 16 | `B OK` | 用户态堆分配-写-读回 |
| 行 21 | `MFS RING3 OK` | ring3 MFS 块设备闭环: 格式化→挂载→建文件→写→卸载→重挂→读回校验 |

## shell 命令

原有命令全部保留，新增：

```
run <file> [arg]    把 tmpfs 里的 ELF 文件装载为新任务, 打印槽号
```

## 架构（test 分支新增）

```
kernel.c (你的) ──3 个钩子──┬─ rust_tick_hook       每 tick 睡眠唤醒
                            ├─ rust_direct_map_init 直映射窗口
                            └─ rust_tasks_init      启动整个 Rust 侧

kbdrv.asm = IRQ1 中断驱动键盘 (纯汇编: 33号门 + 扫描码翻译 + 双环形
队列), shell 与 SYS_READ 各占一条队列; 早期 rust_kb_feed 副本机制已由它取代

rust_kernel.rs = 调度(24槽/优先级/睡眠/死槽回收) + 20+ 系统调用分发
frame/kmem/vma/pagetable = 内存全套
capability  = 令牌发放校验（帧缓冲/端点/文件）
ipc         = 32 通道环形缓冲, 按端点路由, 阻塞唤醒
tmpfs       = 内存文件系统 (8文件×1KB)
elf/elfprog = ELF64 解析 + 位置无关镜像 + 运行时装载
translator  = 用户态 VFS 翻译器协议 (OPEN/READ/WRITE/STAT)
userland1-5 = 六个 ring3 任务 (见上表)
userland6  = 快照客户端
netdrv/    = 网卡驱动服务 (ring3)
net/       = 协议栈服务 (ring3)
pkg/       = 包管理器四进程 (下载/验证/解包/激活)
init/rs/   = init (Rust) + svcmgr (NASM)
ata.S       = ATA PIO 块设备 (LBA28, 逐扇区等 DRQ), 经 SYS_BLKRD/BLKWR 暴露
mfs/        = MFS 规范实现 (C89), MSVC/mingw 编译为平铺镜像, 装载为 ring3 服务 (含 IPC 服务循环)
```

系统调用号：0 read · 1 write/画点 · 2 字形 · 4/5 IPC · 6/7/8 文件
· 9/10 VMO · 11 spawn · 12 yield · 13 fill · 14 sleep · 15 brk · 16 wait
· 17/18 块设备读写 · 25/26 TASK_TERM/WAIT · 27 CAP_GET · 28 EP_CREATE
· 29 IPC_RECV_NB · 60 exit · 61/62 SHUTDOWN/REBOOT

## 构建 / 测试

需要：clang 或 gcc、nasm、rustc(stable 即可)、qemu-system-x86_64、
mkbootimg(bootboot)。

```
make                        # 内核混合构建 C+asm+Rust
bash tools/ci.sh            # 全套: 87 项宿主单测 + 构建 + QEMU 启动 + 屏幕检查
rustc --edition 2021 --test tools/test_root.rs -o /tmp/t && /tmp/t
```

模块契约 / 任务表 / 通道表 / 内存布局：`docs/design.md`。

## 已知边界 / 下一步

- argv 参数：内核侧管道与用户态读参均已验证（uapp/argv.asm
  走 fd3 画到行 20）
- 装载窗口已随任务槽回收（WINTAB 闭环），内存侧长期运行无泄漏
- 页表自举已上线（每进程独立页表仍属后续工作，非当前欠账）
- 翻译器双后端：内核 tmpfs + 你的 fat12 真实磁盘（`d:` 前缀路由）
- 父子退出语义已就位（SYS_WAIT 取退出码）
- MFS ring3 服务已闭环（屏幕行 21 输出 OK）；快照 IPC 闭环已验证（行31 SNAP IPC OK）
- init 引导闭环已跑通（行23 SVC OK）；svcmgr 服务循环 LOOKUP/START/STOP/CHECK_IN
- 协议栈服务已启动（行32 NETSTACK READY）；网络 TX 数据面已打通（commit af978d3）：
  guest 发出的 SYN 帧经 QEMU filter-dump pcap 核对，以太网/IP/TCP 各字段正确；
  修复了内核按端口宽度分派 I/O、netdrv IO/PCI 系统调用传参、TSAD 用 virt、
  令牌段偏移 0x1000、socket 帧补以太网头、TCP 按 dport 路由到 socket。
  网络 RX 仍是遗留问题：网卡 RX 环有 ARP 包但 nic_recv 读到的 status 不一致，
  guest 不回 ARP reply → 收不到 SYN-ACK → HTTP GET 未发出（详见 1.0-HANDOVER.md）。
- 块设备区域固定为 LBA 20000 起、512 块（每块 8 扇区=4KB）

## 合流建议

test 对 main 的侵入只有 kernel.c 的钩子 (24 处 [test] 标记) + Makefile + docs/。
要合流：`git merge test` 冲突面极小；不合流也可独立演进（CI 全绿）。

## 89 轮状态快照 (2026-12-17)

- **Scope 5 四进程链全线打通**: dl(HTTP GET×2) → vf(SHA-256 校验) →
  unpack(MFS 写 /mimicry/store) → act(世代切换 /mimicry/gen)。
  实测: DL READY / VF 校验吻合 / UP OK 28 / ACT GENERATION OK。
- **mfs.bin 工具链变更**: MSVC 产物在 guest 内路径类 IPC -22 (三重
  验证坐实), 改用 Linux GCC 构建 (mfs/build_gcc.sh, SysV ABI 桩)。
  build.yml 的 mfs-flat 已切换, 回提交作业停用。
- **内核修复累计 (76-89 轮)**: 睡眠表 8→24; NS/MFS 网关在途忙 -1→-4;
  MFS 通道号移 C 侧; netdrv 起始片判定; 网络临时端口计数器;
  TCP SYN_SENT 追加; SLEEP 参数寄存器; Makefile mfs.bin/layout.bin
  依赖; 网络数据面按规范 §5.4 重写 (VMO 双环)。
- 规范对照审计: docs/1.0-SPEC-AUDIT.md (19 符合 / 17 偏差无影响 /
  C 类已解决)。

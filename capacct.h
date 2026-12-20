/* capacct.h — 能力槽归属账本
 * [test] 记录 slot→持有任务, 任务退出时由调度路径整批收集,
 * 交给 Rust 侧 rust_cap_revoke 做级联回收, 槽位遂闭环。 */
#ifndef CAPACCT_H
#define CAPACCT_H

void capacct_init(void);
void capacct_note(unsigned int slot, unsigned char task);
unsigned char capacct_owner(unsigned int slot);
int capacct_reap(unsigned char task, unsigned int *out, int max);

/* ---- 硬件能力与网络服务令牌（内核侧分发）----
 * Rust 侧 static mut 在本内核的链接布局下读写不可靠, 这几个跨模块
 * 共享的令牌改放 C 侧静态变量 (C 访问可靠)。 */
unsigned int hwcap_io(void);          /* 网卡驱动服务的硬件能力句柄 */
unsigned int netdrv_ep_cap(void);     /* 网卡驱动服务的帧通道端点令牌 */
void hwcap_set_io(unsigned int h);
void netdrv_ep_set(unsigned int c);

/* ---- 端口范围表 (C 侧存放: Rust 静态数组在本内核链接布局下不可靠) ----
 * group 编码: 高 16 位起始下标, 低 16 位区间个数 */
unsigned int hw_range_add(unsigned short base, unsigned short mask);
int hw_range_allows(unsigned int group, unsigned short port);

/* 跨模块令牌 (C 侧存放: Rust static mut 的写入在本内核不可靠)
 * mfs_cap   : MFS ring3 服务的文件能力令牌
 * netdrv_ep : 网卡驱动服务的帧通道端点令牌 */
unsigned int mfs_cap(void);
void mfs_cap_set(unsigned int c);

/* mfs_ep_srv / mfs_ep_cli : MFS 文件系统服务的 IPC 端点对 (同通道两端)。
 * srv 端写 MFS 服务端令牌页, cli 端写 MFSCLI 令牌页供用户态客户端使用。 */
unsigned int mfs_ep_srv(void);
void mfs_ep_srv_set(unsigned int c);
unsigned int mfs_ep_cli(void);
void mfs_ep_cli_set(unsigned int c);
unsigned int netdrv_ep(void);
void netdrv_ep_set(unsigned int c);

/* netstack_ep : 帧通道 TX 方向的端点 (协议栈→驱动), 与 netdrv_ep 分属两条单向通道
 * (网络规范 §4.2: 接收方向驱动→协议栈, 发送方向协议栈→驱动) */
unsigned int netstack_ep(void);
void netstack_ep_set(unsigned int c);
unsigned int payload_token(void);      /* ring3 载荷的帧缓冲能力令牌 */
void payload_token_set(unsigned int c);
unsigned int payload2_token(void);
void payload2_token_set(unsigned int c);
unsigned int payload3_token(void);
void payload3_token_set(unsigned int c);
unsigned int payload_ep_q(void);
void payload_ep_q_set(unsigned int c);
unsigned int payload_ep_r(void);
void payload_ep_r_set(unsigned int c);
unsigned int payload_ep0(void);
void payload_ep0_set(unsigned int c);

/* init 引导链的能力令牌 (规范 I4/I5):
 * init_spawn_cap : init 用 SYS_SPAWN 拉起引导组件 (CAP_FRAMEBUF 类型)
 * init_ready_ep  : init 收 READY 的端点, svcmgr 从令牌页取得后回送 READY */
unsigned int init_spawn_cap(void);
void init_spawn_cap_set(unsigned int c);
unsigned int init_ready_ep(void);
void init_ready_ep_set(unsigned int c);

/* 当前任务是否持有指定类型的硬件能力 (按 slot→task 账本反查) */
int task_has_ioport(unsigned char task);

/* 当前任务是否持有指定槽位的能力 (规范 N6: 只允许交出自己名下的能力) */
int capacct_holds(unsigned char task, unsigned int slot);
#define HW_CAP_SLOT_BASE 200u   /* 硬件能力在能力账本里的槽段起点 */

#endif

/* capacct.c — 能力槽归属账本与退出回收
 * [test] Rust 侧 CSpace 负责发放与级联撤销 (seL4 风格派生树),
 * 本模块只记账: note 记归属, reap 收集某任务名下全部槽位并清账。
 * 任务退出路径调用 reap → 逐个 rust_cap_revoke, 槽位回到空闲栈。 */
#include "capacct.h"

#define CACCT_SLOTS 256   /* 与 rust_kernel.rs 的 NCAPS 一致 */
#define CACCT_NONE  0xFFu /* 无主 (内核自持的槽不记账) */

static unsigned char cap_owner[CACCT_SLOTS];

/* 跨模块共享的能力令牌 (见 capacct.h) */
static unsigned int hwcap_io_h;
static unsigned int netdrv_ep_c;
static unsigned int netstack_ep_c;
static unsigned int netstack_sock_main_c;
static unsigned int ns_srv_ep_v;
static unsigned int dl_ep_v;
static unsigned int unpack_ep_v;   /* 帧通道 TX 方向: 协议栈→驱动 */
static unsigned int act_ep_v;      /* 解包→激活 控制链端点 (规范 §3 四进程链) */
/* MFS 网关通道号 (Rust static mut 跨函数读写在本内核链接布局下不可靠,
 * 按本文件既有约定放 C 侧 —— 网关读到的才是写入值) */
static unsigned int mfs_cli_cid_v = 0xFFFF;  /* usize::MAX 等价 */
static unsigned int mfs_srv_cid_v = 0xFFFF;
static unsigned int mfs_u6_cid_v = 0xFFFF;
static unsigned int mfs_pkg_cid_v = 0xFFFF;  /* 包管理器链专用客户端通道 */
static unsigned int init_spawn_c;
static unsigned int init_ready_ep_c;
static unsigned int init_fs_ready_ep_c;
static unsigned int init_req_ep_c;
static unsigned int init_task_cap_c;
static unsigned int mfs_cap_v;
static unsigned int mfs_ep_srv_c, mfs_ep_cli_c;
static unsigned int payload_tok, payload2_tok, payload3_tok, ep_q_tok, ep_r_tok, ep0_tok;

unsigned int mfs_cap(void) { return mfs_cap_v; }
void mfs_cap_set(unsigned int c) { mfs_cap_v = c; }
/* MFS 文件系统服务的 IPC 端点对 (同一条通道的两端):
 * srv = 服务端持有的一端, cli = 客户端 (用户态工具) 持有的一端 */
unsigned int mfs_ep_srv(void) { return mfs_ep_srv_c; }
void mfs_ep_srv_set(unsigned int c) { mfs_ep_srv_c = c; }
unsigned int mfs_ep_cli(void) { return mfs_ep_cli_c; }
void mfs_ep_cli_set(unsigned int c) { mfs_ep_cli_c = c; }
unsigned int netdrv_ep(void) { return netdrv_ep_c; }
void netdrv_ep_set(unsigned int c) { netdrv_ep_c = c; }
unsigned int netstack_ep(void) { return netstack_ep_c; }
void netstack_ep_set(unsigned int c) { netstack_ep_c = c; }
unsigned int netstack_sock_main(void) { return netstack_sock_main_c; }
void netstack_sock_main_set(unsigned int c) { netstack_sock_main_c = c; }
unsigned int ns_srv_ep(void) { return ns_srv_ep_v; }
void ns_srv_ep_set(unsigned int c) { ns_srv_ep_v = c; }
unsigned int dl_ep(void) { return dl_ep_v; }
void dl_ep_set(unsigned int c) { dl_ep_v = c; }
unsigned int unpack_ep(void) { return unpack_ep_v; }
void unpack_ep_set(unsigned int c) { unpack_ep_v = c; }
unsigned int act_ep(void) { return act_ep_v; }
void act_ep_set(unsigned int c) { act_ep_v = c; }
unsigned int mfs_cli_cid(void) { return mfs_cli_cid_v; }
void mfs_cli_cid_set(unsigned int c) { mfs_cli_cid_v = c; }
unsigned int mfs_srv_cid(void) { return mfs_srv_cid_v; }
void mfs_srv_cid_set(unsigned int c) { mfs_srv_cid_v = c; }
unsigned int mfs_u6_cid(void) { return mfs_u6_cid_v; }
void mfs_u6_cid_set(unsigned int c) { mfs_u6_cid_v = c; }
unsigned int mfs_pkg_cid(void) { return mfs_pkg_cid_v; }
void mfs_pkg_cid_set(unsigned int c) { mfs_pkg_cid_v = c; }
static unsigned int mfs_pkg_cli_v;
unsigned int mfs_pkg_cli(void) { return mfs_pkg_cli_v; }
void mfs_pkg_cli_set(unsigned int c) { mfs_pkg_cli_v = c; }
unsigned int payload_token(void) { return payload_tok; }
void payload_token_set(unsigned int c) { payload_tok = c; }
unsigned int payload2_token(void) { return payload2_tok; }
void payload2_token_set(unsigned int c) { payload2_tok = c; }
unsigned int payload3_token(void) { return payload3_tok; }
void payload3_token_set(unsigned int c) { payload3_tok = c; }
unsigned int payload_ep_q(void) { return ep_q_tok; }
void payload_ep_q_set(unsigned int c) { ep_q_tok = c; }
unsigned int payload_ep_r(void) { return ep_r_tok; }
void payload_ep_r_set(unsigned int c) { ep_r_tok = c; }
unsigned int payload_ep0(void) { return ep0_tok; }
void payload_ep0_set(unsigned int c) { ep0_tok = c; }

/* 端口范围判定: 纯逻辑, 不依赖静态数组
 *
 * 本内核的链接布局下, 跨模块共享的可写静态数据在运行期会被清掉
 * (Rust static mut 与 C .bss 都出现过读回 0 的情况), 因此端口范围
 * 直接写成逻辑, 保证运行期稳定。
 *
 * 网络规范 N2: 按端口范围授予用户态驱动服务, 范围之外一律拒绝。
 *   组 3 = 网卡驱动服务:
 *     0x0CF8 / 0x0CFC   PCI 配置机制 #1 (地址口 / 数据口)
 *     0xC000-0xC0FF     RTL8139 BAR0 (I/O 端口空间)
 */
int hw_range_allows(unsigned int group, unsigned short port)
{
    if (group != 3u) return 0;
    if (port == 0x0CF8u || port == 0x0CFCu) return 1;
    if (port >= 0xC000u && port <= 0xC0FFu) return 1;
    return 0;
}

unsigned int hw_range_add(unsigned short base, unsigned short mask)
{
    (void)base; (void)mask;
    return 3u;   /* 网卡驱动服务的范围组 */
}

void capacct_init(void) {
    for (int i = 0; i < CACCT_SLOTS; i++) {
        cap_owner[i] = CACCT_NONE;
    }
    hwcap_io_h = 0;
    netdrv_ep_c = 0;
    init_spawn_c = 0;
    init_ready_ep_c = 0;
    init_req_ep_c = 0;
    init_task_cap_c = 0;
    mfs_cap_v = 0;
    payload_tok = payload2_tok = payload3_tok = ep_q_tok = ep_r_tok = ep0_tok = 0;
}

unsigned int init_spawn_cap(void) { return init_spawn_c; }
void init_spawn_cap_set(unsigned int c) { init_spawn_c = c; }
unsigned int init_ready_ep(void) { return init_ready_ep_c; }
void init_ready_ep_set(unsigned int c) { init_ready_ep_c = c; }
unsigned int init_fs_ready_ep(void) { return init_fs_ready_ep_c; }
void init_fs_ready_ep_set(unsigned int c) { init_fs_ready_ep_c = c; }
unsigned int init_req_ep(void) { return init_req_ep_c; }
void init_req_ep_set(unsigned int c) { init_req_ep_c = c; }
unsigned int init_task_cap(void) { return init_task_cap_c; }
void init_task_cap_set(unsigned int c) { init_task_cap_c = c; }

unsigned int hwcap_io(void) { return hwcap_io_h; }
unsigned int netdrv_ep_cap(void) { return netdrv_ep_c; }
void hwcap_set_io(unsigned int h) { hwcap_io_h = h; }

/* 任务是否持有硬件能力: 账本里 slot→task, 反查即可 */
int task_has_ioport(unsigned char task)
{
    for (int i = (int)HW_CAP_SLOT_BASE; i < CACCT_SLOTS; i++) {
        if (cap_owner[i] == task) return 1;
    }
    return 0;
}

void capacct_note(unsigned int slot, unsigned char task) {
    if (slot < CACCT_SLOTS) {
        cap_owner[slot] = task;
    }
}

unsigned char capacct_owner(unsigned int slot) {
    return (slot < CACCT_SLOTS) ? cap_owner[slot] : CACCT_NONE;
}

/* 收集 task 名下全部槽位 (同时清账), 返回数量; 调用方随后逐个 revoke */
int capacct_reap(unsigned char task, unsigned int *out, int max) {
    int n = 0;
    for (int i = 0; i < CACCT_SLOTS && n < max; i++) {
        if (cap_owner[i] == task) {
            out[n++] = (unsigned int)i;
            cap_owner[i] = CACCT_NONE;
        }
    }
    return n;
}

int capacct_holds(unsigned char task, unsigned int slot)
{
    if (slot == 0 || slot >= CACCT_SLOTS) return 0;
    return cap_owner[slot] == task;
}

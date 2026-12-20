// userland6.rs — 快照命令客户端（Ring3 用户态）
//
// 用途（1.0 scope 第 3 项：快照接入实际命令流程）：
//   经 N5 动态端点向 MFS 文件系统服务发 MFS_IPC_SNAP_* 请求，
//   把结果画到屏幕上。用户态组件，不碰内核、不碰 MFS 存储引擎。
//
// 协议：
//   客户端端点令牌由内核写在令牌页 0x3FF00C（MFS 服务端那一端在 0x3FF008）。
//   一次请求 = 一条 48 字节 IPC 消息，载荷是 mfs_req（28 字节，前 28 字节有效）。
//   一次应答 = 一条 48 字节 IPC 消息，载荷是 mfs_resp（前 8 字节有效）。
//
// 语言约束：位置无关、字符串用立即数逐字节构造（平坦二进制装载后 .rodata 不可靠）。

#![allow(dead_code)]

use core::arch::asm;

const SYS_WRITE: u64 = 1;
const SYS_IPC_SEND: u64 = 4;
const SYS_IPC_RECV_NB: u64 = 29;
const SYS_SLEEP: u64 = 14;
const SYS_YIELD: u64 = 12;

/// 客户端端点令牌页（内核写）
// 独立的客户端应答通道令牌页 (内核网关负责把服务端应答转到这里)
const MFSCLI_TOKEN: u64 = 0x003F_F010;

/// mfs_req 操作码（见 mfs/mfs.h）
const MFS_IPC_SNAP_CREATE: u16 = 0x20;
const MFS_IPC_SNAP_RESTORE: u16 = 0x21;
const MFS_IPC_SNAP_DELETE: u16 = 0x22;
const MFS_IPC_SNAP_LIST: u16 = 0x23;

/// mfs_req 布局（28 字节）：op:u16 fd:u16 off:u32 len:u32 arg0:u32 arg1:u32 shm_off:u32 inline[24]
const REQ_SIZE: usize = 28;
/// mfs_resp 布局（40 字节）：status:i32 value:u32 inline[40]
const RESP_SIZE: usize = 8;

/// IPC 消息总长 48 字节, 载荷即 mfs_req / mfs_resp 本身 (内核原样拷贝,
/// 不带任何头 —— 服务端读 msg[0] 作为 op)。
const MSG_SIZE: usize = 48;

/// 客户端任务的独立内核栈 (每任务一条, 避免中断栈互相踩)
static mut SNAP_STACK: [u8; 4096] = [0; 4096];

pub fn stack_top() -> u64 {
    unsafe { (core::ptr::addr_of!(SNAP_STACK) as u64) + 4096 }
}

fn ep_cli() -> u64 {
    unsafe { core::ptr::read_volatile(MFSCLI_TOKEN as *const u32) as u64 }
}

fn ipc_send(tok: u64, buf: *const u8, len: u64) -> u64 {
    let ret: u64;
    unsafe {
        asm!(
            "int 0x80",
            in("rax") SYS_IPC_SEND, in("rdi") tok, in("rsi") buf, in("rdx") len,
            lateout("rax") ret,
        );
    }
    ret
}

/// 非阻塞接收: 通道空立即返回 u64::MAX, 不挂起。
/// 这样 MFS 服务端尚未常驻时客户端也能给出明确结果而不是卡死。
fn ipc_recv_nb(tok: u64, buf: *mut u8, len_out: *mut u64, cap_out: *mut u32) -> u64 {
    let ret: u64;
    unsafe {
        asm!(
            "int 0x80",
            in("rax") SYS_IPC_RECV_NB, in("rdi") tok, in("rsi") buf,
            in("rdx") len_out, in("r8") cap_out, lateout("rax") ret,
        );
    }
    ret
}

/// 往屏幕写一串字节。fd 由内核映射到固定行 (见 rust_kernel.rs 的 SYS_WRITE 分支):
/// fd13 -> 行30, fd14 -> 行31。
fn write_out(fd: u64, s: &[u8]) {
    unsafe {
        asm!(
            "int 0x80",
            in("rax") SYS_WRITE, in("rdi") fd,
            in("rsi") s.as_ptr(), in("rdx") s.len() as u64,
            lateout("rax") _,
        );
    }
}

/// 输出一行 (自动补空格到固定长度, 避免残留上一次的内容)
fn draw_row(fd: u64, s: &[u8]) {
    let mut line = [b' '; 32];
    let n = if s.len() < 32 { s.len() } else { 32 };
    let mut i = 0usize;
    while i < n {
        let c = s[i];
        line[i] = if c >= 32 && c < 127 { c } else { b'.' };
        i = i.wrapping_add(1);
    }
    write_out(fd, &line);
}

/// 组装一条 IPC 消息：cap=0, len=28, data[0..28] = mfs_req
fn build_msg(op: u16, arg0: u32, msg: &mut [u8; MSG_SIZE]) {
    unsafe {
        let p = msg.as_mut_ptr();
        // 裸 mfs_req: op 在字节 0 (服务端 req.op = msg[0] | msg[1]<<8)
        let d = p;
        // mfs_req: op u16, fd u16, off u32, len u32, arg0 u32, arg1 u32, shm_off u32
        core::ptr::write(d as *mut u16, op);
        core::ptr::write(d.add(2) as *mut u16, 0u16);
        core::ptr::write(d.add(4) as *mut u32, 0u32);
        core::ptr::write(d.add(8) as *mut u32, 0u32);
        core::ptr::write(d.add(12) as *mut u32, arg0);
        core::ptr::write(d.add(16) as *mut u32, 0u32);
        core::ptr::write(d.add(20) as *mut u32, 0u32);
        let mut k = 24usize;
        while k < REQ_SIZE {
            core::ptr::write(d.add(k), 0u8);
            k = k.wrapping_add(1);
        }
    }
}

/// 发一条快照请求并等应答。返回应答里的 status（0 成功）。
fn snap_call(op: u16, arg0: u32, resp: &mut [u8; MSG_SIZE]) -> i32 {
    let tok = ep_cli();
    if tok == 0 {
        return -1;
    }
    let mut req = [0u8; MSG_SIZE];
    build_msg(op, arg0, &mut req);
    // 网关同一时刻只放一条在途请求: 返回非 0 表示"忙", 稍后重试
    let mut st = u64::MAX;
    let mut t0 = 0u32;
    while t0 < 200u32 {
        st = ipc_send(tok, req.as_ptr(), MSG_SIZE as u64);
        if st == 0 {
            break;
        }
        unsafe { asm!("int 0x80", in("rax") SYS_SLEEP, in("rsi") 10u64, lateout("rax") _) }
        t0 = t0.wrapping_add(1);
    }
    if st != 0 {
        return -2;
    }
    let mut len_out = 0u64;
    let mut cap_out = 0u32;
    let mut rmsg = [0u8; MSG_SIZE];
    // 等应答: 轮询非阻塞接收, 最多 200 次 × 10ms
    let mut tries = 0u32;
    let mut r = u64::MAX;
    while tries < 200u32 {
        r = ipc_recv_nb(
            tok,
            rmsg.as_mut_ptr(),
            &mut len_out as *mut u64,
            &mut cap_out as *mut u32,
        );
        if r != u64::MAX {
            break;
        }
        unsafe { asm!("int 0x80", in("rax") SYS_SLEEP, in("rsi") 10u64, lateout("rax") _) }
        tries = tries.wrapping_add(1);
    }
    if r == u64::MAX {
        return -3;
    }
    unsafe {
        core::ptr::copy_nonoverlapping(
            resp.as_mut_ptr(),
            rmsg.as_mut_ptr(),
            MSG_SIZE,
        );
    }
    unsafe { core::ptr::read(resp.as_ptr() as *const i32) }
}

fn hex4(v: u32) -> [u8; 4] {
    let mut o = [b'0'; 4];
    let mut k = 0usize;
    let mut sh = 12u32;
    while k < 4 {
        let n = ((v >> sh) & 0xFu32) as u8;
        let d = if n < 10 { b'0' + n } else { b'A' + (n - 10) };
        o[k] = d;
        sh = sh.wrapping_sub(4);
        k = k.wrapping_add(1);
    }
    o
}

fn dec(v: u32) -> [u8; 10] {
    let mut o = [b' '; 10];
    let mut i = 10usize;
    let mut x = v;
    if x == 0 {
        i = 9;
        o[9] = b'0';
    }
    while x > 0 && i > 0 {
        i = i.wrapping_sub(1);
        o[i] = b'0' + ((x % 10) as u8);
        x /= 10;
    }
    o
}

/// 快照客户端入口：依次演示 create / list / restore，结果画在屏幕行 24-26
#[no_mangle]
pub extern "C" fn snap_start() -> ! {
    let mut resp = [0u8; MSG_SIZE];
    // 入口标记: 证明客户端确实被调度到了

    // 1) create —— 建一个快照
    let st = snap_call(MFS_IPC_SNAP_CREATE, 0, &mut resp);
    let mut line = [b' '; 24];
    let tag = [b'S', b'N', b'A', b'P', b' ', b'C', b'R', b'E', b'A', b'T', b'E', b' '];
    let mut i = 0usize;
    while i < tag.len() {
        line[i] = tag[i];
        i = i.wrapping_add(1);
    }
    if st == 0 {
        let id = unsafe { core::ptr::read(resp.as_ptr().add(4) as *const u32) };
        let d = dec(id);
        let mut k = 0usize;
        while k < d.len() {
            line[12 + k] = d[k];
            k = k.wrapping_add(1);
        }
    } else {
        let h = hex4((-(st as i32)) as u32);
        let mut k = 0usize;
        while k < 4 {
            line[12 + k] = h[k];
            k = k.wrapping_add(1);
        }
    }
    draw_row(13, &line);

    // 2) list —— 列出现有快照
    let st2 = snap_call(MFS_IPC_SNAP_LIST, 0, &mut resp);
    let mut line2 = [b' '; 24];
    let tag2 = [b'S', b'N', b'A', b'P', b' ', b'L', b'I', b'S', b'T', b' '];
    let mut i = 0usize;
    while i < tag2.len() {
        line2[i] = tag2[i];
        i = i.wrapping_add(1);
    }
    if st2 == 0 {
        let id = unsafe { core::ptr::read(resp.as_ptr().add(4) as *const u32) };
        let d = dec(id);
        let mut k = 0usize;
        while k < d.len() {
            line2[10 + k] = d[k];
            k = k.wrapping_add(1);
        }
    } else {
        let h = hex4((-(st2 as i32)) as u32);
        let mut k = 0usize;
        while k < 4 {
            line2[10 + k] = h[k];
            k = k.wrapping_add(1);
        }
    }
    draw_row(14, &line2);

    // 3) restore —— 回滚到刚建的快照
    let id = unsafe { core::ptr::read(resp.as_ptr().add(4) as *const u32) };
    let st3 = snap_call(MFS_IPC_SNAP_RESTORE, id, &mut resp);
    let mut line3 = [b' '; 24];
    let tag3 = [b'S', b'N', b'A', b'P', b' ', b'R', b'E', b'S', b'T', b' ', b'O', b'R', b'E', b' '];
    let mut i = 0usize;
    while i < tag3.len() {
        line3[i] = tag3[i];
        i = i.wrapping_add(1);
    }
    if st3 == 0 {
        line3[14] = b'O';
        line3[15] = b'K';
    } else {
        let h = hex4((-(st3 as i32)) as u32);
        let mut k = 0usize;
        while k < 4 {
            line3[14 + k] = h[k];
            k = k.wrapping_add(1);
        }
    }
    draw_row(13, &line3);

    // 4) 结果汇总：三个阶段全成功才算闭环
    let mut sum = [b' '; 16];
    let ok = st == 0 && st2 == 0 && st3 == 0;
    let t = if ok {
        [b'S', b'N', b'A', b'P', b' ', b'I', b'P', b'C', b' ', b'O', b'K']
    } else {
        [b'S', b'N', b'A', b'P', b' ', b'I', b'P', b'C', b' ', b'E', b'R']
    };
    let mut i = 0usize;
    while i < t.len() {
        sum[i] = t[i];
        i = i.wrapping_add(1);
    }
    draw_row(14, &sum);

    loop {
        unsafe { asm!("int 0x80", in("rax") SYS_SLEEP, in("rsi") 100u64, lateout("rax") _) }
    }
}

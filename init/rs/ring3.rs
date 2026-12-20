// init 的 Ring3 引导程序（规范 init §4/§5，I1/I2/I5）
//
// 最小可用闭环：
//   1. 按引导表启动 svcmgr（规范 §4：v1 引导表 {fs, svcmgr}，本版先接 svcmgr）
//   2. 等 svcmgr 回送 READY（48 字节，op=1），带超时（规范 §5.3，30 秒）
//   3. 收到 READY 校验长度与 op，结果写 fd6（屏幕行 23）
//   4. init 不退出（规范 §9.1），持续保活
//
// 实现约束：
//   - 位置无关：字符串在栈上构造，不依赖 .bss，也不依赖 .rodata 字面量
//     （平坦二进制装载后 .rodata 的引用在本内核环境下不可靠）
//   - 接收缓冲用 SYS_BRK 申请（规范 §10：缓冲区来自 SYS_BRK 或 SYS_VMO_CREATE）
//   - 所有长度先校验再使用（规范 §9.5）

#![no_std]
#![no_main]

use core::arch::asm;

const SYS_WRITE: u64 = 1;
const SYS_IPC_RECV_NB: u64 = 29;
const SYS_BRK: u64 = 15;
const SYS_SLEEP: u64 = 14;
const SYS_YIELD: u64 = 12;
const SYS_CAP_GET: u64 = 27;
const SYS_TASK_TERM: u64 = 25;
const SYS_SHUTDOWN: u64 = 61;
const SYS_REBOOT: u64 = 62;
const SYS_IPC_SEND: u64 = 4;
const SYS_SPAWN: u64 = 11;

/// READY 等待超时：30 秒 / 100ms 一轮（规范 §5.3）
const READY_TIMEOUT_ROUNDS: u32 = 300;
/// BRK 缓冲：48 字节消息体 + 8 字节长度 + 4 字节能力 + 4 字节对齐
const BRK_SIZE: u64 = 64;

#[panic_handler]
fn panic(_: &core::panic::PanicInfo) -> ! {
    loop {
        unsafe { asm!("int 0x80", in("rax") SYS_YIELD, lateout("rax") _) }
    }
}

#[inline(always)]
fn cap_get(role: u64) -> u64 {
    let ret: u64;
    unsafe { asm!("int 0x80", in("rax") SYS_CAP_GET, in("rdi") role, lateout("rax") ret) }
    ret
}

#[inline(always)]
fn brk(want: u64) -> u64 {
    let ret: u64;
    unsafe { asm!("int 0x80", in("rax") SYS_BRK, in("rsi") want, lateout("rax") ret) }
    ret
}

#[inline(always)]
fn spawn(tok: u64, name: *const u8, arg: *const u8, arglen: u64) -> u64 {
    let ret: u64;
    unsafe {
        asm!(
            "int 0x80",
            in("rax") SYS_SPAWN, in("rdi") tok, in("rsi") name,
            in("rdx") arg, in("r8") arglen, lateout("rax") ret,
        );
    }
    ret
}

/// 非阻塞接收：通道空立即返回 u64::MAX（规范 init §5.3 的超时轮询用）
#[inline(always)]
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

#[inline(always)]
fn sleep(ticks: u64) {
    unsafe { asm!("int 0x80", in("rax") SYS_SLEEP, in("rsi") ticks, lateout("rax") _) }
}

#[inline(always)]
fn sys_shutdown() {
    unsafe { asm!("int 0x80", in("rax") SYS_SHUTDOWN, lateout("rax") _) }
}

#[inline(always)]
fn sys_reboot() {
    unsafe { asm!("int 0x80", in("rax") SYS_REBOOT, lateout("rax") _) }
}

#[inline(always)]
fn sys_task_term(cap: u64, slot: u64) -> u64 {
    let ret: u64;
    unsafe {
        asm!(
            "int 0x80",
            in("rax") SYS_TASK_TERM, in("rdi") cap, in("rsi") slot,
            lateout("rax") ret,
        );
    }
    ret
}

#[inline(always)]
fn ipc_send(tok: u64, buf: *const u8, len: u64) -> u64 {
    let ret: u64;
    unsafe {
        asm!(
            "int 0x80",
            in("rax") SYS_IPC_SEND, in("rdi") tok,
            in("rsi") buf, in("rdx") len,
            lateout("rax") ret,
        );
    }
    ret
}

/// 写一串字节到屏幕某行（fd 映射见 rust_kernel.rs 的 SYS_WRITE 分支）
#[inline(always)]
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

/// 栈上构造字符串：只用立即数逐字节写，不引用任何 .rodata 字面量
/// （平坦二进制装载后 .rodata 的内容在本内核环境下不可靠）。
fn stack_bytes<const N: usize>(src: &[u8]) -> [u8; N] {
    let mut out = [0u8; N];
    unsafe {
        let dst = out.as_mut_ptr();
        let sp = src.as_ptr();
        let n = if src.len() < N { src.len() } else { N };
        let mut i = 0usize;
        while i < n {
            core::ptr::write(dst.add(i), core::ptr::read(sp.add(i)));
            i = i.wrapping_add(1);
        }
    }
    out
}

#[no_mangle]
pub extern "C" fn _start() -> ! {
    // 规范 §4：引导表第 2 项 svcmgr。名字在栈上构造。
    let name: [u8; 7] = [b's', b'v', b'c', b'm', b'g', b'r', 0u8];
    let empty: [u8; 1] = [0u8];
    let tok_spawn = cap_get(3); // SPAWN 能力
    let tok_fs_ready = cap_get(10); // fs READY 端点 (引导表第 1 项)
    let tok_ready = cap_get(4); // svcmgr READY 端点 (引导表第 2 项)

    // 接收缓冲（规范 §10：来自 SYS_BRK）
    let region = brk(BRK_SIZE);
    if region == 0 || region == u64::MAX {
        let msg: [u8; 6] = [b'N', b'O', b' ', b'B', b'R', b'K'];
        write_out(6, &msg);
        loop {
            sleep(100);
        }
    }
    let buf = region as *mut u8;
    let len_ptr = region.wrapping_add(48) as *mut u64;
    let cap_ptr = region.wrapping_add(56) as *mut u32;

    // ---- 引导表第 1 项: fs ----
    // 规范 §4: fs 必须排在 svcmgr 之前。mfs.bin 由内核直接 spawn,
    // 内核就绪后向 init 的 fs 端点发 READY, init 据此判定 fs 已就绪。
    let mut fs_ready = false;
    let mut fr = 0u32;
    while fr < READY_TIMEOUT_ROUNDS {
        unsafe {
            core::ptr::write(len_ptr, 0u64);
            core::ptr::write(cap_ptr, 0u32);
        }
        if ipc_recv_nb(tok_fs_ready, buf, len_ptr, cap_ptr) == 0 {
            fs_ready = true;
            break;
        }
        sleep(10);
        fr = fr.wrapping_add(1);
    }
    let fs_len = unsafe { core::ptr::read(len_ptr) };
    let fs_op = unsafe { core::ptr::read(buf) };
    let fs_ok = fs_ready && fs_len >= 4 && fs_op == 1;
    let fs_msg: [u8; 6] = if fs_ok {
        [b'F', b'S', b' ', b'O', b'K', b' ']
    } else {
        [b'F', b'S', b' ', b'E', b'R', b' ']
    };
    write_out(7, &fs_msg);

    // fs 未就绪: 不启动 svcmgr (规范 §4 硬顺序), 报错误后保活
    if !fs_ok {
        let msg: [u8; 6] = [b'I', b'N', b'I', b'T', b' ', b'E'];
        write_out(6, &msg);
        loop {
            sleep(100);
        }
    }

    // ---- 引导表第 2 项: svcmgr ----
    let rsp0: u64;
    unsafe { asm!("mov {}, rsp", out(reg) rsp0) };
    let slot = spawn(tok_spawn, name.as_ptr(), empty.as_ptr(), 0);
    let rsp1: u64;
    unsafe { asm!("mov {}, rsp", out(reg) rsp1) };
    {
        // 显示 rsp0/rsp1 的差 (十六进制 4 位)
        let dg = [b'0', b'1', b'2', b'3', b'4', b'5', b'6', b'7', b'8', b'9', b'A', b'B', b'C', b'D', b'E', b'F'];
        let gp = dg.as_ptr();
        let d = rsp0.wrapping_sub(rsp1);
        let mut o = [b'?'; 4];
        let op2 = o.as_mut_ptr();
        unsafe {
            core::ptr::write(op2, b'D');
            core::ptr::write(op2.add(1), core::ptr::read(gp.add(((d >> 12) & 0xF) as usize)));
            core::ptr::write(op2.add(2), core::ptr::read(gp.add(((d >> 8) & 0xF) as usize)));
            core::ptr::write(op2.add(3), core::ptr::read(gp.add(((d >> 4) & 0xF) as usize)));
            asm!("int 0x80", in("rax") SYS_WRITE, in("rdi") 8u64,
                 in("rsi") op2, in("rdx") 4u64, lateout("rax") _);
        }
    }

    // 等 svcmgr READY（规范 §5.3：带超时）
    let mut got = false;
    let mut rounds = 0u32;
    while rounds < READY_TIMEOUT_ROUNDS {
        unsafe {
            core::ptr::write(len_ptr, 0u64);
            core::ptr::write(cap_ptr, 0u32);
        }
        if ipc_recv_nb(tok_ready, buf, len_ptr, cap_ptr) == 0 {
            got = true;
            break;
        }
        sleep(10); // 100ms
        rounds = rounds.wrapping_add(1);
    }

    // 长度先校验再使用（规范 §9.5）；op=1 为 READY
    let len = unsafe { core::ptr::read(len_ptr) };
    let op = unsafe { core::ptr::read(buf) };
    let ok = got && slot != u64::MAX && len >= 4 && op == 1;
    let msg: [u8; 6] = if ok {
        [b'S', b'V', b'C', b' ', b'O', b'K']
    } else {
        [b'S', b'V', b'C', b' ', b'E', b'R']
    };
    write_out(6, &msg);

    // ---- 服务管理请求循环（规范 §6）----
    // init 不退出（规范 §9.1）：持续保活，处理 svcmgr 的 SPAWN/TERMINATE 请求。
    let tok_req = cap_get(8);   // init 请求端点 (svcmgr→init)
    let tok_task = cap_get(9);  // TASK 能力 (SYS_TASK_TERM 需要)

    loop {
        // 非阻塞接收请求（规范 §6.6：同一时刻只处理一个请求）
        unsafe {
            core::ptr::write(len_ptr, 0u64);
            core::ptr::write(cap_ptr, 0u32);
        }
        let r = ipc_recv_nb(tok_req, buf, len_ptr, cap_ptr);
        if r != 0 {
            // 无请求: 休眠后重试
            sleep(10);
            continue;
        }

        // 解析请求（规范 §6.2）：op@0, tag@4, arg0@8
        let req_len = unsafe { core::ptr::read(len_ptr) };
        let op = unsafe { core::ptr::read(buf as *const u32) };
        let tag = unsafe { core::ptr::read(buf.add(4) as *const u32) };
        let arg0 = unsafe { core::ptr::read(buf.add(8) as *const u32) };

        // 构造应答（规范 §6.2）：op@0, status@4, tag@8, value@12
        let mut resp = [0u8; 48];
        let rp = resp.as_mut_ptr();
        unsafe {
            core::ptr::write(rp as *mut u32, op);
            core::ptr::write(rp.add(8) as *mut u32, tag);
        }

        let status: i32;
        let value: u32;
        match op {
            // SPAWN (规范 §6.3): arg0 = 请求区总长, 请求区内含 path
            1 => {
                // 请求区从消息偏移 12 开始 (op+tag+arg0 之后)
                // 最小实现: 路径直接内联在消息里, arg0 为路径长度
                let path_len = if arg0 > 36 { 36 } else { arg0 } as usize;
                let path_ptr = unsafe { buf.add(12) };
                // 路径必须是 NUL 结尾 (规范 §9.5)
                let mut ok = path_len > 0 && path_len <= 36;
                if ok {
                    // 检查 NUL 结尾
                    let mut i = 0;
                    while i < path_len {
                        if unsafe { *path_ptr.add(i) } == 0 {
                            ok = false;
                            break;
                        }
                        i += 1;
                    }
                }
                if !ok {
                    status = -22; // EINVAL
                    value = 0;
                } else {
                    let tid = spawn(tok_spawn, path_ptr, empty.as_ptr(), 0);
                    if tid == u64::MAX || tid == 0 {
                        status = -12; // ENOMEM
                        value = 0;
                    } else {
                        status = 0;
                        value = tid as u32;
                    }
                }
            }
            // TERMINATE (规范 §6.4): arg0 = 任务槽号
            2 => {
                let r = sys_task_term(tok_task, arg0 as u64);
                if r == 0 {
                    status = 0;
                    value = 0;
                } else {
                    status = -9; // EBADF
                    value = 0;
                }
            }
            // SHUTDOWN (规范 §7.1)
            3 => {
                sys_shutdown();
                status = 0;
                value = 0;
            }
            // REBOOT (规范 §7.2)
            4 => {
                sys_reboot();
                status = 0;
                value = 0;
            }
            _ => {
                status = -22; // EINVAL
                value = 0;
            }
        }
        unsafe {
            core::ptr::write(rp.add(4) as *mut i32, status);
            core::ptr::write(rp.add(12) as *mut u32, value);
        }
        // 回发应答（规范 §6.2）
        ipc_send(tok_req, resp.as_ptr(), 48);
    }
}

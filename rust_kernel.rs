// ============================================================
// MimicryOS test 分支 · Rust 内核侧编译单元
// 维护：homo-ai (Hugo_YuGuo)
//
// 模块装配：
//   frame      物理帧位图分配器（含 FrameSource 供给接口）
//   kmem       帧供给的内核小对象池（VMA 节点等自用）
//   vma        虚拟内存区域簿记（有序链表，演进目标 BTree）
//   pagetable  x86_64 四级页表 map/unmap/translate
//
// C 侧可直接调用的接口（声明见 TEST-BRANCH.md）：
//   rust_mem_init() / rust_frame_alloc() / rust_frame_free()
//   rust_mem_report() / rust_kmem_init(frames)
//   rust_map_page() / rust_unmap_page()
//   rust_vma_init() / rust_vma_mmap() / rust_vma_munmap()
//
// 本文件不接管入口、不改动任何既有 C 代码；
// 上述函数何时接线调用，等 main 作者点头（见 TEST-BRANCH.md）。
//
// 编译：rustc --target x86_64-unknown-none --emit=obj（见 Makefile）
// ============================================================

#![no_std]

#[path = "frame.rs"]
mod frame;
#[path = "kmem.rs"]
mod kmem;
#[path = "pagetable.rs"]
mod pagetable;
#[path = "vma.rs"]
mod vma;
#[path = "vmboot.rs"]
mod vmboot;
#[path = "aspace.rs"]
mod aspace;
#[path = "capability.rs"]
mod capability;
#[path = "ipc.rs"]
mod ipc;
#[path = "task.rs"]
mod task;
#[path = "syscall.rs"]
mod syscall;
#[path = "userland.rs"]
mod userland;
#[path = "userland2.rs"]
mod userland2;
mod userland6;
#[path = "userland3.rs"]
mod userland3;
#[path = "userland4.rs"]
mod userland4;
#[path = "userland5.rs"]
mod userland5;
#[path = "tmpfs.rs"]
mod tmpfs;
#[path = "elf.rs"]
mod elf;
#[path = "translator.rs"]
mod translator;
#[path = "elfprog.rs"]
mod elfprog;
#[path = "fat12.rs"]
mod fat12;
#[path = "ioport.rs"]
mod ioport;

use core::panic::PanicInfo;

#[panic_handler]
fn panic(_info: &PanicInfo) -> ! {
    loop {}
}

// 裸机直链没人给 memmove（他的 C 侧只有 memset/memcpy），自己补
#[no_mangle]
pub unsafe extern "C" fn memmove(
    dst: *mut core::ffi::c_void,
    src: *const core::ffi::c_void,
    n: usize,
) -> *mut core::ffi::c_void {
    let d = dst as *mut u8;
    let s = src as *const u8;
    if (d as usize) < (s as usize) {
        let mut i = 0;
        while i < n {
            *d.add(i) = *s.add(i);
            i += 1;
        }
    } else {
        let mut i = n;
        while i > 0 {
            i -= 1;
            *d.add(i) = *s.add(i);
        }
    }
    dst
}

/* ---- main 分支既有 C 接口（kernel.c）---- */
extern "C" {
    fn fb_print(str: *const u8);
}

/* ---- cpu.asm 提供的汇编原语 ---- */
extern "C" {
    fn asm_read_cr0() -> u64;
    fn asm_read_cr3() -> u64;
    fn asm_write_cr3(val: u64);
    fn asm_cpuid(leaf: u32, subleaf: u32, out: *mut u32);
    fn asm_invlpg(addr: u64);
}

/* ---- ioport.S 提供的端口原语（网络规范 N2）---- */
extern "C" {
    fn port_inl(port: u16) -> u32;
    fn port_outl(port: u16, val: u32);
}

// [fix netdrv] 内联 8/16 位端口 I/O: ChipCmd(0x37) 是字节寄存器,
// 用 inl/outl 访问会被 QEMU 拒绝 (Invalid ... size 4)。不依赖 ioport.S,
// 避免其交叉 gcc -m64 重编问题。
#[inline(always)]
unsafe fn io_inb(port: u16) -> u32 {
    let v: u8;
    core::arch::asm!("in al, dx", out("al") v, in("dx") port, options(nostack));
    v as u32
}
#[inline(always)]
unsafe fn io_inw(port: u16) -> u32 {
    let v: u16;
    core::arch::asm!("in ax, dx", out("ax") v, in("dx") port, options(nostack));
    v as u32
}
#[inline(always)]
unsafe fn io_outb(port: u16, val: u32) {
    core::arch::asm!("out dx, al", in("al") (val as u8), in("dx") port, options(nostack));
}
#[inline(always)]
unsafe fn io_outw(port: u16, val: u32) {
    core::arch::asm!("out dx, ax", in("ax") (val as u16), in("dx") port, options(nostack));
}


// ============================================================
// CPU 互操作桥（验证三方混合链接）
// ============================================================

#[no_mangle]
pub extern "C" fn rust_cpu_report() -> u64 {
    let cr0 = unsafe { asm_read_cr0() };
    let cr3 = unsafe { asm_read_cr3() };

    let mut cpu: [u32; 4] = [0; 4];
    unsafe { asm_cpuid(0, 0, cpu.as_mut_ptr()) };

    // CPUID(0) 厂商串：EBX/EDX/ECX → cpu[1]/cpu[3]/cpu[2]
    let mut vendor = [0u8; 13];
    vendor[0..4].copy_from_slice(&cpu[1].to_le_bytes());
    vendor[4..8].copy_from_slice(&cpu[3].to_le_bytes());
    vendor[8..12].copy_from_slice(&cpu[2].to_le_bytes());
    vendor[12] = b'\0';

    unsafe {
        fb_print(b"[rust] cpu bridge ok, vendor=\0".as_ptr());
        fb_print(vendor.as_ptr());
        fb_print(b"\n\0".as_ptr());
    }

    let _ = cr3;
    cr0
}

// ============================================================
// 物理帧管理（02-memory.md）
// ============================================================

const BOOTBOOT_INFO_ADDR: usize = 0xffff_ffff_ffe0_0000;

#[repr(C, packed)]
struct MMapEnt {
    ptr: u64,
    size: u64, // 低 4 位是类型，其余为字节数
}

#[repr(C, packed)]
struct Bootboot {
    magic: [u8; 4],
    size: u32,
    protocol: u8,
    fb_type: u8,
    numcores: u16,
    bspid: u16,
    timezone: i16,
    datetime: [u8; 8],
    initrd_ptr: u64,
    initrd_size: u64,
    fb_ptr: u64,
    fb_size: u32,
    fb_width: u32,
    fb_height: u32,
    fb_scanline: u32,
    _arch: [u8; 64],
    mmap: [MMapEnt; 1],
}

const MMAP_FREE: u64 = 1;

// 1<<19 = 524288 帧 = 2GB，QEMU -m 1024M 只需 ~262144 帧；原 1<<20 的 128KB 位图是 .bss 里最大的一块
const MAX_FRAMES: usize = 1 << 18; // 256K 帧 = 1GB, QEMU -m 1024M 内
const BM_WORDS: usize = MAX_FRAMES / frame::WORD_BITS;

static mut FRAME_BITMAP: [u64; BM_WORDS] = [0; BM_WORDS];
static mut FRAME_ALLOC: Option<frame::FrameAllocator> = None;

/// 懒初始化: C 侧从不调 rust_mem_init, 第一次要帧时自己拉起分配器
unsafe fn ensure_frame_alloc() {
    let p: *mut Option<frame::FrameAllocator> = core::ptr::addr_of_mut!(FRAME_ALLOC);
    if (*p).is_none() {
        rust_mem_init();
    }
}

unsafe fn fa_opt() -> Option<&'static mut frame::FrameAllocator> {
    ensure_frame_alloc();
    let p: *mut Option<frame::FrameAllocator> = core::ptr::addr_of_mut!(FRAME_ALLOC);
    (*p).as_mut()
}

/// 解析 BOOTBOOT 内存图并初始化物理帧分配器。
/// 返回空闲帧总数；magic 校验失败返回 usize::MAX。
#[no_mangle]
pub extern "C" fn rust_mem_init() -> usize {
    unsafe {
        let bb = &*(BOOTBOOT_INFO_ADDR as *const Bootboot);
        let magic = bb.magic;
        if magic != *b"BOOT" {
            return usize::MAX;
        }

        let mut fa = frame::FrameAllocator::from_raw(
            core::ptr::addr_of_mut!(FRAME_BITMAP) as *mut u64,
            BM_WORDS,
            MAX_FRAMES,
        );
        fa.init_all_used();

        let hdr = 128usize;
        let ent = core::mem::size_of::<MMapEnt>();
        let nents = ((bb.size as usize).saturating_sub(hdr)) / ent;
        let first: *const MMapEnt = core::ptr::addr_of!(bb.mmap) as *const MMapEnt;

        for i in 0..nents {
            let e: MMapEnt = core::ptr::read(first.add(i));
            let typ = e.size & 0xF;
            let bytes = e.size & !0xFu64;
            if typ != MMAP_FREE || bytes == 0 {
                continue;
            }
            let start = e.ptr;
            let end = e.ptr.saturating_add(bytes);
            let f0 = ((start + frame::FRAME_SIZE - 1) / frame::FRAME_SIZE) as usize;
            let f1 = ((end + frame::FRAME_SIZE - 1) / frame::FRAME_SIZE) as usize;
            // 6MB 以下: 恒等映射盲区 + 内核页表 + 直映射表帧 + SPAWN/BRK
            // 恒等窗口的专属地盘, 分配器从 40MB 起发帧, 井水不犯河水
            let f0 = f0.max(10240);
            if f1 > f0 {
                fa.mark_free_range(f0, f1 - f0);
            }
        }

        let free = fa.free_count();
        let p: *mut Option<frame::FrameAllocator> = core::ptr::addr_of_mut!(FRAME_ALLOC);
        *p = Some(fa);
        free
    }
}

#[no_mangle]
pub extern "C" fn rust_frame_alloc() -> u64 {
    match unsafe { fa_opt() } {
        Some(fa) => match unsafe { fa.alloc() } {
            Some(idx) => idx as u64,
            None => u64::MAX,
        },
        None => u64::MAX,
    }
}

#[no_mangle]
pub extern "C" fn rust_frame_free(frame_no: u64) -> i32 {
    match unsafe { fa_opt() } {
        Some(fa) => {
            if unsafe { fa.free(frame_no as usize) } {
                0
            } else {
                -1
            }
        }
        None => -1,
    }
}

// ============================================================
// 内核小对象池 + VMA 簿记
// ============================================================

static mut KMEM: kmem::Kmem = kmem::Kmem::new();

/// 内核 VMA 竞技场：0xFFFF_8800_0000_0000 起 8TiB，
/// 避开 BOOTBOOT 保留区（fb / mmio / bootboot 结构 / 内核本体）。
const KERN_VMA_START: u64 = 0xFFFF_8800_0000_0000;
const KERN_VMA_END: u64 = 0xFFFF_9000_0000_0000;

static mut VMA_NODES: [vma::VmaNode; 256] = [vma::VmaNode::EMPTY; 256];
static mut VMA: Option<vma::VmaManager> = None;

unsafe fn vma_opt() -> Option<&'static mut vma::VmaManager> {
    let p: *mut Option<vma::VmaManager> = core::ptr::addr_of_mut!(VMA);
    (*p).as_mut()
}

/// 从物理帧分配器取 n 帧供给小对象池，返回新增字节数。
#[no_mangle]
pub extern "C" fn rust_kmem_init(frames: u64) -> usize {
    unsafe {
        let k: *mut kmem::Kmem = core::ptr::addr_of_mut!(KMEM);
        match fa_opt() {
            Some(fa) => (*k).add_frames(fa, frames as usize),
            None => 0,
        }
    }
}

/// 初始化内核 VMA 管理器（节点池 256 个，.bss 静态供给）。
#[no_mangle]
pub extern "C" fn rust_vma_init() -> i32 {
    unsafe {
        let pool = core::ptr::addr_of_mut!(VMA_NODES) as *mut vma::VmaNode;
        let p: *mut Option<vma::VmaManager> = core::ptr::addr_of_mut!(VMA);
        *p = Some(vma::VmaManager::new(pool, 256, KERN_VMA_START, KERN_VMA_END));
        0
    }
}

/// 在内核 VMA 竞技场切一块（len 字节，页对齐化），返回起始虚拟地址。
#[no_mangle]
pub extern "C" fn rust_vma_mmap(len: u64, flags: u64) -> u64 {
    match unsafe { vma_opt() } {
        Some(m) => m.mmap(len, flags).unwrap_or(u64::MAX),
        None => u64::MAX,
    }
}

/// 取消一块 VMA 簿记；返回 0=有变化，-1=无变化/未初始化。
#[no_mangle]
pub extern "C" fn rust_vma_munmap(start: u64, len: u64) -> i32 {
    match unsafe { vma_opt() } {
        Some(m) => {
            if m.munmap(start, len) {
                0
            } else {
                -1
            }
        }
        None => -1,
    }
}

// ============================================================
// 页表操作（作用于当前 CR3 指向的地址空间）
// ============================================================

/// flags 位定义见 pagetable.rs（PTE_WRITABLE=1<<1, PTE_USER=1<<2,
/// PTE_NO_EXEC=1<<63），C 侧传原始位组合即可。
#[no_mangle]
pub extern "C" fn rust_map_page(vaddr: u64, paddr: u64, flags: u64) -> i32 {
    unsafe {
        let pml4 = asm_read_cr3() & pagetable::PHYS_MASK;
        let fa = match fa_opt() {
            Some(f) => f,
            None => return -1,
        };
        match pagetable::map_page(fa, pml4, vaddr, paddr, flags) {
            Ok(()) => {
                asm_invlpg(vaddr);
                0
            }
            Err(_) => -1,
        }
    }
}

#[no_mangle]
pub extern "C" fn rust_unmap_page(vaddr: u64) -> i32 {
    unsafe {
        let pml4 = asm_read_cr3() & pagetable::PHYS_MASK;
        let fa = match fa_opt() {
            Some(f) => f,
            None => return -1,
        };
        match pagetable::unmap_page(fa, pml4, vaddr) {
            Ok(()) => {
                asm_invlpg(vaddr);
                0
            }
            Err(_) => -1,
        }
    }
}

// ============================================================
// 能力 + IPC
// ============================================================

const NCAPS: usize = 256;
const NCHMSG: usize = 32;
// 规范 N5/N6：动态 IPC 端点与 VMO 扩容。
// 通道 0/1/2 为既有固定通道 (ipc服务/VFS请求/VFS应答), 3..NCHAN-1 由
// SYS_EP_CREATE 按需创建 (规范 N5: 按需创建端点和通道, 替代固定通道)。
const NCHAN: usize = 32;
const NVMO: usize = 24;

static mut IOPORT_RANGES: ioport::RangeTable = ioport::RangeTable::new();

// 硬件能力句柄表: 句柄 → 端口范围组下标。
// 网络规范 N2: 按端口范围授予用户态驱动服务。能力槽表 (CSpace) 在本内核
// 里只用于端点/VMO/任务, 硬件能力另走这张小表, 避免与通用能力系统耦合。
const NHWCAP: usize = 8;
const HW_RANGE_GROUP: u32 = 3;   /* 网卡驱动服务的端口范围组 (0x0CF8/0x0CFC/0xC000-0xC0FF) */
const HW_CAP_SLOT_BASE: u32 = 200; /* 硬件能力在能力账本里的槽段起点 */
static mut HW_CAP_RANGE: [u32; NHWCAP] = [0; NHWCAP];
static mut HW_CAP_USED: [bool; NHWCAP] = [false; NHWCAP];
static mut PAYLOAD_NETDRV_IO: u32 = 1; // 网卡驱动服务的硬件能力句柄
static mut PAYLOAD_NETDRV_EP: u32 = 1; // 网卡驱动服务的帧通道端点

static mut CAP_NODES: [capability::CapNode; NCAPS] =
    [capability::CapNode { obj_type: 0, obj_id: 0, parent: 0, first_child: capability::NO_SLOT, next_sibling: capability::NO_SLOT }; NCAPS];
static mut CAP_USED: [bool; NCAPS] = [false; NCAPS];
static mut CAP_FREE: [u32; NCAPS] = [0; NCAPS];
static mut CAPS: Option<capability::CSpace> = None;

static mut CH_STORAGE: [[ipc::Message; NCHMSG]; NCHAN] =
    [[ipc::Message { cap: 0, len: 0, data: [0; ipc::MSG_PAYLOAD] }; NCHMSG]; NCHAN];
static mut CHAN: [Option<ipc::Channel>; NCHAN] = [const { None }; NCHAN];

static mut VMO_TABLE: [ipc::Vmo; NVMO] =
    [ipc::Vmo { frames: [0; ipc::VMO_MAX_PAGES], npages: 0, refs: 0 }; NVMO];

unsafe fn caps_opt() -> Option<&'static mut capability::CSpace> {
    let p: *mut Option<capability::CSpace> = core::ptr::addr_of_mut!(CAPS);
    (*p).as_mut()
}

#[no_mangle]
pub extern "C" fn rust_cap_init() -> i32 {
    unsafe {
        // 槽 0 保留作 NULL, 实际可用 1..NCAPS-1
        let used = core::ptr::addr_of_mut!(CAP_USED) as *mut bool;
        let nodes = core::ptr::addr_of_mut!(CAP_NODES) as *mut capability::CapNode;
        let mut i = 0usize;
        while i < NCAPS {
            *used.add(i) = false;
            *nodes.add(i) = capability::CapNode {
                obj_type: 0,
                obj_id: 0,
                parent: capability::NO_SLOT,
                first_child: capability::NO_SLOT,
                next_sibling: capability::NO_SLOT,
            };
            i += 1;
        }
        let p: *mut Option<capability::CSpace> = core::ptr::addr_of_mut!(CAPS);
        *p = Some(capability::CSpace::new(nodes, used, NCAPS));
    }
    0
}

#[no_mangle]
pub extern "C" fn rust_cap_grant(obj_type: u32, obj_id: u32) -> u32 {
    match unsafe { caps_opt() } {
        Some(c) => c.grant(obj_type, obj_id, capability::NO_SLOT),
        None => capability::NO_SLOT,
    }
}

#[no_mangle]
pub extern "C" fn rust_cap_derive(parent: u32) -> u32 {
    match unsafe { caps_opt() } {
        Some(c) => c.derive(parent),
        None => capability::NO_SLOT,
    }
}

#[no_mangle]
pub extern "C" fn rust_cap_revoke(slot: u32) -> usize {
    // [debug] 能力回收轨迹 → 0x2102b00 (槽号 2 字节组)
    unsafe {
        static mut RN: u32 = 1;
        let base = 0x2102b00usize as *mut u8;
        let n = RN;
        core::ptr::write_volatile(base.add((n & 0x3F) as usize), (slot & 0xFF) as u8);
        core::ptr::write_volatile(base.add(((n + 1) & 0x3F) as usize), (slot >> 8) as u8);
        RN = n + 2;
    }
    match unsafe { caps_opt() } {
        Some(c) => c.revoke(slot),
        None => 0,
    }
}

#[no_mangle]
pub extern "C" fn rust_cap_lookup(slot: u32, out_type: *mut u32, out_id: *mut u32) -> i32 {
    match unsafe { caps_opt() } {
        Some(c) => match c.lookup(slot) {
            Some((t, id)) => {
                unsafe {
                    *out_type = t;
                    *out_id = id;
                }
                0
            }
            None => -1,
        },
        None => -2,
    }
}

#[no_mangle]
pub extern "C" fn rust_ipc_channel_init() -> i32 {
    unsafe {
        // 规范 N5: 动态端点位图随通道一起清零, 重入也安全
        let used = core::ptr::addr_of_mut!(EP_CH_USED) as *mut bool;
        let mut i = 0usize;
        while i < NCHAN {
            *used.add(i) = false;
            i += 1;
        }
        let base = core::ptr::addr_of_mut!(CHAN) as *mut Option<ipc::Channel>;
        let stor = core::ptr::addr_of_mut!(CH_STORAGE) as *mut ipc::Message;
        let mut i = 0usize;
        while i < NCHAN {
            *(base.add(i)) = Some(ipc::Channel::new(stor.add(i * NCHMSG), NCHMSG));
            i += 1;
        }
    }
    0
}

/// 规范 N5: 按需创建端点与通道。从空闲通道里分配一条, mint 一根
/// ENDPOINT 能力归调用方所有。返回令牌, 失败返回 0。
#[no_mangle]
pub extern "C" fn rust_ep_create(usage: u32) -> u32 {
    unsafe {
        let used = core::ptr::addr_of_mut!(EP_CH_USED) as *mut bool;
        let mut cid = NCHAN;
        let mut i = 0usize;
        while i < NCHAN {
            if !*used.add(i) {
                cid = i;
                break;
            }
            i += 1;
        }
        if cid == NCHAN {
            return 0; // 通道耗尽
        }
        let c = match caps_opt() {
            Some(c) => c,
            None => return 0,
        };
        let tok = (*c).grant(capability::CAP_ENDPOINT, cid as u32, capability::NO_SLOT);
        if tok == capability::NO_SLOT {
            return 0;
        }
        let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
        capacct_note(tok, (*s).cur_index() as u8);
        *used.add(cid) = true;
        let _ = usage;
        tok
    }
}

/// 端点令牌 → (通道号, 通道). 令牌必须是 CAP_ENDPOINT 且 id 落在通道表内
unsafe fn ep_channel(token: u32) -> Option<(usize, *mut ipc::Channel)> {
    let c = caps_opt()?;
    match (*c).lookup(token) {
        Some((t, id)) if t == capability::CAP_ENDPOINT && (id as usize) < NCHAN => {
            let base = core::ptr::addr_of_mut!(CHAN) as *mut Option<ipc::Channel>;
            match (*base.add(id as usize)).as_mut() {
                Some(ch) => Some((id as usize, ch as *mut ipc::Channel)),
                None => None,
            }
        }
        _ => None,
    }
}

/// 通道 c 上有新消息就把登记的等待者叫醒 (发送侧统一负责)
/// 同时按规范 N10 唤醒因队列满而阻塞的发送者: 接收方消费一条消息
/// 就腾出一个槽位, 发送者重试即可成功。
unsafe fn chan_wake(c: usize) {
    let w = core::ptr::addr_of_mut!(CHAN_WAITER) as *mut usize;
    let idx = *w.add(c);
    if idx != usize::MAX {
        let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
        (*s).wake(idx);
        *w.add(c) = usize::MAX;
    }
    let sw = core::ptr::addr_of_mut!(CHAN_SEND_WAITER) as *mut usize;
    let sidx = *sw.add(c);
    if sidx != usize::MAX {
        let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
        (*s).wake(sidx);
        *sw.add(c) = usize::MAX;
    }
}

/// 规范 N6: 能力随 IPC 传递。send_cap != 0 时, 校验调用方名下确有该槽,
/// 再 mint 一根指向同一对象的独立能力放进消息。
/// 拷贝语义: 新槽 parent=NO_SLOT, 不进原槽的派生树 —— 收方撤销不会级联回送方,
/// 送方也不因交出而失去能力。
unsafe fn mint_passable(send_cap: u32, me: u8) -> u32 {
    if send_cap == 0 {
        return 0;
    }
    let c = match caps_opt() {
        Some(c) => c,
        None => return 0,
    };
    let (t, id) = match (*c).lookup(send_cap) {
        Some(x) => x,
        None => return 0,
    };
    // 规范 §7.8 最小权限: 只允许端点与 VMO 随 IPC 传递
    if t != capability::CAP_ENDPOINT && t != capability::CAP_VMO {
        return 0;
    }
    // 规范 §7: 不得交出自己没有的能力
    if capacct_holds(me, send_cap) == 0 {
        return 0;
    }
    (*c).grant(t, id, capability::NO_SLOT)
}

#[no_mangle]
pub extern "C" fn rust_ipc_send(cap: u32, buf: *const u8, len: u64, send_cap: u32) -> i32 {
    let len = len as usize;
    if len > ipc::MSG_PAYLOAD {
        return -2;
    }
    let (cid0, _) = match unsafe { ep_channel(cap) } {
        Some(x) => x,
        None => return -3,
    };
    let me = unsafe {
        let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
        (*s).cur_index() as u8
    };
    // ---- MFS 请求/应答分离路由 (内核网关) ----
    // mfs.bin 是预编译产物 (MSVC, 无法本地重建)。它的服务端与客户端原本共用
    // 一条通道, 于是请求和应答挤在同一个 FIFO 里: 客户端会吃掉自己的请求回显,
    // 服务端也会收到自己刚发出的应答 (op 无效 → EINVAL, 即 -22)。
    // 内核在这里做网关, 把两侧拆开:
    //   客户端通道 --请求--> 服务端通道 S
    //   服务端通道 S --应答--> 当前在途请求的客户端通道
    // 同一时刻只放一条在途请求 (MFS_INFLIGHT), 第二个客户端发送返回 -1 让
    // 调用方重试, 保证应答一定投回发起人。
    let mut cid = cid0;
    unsafe {
        // [fix] MFS 通道号改读 C 侧静态 (Rust static mut 跨函数读写
        // 在本内核链接布局下不可靠, 网关曾读到陈旧 MAX 导致网关整块
        // 被跳过, 包管理器请求被无关服务误读)。
        let mfs_srv = unsafe { mfs_srv_cid() } as usize;
        let mfs_cli = unsafe { mfs_cli_cid() } as usize;
        let mfs_u6 = unsafe { mfs_u6_cid() } as usize;
        let mfs_pkg = unsafe { mfs_pkg_cid() } as usize;
        if mfs_srv != usize::MAX {
            if cid0 == mfs_cli || cid0 == mfs_u6 || cid0 == mfs_pkg {
                if MFS_INFLIGHT != usize::MAX {
                    // [fix] 返回 -4 (非 -1): -1 会被 syscall 层当作"队列满"
                    // 登记发送等待者 (只在通道被消费时唤醒) → 调用方永久
                    // 卡死。-4 走"立即失败"路径, 由调用方 (snap_call /
                    // 包管理器 mfs_call) 主动重试。
                    return -4; // 已有在途请求, 调用方稍后重试
                }
                MFS_INFLIGHT = cid0;
                cid = mfs_srv;
                // [debug] 仅捕获 CLOSE(0x05) 请求: 完整 48B 转存 0x2102c00
                unsafe {
                    if *buf.add(0) == 0x05 {
                        let dmp = 0x2102c00usize as *mut u8;
                        let mut i = 0usize;
                        while i < 48 {
                            core::ptr::write_volatile(dmp.add(i), *buf.add(i));
                            i += 1;
                        }
                        core::ptr::write_volatile(0x2102c40usize as *mut u32, 0x4D465321u32); // '!SFM'
                    }
                }
            } else if cid0 == mfs_srv {
                // 通道 S 的令牌只写进了 mfs.bin 的令牌页 (0x3FF008), 客户端
                // 拿不到它 —— 所以凡是从 S 发出的消息必然是服务端应答,
                // 无需再靠任务号判定 (任务号一旦对不上, 应答会被当成请求
                // 投回 S, 服务端收到自己发的应答又回 EINVAL, 无限 -22)。
                let dst = MFS_INFLIGHT;
                if dst == usize::MAX {
                    return 0; // 没有在途请求: 无主应答, 丢弃
                }
                MFS_INFLIGHT = usize::MAX;
                cid = dst;
            }
        }
        // netstack socket 主端点网关 (同 MFS 模式): dl_main 从客户端通道发
        // 请求 → 路由到服务端通道; netstack 从服务端通道发应答 → 路由回
        // 在途请求的客户端通道。避免 dl_main 发完立即收时读到自己的回显。
        if NS_SRV_CID != usize::MAX {
            if cid0 == NS_CLI_CID {
                if NS_INFLIGHT != usize::MAX {
                    unsafe { fb_putchar(4, 41, b'X', 0x00FF00) };
                    // [fix] 必须返回 -4 而非 -1: -1 在 syscall 层被当作
                    // "队列满" 登记发送等待者 (只在通道被消费时唤醒),
                    // 而在途忙需要的是 *立即失败让调用方重试* —
                    // 返回 -1 会让调用方永久卡死在无人的等待者上。
                    return -4; // 已有在途请求, 调用方稍后重试
                }
                NS_INFLIGHT = cid0;
                cid = NS_SRV_CID;
            } else if cid0 == NS_SRV_CID {
                let dst = NS_INFLIGHT;
                if dst == usize::MAX {
                    return 0; // 没有在途请求: 无主应答, 丢弃
                }
                NS_INFLIGHT = usize::MAX;
                cid = dst;
            }
        }
    }
    let chp = match unsafe { chan_ptr(cid) } {
        Some(p) => p,
        None => return -3,
    };
    let pass = unsafe { mint_passable(send_cap, me) };
    let ch = unsafe { &mut *chp };
    let mut m = ipc::Message { cap: pass, len: len as u16, data: [0; ipc::MSG_PAYLOAD] };
    unsafe {
        let dst = m.data.as_mut_ptr();
        for i in 0..len {
            *dst.add(i) = *buf.add(i);
        }
    }
    match ch.send(&m) {
        Ok(()) => {
            // [debug] NS 网关: 路由后打印 srv 通道 pending 数 (行41 右侧)
            let is_srv = unsafe { cid == NS_SRV_CID };
            if is_srv {
                let pend = ch.pending();
                unsafe {
                    fb_putchar(8, 41, b'0' + (pend / 10) as u8, 0x00FF00);
                    fb_putchar(9, 41, b'0' + (pend % 10) as u8, 0x00FF00);
                    let c10 = (cid / 10) % 10;
                    let c1 = cid % 10;
                    fb_putchar(11, 41, b'0' + c10 as u8, 0x00FFFF);
                    fb_putchar(12, 41, b'0' + c1 as u8, 0x00FFFF);
                }
            }
            unsafe { chan_wake(cid) };
            0
        }
        Err(_) => -1,
    }
}

/// 通道号 → Channel 指针 (网关改道后要按新通道号重取)
unsafe fn chan_ptr(cid: usize) -> Option<*mut ipc::Channel> {
    if cid >= NCHAN {
        return None;
    }
    let base = core::ptr::addr_of_mut!(CHAN) as *mut Option<ipc::Channel>;
    match (*base.add(cid)).as_mut() {
        Some(ch) => Some(ch as *mut ipc::Channel),
        None => None,
    }
}

/// 清掉 MFS 在途请求标记 (调用方超时后调用, 否则服务端不回包会永久卡住)
pub extern "C" fn rust_mfs_unlock() {
    unsafe { MFS_INFLIGHT = usize::MAX; }
}

/// 内核线程直接往指定通道投递 (翻译器应答用), 唤醒逻辑同上
unsafe fn chan_send_to(cid: usize, buf: &[u8], cap: u32) -> i32 {
    if cid >= NCHAN || buf.len() > ipc::MSG_PAYLOAD {
        return -2;
    }
    let base = core::ptr::addr_of_mut!(CHAN) as *mut Option<ipc::Channel>;
    let ch = match (*base.add(cid)).as_mut() {
        Some(c) => c,
        None => return -3,
    };
    let mut m = ipc::Message { cap, len: buf.len() as u16, data: [0; ipc::MSG_PAYLOAD] };
    unsafe {
        let dst = m.data.as_mut_ptr();
        core::ptr::copy_nonoverlapping(buf.as_ptr(), dst, buf.len());
    }
    match ch.send(&m) {
        Ok(()) => {
            chan_wake(cid);
            0
        }
        Err(_) => -1,
    }
}

#[no_mangle]
pub extern "C" fn rust_ipc_recv(buf: *mut u8, len_out: *mut u64, cap_out: *mut u32) -> i32 {
    unsafe { rust_ipc_recv_ch(0, buf, len_out, cap_out) }
}

#[no_mangle]
// 快照命令内核侧助手 (1.0 scope 第 3 项): shell 的 snapshot 命令经此向 MFS 服务
// 发 MFS_IPC_SNAP_* 请求, 阻塞等应答, 返回 mfs_resp.status (0=成功)。
// create 成功时 resp.value = 快照 id, 调用方从 out+4 读。
// send/recv 都剥 IPC 头 (rust_ipc_send 拷载荷, rust_ipc_recv_ch 拷载荷),
// 所以 buf 直接组 mfs_req/mfs_resp, 不带 6 字节头。
pub extern "C" fn rust_snap_call(op: u16, arg0: u32, out: *mut u8) -> i32 {
    let tok = unsafe { mfs_ep_cli() };
    if tok == 0 {
        return -1;
    }
    let (cid, _) = match unsafe { ep_channel(tok) } {
        Some(x) => x,
        None => return -3,
    };
    // 通道是单一 FIFO, 由 shell / MFS 服务端 / userland6 共享。三个问题:
    // 1) 残留应答: 其他客户端(userland6)的错误应答可能留在队列, 会先被 shell
    //    读到 (FIFO), 误判为本次应答。发前把队列里积压的消息清空。
    // 2) 回显: 发完立刻在同一队列 recv, 会把刚发的请求弹回来, 误判为 st=0。
    //    必须先让出, 服务端才有机会弹出本请求并回发应答。
    // 3) 帧: 服务端 memcpy(msg->req) 后 req.op = msg[0], 即载荷第一个字节就是
    //    op。所以必须组"裸 mfs_req" (op@0), 不带 6 字节 IPC 头。
    {
        let mut tmp = [0u8; 48];
        let mut dl = 0u64;
        let mut dc = 0u32;
        while unsafe { rust_ipc_recv_ch(cid, tmp.as_mut_ptr(), &mut dl, &mut dc) } == 0 {}
    }
    let mut req = [0u8; 48];
    unsafe {
        let d = req.as_mut_ptr();
        core::ptr::write(d as *mut u16, op);            // op @0 (服务端读 req.op=msg[0])
        core::ptr::write(d.add(2) as *mut u16, 0u16);   // fd
        core::ptr::write(d.add(4) as *mut u32, 0u32);   // off
        core::ptr::write(d.add(8) as *mut u32, 0u32);   // len
        core::ptr::write(d.add(12) as *mut u32, arg0);  // arg0
        core::ptr::write(d.add(16) as *mut u32, 0u32);  // arg1
        core::ptr::write(d.add(20) as *mut u32, 0u32);  // shm_off
    }
    // 网关同一时刻只放一条在途请求, 忙时重试
    let mut sent = false;
    let mut s_tries = 0u32;
    while s_tries < 200u32 {
        s_tries += 1;
        if rust_ipc_send(tok, req.as_ptr(), 48, 0) == 0 {
            sent = true;
            break;
        }
        unsafe { core::arch::asm!("int 0x80", in("rax") 14u64, in("rsi") 10u64, options(nostack)); }
    }
    if !sent {
        return -2;
    }
    // 让出: 服务端弹出本请求并回发应答, shell 再 recv 才拿到真应答。
    unsafe { core::arch::asm!("int 0x80", in("rax") 14u64, in("rsi") 10u64, options(nostack)); }
    let mut len_out = 0u64;
    let mut cap_out = 0u32;
    let mut resp = [0u8; 48];
    // 非阻塞轮询 + 10ms 睡眠。关键: 通道是共享 FIFO, 弹到的消息可能不是本
    // 请求的应答 (userland6 的请求回显/串扰)。服务端的 mfs_resp.status 只会是
    // 0 (成功) 或负数 (errno); 而请求回显的第一字节是 op (正数)。所以只接受
    // status<=0 的消息作为本请求的应答, status>0 的按他人消息丢弃继续等。
    let mut got = false;
    let mut tries = 0u32;
    while tries < 400u32 {
        tries += 1;
        if rust_ipc_recv_ch(cid, resp.as_mut_ptr(), &mut len_out, &mut cap_out) == 0 {
            let st = unsafe { core::ptr::read_volatile(resp.as_ptr() as *const i32) };
            if st <= 0 {
                got = true;
                break;
            }
        }
        unsafe { core::arch::asm!("int 0x80", in("rax") 14u64, in("rsi") 10u64, options(nostack)); }
    }
    if !got {
        // 服务端没回包: 必须释放在途标记, 否则后续客户端会被永久挡住
        unsafe { MFS_INFLIGHT = usize::MAX; }
        return -4;
    }
    let status = unsafe { core::ptr::read_volatile(resp.as_ptr() as *const i32) };
    if !out.is_null() {
        unsafe { core::ptr::copy_nonoverlapping(resp.as_ptr(), out, 28); }
    }
    status
}

pub extern "C" fn rust_ipc_recv_ch(cid: usize, buf: *mut u8, len_out: *mut u64, cap_out: *mut u32) -> i32 {
    if cid >= NCHAN {
        return -3;
    }
    let base = unsafe { core::ptr::addr_of_mut!(CHAN) as *mut Option<ipc::Channel> };
    let ch = match unsafe { (*base.add(cid)).as_mut() } {
        Some(c) => c,
        None => return -3,
    };
    let mut m = ipc::Message { cap: 0, len: 0, data: [0; ipc::MSG_PAYLOAD] };
    match ch.recv(&mut m) {
        Ok(()) => {
            // len 钳到载荷上限, 用裸指针拷: 下标索引会生成 bounds-check panic 桩
            let n = (m.len as usize).min(ipc::MSG_PAYLOAD);
            let src = m.data.as_ptr();
            for i in 0..n {
                unsafe { *buf.add(i) = *src.add(i); }
            }
            unsafe {
                *len_out = m.len as u64;
                *cap_out = m.cap;
            }
            0
        }
        Err(_) => -1,
    }
}

/// syscall 层 recv 帧适配。
/// Rust 客户端 (init/userland): rdx = &len_out (u64*), r8 = &cap_out (u32*)。
/// MSVC C 桩 (mfs_win.c 附录A): 第 4 参是缓冲区大小 (小整数) 落 rdx,
/// 第 5 参 &len_out 落 r8 —— 与内核约定正好相反。mfs.bin 为预编译产物,
/// 这里按帧特征兼容: rdx <= 256 视为 C 桩帧, 长度写入 r8 所指 u64。
/// 不再写 cap_out (C 侧无此概念), 避免把长度写进用户缓冲区大小字段。
unsafe fn ipc_recv_syscall(
    cid: usize,
    buf: *mut u8,
    rdx: u64,
    r8: u64,
) -> i32 {
    let c_frame = rdx <= 256;
    let (len_out, cap_out): (*mut u64, *mut u32) = if c_frame {
        (r8 as *mut u64, 0 as *mut u32)
    } else {
        (rdx as *mut u64, r8 as *mut u32)
    };
    // cap_out 为空时用临时变量承接, rust_ipc_recv_ch 总会写它
    let mut tmp_cap: u32 = 0;
    let cap_ptr = if cap_out.is_null() { &mut tmp_cap as *mut u32 } else { cap_out };
    // C 桩帧: 长度由内核填入 r8 所指; 若 r8 也为空, 用临时变量
    let mut tmp_len: u64 = 0;
    let len_ptr = if len_out.is_null() { &mut tmp_len as *mut u64 } else { len_out };
    let r = rust_ipc_recv_ch(cid, buf, len_ptr, cap_ptr);
    if r == 0 && !cap_out.is_null() {
        let got = core::ptr::read_volatile(cap_out);
        if got != 0 {
            let s2: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            capacct_note(got, (*s2).cur_index() as u8);
        }
    }
    r
}

#[no_mangle]
pub extern "C" fn rust_vmo_create(pages: u64) -> i32 {
    unsafe {
        let fa = match fa_opt() {
            Some(f) => f,
            None => return -3,
        };
        let table = core::ptr::addr_of_mut!(VMO_TABLE) as *mut ipc::Vmo;
        for i in 0..NVMO {
            let slot = &mut *table.add(i);
            if slot.refs == 0 && slot.npages == 0 {
                match ipc::Vmo::create(fa, pages as usize) {
                    Some(v) => {
                        *slot = v;
                        return i as i32;
                    }
                    None => return -1,
                }
            }
        }
        -2 // 表满
    }
}

#[no_mangle]
pub extern "C" fn rust_vmo_unref(handle: i32) -> i32 {
    if handle < 0 || handle as usize >= NVMO {
        return -1;
    }
    unsafe {
        let fa = match fa_opt() {
            Some(f) => f,
            None => return -3,
        };
        let slot = &mut *(core::ptr::addr_of_mut!(VMO_TABLE) as *mut ipc::Vmo).add(handle as usize);
        if slot.npages == 0 {
            return -2;
        }
        let _ = slot.unpin(fa);
        0
    }
}

// ============================================================
// DMA 缓冲（网络规范 N4）
// 驱动服务需要一块物理连续、可被网卡 DMA 读写、同时用户态也能访问的
// 内存。内核划出专用区域：物理地址写进网卡描述符，用户态拿直映射
// 虚拟地址读写同一份物理内存。
// ============================================================

const NDMA: usize = 8;
const DMA_MAX_PAGES: usize = 64;

// 内核划出的专用 DMA 区 (规范 N4):
// 物理 33MB-40MB, 落在恒等窗口内 —— 用户态用恒等地址直接读写,
// 网卡用同一物理地址做 DMA, 两边看到的是同一份内存。
// 帧分配器从 40MB 起发, 与本区不重叠。
const DMA_REGION_BASE: u64 = 0x0210_0000;
const DMA_REGION_END: u64 = 0x0280_0000;

#[derive(Clone, Copy)]
struct DmaBuf {
    phys: u64,
    npages: usize,
    in_use: bool,
}

static mut DMA_TABLE: [DmaBuf; NDMA] =
    [DmaBuf { phys: 0, npages: 0, in_use: false }; NDMA];
static mut DMA_BUMP: u64 = DMA_REGION_BASE;

/// 分配物理连续的 DMA 区。返回句柄，失败返回 -1。
#[no_mangle]
pub extern "C" fn rust_dma_alloc(pages: u64) -> i32 {
    if pages == 0 || pages as usize > DMA_MAX_PAGES {
        return -1;
    }
    let bytes = (pages as u64) * frame::FRAME_SIZE;
    unsafe {
        let bump = core::ptr::addr_of_mut!(DMA_BUMP) as *mut u64;
        let start = *bump;
        if start + bytes > DMA_REGION_END {
            return -2;
        }
        // 放行恒等页, 用户态可直接读写这块内存
        let mut a = start & !0x1F_FFFFu64;
        while a < start + bytes {
            patch_user_region(a);
            a += 0x20_0000;
        }
        let table = core::ptr::addr_of_mut!(DMA_TABLE) as *mut DmaBuf;
        for i in 0..NDMA {
            let slot = &mut *table.add(i);
            if !slot.in_use {
                slot.phys = start;
                slot.npages = pages as usize;
                slot.in_use = true;
                *bump = start + bytes;
                return i as i32;
            }
        }
        -4
    }
}

/// 取 DMA 区的物理地址与用户态虚拟地址，写入 out[2]。
/// out[0] = 物理地址（写进网卡描述符）
/// out[1] = 用户态虚拟地址（直映射）
#[no_mangle]
pub extern "C" fn rust_dma_addr(handle: i32, out: *mut u64) -> i32 {
    if handle < 0 || handle as usize >= NDMA {
        return -1;
    }
    unsafe {
        let slot = &*(core::ptr::addr_of_mut!(DMA_TABLE) as *const DmaBuf).add(handle as usize);
        if !slot.in_use {
            return -2;
        }
        // 恒等窗口内: 虚拟地址与物理地址相同, 用户态直接读写同一份内存
        *out = slot.phys;
        *out.add(1) = slot.phys;
        0
    }
}

/// 归还 DMA 区
#[no_mangle]
pub extern "C" fn rust_dma_free(handle: i32) -> i32 {
    if handle < 0 || handle as usize >= NDMA {
        return -1;
    }
    unsafe {
        let slot = &mut *(core::ptr::addr_of_mut!(DMA_TABLE) as *mut DmaBuf).add(handle as usize);
        if !slot.in_use {
            return -2;
        }
        slot.in_use = false;
        slot.phys = 0;
        slot.npages = 0;
        0
    }
}

// ============================================================
// 抢占式调度（03-process 第一步）+ 两个 Rust 内核线程
// ============================================================

static mut SCHED: task::Scheduler = task::Scheduler::new();

// 每任务一条独立中断栈 (TSS.RSP0 切换用): 槽位固定映射,
// 运行期 late spawn (SYS_SPAWN / run 命令) 也能按槽补配
static mut IRQ_STACKS: [[u8; 4096]; task::TASK_SLOTS] = [[0; 4096]; task::TASK_SLOTS];


unsafe fn irq_top_for(idx: usize) -> u64 {
    (core::ptr::addr_of_mut!(IRQ_STACKS) as u64) + ((idx as u64) + 1) * 4096
}
static mut STACK_A: [u8; 16384] = [0; 16384];
static mut STACK_B: [u8; 16384] = [0; 16384];
static mut CNT_A: u32 = 0;
static mut CNT_B: u32 = 0;
pub static mut PAYLOAD_TOKEN: u32 = 1; // rust_tasks_init 里发真值
pub static mut PAYLOAD_EP: u32 = 1;    // 端点能力: IPC 通道的钥匙
pub static mut PAYLOAD2_TOKEN: u32 = 1; // 第二个用户任务的画屏钥匙
pub static mut PAYLOAD3_TOKEN: u32 = 1; // 翻译器服务的过门钥匙
pub static mut PAYLOAD4_TOKEN: u32 = 1; // VFS 客户端的画屏钥匙
pub static mut PAYLOAD_EP_Q: u32 = 1;  // 通道1 (翻译器请求) 端点
pub static mut PAYLOAD_EP_R: u32 = 1;  // 通道2 (翻译器应答) 端点
// (PAYLOAD_NETDRV_IO / PAYLOAD_NETDRV_EP 见硬件能力句柄表处)
pub static mut NETDRV_BRK_BASE: u64 = 0;   // 驱动服务专用堆基址

extern "C" {
    fn fb_putchar(cx: i32, cy: i32, c: u8, color: u32);
    fn fb_putpixel(x: i32, y: i32, color: u32);
    fn vmo_init(); // vmo.asm: 共享内存池
    static user_stack_top: u8; // usermode.asm 的符号
    fn capacct_init(); // capacct.c: 能力归属账本清零
    fn capacct_note(slot: u32, task: u8);
    fn capacct_reap(task: u8, out: *mut u32, max: i32) -> i32;
    fn hwcap_io() -> u32;
    fn netdrv_ep_cap() -> u32;
    fn mfs_cap() -> u32;
    fn mfs_cap_set(c: u32);
    pub fn payload_token() -> u32;
    fn payload_token_set(c: u32);
    pub fn payload2_token() -> u32;
    fn payload2_token_set(c: u32);
    pub fn payload3_token() -> u32;
    fn payload3_token_set(c: u32);
    pub fn payload_ep_q() -> u32;
    fn payload_ep_q_set(c: u32);
    pub fn payload_ep_r() -> u32;
    fn payload_ep_r_set(c: u32);
    pub fn payload_ep0() -> u32;
    fn payload_ep0_set(c: u32);
    fn hwcap_set_io(h: u32);
    fn netdrv_ep_set(c: u32);
    fn netstack_ep() -> u32;
    fn netstack_ep_set(c: u32);
    fn netstack_sock_main() -> u32;
    fn netstack_sock_main_set(c: u32);
    fn ns_srv_ep() -> u32;
    fn ns_srv_ep_set(c: u32);
    fn dl_ep() -> u32;
    fn dl_ep_set(c: u32);
    fn unpack_ep() -> u32;
    fn act_ep() -> u32;
    fn act_ep_set(c: u32);
    fn unpack_ep_set(c: u32);
    fn init_spawn_cap() -> u32;
    fn init_spawn_cap_set(c: u32);
    fn init_ready_ep() -> u32;
    fn init_ready_ep_set(c: u32);
    fn init_fs_ready_ep() -> u32;
    fn init_fs_ready_ep_set(c: u32);
    fn init_req_ep() -> u32;
    fn init_req_ep_set(c: u32);
    fn init_task_cap() -> u32;
    fn init_task_cap_set(c: u32);
    fn mfs_ep_srv() -> u32;
    fn mfs_ep_srv_set(c: u32);
    fn mfs_cli_cid() -> u32;
    fn mfs_cli_cid_set(c: u32);
    fn mfs_srv_cid() -> u32;
    fn mfs_srv_cid_set(c: u32);
    fn mfs_u6_cid() -> u32;
    fn mfs_u6_cid_set(c: u32);
    fn mfs_pkg_cid() -> u32;
    fn mfs_pkg_cid_set(c: u32);
    fn mfs_pkg_cli() -> u32;
    fn mfs_pkg_cli_set(c: u32);
    fn mfs_ep_cli() -> u32;
    fn mfs_ep_cli_set(c: u32);
    fn hw_range_add(base: u16, mask: u16) -> u32;
    fn hw_range_allows(group: u32, port: u16) -> i32;
    fn task_has_ioport(task: u8) -> i32;
    fn capacct_holds(task: u8, slot: u32) -> i32;
    fn ata_drv_read(lba: u64, count: u16, buf: *mut u8) -> i32;
    fn ata_drv_write(lba: u64, count: u16, buf: *const u8) -> i32;
}

// Rust 侧自己的 tick 计数 (rust_tick_hook 每 tick +1), 睡眠时限的基准
static mut RUST_TICKS: u64 = 0;

fn tick_now() -> u64 {
    unsafe { core::ptr::read_volatile(&raw const RUST_TICKS) }
}

// 端点能力检查: IPC 系统调用的门票
fn ep_cap_check(token: u32) -> bool {
    unsafe {
        let c: *mut Option<capability::CSpace> = core::ptr::addr_of_mut!(CAPS);
        match (*c).as_mut() {
            Some(cs) => matches!(cs.lookup(token), Some((t, _)) if t == capability::CAP_ENDPOINT),
            None => false,
        }
    }
}

// ---- 帧缓冲参数 (rust_tasks_init 从 bootboot 抄) ----
static mut FB_BASE: u64 = 0;
static mut FB_SCAN: u64 = 4096;
static mut FB_W: i64 = 1024;
static mut FB_H: i64 = 768;

// Ring3 放行: 走直映射改页表 (1MB 以下没恒等映射, 老 asm 版一直在对空气写)
// 沿 PML4→PDPT→PD 全路 U/S+清NX, 末级 4K 时 512 个 PTE 全放行
unsafe fn patch_user_region(va: u64) {
    let mask = 0x000F_FFFF_FFFF_F000;
    let mut table = asm_read_cr3() & mask;

    let i4 = ((va >> 39) & 511) as usize;
    let sl = (table + (i4 as u64) * 8) as *mut u64;
    let mut e = *sl;
    e |= 6;
    e &= !0x8000_0000_0000_0000;
    *sl = e;
    table = e & mask;

    let i3 = ((va >> 30) & 511) as usize;
    let sl = (table + (i3 as u64) * 8) as *mut u64;
    e = *sl;
    let big1 = e & 0x80 != 0;
    e |= 6;
    e &= !0x8000_0000_0000_0000;
    *sl = e;
    if big1 {
        tlb_flush();
        return;
    }
    table = e & mask;

    let i2 = ((va >> 21) & 511) as usize;
    let sl = (table + (i2 as u64) * 8) as *mut u64;
    e = *sl;
    let big2 = e & 0x80 != 0;
    e |= 6;
    e &= !0x8000_0000_0000_0000;
    *sl = e;
    if big2 {
        tlb_flush();
        return;
    }
    table = e & mask;

    for i in 0..512u64 {
        let sl = (table + i * 8) as *mut u64;
        let pte = *sl;
        if pte & 1 != 0 {
            *sl = (pte | 6) & !0x8000_0000_0000_0000;
        }
    }
    tlb_flush();
}

unsafe fn tlb_flush() {
    let c = asm_read_cr3();
    asm_write_cr3(c);
}

// tmpfs 实例: 载荷 open/write, 监视线程 read
static mut FS: tmpfs::TmpFs = tmpfs::TmpFs::new();

// SYS_SPAWN / shell run 读取 tmpfs ELF 用的内核侧缓冲。
// 内核 syscall 不切栈, 在用户栈上开大数组会覆盖用户程序的栈帧,
// 故放内核侧静态数组 (标量数组逐字节写在本裸机环境可靠)。
// 容量必须 >= tmpfs::FILE_CAP: FS.read 按后者作上限写入本缓冲。
static mut SPAWN_BIN: [u8; tmpfs::FILE_CAP] = [0; tmpfs::FILE_CAP];

// SYS_SPAWN 的装载窗口: 每个动态进程 2 页 (段 + 栈), 基址递增
// BOOTBOOT 把 RAM 恒等映射成 2MB 大页, 4K map_page 插不进去 ——
// 与现有用户区同款打法: 恒等物理页上 patch_user_region 放行, 直映射拷段
static mut SPAWN_DBG: u32 = 0; // 故障码: 6=解析 7=拷贝 8=槽满 0xFF=成功
const SPAWN_VBASE: u64 = 0x0060_0000; // 6MB, 在帧分配器保留线以上
// 装载窗口表: 窗口随任务槽绑定, 任务退出即回收复用 (NW 个 = 调度器容量)
const NW: usize = task::SPAWN_SLOTS;
static mut WINTAB: [usize; NW] = [usize::MAX; NW]; // 窗口 → 任务槽, MAX = 空闲

// 用户态 bump 堆: 16MB 起, 到 32MB (MFS 的 DAT 表一次就要 ~4MB)
static mut USER_BRK: u64 = 0x0100_0000;
const USER_BRK_END: u64 = 0x0200_0000;
const USER_BRK_MAX: u64 = 0x0080_0000; // 单次调用上限 8MB

/// 把 tmpfs 里的 ELF 镜像装载成 ring3 任务。arg 为启动参数 (≤64B)。
/// 返回任务槽号, 失败 u64::MAX。
// ---- MFS ring3 服务装载 (规范 5.2) ----
// mfs.bin = PE 的 .text(+合并的 .rdata) 平坦镜像, 链接基址 0x400000、.text RVA 0x1000
// → 代码运行地址 0x401000; mfs_main 经 /ORDER 排在 .text 最前, 故入口即 0x401000。
// 令牌页 0x3FF000 (应用按固定绝对地址取能力令牌); 栈用内核静态区 (已验证可用的方式)。
const MFS_IMG_BASE: u64 = 0x400_000; // 链接镜像基址 (PE ImageBase)
const MFS_CODE: u64 = 0x0200_0000;    // 装载地址 (6-40MB 保留恒等窗口内)
const MFS_TOKEN: u64 = 0x3F_F000;
static mut MFS_STACK: [u8; 16384] = [0; 16384];

// 诊断: 用与 MFS 相同的装载路径跑纯汇编探针 (fd4 → 行 21)
#[allow(dead_code)]
unsafe fn spawn_probe_app() -> u64 {
    let blob: &[u8] = include_bytes!("uapp/probe.bin");
    patch_user_region(MFS_CODE);
    core::ptr::copy_nonoverlapping(blob.as_ptr(), MFS_CODE as *mut u8, blob.len());
    // 栈放在镜像区内部 (0x2000000+0x40000), 与窗口路径同理, 避开内核 .bss 静态栈
    let stk = MFS_CODE + 0x4_0000;
    patch_user_region(stk - 8);
    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(MFS_CODE, stk) {
        Some(i) => {
            (*s).set_irq_top(i as usize, irq_top_for(i as usize));
            i as u64
        }
        None => u64::MAX,
    }
}

// 规范 N5/N6 运行时自检: 动态端点创建 + 能力随 IPC 传递环回。
// 自给自足不依赖既有令牌, 结果写 fd7 (行24)。
unsafe fn spawn_probe_ipc_app() -> u64 {
    let blob: &[u8] = include_bytes!("uapp/probe_ipc.bin");
    if blob.is_empty() {
        return u64::MAX;
    }
    patch_user_region(MFS_CODE);
    core::ptr::copy_nonoverlapping(blob.as_ptr(), MFS_CODE as *mut u8, blob.len());
    let stk = MFS_CODE + 0x4_0000;
    patch_user_region(stk - 8);
    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(MFS_CODE, stk) {
        Some(i) => {
            (*s).set_irq_top(i as usize, irq_top_for(i as usize));
            i as u64
        }
        None => u64::MAX,
    }
}

unsafe fn spawn_mfs_app() -> u64 {
    // 与链接地址严格一致: 代码 0x401000(ImageBase+.text RVA), 数据 0x407000,
    // 栈 0x410000 —— 三者同属 0x400000-0x5FFFFF 的 2MB 叶, 一次放行即可
    let blob: &[u8] = include_bytes!("mfs/mfs.bin");
    let lay: &[u8] = include_bytes!("mfs/layout.bin");
    if lay.len() < 24 {
        return u64::MAX;
    }
    let rd = |i: usize| -> u64 {
        let p = lay.as_ptr().add(i * 8);
        let mut v = 0u64;
        let mut k = 0usize;
        while k < 8 {
            v |= (*p.add(k) as u64) << (k * 8);
            k += 1;
        }
        v
    };
    let entry = rd(0);
    let data_va = rd(1);
    let data_len = rd(2) as usize;

    patch_user_region(0x40_1000); // 覆盖 0x400000-0x5FFFFF
    core::ptr::copy_nonoverlapping(blob.as_ptr(), 0x40_1000 as *mut u8, blob.len());
    if data_va != 0 && data_len > 0 {
        core::ptr::write_bytes(data_va as *mut u8, 0, data_len);
    }
    patch_user_region(MFS_TOKEN);
    // MFS 的能力令牌: 内核写进令牌页 (用户态按固定地址取)
    core::ptr::write_volatile(MFS_TOKEN as *mut u32, mfs_cap());  // 服务端 TOKEN_ADDR=0x3FF000 (块调用令牌)
    // MFS 服务端自己的 IPC 端点 (令牌页), 客户端端点在 MFSCLI 令牌页
    const MFS_EP_TOKEN: u64 = 0x003F_F008;
    const MFSCLI_TOKEN: u64 = 0x003F_F00C;   // shell 客户端
    const MFS_U6_TOKEN: u64 = 0x003F_F010;   // userland6 快照演示客户端
    const MFS_PKG_TOKEN: u64 = 0x003F_F014;  // 包管理器链客户端 (89 轮)
    patch_user_region(MFS_EP_TOKEN);
    patch_user_region(MFSCLI_TOKEN);
    patch_user_region(MFS_U6_TOKEN);
    patch_user_region(MFS_PKG_TOKEN);
    core::ptr::write_volatile(MFS_EP_TOKEN as *mut u32, mfs_ep_srv());
    core::ptr::write_volatile(MFSCLI_TOKEN as *mut u32, mfs_ep_cli());
    core::ptr::write_volatile(MFS_U6_TOKEN as *mut u32, MFS_U6_TOK);
    core::ptr::write_volatile(MFS_PKG_TOKEN as *mut u32, mfs_pkg_cli());

    // 栈离 .data 尾部 (0x40BFE0) 留足 ~460KB 余量, 避免下溢踩数据区
    let stk = 0x48_0000u64;
    patch_user_region(stk - 8);
    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(entry, stk) {
        Some(i) => {
            (*s).set_irq_top(i as usize, irq_top_for(i as usize));
            i as u64
        }
        None => u64::MAX,
    }
}

// ---- 用户态网卡驱动服务装载 (网络规范 §2/§8) ----
// netdrv.bin = AT&T 汇编写的平坦二进制, 链接地址 0x400000 (规范 §8),
// 代码位置无关, 运行基址由内核按任务槽分配, 与 MFS 的装载窗口分开。
// 令牌页: 0x3FE000 = I/O 能力令牌, 0x3FE004 = 帧通道端点令牌,
//         0x3FE008 = 用户态堆基址 (SYS_BRK 从这里开始发)。
const NETDRV_LINK: u64 = 0x0400_0000;  // 链接地址 (规范 §8)
const NETDRV_RUN: u64 = 0x004A_0000;   // 运行基址 (MFS 栈之后的已验证区域)
const NETDRV_STACK: u64 = 0x004C_0000;
// 令牌段在平坦镜像内的偏移 (netdrv/link.ld 的 .netdrv_tokens 段)
const NETDRV_TOKEN_OFF: u64 = 0x1000;  /* [fix] 与 netdrv link.ld 固定偏移对齐 (0x700 随代码增长重叠, 再挪 4KB) */

unsafe fn spawn_netdrv_app() -> u64 {
    let blob: &[u8] = include_bytes!("netdrv/netdrv.bin");
    if blob.is_empty() {
        return u64::MAX;
    }
    // 放行运行基址与栈页
    patch_user_region(NETDRV_RUN);
    patch_user_region(NETDRV_STACK - 8);
    // 恒等窗口内: 用户态用恒等地址执行, 内核也必须写恒等地址 (MFS 同此)
    let dst: *mut u8 = NETDRV_RUN as *mut u8;
    core::ptr::copy_nonoverlapping(blob.as_ptr(), dst, blob.len());
    // 令牌写进镜像自己的 .data 段 (netdrv 用 RIP 相对读, 位置无关)
    // 令牌段由链接脚本固定在 .netdrv_tokens, 偏移见 NETDRV_TOKEN_OFF
    let toff = NETDRV_TOKEN_OFF;
    let tok_ptr = (NETDRV_RUN + toff) as *mut u32;
    let ep_ptr = (NETDRV_RUN + toff + 4) as *mut u32;
    core::ptr::write_volatile(tok_ptr, crate::PAYLOAD_NETDRV_IO);
    core::ptr::write_volatile(ep_ptr, crate::PAYLOAD_NETDRV_EP);

    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(NETDRV_RUN, NETDRV_STACK) {
        Some(i) => {
            (*s).set_irq_top(i as usize, irq_top_for(i as usize));
            // 登记硬件能力: 该任务获准访问 PCI 配置口与网卡寄存器
            // (规范 N1/N2/N4; 能力判定在内核按任务做)
            capacct_note(HW_CAP_SLOT_BASE, i as u8);
            i as u64
        }
        None => u64::MAX,
    }
}

// netstack.bin = 协议栈服务进程的平坦二进制 (网络规范 §8)。
// 端点不写进镜像: 协议栈用 SYS_CAP_GET role 5/2 从内核能力系统取 (规范 N5)。
// 运行基址放在 netdrv 之后, 与 MFS 的装载窗口分开。
const NETSTACK_RUN: u64 = 0x0042_0000;
const NETSTACK_STACK: u64 = 0x0046_0000;

const NETSTACK_BIN: &[u8] = include_bytes!("net/netstack.bin");
const NETSTACK_LEN: usize = NETSTACK_BIN.len();

#[no_mangle]
#[used]
#[link_section = ".netstack_blob"]
pub static NETSTACK_BLOB: [u8; NETSTACK_LEN] = *include_bytes!("net/netstack.bin");

unsafe fn spawn_netstack_app() -> u64 {
    let blob: &[u8] = &NETSTACK_BLOB;
    if blob.is_empty() {
        return u64::MAX;
    }
    patch_user_region(NETSTACK_RUN);
    patch_user_region(NETSTACK_STACK - 8);
    let dst: *mut u8 = NETSTACK_RUN as *mut u8;
    core::ptr::copy_nonoverlapping(blob.as_ptr(), dst, blob.len());
    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(NETSTACK_RUN, NETSTACK_STACK) {
        Some(i) => {
            (*s).set_irq_top(i, irq_top_for(i));
            i as u64
        }
        None => u64::MAX,
    }
}

const DL_RUN: u64 = 0x0050_0000;
const DL_STACK: u64 = 0x0054_0000;
const DL_BIN: &[u8] = include_bytes!("pkg/dl_main.bin");
const DL_LEN: usize = DL_BIN.len();

#[no_mangle]
#[used]
#[link_section = ".dl_blob"]
pub static DL_BLOB: [u8; DL_LEN] = *include_bytes!("pkg/dl_main.bin");

unsafe fn spawn_dl_app() -> u64 {
    let blob: &[u8] = &DL_BLOB;
    if blob.is_empty() {
        return u64::MAX;
    }
    patch_user_region(DL_RUN);
    patch_user_region(DL_STACK - 8);
    let dst: *mut u8 = DL_RUN as *mut u8;
    core::ptr::copy_nonoverlapping(blob.as_ptr(), dst, blob.len());
    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(DL_RUN, DL_STACK) {
        Some(i) => {
            (*s).set_irq_top(i, irq_top_for(i));
            i as u64
        }
        None => u64::MAX,
    }
}

// 包管理器验证进程 (规范 §3: 只校验签名与哈希)
const VF_RUN: u64 = 0x0058_0000;
const VF_STACK: u64 = 0x005C_0000;
const VF_BIN: &[u8] = include_bytes!("pkg/vf_main.bin");
const VF_LEN: usize = VF_BIN.len();

#[no_mangle]
#[used]
#[link_section = ".vf_blob"]
pub static VF_BLOB: [u8; VF_LEN] = *include_bytes!("pkg/vf_main.bin");

unsafe fn spawn_vf_app() -> u64 {
    let blob: &[u8] = &VF_BLOB;
    if blob.is_empty() {
        return u64::MAX;
    }
    patch_user_region(VF_RUN);
    patch_user_region(VF_STACK - 8);
    let dst: *mut u8 = VF_RUN as *mut u8;
    core::ptr::copy_nonoverlapping(blob.as_ptr(), dst, blob.len());
    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(VF_RUN, VF_STACK) {
        Some(i) => {
            (*s).set_irq_top(i, irq_top_for(i));
            i as u64
        }
        None => u64::MAX,
    }
}

// 包管理器解包进程 (规范 §3: 唯一有权写 store 的进程)
const UNPACK_RUN: u64 = 0x0044_0000;
const UNPACK_STACK: u64 = 0x0044_8000;
const UNPACK_BIN: &[u8] = include_bytes!("pkg/unpack_main.bin");
const UNPACK_LEN: usize = UNPACK_BIN.len();

#[no_mangle]
#[used]
#[link_section = ".unpack_blob"]
pub static UNPACK_BLOB: [u8; UNPACK_LEN] = *include_bytes!("pkg/unpack_main.bin");

unsafe fn spawn_unpack_app() -> u64 {
    let blob: &[u8] = &UNPACK_BLOB;
    if blob.is_empty() {
        return u64::MAX;
    }
    patch_user_region(UNPACK_RUN);
    patch_user_region(UNPACK_STACK - 8);
    let dst: *mut u8 = UNPACK_RUN as *mut u8;
    core::ptr::copy_nonoverlapping(blob.as_ptr(), dst, blob.len());
    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(UNPACK_RUN, UNPACK_STACK) {
        Some(i) => {
            (*s).set_irq_top(i, irq_top_for(i));
            i as u64
        }
        None => u64::MAX,
    }
}

// 包管理器激活进程 (规范 §3/§4.2: 生成世代并切换)
const ACT_RUN: u64 = 0x0054_0000;
const ACT_STACK: u64 = 0x0054_8000;
const ACT_BIN: &[u8] = include_bytes!("pkg/act_main.bin");
const ACT_LEN: usize = ACT_BIN.len();

#[no_mangle]
#[used]
#[link_section = ".act_blob"]
pub static ACT_BLOB: [u8; ACT_LEN] = *include_bytes!("pkg/act_main.bin");

unsafe fn spawn_act_app() -> u64 {
    let blob: &[u8] = &ACT_BLOB;
    if blob.is_empty() {
        return u64::MAX;
    }
    patch_user_region(ACT_RUN);
    patch_user_region(ACT_STACK - 8);
    let dst: *mut u8 = ACT_RUN as *mut u8;
    core::ptr::copy_nonoverlapping(blob.as_ptr(), dst, blob.len());
    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(ACT_RUN, ACT_STACK) {
        Some(i) => {
            (*s).set_irq_top(i, irq_top_for(i));
            i as u64
        }
        None => u64::MAX,
    }
}

unsafe fn spawn_elf_image(bin: &[u8], arg: &[u8], parent: usize) -> u64 {
    let dbg = core::ptr::addr_of_mut!(SPAWN_DBG);
    *dbg = 0;
    // 领一个空闲装载窗口 (与任务槽绑定, 退出时归还)
    let mut w = NW;
    let wt = core::ptr::addr_of_mut!(WINTAB) as *mut usize;
    let mut k = 0usize;
    while k < NW {
        if *wt.add(k) == usize::MAX {
            w = k;
            break;
        }
        k += 1;
    }
    if w == NW {
        *dbg = 9; // 窗口耗尽
        return u64::MAX;
    }
    // 窗口 12 页 (48KB): 代码/数据 + 末页栈, 可容纳 22.5KB 镜像与其 20KB .data
    let base = SPAWN_VBASE + (w as u64) * 0x1_2000;
    let mut pg = 0u64;
    while pg < 12 {
        patch_user_region(base + pg * 0x1000);
        pg += 1;
    }
    *dbg = 0x11; // 探针: 页放行完成
    // 段按差值平移: 镜像里的 p_vaddr 与运行基址可以不同 (代码 RIP 相对寻址)
    // 直映射没铺之前走恒等 (低 RAM phys==virt), 铺了之后走直映射窗口
    let seg_virt = if frame::DIRECT {
        (base + frame::DIRECT_BASE) as *mut u8
    } else {
        base as *mut u8
    };
    let (img_vaddr, entry0) = match crate::elf::ElfFile::parse(bin) {
        Ok(e) => {
            *dbg = 0x60 | (e.seg_count as u32);
            let mut iv = 0u64;
            if e.seg_count > 0 {
                if let Some(s0) = e.segments[0] {
                    iv = s0.vaddr;
                }
            }
            (iv, e.entry)
        }
        Err(_) => {
            *dbg = 6;
            return u64::MAX;
        }
    };
    let loaded = elfprog::load(bin, |va, bytes, _| {
        if va < img_vaddr {
            return Err(crate::elf::ElfError::TruncatedProgramHeader);
        }
        let off = (va - img_vaddr) as usize;
        if off + bytes.len() > 0x11000 {
            return Err(crate::elf::ElfError::TruncatedProgramHeader);
        }
        core::ptr::copy_nonoverlapping(bytes.as_ptr(), seg_virt.add(off), bytes.len());
        Ok(())
    });
    if loaded.is_err() {
        *dbg = 7;
        return u64::MAX;
    }
    *dbg = 0x22; // 探针: 段拷贝完成, 写参数块前
    // 参数块放栈页底部固定地址 (约定: base+0x1000 = len, base+0x1008 = ptr,
    // 程序用 RIP 相对读), 参数串紧随其后; 与栈顶活动区相距整页, 无碰撞
    let mut alen = arg.len();
    if alen > 64 {
        alen = 64;
    }
    if alen > 0 {
        let stkw = if frame::DIRECT {
            (base + 0x1000 + frame::DIRECT_BASE) as *mut u8
        } else {
            (base + 0x1000) as *mut u8
        };
        core::ptr::write_volatile(stkw as *mut u64, alen as u64);
        core::ptr::write_volatile(stkw.wrapping_add(8) as *mut u64, base + 0x1010);
        let argv = stkw.wrapping_add(16);
        core::ptr::copy_nonoverlapping(arg.as_ptr(), argv, alen);
    }
    *dbg = 0x23; // 探针: 参数块完成, 进 spawn_user 前
    let entry = entry0 - img_vaddr + base;
    let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
    match (*s).spawn_user(entry, base + 0x1_2000) {
        Some(i) => {
            // late spawn 补配独立中断栈, 槽位固定映射不会与 init 任务相撞
            (*s).set_irq_top(i as usize, irq_top_for(i as usize));
            // 记父子关系: 子退出时发事件唤醒父 (SYS_WAIT)
            (*s).set_parent(i as usize, parent);
            // 窗口与任务槽绑定, 退出时按槽归还
            *wt.add(w) = i;
            i as u64
        }
        None => {
            *dbg = 8;
            u64::MAX
        }
    }
}

// ---- 键盘输入: kbdrv.asm 的 IRQ1 驱动负责收码入队 ----
// SYS_READ 经 kbdrv_take 直接从汇编环形缓冲取字节

/// SYS_READ: 从 kbdrv 汇编队列取最多 len 字节 (非阻塞)
unsafe fn kb_take(dst: *mut u8, len: usize) -> usize {
    extern "C" {
        fn kbdrv_take(buf: *mut u8, maxlen: u64) -> u64;
    }
    kbdrv_take(dst, len as u64) as usize
}

#[allow(dead_code)]
// 调试探针: 打 cr3 + 四级表项 (排查完就删)
unsafe fn pte_dump(va: u64, tag: &[u8]) {
    let cr3 = asm_read_cr3() & 0x000F_FFFF_FFFF_F000;
    let mut line = [0u8; 240];
    let mut pos = 0usize;
    let mut put = |b: u8, pos: &mut usize| {
        *(line.as_mut_ptr().add(*pos)) = b;
        *pos += 1;
    };
    for &b in tag {
        put(b, &mut pos);
    }
    put(b' ', &mut pos);
    let mut hx = [0u8; 16];
    fmt_hex64(cr3, &mut hx);
    for &h in &hx {
        put(h, &mut pos);
    }
    put(b' ', &mut pos);
    let mut t = cr3;
    for lvl in 0..4usize {
        let e = *((t + (((va >> (39 - lvl * 9)) & 511) as u64) * 8) as *const u64);
        fmt_hex64(e, &mut hx);
        for &h in &hx {
            put(h, &mut pos);
        }
        put(b' ', &mut pos);
        t = e & 0x000F_FFFF_FFFF_F000;
        if e & 0x80 != 0 && lvl < 3 {
            put(b'L', &mut pos);
            put(b'P', &mut pos);
            break;
        }
    }
    put(b'\n', &mut pos);
    put(0, &mut pos);
    fb_print(line.as_ptr());
}

fn fmt_hex64(v: u64, out: &mut [u8; 16]) -> usize {
    let hex = b"0123456789ABCDEF";
    for i in 0..16 {
        out[i] = hex[((v >> (60 - i * 4)) & 0xF) as usize];
    }
    16
}

// 能力检查: 令牌得是 CAP_VMO 槽位才算帧缓冲的钥匙
fn fb_cap_check(token: u32) -> bool {
    unsafe {
        let c: *mut Option<capability::CSpace> = core::ptr::addr_of_mut!(CAPS);
        match (*c).as_mut() {
            Some(cs) => matches!(cs.lookup(token), Some((t, _)) if t == capability::CAP_VMO),
            None => false,
        }
    }
}

// 能力检查: 令牌得是 CAP_IOPORT 槽位，且端口在授权范围内才放行
// (网络规范 N2: 按端口范围授予用户态驱动服务)
fn iopl_cap_check(token: u32, port: u16) -> bool {
    unsafe {
        // 句柄 1 是网卡驱动服务的硬件能力 (PCI 配置口 + 网卡寄存器)
        if token == 1 {
            return hw_range_allows(HW_RANGE_GROUP, port) != 0;
        }
        // 兼容: CSpace 里的 CAP_IOPORT 能力
        let c: *mut Option<capability::CSpace> = core::ptr::addr_of_mut!(CAPS);
        match (*c).as_mut() {
            Some(cs) => match cs.lookup(token) {
                Some((t, id)) if t == capability::CAP_IOPORT => {
                    let tbl = core::ptr::addr_of_mut!(IOPORT_RANGES) as *mut ioport::RangeTable;
                    (*tbl).allows(id, port)
                }
                _ => false,
            },
            None => false,
        }
    }
}

// 能力检查: DMA 缓冲也走 CAP_IOPORT 能力（驱动服务持有硬件能力）
fn dma_cap_check(token: u32) -> bool {
    token == 1
}

// 能力检查: 任务能力（init 持有它启动过的任务）
fn task_cap_check(token: u32) -> bool {
    unsafe {
        let c: *mut Option<capability::CSpace> = core::ptr::addr_of_mut!(CAPS);
        match (*c).as_mut() {
            Some(cs) => matches!(cs.lookup(token), Some((t, _)) if t == capability::CAP_TASK),
            None => false,
        }
    }
}

// int0x80 跳板落点: 返回新 rsp (0=原地), yield/阻塞靠它换栈
#[no_mangle]
pub extern "C" fn rust_syscall_entry(frame: *mut syscall::SyscallFrame) -> u64 {
    unsafe {
        let f = &mut *frame;
        // 4 = IPC_SEND: rdi=端点令牌 rsi=用户缓冲 rdx=长度, 过能力门才进通道
        // 60 = SYS_EXIT: 当前任务不再可调度, 切走
        if f.rax == 60 {
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let me = (*s).cur_index();
            // 退出清算: 名下能力槽整批级联回收, 账随槽清
            // (reap 上界 16 由账本容量保证, 裸指针遍历避开越界检查符号)
            let mut dead: [u32; 16] = [0; 16];
            let n = capacct_reap(me as u8, dead.as_mut_ptr(), 16) as usize;
            let dp = dead.as_ptr();
            let mut k = 0usize;
            while k < n {
                rust_cap_revoke(*dp.add(k));
                k += 1;
            }
            (*s).exit_cur();
            // 归还装载窗口: 任务退出, 它占的窗口下个 spawn 可复用
            let wt = core::ptr::addr_of_mut!(WINTAB) as *mut usize;
            let mut k = 0usize;
            while k < NW {
                if *wt.add(k) == me {
                    *wt.add(k) = usize::MAX;
                    break;
                }
                k += 1;
            }
            // 退出码记给父: 有父则发退出事件并唤醒阻塞中的父
            (*s).child_exit(me, f.rdi as u8);
            if let Some(p) = (*s).parent_of(me) {
                (*s).wake(p);
            }
            f.rax = 0;
            return rust_schedule(frame as u64);
        }
        // 16 = WAIT: rsi = 子槽号 → rax = 退出码; 事件未到则阻塞等唤醒
        if f.rax == 16 {
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let child = f.rsi as usize;
            if let Some(code) = (*s).take_exitev(child) {
                f.rax = code as u64;
                return 0;
            }
            (*s).block_cur();
            f.rax = 0;
            return rust_schedule(frame as u64);
        }
        // 0 = SYS_READ (Linux ABI): rdi=fd rsi=buf rdx=len, 从 kbdrv 汇编队列取
        // 17/18 = BLKRD/BLKWR: rdi=令牌 rsi=lba rdx=扇区数 r8=缓冲 (MFS 等 ring3 文件系统用)
        // 缓冲是用户虚拟地址: 内核侧的 ATA 汇编用 rep insw/outsw 直接按该地址访存,
        // 必须先转成内核直映射地址, 否则会拿用户地址当内核指针用而页错误。
        if f.rax == 17 || f.rax == 18 {
            let op = f.rax;
            f.rax = if fb_cap_check(f.rdi as u32) {
                let cnt = if f.rdx > 8 { 8 } else { f.rdx } as u16;
                let uva = f.r8;
                let kva = if frame::DIRECT {
                    (uva + frame::DIRECT_BASE) as u64
                } else {
                    uva
                };
                let r = if op == 17 {
                    ata_drv_read(f.rsi, cnt, kva as *mut u8)
                } else {
                    ata_drv_write(f.rsi, cnt, kva as *const u8)
                };
                if r == 0 { 0 } else { u64::MAX }
            } else {
                u64::MAX
            };
            return 0;
        }
        // 非阻塞: 空则返回 0, 由调用方让出后重试 (汇编中断侧无唤醒钩子)
        if f.rax == 0 {
            let len = if f.rdx > 64 { 64 } else { f.rdx } as usize;
            let dst = f.rsi as *mut u8;
            f.rax = kb_take(dst, len) as u64;
            return 0;
        }
        // 1 = SYS_WRITE 的 Linux 兼容形态: fd1→行11, fd2→行14, fd3→行20, fd4→行21 (MFS),
        // fd5→行22 (网卡驱动服务), fd6→行23 (服务管理器), fd7→行24 (init),
        // fd8→行25 (内核诊断), fd9→行26 (svcmgr 诊断),
        // fd10→行27 / fd11→行28 / fd12→行29 (init 三阶段诊断),
        // fd13→行30 / fd14→行31 (快照客户端),
        // fd15→行32 (协议栈服务), fd19→行36 (激活进程), fd20→行37 (调试)
        // fd21→行38, fd22→行39 (调试)
        // [netdrv 调试] fd23→行18, fd24→行19, fd25→行26 (驱动 TX 探针专用, 避开 006 启动输出行)
        if f.rax == 1 && f.rdi >= 1 && f.rdi <= 26 {
            let row = match f.rdi {
                2 => 14,
                3 => 20,
                4 => 21,
                5 => 22,
                6 => 23,
                7 => 24,
                8 => 25,
                9 => 26,
                10 => 27,
                11 => 28,
                12 => 29,
                13 => 30,
                14 => 31,
                15 => 32,
                16 => 33,   // 包管理器下载进程 (规范 §3)
                17 => 34,   // 验证进程
                18 => 35,   // 解包进程
                19 => 36,   // 激活进程
                20 => 37,   // 调试 (netstack 专用)
                21 => 38,   // 调试
                22 => 39,   // 调试
                23 => 18,   // netdrv TX 收片日志 (行18 空闲)
                24 => 19,   // netdrv TX 心跳/TA/TB (行19 空闲)
                25 => 26,   // netdrv 启动探针 (行26 空闲)
                26 => 27,   // netdrv RX 寄存器探针 (行27 空闲)
                _ => 11,
            };
            let len = if f.rdx > 64 { 64 } else { f.rdx } as usize;
            let src = f.rsi as *const u8;
            let mut k = 0usize;
            while k < len {
                let ch = *src.add(k);
                fb_putchar(k as i32, row, ch, 0x00FF00);
                k += 1;
            }
            f.rax = len as u64;
            return 0;
        }
        // 11 = SYS_SPAWN: rsi = tmpfs 文件名 (12B), rdx = 参数指针, r8 = 参数长
        // 读 ELF 镜像装载为 ring3 任务, 参数压进程栈
        if f.rax == 11 {
            f.rax = if fb_cap_check(f.rdi as u32) {
                let mut name = [0u8; tmpfs::NAME_LEN];
                let src = f.rsi as *const u8;
                let mut k = 0usize;
                while k < tmpfs::NAME_LEN {
                    *(name.as_mut_ptr().add(k)) = *src.add(k);
                    k += 1;
                }
                // 参数: 用户内存 ≤64B
                let mut arg = [0u8; 64];
                let mut alen = if f.r8 > 64 { 64 } else { f.r8 } as usize;
                let asrc = f.rdx as *const u8;
                let mut k = 0usize;
                while k < alen {
                    *(arg.as_mut_ptr().add(k)) = *asrc.add(k);
                    k += 1;
                }
                match FS.open(&name) {
                    Some(h) => {
                        let binp = core::ptr::addr_of_mut!(SPAWN_BIN) as *mut u8;
                        let n = FS.read(h, 0, core::slice::from_raw_parts_mut(binp, tmpfs::FILE_CAP));
                        if n == 0 {
                            u64::MAX
                        } else {
                            spawn_elf_image(core::slice::from_raw_parts(binp, n), &arg[..alen], (*core::ptr::addr_of_mut!(SCHED)).cur_index())
                        }
                    }
                    None => u64::MAX,
                }
            } else {
                u64::MAX
            };
            return 0;
        }
        if f.rax == 4 {
            // 规范 N6: r10 = 随消息交出的能力槽 (0 = 不交出)
            // 规范 N10: 队列满时让出 CPU 并重试, 不返回错误
            if !ep_cap_check(f.rdi as u32) {
                f.rax = u64::MAX;
                return 0;
            }
            let len = if f.rdx > 48 { 48 } else { f.rdx };
            let tok = f.rdi as u32;
            let scap = f.r10 as u32;
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            loop {
                let r = unsafe { rust_ipc_send(tok, f.rsi as *const u8, len, scap) };
                if r == 0 {
                    f.rax = 0;
                    return 0;
                }
                if r != -1 {
                    // 端点无效 / 长度超限: 不可恢复
                    f.rax = u64::MAX;
                    return 0;
                }
                // 队列满: 登记为发送方等待者, 让出 CPU, 被唤醒后以失败返回,
                // 由调用方重试 (规范 N10: 让出 CPU 并重试)
                match unsafe { ep_channel(tok) } {
                    Some((c, _)) => {
                        let w = core::ptr::addr_of_mut!(CHAN_SEND_WAITER) as *mut usize;
                        *w.add(c) = (*s).cur_index();
                        (*s).block_cur();
                        f.rax = u64::MAX;
                        return rust_schedule(frame as u64);
                    }
                    None => {
                        f.rax = u64::MAX;
                        return 0;
                    }
                }
            }
        }
        // 5 = IPC_RECV: 按令牌路由到对应通道, 收到就拷给用户, 空了就登记等待并阻塞
        if f.rax == 5 {
            let cid = match unsafe { ep_channel(f.rdi as u32) } {
                Some((c, _)) => c,
                None => {
                    f.rax = u64::MAX;
                    return 0;
                }
            };
            let r = unsafe { ipc_recv_syscall(cid, f.rsi as *mut u8, f.rdx, f.r8) };
            if r == 0 {
                f.rax = 0;
                return 0;
            }
            // 通道空: 登记该通道的等待者, 阻塞, 切走。
            // [fix] 返回失败 (u64::MAX) 而非 0: 唤醒意味着"可能有消息"而非
            // "缓冲已填好"。返回 0 会让调用方拿到假成功 + 陈旧缓冲区,
            // 处理垃圾数据 (MFS 服务端的 EINVAL 应答即由此来)。
            // 调用方见到失败重试 recv, 此时消息在队列 → 真成功, 缓冲真填好。
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let w = core::ptr::addr_of_mut!(CHAN_WAITER) as *mut usize;
            *w.add(cid) = (*s).cur_index();
            (*s).block_cur();
            f.rax = u64::MAX;
            return rust_schedule(frame as u64);
        }
        // 29 = SYS_IPC_RECV_NB: 非阻塞收。通道空立即返回 u64::MAX, 不挂起。
        // init 规范 §5.3: READY 有超时, 用轮询+睡眠实现, 避免依赖阻塞恢复路径。
        if f.rax == syscall::SYS_IPC_RECV_NB {
            let cid = match unsafe { ep_channel(f.rdi as u32) } {
                Some((c, _)) => c,
                None => {
                    f.rax = u64::MAX;
                    return 0;
                }
            };
            let r = unsafe { ipc_recv_syscall(cid, f.rsi as *mut u8, f.rdx, f.r8) };
            if r == 0 && cid == 5 {
                // [debug] 通道5 收到消息计数 (行42, 2 位十六进制)
                unsafe {
                    static mut C5N: u32 = 0;
                    C5N = (C5N + 1) % 1000;
                    fb_putchar(0, 42, b'0' + (C5N / 100) as u8, 0x00FFFF);
                    fb_putchar(1, 42, b'0' + ((C5N / 10) % 10) as u8, 0x00FFFF);
                    fb_putchar(2, 42, b'0' + (C5N % 10) as u8, 0x00FFFF);
                }
            }
            f.rax = if r == 0 { 0 } else { u64::MAX };
            return 0;
        }
        // 12 = YIELD: 主动让出 CPU
        if f.rax == 12 {
            f.rax = 0;
            return rust_schedule(frame as u64);
        }
        // 15 = BRK: rsi = 请求字节数 (rdi=能力令牌的既有约定);
        // MFS 的 Linux 风格桩把首参放 rdi 且 rsi=0, 两者兼容
        if f.rax == 15 {
            let req = if f.rsi != 0 { f.rsi } else { f.rdi };
            let want = if req > USER_BRK_MAX { USER_BRK_MAX } else { req };
            let want = (want + 15) & !15u64;
            let brk = core::ptr::addr_of_mut!(USER_BRK);
            if want == 0 || *brk + want > USER_BRK_END {
                f.rax = u64::MAX;
                return 0;
            }
            let p = *brk;
            // 区域清零 (恒等或直映射) + 放行为用户可写
            let kv = if frame::DIRECT {
                (p + frame::DIRECT_BASE) as *mut u8
            } else {
                p as *mut u8
            };
            core::ptr::write_bytes(kv, 0, want as usize);
            let mut a = p & !0x1F_FFFFu64;
            while a < p + want {
                patch_user_region(a);
                a += 0x20_0000;
            }
            *brk += want;
            f.rax = p;
            return 0;
        }
        // 14 = SLEEP: rsi = 延迟 (tick, 100Hz), 到点由 tick 钩子唤醒
        if f.rax == 14 {
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let delay = if f.rsi > 6000 { 6000 } else { f.rsi };
            let now = tick_now() as u64;
            if (*s).sleep_push((*s).cur_index(), now + delay) {
                (*s).block_cur();
                f.rax = 0;
                return rust_schedule(frame as u64);
            }
            f.rax = u64::MAX; // 睡眠表满
            return 0;
        }
        // 6/7/8 = 文件打开/写/读: 文件令牌 = grant(CAP_VMO, 文件号)
        if f.rax == 6 {
            // OPEN: rdi=调用方任一有效令牌, rsi=名字指针 → rax=新文件令牌
            f.rax = if fb_cap_check(f.rdi as u32) {
                let mut name = [0u8; tmpfs::NAME_LEN];
                let src = f.rsi as *const u8;
                let mut k = 0usize;
                while k < tmpfs::NAME_LEN {
                    *(name.as_mut_ptr().add(k)) = *src.add(k);
                    k += 1;
                }
                match FS.open(&name) {
                    Some(h) => {
                        let tok = rust_cap_grant(syscall::CAP_FRAMEBUF, h as u32);
                        // 记归属: 调用任务退出时随 reap 整批回收
                        if tok != capability::NO_SLOT {
                            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
                            capacct_note(tok, (*s).cur_index() as u8);
                        }
                        tok as u64
                    }
                    None => u64::MAX,
                }
            } else {
                u64::MAX
            };
            return 0;
        }
        if f.rax == 7 || f.rax == 8 {
            // WRF/RDF: rdi=文件令牌 rsi=用户缓冲 rdx=长度
            let fid = match (unsafe {
                let c: *mut Option<capability::CSpace> = core::ptr::addr_of_mut!(CAPS);
                match (*c).as_mut() {
                    Some(cs) => cs.lookup(f.rdi as u32),
                    None => None,
                }
            }) {
                Some((t, fid)) if t == syscall::CAP_FRAMEBUF => fid as usize,
                _ => {
                    f.rax = u64::MAX;
                    return 0;
                }
            };
            let len = if f.rdx > 64 { 64 } else { f.rdx } as usize;
            if f.rax == 7 {
                let mut tmp = [0u8; 64];
                let src = f.rsi as *const u8;
                let mut k = 0usize;
                while k < len {
                    *(tmp.as_mut_ptr().add(k)) = *src.add(k);
                    k += 1;
                }
                let sl = core::slice::from_raw_parts(tmp.as_ptr(), len);
                f.rax = FS.write(fid, 0, sl) as u64;
            } else {
                let mut tmp = [0u8; 64];
                let n = FS.read(fid, 0, &mut tmp);
                let dst = f.rsi as *mut u8;
                let mut k = 0usize;
                while k < n {
                    *dst.add(k) = *(tmp.as_ptr().add(k));
                    k += 1;
                }
                f.rax = n as u64;
            }
            return 0;
        }
        // 3 = SYS_IO_READ: rsi=port, rdx=size(1/2/4) → rax=value
        if f.rax == syscall::SYS_IO_READ {
            let port = f.rsi as u16;
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let me = (*s).cur_index() as u8;
            if task_has_ioport(me) == 0 || hw_range_allows(HW_RANGE_GROUP, port) == 0 {
                f.rax = u64::MAX;
                return 0;
            }
            let size = f.rdx as u32;
            // [fix netdrv] 按宽度分派到 inb/inw/inl, 避免 8 位寄存器用 inl 被 QEMU 拒绝
            let val: u64 = match size {
                1 => (unsafe { io_inb(port) }) as u64,
                2 => (unsafe { io_inw(port) }) as u64,
                4 => (unsafe { port_inl(port) }) as u64,
                _ => { f.rax = u64::MAX; return 0; }
            };
            f.rax = val;
            return 0;
        }
        // 19 = SYS_IO_WRITE: rsi=port, rdx=size, r10=value → rax=0
        if f.rax == syscall::SYS_IO_WRITE {
            let port = f.rsi as u16;
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let me = (*s).cur_index() as u8;
            if task_has_ioport(me) == 0 || hw_range_allows(HW_RANGE_GROUP, port) == 0 {
                f.rax = u64::MAX;
                return 0;
            }
            let size = f.rdx as u32;
            let value = f.r10 as u32;
            // [fix netdrv] 按宽度分派到 outb/outw/outl
            match size {
                1 => unsafe { io_outb(port, value & 0xFF) },
                2 => unsafe { io_outw(port, value & 0xFFFF) },
                4 => unsafe { port_outl(port, value) },
                _ => { f.rax = u64::MAX; return 0; }
            }
            f.rax = 0;
            return 0;
        }
        // 20 = SYS_PCI_READ: rsi=bus, rdx=slot, r10=func, r8=off → rax=value
        // 21 = SYS_PCI_WRITE: 同上, r9=value
        // 规范 N1: PCI 配置空间访问是内核能力, 内核代读; 能力判定看调用任务
        if f.rax == syscall::SYS_PCI_READ || f.rax == syscall::SYS_PCI_WRITE {
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let me = (*s).cur_index() as u8;
            if task_has_ioport(me) == 0 {
                f.rax = u64::MAX;
                return 0;
            }
            let bus = f.rsi as u8;
            let slot = f.rdx as u8;
            let func = f.r10 as u8;
            let off = f.r8 as u8;
            let addr = (1u32 << 31) | ((bus as u32) << 16) | ((slot as u32) << 11) |
                       ((func as u32) << 8) | (off as u32 & 0xFC);
            unsafe {
                port_outl(0x0CF8, addr);
                if f.rax == syscall::SYS_PCI_READ {
                    f.rax = port_inl(0x0CFC) as u64;
                } else {
                    port_outl(0x0CFC, f.r9 as u32);
                    f.rax = 0;
                }
            }
            return 0;
        }
        // 27 = SYS_CAP_GET: rdi=用途编号 → rax=能力令牌
        // 用途: 1 = 网卡硬件能力(I/O 端口 + DMA), 2 = 帧通道端点
        // 规范 §7.8: 按最小权限发放, 驱动服务不持协议栈/应用的能力
        if f.rax == syscall::SYS_CAP_GET {
            let role = f.rdi as u32;
            // 硬件能力句柄固定为 1 (网卡驱动服务), 端点令牌取自 C 侧
            let tok = match role {
                1 => 1,
                2 => netdrv_ep_cap(),
                5 => netstack_ep(),   // 驱动侧取 TX 通道端点
                6 => netstack_ep(),   // 协议栈侧取 TX 通道端点
                11 => netstack_sock_main(), // 应用取协议栈 socket 主端点 (客户端通道)
                14 => ns_srv_ep(),          // netstack 取服务端通道端点
                12 => dl_ep(),        // 验证进程取下载进程端点
                13 => unpack_ep(),   // 验证/解包进程端点 (收发数据) (同一通道另一端)
                15 => act_ep(),       // 激活进程取解包进程端点 (规范 §3 四进程链)
                7 => netdrv_ep_cap(), // 协议栈侧取 RX 通道端点
                3 => init_spawn_cap(),
                4 => init_ready_ep(),
                10 => init_fs_ready_ep(),
                8 => init_req_ep(),
                9 => init_task_cap(),
                _ => 0,
            };
            // 令牌必须真的存在 (能力槽有效), 否则拒绝
            f.rax = if tok != 0 && tok != capability::NO_SLOT { tok as u64 } else { u64::MAX };
            return 0;
        }
        // 28 = SYS_EP_CREATE: 规范 N5 按需创建端点与通道 → rax=新端点令牌
        if f.rax == syscall::SYS_EP_CREATE {
            f.rax = unsafe { rust_ep_create(f.rdi as u32) } as u64;
            return 0;
        }
        // 22/23/24 = DMA_ALLOC / DMA_ADDR / DMA_FREE
        // 规范 N4: 内核划出专用 DMA 区, 驱动服务拿物理地址写网卡描述符
        if f.rax == syscall::SYS_DMA_ALLOC {
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            if task_has_ioport((*s).cur_index() as u8) == 0 { f.rax = u64::MAX; return 0; }
            f.rax = rust_dma_alloc(f.rsi) as u64;
            return 0;
        }
        if f.rax == syscall::SYS_DMA_ADDR {
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            if task_has_ioport((*s).cur_index() as u8) == 0 { f.rax = u64::MAX; return 0; }
            f.rax = rust_dma_addr(f.rsi as i32, f.rdx as *mut u64) as u64;
            return 0;
        }
        if f.rax == syscall::SYS_DMA_FREE {
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            if task_has_ioport((*s).cur_index() as u8) == 0 { f.rax = u64::MAX; return 0; }
            f.rax = rust_dma_free(f.rsi as i32) as u64;
            return 0;
        }
        // 25 = SYS_TASK_TERM: rdi=TASK cap, rsi=任务槽号 → rax=0
        // 规范 I3: init 能终止它启动的任务
        if f.rax == syscall::SYS_TASK_TERM {
            if !task_cap_check(f.rdi as u32) { f.rax = u64::MAX; return 0; }
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let target = f.rsi as usize;
            // 只能终止自己的子任务, 不能终止自己
            let me = (*s).cur_index();
            if target == me || (*s).parent_of(target) != Some(me) {
                f.rax = u64::MAX;
                return 0;
            }
            (*s).kill(target);
            f.rax = 0;
            return 0;
        }
        // 26 = SYS_TASK_WAIT: rdi=TASK cap, rsi=子槽号, rdx=out[1](退出码) → rax=0
        // 规范 I2: 任务退出通知, 父任务可取退出码
        if f.rax == syscall::SYS_TASK_WAIT {
            if !task_cap_check(f.rdi as u32) { f.rax = u64::MAX; return 0; }
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let child = f.rsi as usize;
            let me = (*s).cur_index();
            if (*s).parent_of(child) != Some(me) {
                f.rax = u64::MAX;
                return 0;
            }
            if let Some(code) = (*s).take_exitev(child) {
                if f.rdx != 0 {
                    let out = f.rdx as *mut u8;
                    core::ptr::write_volatile(out, code);
                }
                f.rax = 0;
                return 0;
            }
            // 还没退出: 登记等待, 阻塞
            (*s).block_cur();
            f.rax = 0;
            return rust_schedule(frame as u64);
        }
        // 61 = SYS_SHUTDOWN / 62 = SYS_REBOOT: init §7 关机/重启 (仅 init 可用)
        if f.rax == syscall::SYS_SHUTDOWN || f.rax == syscall::SYS_REBOOT {
            let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
            let me = (*s).cur_index();
            if me != INIT_TASK_IDX {
                f.rax = u64::MAX; // 只有 init 能关机/重启
                return 0;
            }
            if f.rax == syscall::SYS_SHUTDOWN {
                // 关机: 关中断后 halt
                unsafe {
                    core::arch::asm!("cli; hlt", options(nostack));
                }
            } else {
                // 重启: 故意触发三重故障 (加载坏 IDT → #GP → #DF → #DF → 复位)
                unsafe {
                    let bad_idt: [u8; 10] = [0xff, 0xff, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00];
                    core::arch::asm!(
                        "cli",
                        "lidt [rdi]",
                        in("rdi") bad_idt.as_ptr(),
                        options(nostack)
                    );
                }
            }
            f.rax = 0;
            return 0;
        }
        let mut fb = syscall::Framebuffer {
            base: FB_BASE,
            scan: FB_SCAN,
            w: FB_W,
            h: FB_H,
        };
        syscall::dispatch(f, fb_cap_check, &mut fb);
        0
    }
}

unsafe fn draw_count(col: i32, row: i32, v: u32, color: u32) {
    for x in 0..27i32 {
        for y in 0..16i32 {
            fb_putpixel(col * 9 + x, row * 17 + y, 0x000000);
        }
    }
    fb_putchar(col, row, b'0' + ((v / 100) % 10) as u8, color);
    fb_putchar(col + 1, row, b'0' + ((v / 10) % 10) as u8, color);
    fb_putchar(col + 2, row, b'0' + (v % 10) as u8, color);
}

// 线程体只做计数+自旋, 所有渲染收归 pit_tick 上下文, 避免多点位画屏打架
extern "C" fn thread_alpha() -> ! {
    loop {
        unsafe {
            CNT_A = CNT_A.wrapping_add(1);
        }
        for _ in 0..500000 {
            core::hint::spin_loop();
        }
    }
}

extern "C" fn thread_beta() -> ! {
    loop {
        unsafe {
            CNT_B = CNT_B.wrapping_add(1);
        }
        for _ in 0..500000 {
            core::hint::spin_loop();
        }
    }
}

// IPC 服务线程: 从通道收消息, 往返一次计一次数
static mut STACK_C: [u8; 16384] = [0; 16384];
static mut IPC_COUNT: u32 = 0;
static mut IPC_SCRATCH: [u8; 64] = [0; 64];
// MFS 网关: 服务端通道 / 客户端通道 / 在途请求标记 / 服务端任务号
static mut MFS_SRV_CID: usize = usize::MAX;
static mut MFS_CLI_CID: usize = usize::MAX;
static mut MFS_U6_CID: usize = usize::MAX;
static mut MFS_PKG_CID: usize = usize::MAX;
static mut MFS_INFLIGHT: usize = usize::MAX;
static mut MFS_U6_TOK: u32 = 0;
// netstack socket 主端点: 同 MFS 一样拆成客户端/服务端两条通道 + 网关,
// 避免 dl_main 发完请求立即收时读到自己的回显。
static mut NS_SRV_CID: usize = usize::MAX;
static mut NS_CLI_CID: usize = usize::MAX;
static mut NS_INFLIGHT: usize = usize::MAX;
static mut INIT_TASK_IDX: usize = usize::MAX; // init 任务槽号 (关机/重启权限校验)
static mut CHAN_WAITER: [usize; NCHAN] = [usize::MAX; NCHAN]; // 每通道一个阻塞等待者
// 规范 N10: 发送方队列满时让出 CPU 并重试 —— 每通道一个阻塞发送者,
// 接收方消费消息时唤醒, 避免忙等。
static mut CHAN_SEND_WAITER: [usize; NCHAN] = [usize::MAX; NCHAN];
// 规范 N5: 动态端点位图 —— 标记哪些通道已存在端点能力,
// SYS_EP_CREATE 只从空闲通道分配。
static mut EP_CH_USED: [bool; NCHAN] = [false; NCHAN];

// fs 监视线程: 读 LOG 文件首字节上屏第 9 行, 爬升 = 用户写→内核存→内核读 全通
static mut STACK_D: [u8; 16384] = [0; 16384];

extern "C" fn thread_fswatch() -> ! {
    loop {
        unsafe {
            let mut b = [0u8; 1];
            let n = FS.read(0, 0, &mut b);
            if n == 1 {
                draw_count(7, 9, b[0] as u32, 0xFFFFFF);
            }
        }
        for _ in 0..300000 {
            core::hint::spin_loop();
        }
    }
}

extern "C" fn thread_ipc() -> ! {
    loop {
        unsafe {
            let mut len_out: u64 = 0;
            let mut cap_out: u32 = 0;
            let r = rust_ipc_recv(
                IPC_SCRATCH.as_mut_ptr(),
                &mut len_out,
                &mut cap_out,
            );
            if r == 0 {
                IPC_COUNT += 1;
                draw_count(3, 8, IPC_COUNT, 0xFF00FF);
            } else {
                // 通道空: 阻塞自己, 载荷一发消息就被唤醒
                let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
                CHAN_WAITER[0] = (*s).cur_index();
                (*s).block_cur();
            }
        }
        for _ in 0..100000 {
            core::hint::spin_loop();
        }
    }
}

// kernel_main 里 enable_interrupts 之前调一次
#[no_mangle]
pub extern "C" fn rust_tasks_init() -> i32 {
    unsafe {
        // 能力系统上线, 发两把钥匙: 帧缓冲(VMO) + IPC 端点(ENDPOINT)
        rust_cap_init();
        capacct_init(); // [test] C 侧归属账本随能力系统一起上线
        // 令牌统一放 C 侧: Rust static mut 的写入在本内核不可靠 (读回 0)
        let tok = rust_cap_grant(syscall::CAP_FRAMEBUF, 0);
        payload_token_set(tok);
        let ep0 = rust_cap_grant(capability::CAP_ENDPOINT, 0);
        payload_ep0_set(ep0);
        let p2 = rust_cap_grant(syscall::CAP_FRAMEBUF, 0);
        payload2_token_set(p2);
        // VFS 翻译器两件套: 服务与客户端的过门钥匙 + 通道 1/2 端点
        let p3 = rust_cap_grant(syscall::CAP_FRAMEBUF, 0);
        payload3_token_set(p3);
        let p4 = rust_cap_grant(syscall::CAP_FRAMEBUF, 0);
        mfs_cap_set(p4);
        let eq = rust_cap_grant(capability::CAP_ENDPOINT, 1);
        payload_ep_q_set(eq);
        let er = rust_cap_grant(capability::CAP_ENDPOINT, 2);
        payload_ep_r_set(er);
        // init 引导链 (规范 I4/I5): SYS_SPAWN 能力。
        // 用 CAP_FRAMEBUF 类型, SYS_SPAWN 的 fb_cap_check 接受它。
        // READY 端点在 IPC 通道初始化之后创建（见下方）。
        init_spawn_cap_set(rust_cap_grant(syscall::CAP_FRAMEBUF, 0));
        // 网卡驱动服务 (网络规范 N1/N2/N4): 发一块硬件能力
        //   端口区间: PCI 配置口 0x0CF8/0x0CFC + RTL8139 BAR0 0xC000-0xC0FF
        //   两者地址不连续, 用范围表登记; 范围之外的端口一律拒绝 (默认拒绝)
        // 权限分离 (规范 §7.8): 驱动服务只持硬件能力, 不持协议栈/应用的能力
        let netdrv_io = {
            // 端口区间: PCI 配置口 0x0CF8/0x0CFC + RTL8139 BAR0 0xC000-0xC0FF
            // 两者地址不连续, 登记成三个相邻区间 → 组 id 3
            let first = hw_range_add(0x0CF8, 0xFFFF) >> 16;
            hw_range_add(0x0CFC, 0xFFFF);
            hw_range_add(0xC000, 0xFF00);
            let rid = (first << 16) | 3;
            // 句柄 1 = 第一组端口范围; 句柄表登记后内核按范围放行
            let h = core::ptr::addr_of_mut!(HW_CAP_USED) as *mut bool;
            let r = core::ptr::addr_of_mut!(HW_CAP_RANGE) as *mut u32;
            let mut hi = 0usize;
            while hi < NHWCAP {
                if !*h.add(hi) {
                    *h.add(hi) = true;
                    *r.add(hi) = rid;
                    break;
                }
                hi += 1;
            }
            (hi + 1) as u32
        };
        hwcap_set_io(netdrv_io);
        // 帧通道端点: 驱动→协议栈 方向 (网络规范 4.2)
        let netdrv_ep = rust_cap_grant(capability::CAP_ENDPOINT, 3);
        netdrv_ep_set(netdrv_ep);
        // 帧通道端点: 协议栈→驱动 方向 (网络规范 4.2 的第二条单向通道)
        let netstack_ep = rust_cap_grant(capability::CAP_ENDPOINT, 4);
        netstack_ep_set(netstack_ep);

        // [fix] 通道初始化 + 固定通道(0..4)标记必须先于任何动态 rust_ep_create:
        // 否则动态端点落到 0..3, 与 ep0/eq/er(任务A/翻译器)及帧通道(3/4)冲突;
        // 且 rust_ipc_channel_init 会清 EP_CH_USED 位图, 事后补标记无效。
        rust_ipc_channel_init();
        {
            let used = core::ptr::addr_of_mut!(EP_CH_USED) as *mut bool;
            *used.add(0) = true;
            *used.add(1) = true;
            *used.add(2) = true;
            *used.add(3) = true;
            *used.add(4) = true;
        }
        // 包管理器端点 (规范 §3): 应用取协议栈 socket 主端点 (role 11),
        // 验证进程取下载进程端点 (role 12), 解包/验证收发端点 (role 13)
        // netstack socket 主端点拆成两条通道 + 网关 (同 MFS):
        //   role 11 → 客户端通道 (dl_main 发请求)
        //   role 14 → 服务端通道 (netstack 收请求, 回发应答到客户端通道)
        let ns_cli = rust_ep_create(0);
        let ns_srv = rust_ep_create(0);
        netstack_sock_main_set(ns_cli);
        {
            let cli_cid = match caps_opt() {
                Some(c) => match (*c).lookup(ns_cli) {
                    Some((_t, id)) => id as usize,
                    None => usize::MAX,
                },
                None => usize::MAX,
            };
            let srv_cid = match caps_opt() {
                Some(c) => match (*c).lookup(ns_srv) {
                    Some((_t, id)) => id as usize,
                    None => usize::MAX,
                },
                None => usize::MAX,
            };
            if cli_cid != usize::MAX && srv_cid != usize::MAX {
                NS_SRV_CID = srv_cid;
                NS_CLI_CID = cli_cid;
                // [fix] 必须把服务端令牌登记到 C 侧, 否则 role 14 返回 0,
                // netstack 取不到主端点会打印 NS NO MAIN EP 并退出
                ns_srv_ep_set(ns_srv);
                // 把服务端令牌写进 netstack 的令牌页 (0x3FF010), 供其取用
                unsafe {
                    let tok_page = 0x3ff010usize as *mut u32;
                    *tok_page = ns_srv;
                }
            }
        }
        dl_ep_set(rust_ep_create(0));
        unpack_ep_set(rust_ep_create(0));
        // 激活进程端点 (规范 §3: 解包→激活 控制链, act_ep 由 unpack 发 act 收)
        act_ep_set(rust_ep_create(0));
        // 驱动服务专用堆: 从 0x3000000 起 (与用户通用堆分开, 便于回收)
        let nb: *mut u64 = core::ptr::addr_of_mut!(NETDRV_BRK_BASE);
        *nb = 0x0300_0000;
        // [fix] rust_ipc_channel_init 已上移到动态创建之前, 此处不再重复调用
        // 规范 N5: 既有固定通道 0/1/2 已存在端点能力, 标记为已占用,
        // 动态创建从通道 5 开始。帧通道两条单向通道占 3/4, 必须一并标记,
        // 否则动态端点会落到 4 上, 与协议栈帧通道共用队列互相吞消息。
        {
            let used = core::ptr::addr_of_mut!(EP_CH_USED) as *mut bool;
            *used.add(0) = true;
            *used.add(1) = true;
            *used.add(2) = true;
            *used.add(3) = true;
            *used.add(4) = true;
        }
        // init 的 fs READY 端点 (规范 §4: 引导表第 1 项 fs 先就绪)
        // 内核直接 spawn mfs.bin, 就绪后由内核向此端点发 READY,
        // init 据此判定 fs 已就绪, 再启动 svcmgr。
        init_fs_ready_ep_set(rust_ep_create(0));
        // init 的 READY 端点 (规范 I5): 动态创建一条通道, 令牌经 SYS_CAP_GET(4)
        // 交给 init, 也写进 svcmgr 令牌页让其回送 READY。
        init_ready_ep_set(rust_ep_create(0));
        // init 的请求端点 (svcmgr→init: START/STOP 转发, 规范 init §2)
        init_req_ep_set(rust_ep_create(0));
        // init 的 TASK 能力 (规范 I3: init 能终止它启动的任务, SYS_TASK_TERM 需要)
        init_task_cap_set(rust_cap_grant(capability::CAP_TASK, 0));
        // MFS 文件系统服务的 IPC 端点 (规范 init §4: fs 在引导表内, 常驻服务)。
        // 请求与应答必须分开, 否则挤在同一个 FIFO 里会互相吃掉:
        //   通道 S = 服务端收请求 (mfs.bin 从 0x3FF008 读令牌, 并往同一令牌回包)
        //   通道 C = shell 客户端收应答 (令牌页 0x3FF00C)
        //   通道 D = userland6 快照演示客户端收应答 (令牌页 0x3FF010)
        // rust_ipc_send 里的网关负责在 S/C/D 之间搬运, 详见那段注释。
        {
            let e = rust_ep_create(0);
            if e != 0 {
                let scid = match caps_opt() {
                    Some(c) => match (*c).lookup(e) {
                        Some((_t, id)) => id as usize,
                        None => usize::MAX,
                    },
                    None => usize::MAX,
                };
                let e2 = rust_ep_create(0);
                let ccid = match caps_opt() {
                    Some(c) => match (*c).lookup(e2) {
                        Some((_t, id)) => id as usize,
                        None => usize::MAX,
                    },
                    None => usize::MAX,
                };
                let e3 = rust_ep_create(0);
                let u6cid = match caps_opt() {
                    Some(c) => match (*c).lookup(e3) {
                        Some((_t, id)) => id as usize,
                        None => usize::MAX,
                    },
                    None => usize::MAX,
                };
                if scid != usize::MAX && ccid != usize::MAX && u6cid != usize::MAX {
                    mfs_ep_srv_set(e);
                    mfs_ep_cli_set(e2);
                    MFS_U6_TOK = e3;
                    // [fix] 通道号写 C 侧 (跨函数读取可靠)
                    mfs_srv_cid_set(scid as u32);
                    mfs_cli_cid_set(ccid as u32);
                    mfs_u6_cid_set(u6cid as u32);
                    // [89 轮] 包管理器链专用客户端通道 (应答隔离:
                    // userland6 快照演示与 unpack/act 共用 U6 通道时
                    // 应答在共享 FIFO 交错串户)
                    let e4 = rust_ep_create(0);
                    let pkcid = match caps_opt() {
                        Some(c) => match (*c).lookup(e4) {
                            Some((_t, id)) => id as usize,
                            None => usize::MAX,
                        },
                        None => usize::MAX,
                    };
                    mfs_pkg_cli_set(e4);
                    mfs_pkg_cid_set(pkcid as u32);   // [fix] 通道号 (非令牌!): 网关匹配 cid0 用
                    MFS_PKG_CID = pkcid;
                }
            }
        }
        vmo_init(); // 共享内存池上线
        // 帧缓冲参数从 bootboot 抄 (fb_ptr@0x28, scanline/width/height)
        let bb = &*(0xffff_ffff_ffe0_0000usize as *const u8);
        let p = bb as *const u8;
        FB_BASE = core::ptr::read_unaligned(p.add(0x28) as *const u64);
        FB_SCAN = core::ptr::read_unaligned(p.add(0x3C) as *const u32) as u64;
        FB_W = core::ptr::read_unaligned(p.add(0x34) as *const u32) as i64;
        FB_H = core::ptr::read_unaligned(p.add(0x38) as *const u32) as i64;

        let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
        (*s).adopt_current(); // 现在跑着的 kernel_main/shell 是任务 0
        spawn_mfs_app(); // ring3 MFS 服务
        spawn_netdrv_app(); // ring3 网卡驱动服务 (网络规范 §2)
        spawn_netstack_app(); // ring3 协议栈服务 (网络规范 §2, 依赖帧通道)
        spawn_dl_app(); // 包管理器下载进程 (规范 §3: 只取数据, 不写 store)
        spawn_vf_app(); // 包管理器验证进程 (规范 §3: 只校验哈希)
        spawn_unpack_app(); // 包管理器解包进程 (规范 §3: 唯一写 store)
        spawn_act_app(); // 激活进程 (规范 §4.2/§3): 等解包完成触发, 不占 MFS 在途
        let sa = core::ptr::addr_of_mut!(STACK_A) as u64 + 16384;
        let sb = core::ptr::addr_of_mut!(STACK_B) as u64 + 16384;
        let a = (*s).spawn(thread_alpha as u64, sa);
        let b = (*s).spawn(thread_beta as u64, sb);
        let sc = core::ptr::addr_of_mut!(STACK_C) as u64 + 16384;
        let d = (*s).spawn(thread_ipc as u64, sc);
        let sd = core::ptr::addr_of_mut!(STACK_D) as u64 + 16384;
        let e5 = (*s).spawn(thread_fswatch as u64, sd);
        let ue = userland::user_payload_start as u64;
        let us = core::ptr::addr_of!(user_stack_top) as u64;
        let c = (*s).spawn_user(ue, us);
        let u2 = userland2::user2_start as u64;
        let c2 = (*s).spawn_user(u2, userland2::stack_top());
        // ELF 任务: 镜像先落 tmpfs 文件 "init", 再从文件读回解析装载
        // —— 打通 文件系统 → ELF 解析 → ring3 进程 的完整链路
        static mut ELF_IMG: [u8; 16384] = [0; 16384];
        static mut ELF_SEG: [u8; 0x1000] = [0; 0x1000];
        static mut ELF_STACK: [u8; 4096] = [0; 4096];
        let img = core::ptr::addr_of_mut!(ELF_IMG) as *mut u8;
        let seg_base = core::ptr::addr_of_mut!(ELF_SEG) as u64;
        // 段虚拟基址 = 段实际地址, 装载即按恒等地址拷贝, 无需额外建页
        let img_len = elfprog::build_image(core::slice::from_raw_parts_mut(img, 16384), seg_base);
        // 1) 镜像落盘
        let fh = match FS.open(b"init") {
            Some(h) => h,
            None => return -4,
        };
        if FS.write(fh, 0, core::slice::from_raw_parts(img, img_len)) != img_len {
            return -4;
        }
        // 用户程序一: hello —— 纯汇编 uapp/hello.asm (NASM -f bin), fd2 → 行 14
        static mut HELLO_IMG: [u8; 256] = [0; 256];
        let hp = core::ptr::addr_of_mut!(HELLO_IMG) as *mut u8;
        let hn = elfprog::build_image_code(
            core::slice::from_raw_parts_mut(hp, 256),
            0x0040_0000,
            include_bytes!("uapp/hello.bin"),
        );
        let hh = match FS.open(b"hello") {
            Some(h) => h,
            None => return -4,
        };
        if FS.write(hh, 0, core::slice::from_raw_parts(hp, hn)) != hn {
            return -4;
        }
        // 用户程序二: argv —— 纯汇编 uapp/argv.asm, 读参数块 write(fd3) → 行 20;
        // kernel_main 与 shell `run argv <词>` 均可端到端验证参数链路
        static mut ARGV_IMG: [u8; 256] = [0; 256];
        let vp = core::ptr::addr_of_mut!(ARGV_IMG) as *mut u8;
        let vn = elfprog::build_image_code(
            core::slice::from_raw_parts_mut(vp, 256),
            0x0040_0000,
            include_bytes!("uapp/argv.bin"),
        );
        let vh = match FS.open(b"argv") {
            Some(h) => h,
            None => return -4,
        };
        if FS.write(vh, 0, core::slice::from_raw_parts(vp, vn)) != vn {
            return -4;
        }
        // 2) 从文件读回, 解析并装载
        let bin_len = FS.read(fh, 0, core::slice::from_raw_parts_mut(img, 16384));
        let elf_entry = elfprog::load(core::slice::from_raw_parts(img, bin_len), |va, bytes, _| {
            core::ptr::copy_nonoverlapping(bytes.as_ptr(), va as *mut u8, bytes.len());
            Ok(())
        });
        let elf_entry = match elf_entry {
            Ok(e) => e,
            Err(_) => return -2,
        };
        let elf_stack_top = core::ptr::addr_of_mut!(ELF_STACK) as u64 + 4096;
        let c3 = (*s).spawn_user(elf_entry, elf_stack_top);
        if c3.is_none() {
            return -3;
        }
        // VFS 翻译器服务 + 客户端: ring3 经通道 1/2 做 OPEN/WRITE/READ 往返
        let sv = (*s).spawn_user(userland3::srv_start as u64, userland3::stack_top());
        let cl = (*s).spawn_user(userland4::cli_start as u64, userland4::stack_top());
        if sv.is_none() || cl.is_none() {
            return -5;
        }
        // 键盘回显: SYS_READ 阻塞读, 有键唤醒
        let ec = (*s).spawn_user(userland5::echo_start as u64, userland5::stack_top());
        if ec.is_none() {
            return -6;
        }
        // 快照命令客户端 (1.0 scope 第 3 项): 经 IPC 向 MFS 服务发 MFS_IPC_SNAP_*
        let sn = (*s).spawn_user(userland6::snap_start as u64, userland6::stack_top());
        if sn.is_none() {
            return -7;
        }
        if a.is_none() || b.is_none() || c.is_none() || d.is_none() || e5.is_none() || c2.is_none()
        {
            return -1;
        }
        // 每任务一条独立中断栈, 调度切换时写 TSS.RSP0 — ring3 帧不再互相踩
        // 每任务一条独立中断栈: 按槽位固定映射, 运行期任何时刻 spawn 都能补配
        for i in 0..(*s).n {
            (*s).set_irq_top(i, irq_top_for(i));
        }
        // 直映射已上线, 页表修补在 Rust 里做
        patch_user_region(ue);
        patch_user_region(us);
        patch_user_region(seg_base);
        patch_user_region(elf_stack_top - 4096);
        // argv 端到端: 与 ELF 初始 spawn 完全同上下文 (enable 前直接装载),
        // 参数 "WORLD" 走栈页参数块, 程序 write(fd3) 画到行 20
        spawn_elf_image(core::slice::from_raw_parts(vp, vn), b"WORLD", usize::MAX);
        // 规范 N5/N6 运行时自检: 动态端点 + 能力随 IPC 传递环回
        spawn_probe_ipc_app();
        // 规范 I1/I6: 内核拉起 init（Rust 用户态引导程序）。
        // init.bin 是位置无关平坦二进制, 用与 hello/argv 相同的 ELF 包装
        // 走 tmpfs → ELF 解析 → ring3 装载链路, 不依赖 .bss。
        {
            static mut INIT_IMG: [u8; 16384] = [0; 16384];
            let ip = core::ptr::addr_of_mut!(INIT_IMG) as *mut u8;
            let ilen = elfprog::build_image_code(
                core::slice::from_raw_parts_mut(ip, 16384),
                0x0040_0000,
                include_bytes!("init/init.bin"),
            );
            if ilen > 0 {
                // spawn_elf_image 直接从包装缓冲装载, 不读 tmpfs。
                let init_idx = spawn_elf_image(core::slice::from_raw_parts(ip, ilen), b"", usize::MAX);
                INIT_TASK_IDX = init_idx as usize;
                // 规范 §4: fs 是引导表第 1 项, 必须在 svcmgr 之前就绪。
                // mfs.bin 由内核直接 spawn (预编译平坦二进制, init 无法经
                // SYS_SPAWN 拉起), 内核在这里代它向 init 的 fs 端点发 READY。
                {
                    let tok = init_fs_ready_ep();
                    if tok != 0 {
                        if let Some((cid, _)) = unsafe { ep_channel(tok) } {
                            let mut req = [0u8; 48];
                            unsafe {
                                *(req.as_mut_ptr() as *mut u32) = 1u32; // op = READY
                            }
                            unsafe { chan_send_to(cid, &req, 0); }
                        }
                    }
                }
            }
            // 把 NASM 写的 svcmgr 包装成 tmpfs ELF，供 init 用 SYS_SPAWN 拉起。
            // READY 端点令牌由 svcmgr 自己经 SYS_CAP_GET(4) 取, 不再依赖固定令牌页。
            static mut SVC_IMG: [u8; 1024] = [0; 1024];
            let sp = core::ptr::addr_of_mut!(SVC_IMG) as *mut u8;
            let slen = elfprog::build_image_code(
                core::slice::from_raw_parts_mut(sp, 1024),
                0x0040_0000,
                include_bytes!("svcmgr/ring3.bin"),
            );
            if slen > 0 {
                let sh = match FS.open(b"svcmgr") {
                    Some(h) => h,
                    None => return -8,
                };
                if FS.write(sh, 0, core::slice::from_raw_parts(sp, slen)) != slen {
                    return -8;
                }
            }
        }
        0
    }
}

// pit_tick 取线程计数做单点渲染
#[no_mangle]
// pit_tick 每 tick 调 (kernel.c 首行), 计数 + 到点睡眠唤醒
#[no_mangle]
pub extern "C" fn rust_tick_hook() {
    unsafe {
        let t = core::ptr::addr_of_mut!(RUST_TICKS);
        *t += 1;
        let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
        (*s).sleep_wake(*t);
    }
}

// shell 的 run 命令入口: 按名装载 tmpfs ELF 为新任务, 返回槽号 (u64::MAX=败)
// dbg 标记: 0xC0=入口 0xC1=open 成功 0xCD=读到空 0xC3=装载完成 0xCE=open 败
#[no_mangle]
pub extern "C" fn rust_spawn_file(name: *const u8, arg: *const u8, arglen: u64) -> u64 {
    unsafe {
        let dbg = core::ptr::addr_of_mut!(SPAWN_DBG);
        *dbg = 0xC0;
        let mut nm = [0u8; tmpfs::NAME_LEN];
        let mut k = 0usize;
        // C 串语义: 首个 NUL 之后全按 0 填, 不把 cmd 缓冲的残渣带进文件名
        let mut nul = false;
        while k < tmpfs::NAME_LEN {
            let c = if nul { 0 } else { *name.add(k) };
            if c == 0 {
                nul = true;
            }
            *(nm.as_mut_ptr().add(k)) = c;
            k += 1;
        }
        let mut ab = [0u8; 64];
        let mut alen = if arglen > 64 { 64 } else { arglen as usize };
        // 参数同样按 C 串语义: 首个 NUL 截断
        let mut k = 0usize;
        while k < alen {
            let c = *arg.add(k);
            if c == 0 {
                alen = k;
                break;
            }
            *(ab.as_mut_ptr().add(k)) = c;
            k += 1;
        }
        match FS.open(&nm) {
            Some(h) => {
                *dbg = 0xC1;
                let binp = core::ptr::addr_of_mut!(SPAWN_BIN) as *mut u8;
                let n = FS.read(h, 0, core::slice::from_raw_parts_mut(binp, tmpfs::FILE_CAP));
                if n == 0 {
                    *dbg = 0xCD;
                    return u64::MAX;
                }
                *dbg = 0xC0 | (n as u32 & 0xFF); // 读到的长度低 8 位
                let r = spawn_elf_image(core::slice::from_raw_parts(binp, n), &ab[..alen], usize::MAX);
                *dbg = 0xC3;
                r
            }
            None => {
                *dbg = 0xCE;
                u64::MAX
            }
        }
    }
}

// pit_tick 取线程计数做单点渲染
#[no_mangle]
pub extern "C" fn rust_thread_counts(which: u32) -> u32 {
    unsafe {
        if which == 0 {
            CNT_A
        } else {
            CNT_B
        }
    }
}

// pit_tick 每 tick 调, 传当前现场位置, 返回下一个该跑的 rsp (0=不动)
#[no_mangle]
/// [fix] ring3 异常钩子 (MFS 规范 §2: 服务进程崩溃不得拖垮内核):
/// cs 低 2 位 = 3 → 用户态故障: 清算并杀死故障任务, 返回新 rsp 切下一任务;
/// ring0 故障返回 0 → 走原停机路径 (内核 bug 仍致命)。
/// 帧布局与 IRQ/syscall 同 (22 槽): cs 在 15 寄存器 + int_no + err 之后 (偏移 136)。
#[no_mangle]
pub extern "C" fn rust_fault_kill(frame: u64) -> u64 {
    let cs = unsafe { *(frame as *const u64).add(18) };  // 15 寄存器+int_no+err 后: rip=17, cs=18
    if cs & 3 == 0 {
        return 0; // ring0: 停机
    }
    unsafe {
        let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
        let me = (*s).cur_index();
        // 退出清算: 同 SYS_EXIT (能力级联回收 + 窗口归还 + 父退出事件)
        let mut dead: [u32; 16] = [0; 16];
        let n = capacct_reap(me as u8, dead.as_mut_ptr(), 16) as usize;
        let dp = dead.as_ptr();
        let mut k = 0usize;
        while k < n {
            rust_cap_revoke(*dp.add(k));
            k += 1;
        }
        (*s).exit_cur();
        let wt = core::ptr::addr_of_mut!(WINTAB) as *mut usize;
        let mut k = 0usize;
        while k < NW {
            if *wt.add(k) == me {
                *wt.add(k) = usize::MAX;
                break;
            }
            k += 1;
        }
        // 退出码 139 = 128+11 (SIGSEGV 惯例), 父 WAIT 可取
        (*s).child_exit(me, 139u8);
        if let Some(p) = (*s).parent_of(me) {
            (*s).wake(p);
        }
        // 控制台留痕: 故障任务 RIP/CR2 (定位用)
        // 全程裸指针写 (动态索引会触发裸机环境没有的 panic 边界检查)
        let rip = *(frame as *const u64).add(17);
        let cr2: u64;
        unsafe {
            core::arch::asm!("mov {}, cr2", out(reg) cr2, options(nostack));
        }
        let mut line: [u8; 48] = [0; 48];
        let lp = line.as_mut_ptr();
        const PRE: &[u8] = b"[fault] killed rip=\0";
        let mut i = 0usize;
        while i < PRE.len() - 1 {
            unsafe { *lp.add(i) = PRE[i] };
            i += 1;
        }
        let mut sh = 60i32;
        while sh >= 0 {
            let d = ((rip >> sh) & 0xF) as u8;
            unsafe { *lp.add(i) = if d < 10 { b'0' + d } else { b'a' + (d - 10) } };
            i += 1;
            sh -= 4;
        }
        const MID: &[u8] = b" cr2=\0";
        let mut j = 0usize;
        while j < MID.len() - 1 {
            unsafe { *lp.add(i) = MID[j] };
            i += 1;
            j += 1;
        }
        sh = 60i32;
        while sh >= 0 {
            let d = ((cr2 >> sh) & 0xF) as u8;
            unsafe { *lp.add(i) = if d < 10 { b'0' + d } else { b'a' + (d - 10) } };
            i += 1;
            sh -= 4;
        }
        unsafe { *lp.add(i) = 0 };
        unsafe { fb_print(line.as_ptr()) };
        rust_schedule(frame)
    }
}

#[no_mangle]
pub extern "C" fn rust_schedule(frame: u64) -> u64 {
    unsafe {
        let s: *mut task::Scheduler = core::ptr::addr_of_mut!(SCHED);
        (*s).schedule(frame)
    }
}

// ============================================================
// 页表自举 / fork
// ============================================================

// 直映射不切 CR3: 在现行页表的空闲 PML4 槽上铺 1GB 大页窗口。
// 表帧走低分配线以上的恒等映射帧 (恒等可写), 铺完置 DIRECT 标志。
#[no_mangle]
pub extern "C" fn rust_direct_map_init(max_phys: u64) -> i32 {
    unsafe {
        if frame::DIRECT {
            return 0;
        }
        let fa = match fa_opt() {
            Some(f) => f,
            None => return -1,
        };
        let pml4 = asm_read_cr3() & 0x000F_FFFF_FFFF_F000;
        let slot = (frame::DIRECT_BASE >> 39) as usize & 511;
        let pml4v = pml4 as *mut u64;
        if *pml4v.add(slot) & 1 != 0 {
            return -2; // 槽被占
        }
        let pdpt = match frame::FrameSource::alloc_frame(fa) {
            Some(p) => p,
            None => return -3,
        };
        let pdptv = pdpt as *mut u64;
        core::ptr::write_bytes(pdptv as *mut u8, 0, 4096);
        let gigs = ((max_phys + 0x3FFF_FFFF) / 0x4000_0000).max(1);
        let mut g = 0u64;
        while g < gigs {
            let pd = match frame::FrameSource::alloc_frame(fa) {
                Some(p) => p,
                None => return -3,
            };
            let pdv = pd as *mut u64;
            core::ptr::write_bytes(pdv as *mut u8, 0, 4096);
            let mut j = 0u64;
            while j < 512 {
                let pa = (g << 30) | (j << 21);
                if pa >= max_phys {
                    break;
                }
                *pdv.add(j as usize) = pa | 1 | 2 | (1 << 7); // P|W|PS
                j += 1;
            }
            *pdptv.add(g as usize) = pd | 1 | 2;
            g += 1;
        }
        *pml4v.add(slot) = pdpt | 1 | 2;
        frame::DIRECT = true;
        0
    }
}

// 建自己的页表抄高半区+铺直映射然后切过去。max_phys=物理内存上限
#[no_mangle]
pub extern "C" fn rust_vm_bootstrap(max_phys: u64) -> i32 {
    unsafe {
        let fa = match fa_opt() {
            Some(f) => f,
            None => return -1,
        };
        let old = asm_read_cr3();
        match vmboot::build(fa, old, max_phys) {
            Some(np) => {
                asm_write_cr3(np);
                frame::DIRECT = true;
                let mut hx = [0u8; 16];
                let mut ln = [0u8; 64];
                let mut p = 0;
                for &b in b"[vm] old=" {
                    ln[p] = b;
                    p += 1;
                }
                fmt_hex64(old, &mut hx);
                for &h in &hx {
                    ln[p] = h;
                    p += 1;
                }
                for &b in b" new=" {
                    ln[p] = b;
                    p += 1;
                }
                fmt_hex64(np, &mut hx);
                for &h in &hx {
                    ln[p] = h;
                    p += 1;
                }
                ln[p] = b'\n';
                p += 1;
                ln[p] = 0;
                fb_print(ln.as_ptr());
                0
            }
            None => -1,
        }
    }
}

#[no_mangle]
pub extern "C" fn rust_user_aspace_new() -> u64 {
    unsafe {
        let fa = match fa_opt() {
            Some(f) => f,
            None => return u64::MAX,
        };
        aspace::new_user(fa, asm_read_cr3()).unwrap_or(u64::MAX)
    }
}

#[no_mangle]
pub extern "C" fn rust_fork_copy(out_pages: *mut u64) -> u64 {
    unsafe {
        let fa = match fa_opt() {
            Some(f) => f,
            None => return u64::MAX,
        };
        let src = asm_read_cr3() & pagetable::PHYS_MASK;
        let dst = match aspace::new_user(fa, src) {
            Some(p) => p,
            None => return u64::MAX,
        };
        let n = aspace::fork_deep(fa, src, dst);
        if !out_pages.is_null() {
            *out_pages = n as u64;
        }
        dst
    }
}

// ============================================================
// 报告输出
// ============================================================

fn fmt_dec(mut v: u64, out: &mut [u8; 20]) -> usize {
    if v == 0 {
        out[0] = b'0';
        return 1;
    }
    let mut tmp = [0u8; 20];
    let mut n = 0;
    while v > 0 && n < 20 {
        tmp[n] = b'0' + (v % 10) as u8;
        v /= 10;
        n += 1;
    }
    for i in 0..n {
        out[i] = tmp[n - 1 - i];
    }
    n
}

#[no_mangle]
pub extern "C" fn rust_mem_report() {
    let (free, total) = match unsafe { fa_opt() } {
        Some(fa) => (fa.free_count(), fa.total()),
        None => return,
    };
    let mut line = [0u8; 96];
    let mut pos = 0;

    let mut put = |s: &[u8]| {
        for &b in s {
            if pos < line.len() {
                line[pos] = b;
                pos += 1;
            }
        }
    };

    put(b"[rust] frames free=");
    let mut num = [0u8; 20];
    let n = fmt_dec(free as u64, &mut num);
    put(&num[..n]);
    put(b" / ");
    let n = fmt_dec(total as u64, &mut num);
    put(&num[..n]);
    put(b" (4K each)\n\0");

    unsafe { fb_print(line.as_ptr()) };
}

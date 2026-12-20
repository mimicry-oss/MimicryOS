//! 系统调用层（07-syscall.md）：分发 + 能力门控 + 帧缓冲渲染
//! 跳板在 usermode.asm（存 15 个寄存器 → rust_syscall_entry(帧) → 还原）
//! 帧内布局 = 跳板压栈顺序的逆序, 改跳板必须同步改这里

use crate::capability;

pub const SYS_READ: u64 = 0;
pub const SYS_WRITE: u64 = 1;
pub const SYS_PUTPIXEL: u64 = 1;
pub const SYS_GLYPH: u64 = 2;
pub const SYS_IO_READ: u64 = 3;       /* rdi=IO cap, rsi=port, rdx=size(1/2/4) → rax=value */
pub const SYS_FILL: u64 = 13;
pub const SYS_EXIT: u64 = 60;
pub const SYS_IO_WRITE: u64 = 19;     /* rdi=IO cap, rsi=port, rdx=size, r10=value → rax=0 */
pub const SYS_PCI_READ: u64 = 20;     /* rdi=IO cap, rsi=bus, rdx=slot, r10=func, r8=off → rax=value */
pub const SYS_PCI_WRITE: u64 = 21;    /* rdi=IO cap, rsi=bus, rdx=slot, r10=func, r8=off, r9=value → rax=0 */
pub const SYS_DMA_ALLOC: u64 = 22;    /* rdi=IO cap, rsi=pages → rax=句柄 */
pub const SYS_DMA_ADDR: u64 = 23;     /* rdi=IO cap, rsi=句柄, rdx=out[2] → rax=0 */
pub const SYS_DMA_FREE: u64 = 24;     /* rdi=IO cap, rsi=句柄 → rax=0 */
pub const SYS_TASK_TERM: u64 = 25;    /* rdi=TASK cap, rsi=任务槽号 → rax=0 */
pub const SYS_TASK_WAIT: u64 = 26;    /* rdi=TASK cap, rsi=子槽号, rdx=out[1](退出码) → rax=0 */
pub const SYS_CAP_GET: u64 = 27;      /* rdi=用途编号 → rax=能力令牌 (0=失败) */
pub const SYS_EP_CREATE: u64 = 28;   /* 规范 N5: rdi=用途 → rax=新端点令牌 (0=失败) */
pub const SYS_IPC_RECV_NB: u64 = 29;  /* 非阻塞收: 通道空立即返回 u64::MAX, 不挂起 */
pub const SYS_SHUTDOWN: u64 = 61;    /* init §7: 关机 (仅 init 可用) */
pub const SYS_REBOOT: u64 = 62;      /* init §7: 重启 (仅 init 可用) */

pub const CAP_FRAMEBUF: u32 = capability::CAP_VMO; // 帧缓冲就是一种 VMO
pub const CAP_IOPORT: u32 = capability::CAP_IOPORT; /* I/O 端口与 PCI 配置访问能力 */

/// 与跳板压栈布局一一对应（内存升序 = 压栈逆序）
#[repr(C)]
pub struct SyscallFrame {
    pub r15: u64, pub r14: u64, pub r13: u64, pub r12: u64,
    pub r11: u64, pub r10: u64, pub r9: u64, pub r8: u64,
    pub rbp: u64, pub rdi: u64, pub rsi: u64, pub rdx: u64,
    pub rcx: u64, pub rbx: u64, pub rax: u64,
}

/// 3x5 微点阵: (ascii, 5 行位图, bit0=最左)
pub const MICROFONT: &[(u8, [u8; 5])] = &[
    (b'R', [7, 5, 7, 6, 5]),
    (b'I', [7, 2, 2, 2, 7]),
    (b'N', [5, 7, 7, 5, 5]),
    (b'G', [7, 4, 5, 5, 7]),
    (b'3', [7, 1, 7, 1, 7]),
    (b' ', [0, 0, 0, 0, 0]),
    (b'O', [7, 5, 5, 5, 7]),
    (b'K', [5, 6, 4, 6, 5]),
    (b'V', [5, 5, 5, 5, 2]),
    (b'F', [7, 4, 6, 4, 4]),
    (b'S', [3, 4, 2, 1, 6]),
    (b'A', [2, 5, 7, 5, 5]),
    (b'B', [6, 5, 6, 5, 6]),
    (b'C', [3, 4, 4, 4, 3]),
    (b'D', [6, 5, 5, 5, 6]),
    (b'E', [7, 4, 6, 4, 7]),
    (b'H', [5, 5, 7, 5, 5]),
    (b'J', [1, 1, 1, 5, 2]),
    (b'L', [4, 4, 4, 4, 7]),
    (b'M', [5, 7, 5, 5, 5]),
    (b'P', [7, 5, 7, 4, 4]),
    (b'Q', [7, 5, 5, 7, 1]),
    (b'T', [7, 2, 2, 2, 2]),
    (b'U', [5, 5, 5, 5, 7]),
    (b'W', [5, 5, 7, 7, 5]),
    (b'X', [5, 5, 2, 5, 5]),
    (b'Y', [5, 5, 2, 2, 2]),
    (b'Z', [7, 1, 2, 4, 7]),
    (b'0', [7, 5, 5, 5, 7]),
    (b'1', [2, 6, 2, 2, 7]),
    (b'2', [7, 1, 7, 4, 7]),
    (b'4', [5, 5, 7, 1, 1]),
    (b'5', [7, 4, 7, 1, 7]),
    (b'6', [7, 4, 7, 5, 7]),
    (b'7', [7, 1, 1, 1, 1]),
    (b'8', [7, 5, 7, 5, 7]),
    (b'9', [7, 5, 7, 1, 7]),
];

/// 渲染后端: 内核侧写真帧, 宿主测试收进 Vec
pub trait FbSink {
    fn put(&mut self, x: i64, y: i64, color: u32);
    fn size(&self) -> (i64, i64);

    /// 矩形填充, 缺省用 put 循环; 先擦后画的擦就是它
    fn fill(&mut self, x: i64, y: i64, w: i64, h: i64, color: u32) {
        let mut dy = 0i64;
        while dy < h {
            let mut dx = 0i64;
            while dx < w {
                self.put(x + dx, y + dy, color);
                dx += 1;
            }
            dy += 1;
        }
    }
}

pub struct Framebuffer {
    pub base: u64,
    pub scan: u64,
    pub w: i64,
    pub h: i64,
}

impl FbSink for Framebuffer {
    fn put(&mut self, x: i64, y: i64, color: u32) {
        if x < 0 || y < 0 || x >= self.w || y >= self.h {
            return;
        }
        unsafe {
            let p = (self.base + (y as u64) * self.scan + (x as u64) * 4) as *mut u32;
            core::ptr::write_volatile(p, color);
        }
    }
    fn size(&self) -> (i64, i64) {
        (self.w, self.h)
    }
}

/// 帧内字形绘制: 3x5 位图放大 3 倍 → 9x15
pub fn draw_glyph(sink: &mut dyn FbSink, ch: u8, x: i64, y: i64, color: u32) -> u64 {
    let g = match MICROFONT.iter().find(|g| g.0 == ch) {
        Some(g) => g,
        None => return 1, // 字库里没有
    };
    for row in 0..5i64 {
        let bits = g.1[row as usize];
        for col in 0..3i64 {
            if bits & (1 << col) != 0 {
                for dy in 0..3i64 {
                    for dx in 0..3i64 {
                        sink.put(x + col * 3 + dx, y + row * 3 + dy, color);
                    }
                }
            }
        }
    }
    0
}

/// 分发核（纯逻辑可测）：
/// rax=号, rdi=能力令牌, rsi/rdx/r8=参数; 返回值写回帧 rax
/// cap_check(令牌) 由调用方接能力系统; 渲染走 sink
pub fn dispatch(
    f: &mut SyscallFrame,
    cap_check: fn(u32) -> bool,
    sink: &mut dyn FbSink,
) {
    let ret = match f.rax {
        SYS_READ => {
            // Linux ABI 兼容路径: 暂时返回 0 (EOF)
            0
        }
        SYS_WRITE => {
            // Linux ABI 兼容路径 (fd=1,2): rdi=fd, rsi=buf, rdx=count
            // 如果 rdi 是已授权的能力令牌，则回退至原生 SYS_PUTPIXEL
            if cap_check(f.rdi as u32) {
                sink.put(f.rsi as i64, f.rdx as i64, f.r8 as u32);
                0
            } else {
                // 模拟标准输出，成功返回写入长度
                f.rdx
            }
        }
        SYS_GLYPH => {
            if !cap_check(f.rdi as u32) {
                u64::MAX
            } else {
                draw_glyph(sink, f.rsi as u8, f.rdx as i64, f.r8 as i64, f.r9 as u32)
            }
        }
        SYS_EXIT => {
            // 退出当前任务
            0
        }
        SYS_FILL => {
            // 矩形填充: rdi=令牌 rsi=x rdx=y r8=w r9=h r10=色
            // 数字滚动会留残影, 先擦后画; w/h 钳死防野调用长期占着关中断窗口
            if !cap_check(f.rdi as u32) {
                u64::MAX
            } else {
                let w = if f.r8 > 512 { 512 } else { f.r8 } as i64;
                let h = if f.r9 > 512 { 512 } else { f.r9 } as i64;
                sink.fill(f.rsi as i64, f.rdx as i64, w, h, f.r10 as u32);
                0
            }
        }
        _ => u64::MAX,
    };
    f.rax = ret;
}

#[cfg(test)]
mod tests {
    use super::*;

    struct MemSink {
        px: Vec<(i64, i64, u32)>,
    }
    impl FbSink for MemSink {
        fn put(&mut self, x: i64, y: i64, color: u32) {
            self.px.push((x, y, color));
        }
        fn size(&self) -> (i64, i64) {
            (1024, 768)
        }
    }

    fn frame(nr: u64, cap: u64, a1: u64, a2: u64, a3: u64) -> SyscallFrame {
        SyscallFrame {
            r15: 0, r14: 0, r13: 0, r12: 0, r11: 0, r10: 0, r9: a3,
            r8: a3, rbp: 0, rdi: cap, rsi: a1, rdx: a2, rcx: 0, rbx: 0, rax: nr,
        }
    }

    #[test]
    fn t1_good_cap_draws() {
        let mut f = frame(SYS_PUTPIXEL, 1, 10, 20, 0xFF00FF);
        let mut s = MemSink { px: Vec::new() };
        dispatch(&mut f, |t| t == 1, &mut s);
        assert_eq!(f.rax, 0);
        assert_eq!(s.px, vec![(10, 20, 0xFF00FF)]);
    }

    #[test]
    fn t2_bad_cap_rejected() {
        let mut f = frame(SYS_PUTPIXEL, 99, 10, 20, 0xFFFFFF);
        let mut s = MemSink { px: Vec::new() };
        dispatch(&mut f, |t| t == 1, &mut s);
        // 无能力令牌时，回退到标准输出写入模式，未在 fb 绘制
        assert_eq!(f.rax, f.rdx);
        assert!(s.px.is_empty(), "未授权时不在帧缓冲画点");
    }

    #[test]
    fn t3_glyph_pixels() {
        let mut f = frame(SYS_GLYPH, 1, b'O' as u64, 5, 0x00FFFF);
        let mut s = MemSink { px: Vec::new() };
        dispatch(&mut f, |t| t == 1, &mut s);
        assert_eq!(f.rax, 0);
        // O 的位图 [7,5,5,5,7] 放大 3 倍: 亮块 = 行0(3列) + 行1..3(2列) + 行4(3列)
        // 每实位块 3x3=9 像素: (3+2+2+2+3)块 * 9 = 108
        assert_eq!(s.px.len(), 108);
    }

    #[test]
    fn t4_unknown_glyph() {
        // 小写 z 不在字库里 (字库收大写字母集)
        let mut f = frame(SYS_GLYPH, 1, b'z' as u64, 5, 0xFFFFFF);
        let mut s = MemSink { px: Vec::new() };
        dispatch(&mut f, |t| t == 1, &mut s);
        assert_eq!(f.rax, 1);
        assert!(s.px.is_empty());
    }

    #[test]
    fn t5_unknown_syscall() {
        let mut f = frame(42, 1, 0, 0, 0);
        let mut s = MemSink { px: Vec::new() };
        dispatch(&mut f, |t| t == 1, &mut s);
        assert_eq!(f.rax, u64::MAX);
    }

    #[test]
    fn t6_fill_paints_rect_with_cap() {
        let mut f = frame(SYS_FILL, 1, 5, 6, 2);
        f.r9 = 2;
        f.r10 = 0x00FF00;
        let mut s = MemSink { px: Vec::new() };
        dispatch(&mut f, |t| t == 1, &mut s);
        assert_eq!(f.rax, 0);
        assert_eq!(s.px.len(), 4); // 2x2 全画
        assert!(s.px.iter().all(|p| p.2 == 0x00FF00));
    }

    #[test]
    fn t7_fill_without_cap_rejected() {
        let mut f = frame(SYS_FILL, 99, 0, 0, 10);
        f.r9 = 10;
        f.r10 = 1;
        let mut s = MemSink { px: Vec::new() };
        dispatch(&mut f, |t| t == 1, &mut s);
        assert_eq!(f.rax, u64::MAX);
        assert!(s.px.is_empty());
    }

    #[test]
    fn t8_fill_clamps_size() {
        let mut f = frame(SYS_FILL, 1, 0, 0, u64::MAX);
        f.r9 = u64::MAX;
        f.r10 = 1;
        let mut s = MemSink { px: Vec::new() };
        dispatch(&mut f, |t| t == 1, &mut s);
        assert_eq!(f.rax, 0);
        assert_eq!(s.px.len(), 512 * 512);
    }
}

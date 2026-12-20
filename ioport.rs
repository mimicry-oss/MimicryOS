//! ioport.rs — I/O 端口与 PCI 配置空间的能力化访问（网络规范 N1/N2）
//!
//! 规范要求：内核只提供硬件访问能力，网络协议与驱动逻辑都在用户态。
//! 驱动服务持有的 CAP_IOPORT 能力带一个端口范围，内核按范围放行。
//!
//! 端口范围用 obj_id 编码：obj_id 高 16 位是范围表起始下标，低 16 位是
//! 区间个数。一个能力可以覆盖多个不连续区间 —— PCI 配置口
//! (0x0CF8/0x0CFC) 与网卡寄存器 (0xC000-0xC0FF) 地址不连续。
//!
//! 区间语义：base + mask，端口 p 落在区间内当且仅当
//!   (p - base) & mask == 0
//! mask 位为 1 表示该位必须与 base 相同，为 0 表示该位任意。

pub const IOPORT_BASE_SHIFT: u32 = 16;
pub const IOPORT_MASK_MAX: u32 = 0xFFFF;

/// 端口区间表：标量数组存放（base/mask 分开存）
///
/// 裸机内核里 Rust 的结构体整体赋值依赖 memcpy, 只有第一个字段可靠写入,
/// 所以表项用两个标量数组而不是结构体数组。
pub const MAX_RANGES: usize = 16;

/// 端口范围表（内核维护，obj_id 引用下标）
pub struct RangeTable {
    base: [u16; MAX_RANGES],
    mask: [u16; MAX_RANGES],
    used: [bool; MAX_RANGES],
}

impl RangeTable {
    pub const fn new() -> RangeTable {
        RangeTable {
            base: [0; MAX_RANGES],
            mask: [0xFFFF; MAX_RANGES],
            used: [false; MAX_RANGES],
        }
    }

    /// 登记一个区间，返回组编码 (高16=起始下标, 低16=个数)；表满返回 u32::MAX
    pub fn add(&mut self, base: u16, mask: u16) -> u32 {
        let mut i = 0usize;
        while i < MAX_RANGES {
            if !self.used[i] {
                self.base[i] = base;
                self.mask[i] = mask;
                self.used[i] = true;
                return ((i as u32) << 16) | 1;
            }
            i += 1;
        }
        u32::MAX
    }

    /// 登记一组区间，返回 obj_id（高 16 位起始下标, 低 16 位个数）
    pub fn add_many(&mut self, rs: &[(u16, u16)]) -> u32 {
        if rs.is_empty() {
            return u32::MAX;
        }
        let first = match self.add_raw(rs[0].0, rs[0].1) {
            Some(i) => i,
            None => return u32::MAX,
        };
        let mut n = 1usize;
        for r in &rs[1..] {
            if self.add_raw(r.0, r.1).is_none() {
                break;
            }
            n += 1;
        }
        ((first as u32) << 16) | (n as u32)
    }

    fn add_raw(&mut self, base: u16, mask: u16) -> Option<usize> {
        let mut i = 0usize;
        while i < MAX_RANGES {
            if !self.used[i] {
                self.base[i] = base;
                self.mask[i] = mask;
                self.used[i] = true;
                return Some(i);
            }
            i += 1;
        }
        None
    }

    /// 端口是否落在 obj_id 对应的区间组里
    pub fn allows(&self, obj_id: u32, port: u16) -> bool {
        let first = (obj_id >> 16) as usize;
        let count = (obj_id & 0xFFFF) as usize;
        if count == 0 {
            return false;
        }
        let mut i = first;
        let mut left = count;
        while left > 0 && i < MAX_RANGES {
            if self.used[i] {
                let base = self.base[i];
                let mask = self.mask[i];
                if (port.wrapping_sub(base) & mask) == 0 {
                    return true;
                }
            }
            i += 1;
            left -= 1;
        }
        false
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn single_range_exact() {
        let mut t = RangeTable::new();
        let id = t.add(0x0CF8, 0xFFFF);
        assert!(t.allows(id, 0x0CF8));
        assert!(!t.allows(id, 0x0CFC));
        assert!(!t.allows(id, 0x0CF9));
    }

    #[test]
    fn window_256() {
        // 高 8 位必须相同 → mask=0xFF00
        let mut t = RangeTable::new();
        let id = t.add(0xC000, 0xFF00);
        assert!(t.allows(id, 0xC000));
        assert!(t.allows(id, 0xC0FF));
        assert!(t.allows(id, 0xC080));
        assert!(!t.allows(id, 0xC100));
        assert!(!t.allows(id, 0xBFFF));
    }

    #[test]
    fn window_4k() {
        let mut t = RangeTable::new();
        let id = t.add(0xC000, 0xF000);
        assert!(t.allows(id, 0xC000));
        assert!(t.allows(id, 0xCFFF));
        assert!(!t.allows(id, 0xD000));
    }

    #[test]
    fn table_multi_range() {
        let mut t = RangeTable::new();
        // PCI 配置口 + 网卡寄存器: 地址不连续, 一组区间共用一个 obj_id
        let id = t.add_many(&[
            (0x0CF8, 0xFFFF), // PCI 配置地址口
            (0x0CFC, 0xFFFF), // PCI 配置数据口
            (0xC000, 0xFF00), // 网卡寄存器 0xC000-0xC0FF
        ]);
        assert_ne!(id, u32::MAX);
        assert!(t.allows(id, 0x0CF8));
        assert!(t.allows(id, 0x0CFC));
        assert!(t.allows(id, 0xC000));
        assert!(t.allows(id, 0xC0FF));
        // 范围之外一律拒绝
        assert!(!t.allows(id, 0x0CF9));
        assert!(!t.allows(id, 0xC100));
        assert!(!t.allows(id, 0xD000));
    }

    #[test]
    fn table_unknown_id_denied() {
        let t = RangeTable::new();
        assert!(!t.allows(0, 0xC000));
        assert!(!t.allows(999, 0xC000));
    }

    #[test]
    fn table_full() {
        let mut t = RangeTable::new();
        for _ in 0..MAX_RANGES {
            assert_ne!(t.add(0x100, 0xFF00), u32::MAX);
        }
        assert_eq!(t.add(0x200, 0xFF00), u32::MAX);
    }
}

// capabilities. seL4 风格: 扁平 slot 表 + 派生树, revoke 级联
// slot 0 永远空着, 0 当 NULL 用

pub const CAP_ENDPOINT: u32 = 1;
pub const CAP_VMO: u32 = 2;
pub const CAP_TASK: u32 = 3;
pub const CAP_IOPORT: u32 = 4;   /* I/O 端口与 PCI 配置空间访问（网络驱动用） */

pub const NO_SLOT: u32 = u32::MAX;

#[derive(Clone, Copy)]
pub struct CapNode {
    pub obj_type: u32,
    pub obj_id: u32,
    pub parent: u32,
    pub first_child: u32,
    pub next_sibling: u32,
}

pub struct CSpace {
    nodes: *mut CapNode,
    used: *mut bool,
    total: usize,
    live: usize,
}

impl CSpace {
    pub fn new(nodes: *mut CapNode, used: *mut bool, total: usize) -> CSpace {
        unsafe {
            for i in 0..total {
                *used.add(i) = false;
            }
        }
        CSpace { nodes, used, total, live: 0 }
    }

    // 槽 0 保留作 NULL, 实际可用 1..total-1
    // 空闲槽按位图顺序扫描分配: 不依赖空闲栈, 避免栈与位图不同步
    fn alloc_slot(&mut self) -> Option<u32> {
        let mut s = 1usize;
        while s < self.total {
            if unsafe { !*self.used.add(s) } {
                return Some(s as u32);
            }
            s += 1;
        }
        None
    }

    fn release_slot(&mut self, s: u32) {
        unsafe {
            *self.used.add(s as usize) = false;
        }
        self.live -= 1;
    }

    // parent = NO_SLOT 就是凭空 mint 一根
    pub fn grant(&mut self, obj_type: u32, obj_id: u32, parent: u32) -> u32 {
        if parent != NO_SLOT && unsafe { !*self.used.add(parent as usize) } {
            return NO_SLOT;
        }
        let s = match self.alloc_slot() {
            Some(x) => x,
            None => return NO_SLOT,
        };
        unsafe {
            // 逐字段写: 裸机环境里 Rust 的结构体整体赋值依赖 memcpy,
            // 只写进第一个字段 (其余字段恒为 0), 能力对象会丢 obj_id
            let n = self.nodes.add(s as usize);
            (*n).obj_type = obj_type;
            (*n).obj_id = obj_id;
            (*n).parent = parent;
            (*n).first_child = NO_SLOT;
            (*n).next_sibling = NO_SLOT;
            if parent != NO_SLOT {
                let p = self.nodes.add(parent as usize);
                (*n).next_sibling = (*p).first_child;
                (*p).first_child = s;
            }
            *self.used.add(s as usize) = true;
        }
        self.live += 1;
        s
    }

    pub fn derive(&mut self, parent: u32) -> u32 {
        if parent == NO_SLOT || unsafe { !*self.used.add(parent as usize) } {
            return NO_SLOT;
        }
        let (t, id) = unsafe {
            let p = self.nodes.add(parent as usize);
            ((*p).obj_type, (*p).obj_id)
        };
        self.grant(t, id, parent)
    }

    pub fn lookup(&self, s: u32) -> Option<(u32, u32)> {
        if s == NO_SLOT || s as usize >= self.total {
            return None;
        }
        if unsafe { !*self.used.add(s as usize) } {
            return None;
        }
        let n = unsafe { *self.nodes.add(s as usize) };
        Some((n.obj_type, n.obj_id))
    }

    // seL4 语义: 杀光后代, 自己留着
    pub fn revoke(&mut self, s: u32) -> usize {
        if s == NO_SLOT || s as usize >= self.total {
            return 0;
        }
        if unsafe { !*self.used.add(s as usize) } {
            return 0;
        }
        let first = unsafe { (*self.nodes.add(s as usize)).first_child };
        unsafe { (*self.nodes.add(s as usize)).first_child = NO_SLOT; }
        let mut n = 0;
        self.kill_chain(first, &mut n);
        n
    }

    fn kill_chain(&mut self, s: u32, n: &mut usize) {
        if s == NO_SLOT {
            return;
        }
        let node = unsafe { *self.nodes.add(s as usize) };
        self.kill_chain(node.next_sibling, n);
        self.kill_chain(node.first_child, n);
        self.release_slot(s);
        *n += 1;
    }

    pub fn live_count(&self) -> usize {
        self.live
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn cs(n: usize) -> (Vec<CapNode>, Vec<bool>, CSpace) {
        let mut nodes = vec![CapNode { obj_type: 0, obj_id: 0, parent: 0, first_child: NO_SLOT, next_sibling: NO_SLOT }; n];
        let mut used = vec![false; n];
        let c = CSpace::new(nodes.as_mut_ptr(), used.as_mut_ptr(), n);
        (nodes, used, c)
    }

    #[test]
    fn grant_lookup_basic() {
        let (_a, _b, mut c) = cs(16);
        let s = c.grant(CAP_VMO, 42, NO_SLOT);
        assert_ne!(s, NO_SLOT);
        assert_eq!(c.lookup(s), Some((CAP_VMO, 42)));
        assert_eq!(c.lookup(NO_SLOT), None);
        assert_eq!(c.lookup(99), None);
    }

    #[test]
    fn derive_and_revoke_cascade() {
        let (_a, _b, mut c) = cs(16);
        let root = c.grant(CAP_ENDPOINT, 7, NO_SLOT);
        let child = c.derive(root);
        let grand = c.derive(child);
        assert_ne!(child, NO_SLOT);
        assert_ne!(grand, NO_SLOT);
        assert_eq!(c.live_count(), 3);

        let killed = c.revoke(root);
        assert_eq!(killed, 2);
        assert_eq!(c.lookup(child), None);
        assert_eq!(c.lookup(grand), None);
        assert_eq!(c.lookup(root), Some((CAP_ENDPOINT, 7)));
        assert_eq!(c.live_count(), 1);
    }

    #[test]
    fn revoke_middle_only_kills_below() {
        let (_a, _b, mut c) = cs(16);
        let root = c.grant(CAP_VMO, 1, NO_SLOT);
        let a = c.derive(root);
        let b = c.derive(root);
        let a2 = c.derive(a);

        assert_eq!(c.revoke(a), 1);
        assert_eq!(c.lookup(a2), None);
        assert_eq!(c.lookup(b), Some((CAP_VMO, 1)));
        assert_eq!(c.lookup(root), Some((CAP_VMO, 1)));
    }

    #[test]
    fn slots_recycled() {
        let (_a, _b, mut c) = cs(4);
        let r = c.grant(CAP_TASK, 1, NO_SLOT);
        let _x = c.derive(r);
        c.revoke(r);
        let y = c.grant(CAP_TASK, 2, NO_SLOT);
        assert_ne!(y, NO_SLOT);
        assert_eq!(c.live_count(), 2); // r 还活着 + y
        assert_eq!(c.lookup(y), Some((CAP_TASK, 2)));
    }

    #[test]
    fn exhaustion() {
        // 槽 0 保留作 NULL, 3 个槽只有 2 个可用
        let (_a, _b, mut c) = cs(3);
        assert_ne!(c.grant(CAP_VMO, 0, NO_SLOT), NO_SLOT);
        assert_ne!(c.grant(CAP_VMO, 0, NO_SLOT), NO_SLOT);
        assert_eq!(c.grant(CAP_VMO, 0, NO_SLOT), NO_SLOT);
    }

    #[test]
    fn derive_from_dead_parent() {
        let (_a, _b, mut c) = cs(8);
        let r = c.grant(CAP_VMO, 5, NO_SLOT);
        let x = c.derive(r);
        c.revoke(r);
        assert_eq!(c.derive(x), NO_SLOT);
        assert_eq!(c.grant(CAP_VMO, 5, x), NO_SLOT);
    }

    /// 规范 N6: 能力随 IPC 传递用拷贝语义 —— mint 一根指向同一对象的
    /// 独立能力 (parent=NO_SLOT), 不进送方的派生树。
    /// 关键性质: 已交出的能力与送方的能力在撤销链路上完全无关。
    #[test]
    fn ipc_copy_independent_of_sender_tree() {
        let (_a, _b, mut c) = cs(16);
        let sender = c.grant(CAP_VMO, 77, NO_SLOT);   // 送方的能力
        let child = c.derive(sender);                // 进了 sender 的派生树
        // 随消息交出: mint 一根独立能力, parent=NO_SLOT, 不在任何派生树里
        let handed = c.grant(CAP_VMO, 77, NO_SLOT);
        assert_ne!(handed, NO_SLOT);
        assert_ne!(handed, sender);
        assert_eq!(c.lookup(handed), Some((CAP_VMO, 77)));
        // 收方撤销 handed: 只杀它自己的后代 (无), 送方的树原封不动
        assert_eq!(c.revoke(handed), 0);
        assert_eq!(c.lookup(child), Some((CAP_VMO, 77)));
        assert_eq!(c.lookup(sender), Some((CAP_VMO, 77)));
        // 反过来: 回收送方 (级联杀 child), 已交出的 handed 纹丝不动
        assert_eq!(c.revoke(sender), 1); // 杀 child
        assert_eq!(c.lookup(child), None);
        assert_eq!(c.lookup(handed), Some((CAP_VMO, 77)));
    }
}

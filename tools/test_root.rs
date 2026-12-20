//! 宿主测试 crate 根 —— MimicryOS test 分支
//! 用法（laptop 或任何装了 rustc 的 Linux）：
//!     rustc --test tools/test_root.rs -o /tmp/mim_test && /tmp/mim_test
//!
//! 把内核模块原样 include 进来跑各自的 #[cfg(test)] 单测，
//! 再加跨模块集成测试。CI 见 tools/ci.sh。

#[path = "../frame.rs"]
mod frame;
#[path = "../kmem.rs"]
mod kmem;
#[path = "../pagetable.rs"]
mod pagetable;
#[path = "../vma.rs"]
mod vma;
#[path = "../vmboot.rs"]
mod vmboot;
#[path = "../aspace.rs"]
mod aspace;
#[path = "../task.rs"]
mod task;
#[path = "../syscall.rs"]
mod syscall;
#[path = "../capability.rs"]
mod capability;
#[path = "../ipc.rs"]
mod ipc;
#[path = "../tmpfs.rs"]
mod tmpfs;
#[path = "../elf.rs"]
mod elf;
#[path = "../translator.rs"]
mod translator;
#[path = "../elfprog.rs"]
mod elfprog;

mod integration {
    use crate::frame::{FrameAllocator, FrameSource, WORD_BITS};
    use crate::pagetable::{map_page, translate, unmap_page, MapError, PTE_WRITABLE, PTE_USER};
    use crate::vma::{VmaManager, VmaNode};

    /// 真实位图分配器 + 可寻址背衬内存的组合（等价于内核侧身份映射）。
    struct HostFrames {
        alloc: FrameAllocator,
        base: *mut u8,
    }
    impl FrameSource for HostFrames {
        fn alloc_frame(&mut self) -> Option<u64> {
            self.alloc.alloc_frame()
        }
        fn free_frame(&mut self, phys: u64) {
            self.alloc.free_frame(phys)
        }
        fn frame_to_virt(&self, phys: u64) -> *mut u8 {
            unsafe { self.base.add(phys as usize) }
        }
    }

    /// 真·FrameAllocator 喂真·页表映射器：全链路组合验证。
    #[test]
    fn real_allocator_feeds_real_mapper() {
        const N: usize = 128;
        let mut bitmap = vec![0u64; N / WORD_BITS];
        let mut backing = vec![0u8; N * 4096];
        let mut fs = HostFrames {
            alloc: unsafe { FrameAllocator::from_raw(bitmap.as_mut_ptr(), N / WORD_BITS, N) },
            base: backing.as_mut_ptr(),
        };
        unsafe {
            fs.alloc.init_all_used();
            fs.alloc.mark_free_range(0, N);
        }
        let pml4 = fs.alloc_frame().unwrap();
        let v = 0x0000_5000_0000_1000u64;
        assert_eq!(unsafe { map_page(&mut fs, pml4, v, 0x2B000, PTE_WRITABLE | PTE_USER) }, Ok(()));
        assert_eq!(unsafe { translate(&mut fs, pml4, v) }, Some(0x2B000));
        assert_eq!(unsafe { unmap_page(&mut fs, pml4, v) }, Ok(()));
        assert_eq!(unsafe { translate(&mut fs, pml4, v) }, None);
        assert_eq!(unsafe { unmap_page(&mut fs, pml4, v) }, Err(MapError::NotMapped));
    }

    /// VMA 切出的地址区间与页表 flags 原样传递。
    #[test]
    fn vma_regions_carry_flags() {
        let mut pool = [VmaNode::EMPTY; 8];
        let mut m = VmaManager::new(pool.as_mut_ptr(), 8, 0x1000_0000, 0x1010_0000);
        let a = m.mmap(4096, PTE_WRITABLE | PTE_USER).unwrap();
        let (_, _, flags) = m.find(a).unwrap();
        assert_eq!(flags & PTE_USER, PTE_USER);
        assert_eq!(flags & PTE_WRITABLE, PTE_WRITABLE);
    }

    /// 内核启动路径同款链路：镜像落 tmpfs → 读回 → ELF 解析装载。
    #[test]
    fn elf_roundtrip_through_tmpfs() {
        use crate::elfprog;
        use crate::tmpfs::TmpFs;
        let mut fs = TmpFs::new();
        let mut img = [0u8; 512];
        let base = 0x0040_0000u64;
        let n = elfprog::build_image(&mut img, base);
        let h = fs.open(b"init").unwrap();
        assert_eq!(fs.write(h, 0, &img[..n]), n);
        let mut back = [0u8; 256];
        let rn = fs.read(h, 0, &mut back);
        assert_eq!(rn, n);
        assert_eq!(&back[elfprog::CODE_OFF + elfprog::CODE_LEN..rn], b"ELF OK\n\0");
        let mut got_va = 0u64;
        let entry = elfprog::load(&back[..rn], |va, bytes, _| {
            got_va = va;
            assert_eq!(bytes.len(), rn);
            Ok(())
        })
        .unwrap();
        assert_eq!(got_va, base);
        assert_eq!(entry, base + elfprog::CODE_OFF as u64);
    }
}

; ============================================================
; usermode.asm — Ring 3 基础设施（跳板层, 逻辑全部在 Rust）
; GDT/TSS 自建, 页表 U/S 修补, int 0x80 门, 用户栈
; 系统调用分发/字库/用户载荷 → syscall.rs / userland.rs (Rust)
; ABI 按设计文档 07: rax=号 rdi=能力令牌 rsi/rdx/r8=参数
; ============================================================

[bits 64]

extern idt_set_gate
extern rust_syscall_entry

section .data
align 16
gdt:
    dq 0                          ; null
    dq 0x00AF9A000000FFFF         ; 0x08 kcode L=1
    dq 0x00CF92000000FFFF         ; 0x10 kdata
    dq 0x0020FA000000FFFF         ; 0x18 ucode ring3 L=1
    dq 0x00CFF2000000FFFF         ; 0x20 udata ring3
    dq 0                          ; 0x28 tss 低 8B (运行时填)
    dq 0                          ;       tss 高 8B
gdtr:
    dw 63
    dq gdt

section .bss
align 16
tss:        resb 128
irq_stack0: resq 512            ; ring3 进来的内核栈 (TSS RSP0)
user_stack: resq 512            ; 用户栈

section .text

; ---------------- 初始化: lgdt/ltr + 页表放行 + 开 0x80 门 ----------------
global usermode_init
usermode_init:
    ; TSS 描述符 (16B) 手搓
    mov rax, tss
    mov rbx, 103
    mov rcx, rax
    and rcx, 0xFFFF
    shl rcx, 16
    or rbx, rcx                 ; limit15_0 | base15_0<<16
    mov rcx, rax
    shr rcx, 16
    and rcx, 0xFF
    shl rcx, 32
    or rbx, rcx                 ; base23_16<<32
    mov rcx, 0x89
    shl rcx, 40
    or rbx, rcx                 ; type=0x89 available 64bit TSS, P=1
    mov rcx, 103
    shr rcx, 16
    and rcx, 0xF
    shl rcx, 48
    or rbx, rcx                 ; limit19_16<<48
    mov rcx, rax
    shr rcx, 24
    and rcx, 0xFF
    shl rcx, 56
    or rbx, rcx                 ; base31_24<<56
    mov [gdt + 5*8], rbx
    mov rbx, rax
    shr rbx, 32
    and rbx, 0xFFFFFFFF
    mov [gdt + 6*8], rbx        ; base63_32

    lgdt [gdtr]
    push qword 0x08
    lea rax, [rel .flush]
    push rax
    retfq
.flush:
    mov ax, 0x10
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov ax, 0x0
    mov fs, ax
    mov gs, ax

    mov ax, 0x28
    ltr ax

    ; RSP0 = irq_stack0 顶 (TSS 偏移 4)
    lea rax, [irq_stack0 + 4096]
    mov [tss + 4], rax

    ; (页表放行改由 Rust 侧 patch_user_region 走直映射完成)

    ; IDT 128 号门: DPL=3 让 ring3 能 int
    mov edi, 128
    mov rsi, strict qword syscall_int_entry
    mov edx, 0x08
    mov ecx, 0xEE
    call idt_set_gate
    ret

; rcx = va, 沿 PML4→PDPT→PD 全路 U/S 置位 + NX 清位
; 末级 4K 页时整 PD 的 512 个 PTE 全放行（.data 掉哪页都不怕）
global tss

; --- syscall 内核栈与保存槽 ---
; 放在本文件 .bss 段: 汇编定义的符号读写可靠 (Rust 的 static mut 在本裸机
; 环境下写入不可靠)。.bss 在内核高半区, 已由内核页表映射。
section .bss
global SYSCALL_USER_FRAME_RSP
SYSCALL_USER_FRAME_RSP: resq 1
SYSCALL_STACK: resb 16384

section .text
global syscall_int_entry
extern vmo_syscall
syscall_int_entry:
    ; --- 内核改用独立内核栈, 不再借用用户栈 ---
    ; 内核在用户栈上开栈帧会覆盖用户调用点的返回地址, syscall 返回后
    ; 用户态跳到被破坏的地址。改为: 寄存器帧仍按原布局建在用户栈 (供调度器
    ; 保存/恢复任务上下文, 与 IRQ 路径布局一致), 内核执行一律在独立内核栈。
    ; 中断门在 syscall 期间关中断, 单核下 syscall 不会嵌套, 故用单个栈。
    push qword 0                    ; err 垫平 — 帧统一成 22 槽, 和 IRQ 路径同布局
    push qword 128                  ; int_no
    push rax
    push rbx
    push rcx
    push rdx
    push rsi
    push rdi
    push rbp
    push r8
    push r9
    push r10
    push r11
    push r12
    push r13
    push r14
    push r15
    mov rbx, rsp                    ; rbx = 用户栈上的 frame 起点
    ; rbx 是 callee-saved 寄存器, rust_syscall_entry 会保护它,
    ; 故 .keep 时仍可用, 无需额外存槽。
    lea rax, [rel SYSCALL_STACK]
    add rax, 16384                  ; rax = 内核栈顶
    mov rsp, rax                    ; 切到内核栈
    mov rdi, rbx                    ; SyscallFrame* (在用户栈上)
    mov rax, [rdi + 112]            ; 系统调用号
    cmp rax, 9
    je .vmo
    cmp rax, 10
    je .vmo
    call rust_syscall_entry         ; 返回新 rsp (0=原地)
    jmp .swap
.vmo:
    call vmo_syscall
.swap:
    test rax, rax
    jz .keep
    mov rsp, rax                    ; yield/阻塞: 换栈切任务
    jmp .popregs
.keep:
    mov rsp, rbx                    ; rbx 仍是 frame 指针 (callee-saved)
.popregs:
    pop r15
    pop r14
    pop r13
    pop r12
    pop r11
    pop r10
    pop r9
    pop r8
    pop rbp
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop rbx
    pop rax
    add rsp, 16
    iretq

global user_stack_top
user_stack_top equ user_stack + 4096

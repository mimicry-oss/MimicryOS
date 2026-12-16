/* netdrv/netdrv.S — 用户态网卡驱动服务（RTL8139）
 *
 * 网络规范 §2/§4：驱动服务是 Ring3 进程，只做硬件搬运，不解析任何上层
 * 协议；协议栈服务是另一个 Ring3 进程，两者只靠 IPC 帧通道通信。
 * 规范 §7 红线：驱动服务只持硬件能力，不持协议栈或应用的任何能力。
 *
 * 内核只提供能力（规范 N1/N2/N4）：
 *   SYS_IO_READ(3) / SYS_IO_WRITE(19)      端口 I/O，范围受 CAP_IOPORT 约束
 *   SYS_PCI_READ(20) / SYS_PCI_WRITE(21)   PCI 配置空间
 *   SYS_DMA_ALLOC(22) / DMA_ADDR(23)       物理连续的 DMA 缓冲
 *
 * 装载约定（网络规范 §8，与 MFS 规范 5.2/5.3 相同）：
 *   平坦二进制装载到 0x400000，代码位置无关，入口结束调 SYS_EXIT(60)，
 *   不依赖 .bss，缓冲区来自 SYS_BRK。
 *
 * 本文件用 GAS / AT&T 语法。
 */

/* ---- syscall 号 ---- */
    .set SYS_IO_READ,      3
    .set SYS_IPC_SEND,     4
    .set SYS_YIELD,       12
    .set SYS_SLEEP,       14
    .set SYS_BRK,         15
    .set SYS_IO_WRITE,    19
    .set SYS_PCI_READ,    20
    .set SYS_PCI_WRITE,   21
    .set SYS_DMA_ALLOC,   22
    .set SYS_DMA_ADDR,    23
    .set SYS_CAP_GET,     27
    .set SYS_IPC_RECV_NB, 29
    .set SYS_EXIT,        60

/* ---- RTL8139 寄存器 ---- */
    .set RTL_MAC0,      0x00
    .set RTL_TSD0,      0x10
    .set RTL_TSAD0,     0x20
    .set RTL_RXBUF,     0x30
    .set RTL_CHIPCMD,   0x37
    .set RTL_CAPR,      0x38
    .set RTL_CBR,       0x3A
    .set RTL_RXCONFIG,  0x44

    .set RTL_CMD_RESET, 0x10
    .set RTL_CMD_RXENB, 0x08
    .set RTL_CMD_TXENB, 0x04
    .set RTL_TSD_OK,    0x8000
    .set RTL_TSD_SIZE,  0x1FFF

    .set RTL_RXBUF_SIZE, 8192
    .set RTL_RXHDR,      4      /* QEMU 接收环头: status(2) + length(2) */
    .set RTL_CAPR_OFF,   16     /* CAPR 寄存器值 = 内部读指针 - 16 */

/* ---- 常量 ---- */
    .set PCI_VENDOR_RTL,  0x10EC
    .set PCI_DEVICE_8139, 0x8139
    .set DMA_RX_PAGES,    2      /* 8KB 接收环 = 2 页 */
    .set DMA_TX_PAGES,    1      /* 2KB 发送缓冲 */
    .set FRAME_MAX,       1514
    .set FRAME_MIN,       60

/* 令牌与端点由内核写入本镜像的 .data 段 (位置无关, 随镜像走),
 * netdrv 用 RIP 相对寻址读取, 无需固定虚拟地址 */

/* 帧通道: 驱动→协议栈 */
    .set CHAN_RX_EP,      3

/* =========================================================================
 * 入口
 * ======================================================================= */
    .section .text
    .globl _start
_start:
    /* 令牌放栈上 (镜像的 .data 段只读, 写不进去);
     * 栈帧: rbp 指向初始栈顶, 令牌槽在 -8/-16 */
    mov %rsp, %rbp
    /* 取 I/O 硬件能力令牌 (内核按用途发放) */
    mov $1, %edi
    mov $SYS_CAP_GET, %eax
    int $0x80
    mov %rax, %rbx
    mov %ebx, %r12d
    test %r12d, %r12d
    jz L_fail_noToken
    cmp $-1, %rax
    je L_fail_noToken
    mov %r12d, -8(%rbp)

    /* 取帧通道端点令牌 (RX 方向: 驱动→协议栈) */
    mov $2, %edi
    mov $SYS_CAP_GET, %eax
    int $0x80
    mov %eax, %r12d
    mov %r12d, -16(%rbp)
    /* [fix] RX 端点全局副本: -16(%rbp) 在主循环中被 syscall 破坏
     * (实测读到代码地址 0x4a0439), 导致 frame_forward 用错误端点
     * IPC_SEND 返回 -1, netstack 永远收不到 ARP/SYN-ACK。 */
    mov %r12d, L_rx_ep(%rip)

    /* 取帧通道端点令牌 (TX 方向: 协议栈→驱动), 网络规范 4.2 的第二条单向通道 */
    mov $5, %edi
    mov $SYS_CAP_GET, %eax
    int $0x80
    mov %eax, %r12d
    mov %r12d, L_tx_ep(%rip)

    /* 重组缓冲: 协议栈→驱动 方向拼帧用 (规范: 缓冲区来自 SYS_BRK) */
    /* [fix] 内核 SYS_BRK 取 rsi!=0 ? rsi : rdi — 残留 rsi 是野卡, 两个都显式设 */
    mov $FRAME_MAX, %edi
    mov $FRAME_MAX, %esi
    mov $SYS_BRK, %eax
    int $0x80
    cmp $-1, %rax
    je L_fail_noBrk
    mov %rax, L_rx2_buf(%rip)


    /* ---- PCI 枚举: 找 10EC:8139 ---- */
    call pci_find_rtl8139
    test %eax, %eax
    jz L_fail_noNic
    mov %rax, %r12              /* r12d = io_base */

    /* 读 MAC (6 字节) */
    lea L_mac(%rip), %r13
    xor %r14d, %r14d
L_mac_loop:
    mov %r12d, %edi
    add %r14d, %edi
    add $RTL_MAC0, %edi
    call sys_inb
    mov %al, (%r13,%r14)
    inc %r14
    cmp $6, %r14
    jne L_mac_loop

    /* ---- 申请用户态缓冲 (SYS_BRK): 不用 .bss ---- */
    /* SYS_BRK(rdi=令牌, rsi=字节数) → rax=基址 */
    mov %ebx, %edi
    mov $0x2800, %esi             /* 要 10KB: 接收缓冲 1600 + 消息区 + 余量 */
    mov $SYS_BRK, %eax
    int $0x80
    cmp $-1, %rax
    je L_fail_noBrk
    mov %rax, %r15                /* r15 = 缓冲基址 */

    /* 布局: [0..1599] 接收帧缓冲, [1600..1647] IPC 消息 */
    lea 1600(%r15), %r14          /* r14 = 消息区 */

    /* ---- 分配 DMA 缓冲 ---- */
    mov %rbx, %rdi
    mov $DMA_RX_PAGES, %esi
    mov $SYS_DMA_ALLOC, %eax
    int $0x80
    cmp $-1, %rax
    je L_fail
    mov %rax, %r13                /* r13 = rx dma 句柄 */

    mov %rbx, %rdi
    mov %r13d, %esi
    lea L_dmaout(%rip), %rdx
    mov $SYS_DMA_ADDR, %eax
    int $0x80
    cmp $0, %rax
    jne L_fail
    mov L_dmaout(%rip), %r8       /* r8 = rx 物理地址 */
    mov L_dmaout+8(%rip), %r9     /* r9 = rx 虚拟地址 */

    /* 发送缓冲 */
    mov %rbx, %rdi
    mov $DMA_TX_PAGES, %esi
    mov $SYS_DMA_ALLOC, %eax
    int $0x80
    cmp $-1, %rax
    je L_fail
    mov %rax, %r13

    mov %rbx, %rdi
    mov %r13d, %esi
    lea L_dmaout(%rip), %rdx
    mov $SYS_DMA_ADDR, %eax
    int $0x80
    cmp $0, %rax
    jne L_fail
    mov L_dmaout(%rip), %r10      /* r10 = tx 物理地址 */
    mov L_dmaout+8(%rip), %r11    /* r11 = tx 虚拟地址 */

    /* ---- 配置网卡 ---- */
    mov %r9d, %edi
    mov $RTL_RXBUF_SIZE, %rcx
    xor %eax, %eax
    cld
    rep stosb

    mov %r12d, %edi
    add $RTL_RXBUF, %edi
    mov %r8d, %esi
    call sys_outl

    /* 启用 RX/TX */
    mov %r12d, %edi
    add $RTL_CHIPCMD, %edi
    mov $RTL_CMD_RXENB | RTL_CMD_TXENB, %esi
    call sys_outb

    mov %r12d, %edi
    add $RTL_RXCONFIG, %edi
    mov $0x0800000E, %esi
    call sys_outl

    /* 记状态 */
    mov %r12d, L_io_base(%rip)
    mov %r9, L_rx_virt(%rip)
    mov %r10, L_tx_phys(%rip)
    mov %r11, L_tx_virt(%rip)
    mov %r15, L_buf(%rip)
    mov %r14, L_msgbuf(%rip)
    mov -16(%rbp), %eax

    /* ---- 报告就绪 ---- */
    lea L_msg_ok(%rip), %rsi
    mov $L_msg_ok_len, %rdx
    mov $5, %edi
    mov $1, %eax
    int $0x80

    /* ---- 主循环 ---- */
L_loop:
    /* 先收协议栈要发的帧 (TX 方向) */
    call tx_poll
    test %eax, %eax
    jz 1f
    mov %eax, L_tx_frame_len(%rip)
    mov L_tx_frame_len(%rip), %eax
    call nic_send
1:
    call nic_recv
    test %eax, %eax
    jz L_sleep
    mov %rax, %rcx
    call frame_forward
L_sleep:
    /* 内核约定: SYS_SLEEP 读 rsi (init 也用 rsi); 原先放 rdi 会让
     * rsi 残留 L_msgbuf 指针 → delay 被钳到 6000 tick (60s), 主循环
     * 几乎不轮询, TX/RX 全堵。 */
    mov $1, %esi
    mov $SYS_SLEEP, %eax
    int $0x80
    jmp L_loop

L_fail_noToken:
    lea L_msg_noTok(%rip), %rsi
    mov $L_msg_noTok_len, %rdx
    mov $5, %edi
    mov $1, %eax
    int $0x80
    jmp L_fail_exit
L_fail_noNic:
    lea L_msg_noNic(%rip), %rsi
    mov $L_msg_noNic_len, %rdx
    mov $5, %edi
    mov $1, %eax
    int $0x80
    jmp L_fail_exit
L_fail_noBrk:
    lea L_msg_noBrk(%rip), %rsi
    mov $L_msg_noBrk_len, %rdx
    mov $5, %edi
    mov $1, %eax
    int $0x80
    jmp L_fail_exit
L_fail:
    lea L_msg_fail(%rip), %rsi
    mov $L_msg_fail_len, %rdx
    mov $5, %edi
    mov $1, %eax
    int $0x80
L_fail_exit:
    mov $60, %edi
    mov $SYS_EXIT, %eax
    int $0x80



/* =========================================================================
 * pci_find_rtl8139 — 返回 eax=io_base；找不到返回 0
 * ======================================================================= */
pci_find_rtl8139:
    /* slot 计数放 r15: r8 是 syscall 的 off 参数寄存器, 不能当循环变量 */
    xor %r15d, %r15d
1:
    mov %r15d, %esi            /* slot */
    xor %edi, %edi              /* bus */
    xor %edx, %edx              /* func */
    xor %ecx, %ecx              /* off */
    call sys_pci_read
    mov %rax, %r9
    mov %r9, %r10
    and $0xFFFF, %r10d          /* vendor */
    shr $16, %r9d               /* device */
    cmp $PCI_VENDOR_RTL, %r10d
    jne 2f
    cmp $PCI_DEVICE_8139, %r9d
    jne 2f

    /* 命中: 启用 IO + 总线主控 */
    mov %r15d, %esi
    xor %edi, %edi
    xor %edx, %edx
    mov $4, %ecx
    call sys_pci_read
    or $0x0005, %eax
    mov %eax, %r10d
    mov %r15d, %esi
    xor %edi, %edi
    xor %edx, %edx
    mov $4, %ecx
    mov %r10, %r8
    call sys_pci_write

    /* 读 BAR0 */
    mov %r15d, %esi
    xor %edi, %edi
    xor %edx, %edx
    mov $0x10, %ecx
    call sys_pci_read
    and $0xFFF0, %eax
    test %eax, %eax
    jz 3f
    ret
2:
    inc %r15d
    cmp $32, %r15d
    jb 1b
    xor %eax, %eax
    ret
3:
    xor %eax, %eax
    ret

/* =========================================================================
 * 端口 I/O 薄壳: edi=port, esi=value(写)
 * ======================================================================= */
sys_inb:
    mov $1, %edx
    jmp sys_io_read

sys_inw:
    mov $2, %edx
    jmp sys_io_read

sys_inl:
    mov $4, %edx
/* 内核约定: rdi=令牌 rsi=port rdx=size (读) */
sys_io_read:
    mov %edi, %esi
    mov $SYS_IO_READ, %eax
    jmp sys_io_call

sys_outb:
    mov $1, %edx
    jmp sys_io_write

sys_outw:
    mov $2, %edx
    jmp sys_io_write

sys_outl:
    mov $4, %edx
sys_io_write:
    /* [fix] 内核读 rsi=port / r10=value; 入口 edi=port, esi=value。
     * 先把 value 存入 r10, 再把 port 搬入 esi (sys_io_call 会覆盖 edi)。 */
    mov %rsi, %r10
    mov %edi, %esi
    mov $SYS_IO_WRITE, %eax
sys_io_call:
    mov $1, %edi              /* I/O 硬件能力句柄 */
    int $0x80
    ret

/* =========================================================================
 * PCI 配置空间薄壳
 *   sys_pci_read:  edi=bus esi=slot edx=func ecx=off → eax
 *   sys_pci_write: edi=bus esi=slot edx=func ecx=off r8d=value
 * ======================================================================= */
/* 内核约定: rdi=令牌 rsi=bus rdx=slot r10=func r8=off (r9=写值) */
/* 我的封装: edi=bus esi=slot edx=func ecx=off
 * 内核约定: rdi=令牌 rsi=bus rdx=slot r10=func r8=off (r9=写值) */
sys_pci_read:
    mov %rsi, %r11
    mov %rdx, %r10
    mov %rcx, %r8
    mov %rdi, %rsi
    mov %r11, %rdx
    mov $SYS_PCI_READ, %eax
    jmp sys_pci_call

sys_pci_write:
    /* [fix] 内核从 r9 取写值, 而调用方把 value 放 r8; 先搬到 r9。 */
    mov %r8, %r9
    mov %rsi, %r11
    mov %rdx, %r10
    mov %rcx, %r8
    mov %rdi, %rsi
    mov %r11, %rdx
    mov $SYS_PCI_WRITE, %eax
sys_pci_call:
    mov $1, %edi              /* I/O 硬件能力句柄 */
    int $0x80
    ret

/* =========================================================================
 * nic_recv — 轮询接收环 (Linux 8139too 驱动方式)
 * 用 ChipCmd & RxBufEmpty 判断有包, 不用 CBR/CAPR 比较
 * ======================================================================= */
nic_recv:
    mov L_io_base(%rip), %r12d

    /* 检查 ChipCmd & RxBufEmpty (bit 0): 0 = 有包 */
    mov %r12d, %edi
    add $RTL_CHIPCMD, %edi
    call sys_inb
    test $1, %al
    jnz L_recv_none             /* RxBufEmpty=1: 无包 */

    /* cur_rx 从软件变量取 (从 0 开始, 递增) */
    mov L_cur_rx(%rip), %r14d

    /* pkt = rx_virt + cur_rx */
    mov L_rx_virt(%rip), %r15
    add %r14, %r15

    movzwl (%r15), %r8d         /* status */
    movzwl 2(%r15), %r9d        /* plen = size+4 (含 CRC) */
    test $1, %r8d
    jz L_recv_skip              /* RxStatusOK=0: 包未就绪 */

    cmp $64, %r9d
    jb L_recv_skip
    cmp $1518, %r9d
    ja L_recv_skip

    sub $4, %r9d                /* 去掉 CRC */
    cmp $FRAME_MAX, %r9d
    jbe 1f
    mov $FRAME_MAX, %r9d
1:
    /* 拷到用户缓冲 */
    mov L_buf(%rip), %rdi
    lea 4(%r15), %rsi
    mov %r9, %rcx
    cld
    rep movsb

    /* 推进 cur_rx = (cur_rx + plen + 4 + 3) & ~3, 回写 CAPR */
    movzwl 2(%r15), %ecx
    add $4, %ecx                /* +4 = 含 CRC 的总长 */
    add $3, %ecx
    and $~3, %ecx
    add %r14, %rcx
    and $0x1FFF, %ecx
    mov %ecx, L_cur_rx(%rip)
    sub $RTL_CAPR_OFF, %ecx
    and $0x1FFF, %ecx
    mov %r12d, %edi
    add $RTL_CAPR, %edi
    mov %cx, %si
    call sys_outw

    mov %r9d, %eax
    ret

L_recv_skip:
    /* 包错误: 也推进 cur_rx */
    movzwl 2(%r15), %ecx
    add $4, %ecx
    add $3, %ecx
    and $~3, %ecx
    add %r14, %rcx
    and $0x1FFF, %ecx
    mov %ecx, L_cur_rx(%rip)
    sub $RTL_CAPR_OFF, %ecx
    and $0x1FFF, %ecx
    mov %r12d, %edi
    add $RTL_CAPR, %edi
    mov %cx, %si
    call sys_outw
    xor %eax, %eax
    ret

L_recv_none:
    xor %eax, %eax
    ret

/* =========================================================================
 * frame_forward — 把缓冲里的帧拆成 48 字节 IPC 消息发往帧通道
 *   ecx = 帧总长
 *   消息格式（规范 4.2）：
 *     u8 kind(1=起始片 2=后续片) u8 flags(bit0=最后片)
 *     u16 len(1..44) u8 data[44]
 * ======================================================================= */
frame_forward:
    /* [fix] 总长必须存独立变量: 原代码把它放 edx, 但循环内 SYS_IPC_SEND
     * 前 `mov $48,%edx` 把 edx 覆盖成消息大小, 导致末尾 `cmp %edx,%r8d`
     * 拿 48 当总长 — 60 字节帧被拆成 44+4=48, netstack 重组后 <60 丢弃,
     * 网关 ARP/SYN-ACK 全部收不到。 */
    mov %ecx, L_fw_total(%rip)
    mov %ecx, %edx              /* 本片计算用的剩余基数 */
    mov L_buf(%rip), %rsi       /* 源 */
    mov L_msgbuf(%rip), %rdi    /* 消息区 */
    xor %r8d, %r8d              /* 已发字节 */

1:
    /* 本片长度 = min(44, 剩余); 用 L_fw_total 而非 edx
     * (edx 被 SYS_IPC_SEND 的 $48 污染) */
    mov L_fw_total(%rip), %ecx
    sub %r8d, %ecx
    cmp $44, %ecx
    jbe 2f
    mov $44, %ecx
2:
    mov L_msgbuf(%rip), %rdi
    /* [fix] 起始片判定: 帧 offset==0 (r8==0), 不是"片长==44"。
     * 原条件导致 3 片以上的帧中间满 44 字节的片也被标 START,
     * netstack 重组被反复重置, 只剩末片 (<60) 丢弃 —
     * 60B 帧 (44+16) 碰巧能过, 133B HTTP 响应帧全丢。 */
    test %r8d, %r8d
    jnz 3f
    movb $1, (%rdi)             /* kind = 起始片 */
    jmp 4f
3:
    movb $2, (%rdi)             /* kind = 后续片 */
4:
    movb $0, 1(%rdi)
    mov %ecx, %eax
    mov %ax, 2(%rdi)

    /* data: 每片都从帧基址 + 已发偏移取源, 不能在上次 rep 后的 rsi 上再累加。 */
    mov L_msgbuf(%rip), %rdi
    add $4, %rdi
    mov L_buf(%rip), %rsi
    add %r8, %rsi               /* 源 = 帧基址 + 本片偏移 */
    mov %ecx, %r9d              /* rep movsb 会清 rcx, 先保存本片长度 */
    cld
    rep movsb

    /* 末片: flags bit0 = 1 (同样用 L_fw_total, 不能用被污染的 edx) */
    mov L_msgbuf(%rip), %rdi
    mov %r8d, %r10d
    add %r9d, %r10d
    mov L_fw_total(%rip), %ecx
    cmp %ecx, %r10d
    jne 5f
    movb $1, 1(%rdi)
5:
    /* SYS_IPC_SEND(4): rdi=端点令牌 rsi=消息 rdx=48 */
    mov L_rx_ep(%rip), %edi
    mov L_msgbuf(%rip), %rsi
    mov $48, %edx
    mov $SYS_IPC_SEND, %eax
    int $0x80
    cmp $-1, %rax
    je L_fw_retry

    add %r9d, %r8d
    mov L_fw_total(%rip), %ecx
    cmp %ecx, %r8d
    jb 1b
    ret

L_fw_retry:
    mov $SYS_YIELD, %eax
    int $0x80
    jmp 1b

/* ---- TX 方向 (协议栈→驱动): 收分片并重组, 再由 nic_send 发上网卡 ----
 * 网络规范 4.2: 帧由一个起始片加若干后续片组成, 收到带末片标志的为止;
 * 拼接途中收到新起始片要丢弃已拼部分; 帧长须在 60..1514 之间。
 * 返回: eax = 帧长 (重组完成), 0 = 尚无完整帧 */
tx_poll:
    push %rbx
    push %r12
    push %r13
    push %r14
    push %r15

    mov L_tx_ep(%rip), %r12d
    test %r12d, %r12d
    jz L_tx_none

    /* SYS_IPC_RECV_NB: rdi=端点, rsi=缓冲, rdx=长度输出指针, r8=能力输出指针 */
    mov %r12d, %edi
    mov L_msgbuf(%rip), %rsi
    lea L_rx2_len_tmp(%rip), %rdx
    lea L_rx2_cap_tmp(%rip), %r8
    mov $SYS_IPC_RECV_NB, %eax
    int $0x80
    cmp $-1, %rax
    je L_tx_none

    /* 消息布局: kind u8 @0, flags u8 @1, len u16 @2, data[44] @4 */
    mov L_msgbuf(%rip), %r13
    movzbl 0(%r13), %ebx        /* kind */
    movzbl 1(%r13), %r14d       /* flags */
    movzwl 2(%r13), %r15d       /* len */
    cmp $1, %ebx
    je L_tx_start
    cmp $2, %ebx
    je L_tx_cont
    jmp L_tx_none               /* 控制类消息: 驱动侧暂不处理 */

L_tx_start:
    /* 新起始片: 若之前拼了一半就丢弃重来 (规范 4.2) */
    movl $0, L_rx2_len(%rip)
    cmp $44, %r15d
    ja L_tx_none                /* len 必须在 1..44 */
    test %r15d, %r15d
    jz L_tx_none

L_tx_cont:
    mov L_rx2_buf(%rip), %rdi
    test %rdi, %rdi
    jz L_tx_none
    mov L_rx2_len(%rip), %ebx    /* 已拼长度 */
    mov %ebx, %r12d
    add %r15d, %r12d             /* 新长度 */
    cmp $1514, %r12d
    ja L_tx_drop                /* 超长: 丢弃并计数 */
    mov L_rx2_buf(%rip), %rdi
    add %rbx, %rdi               /* dst = buf + 旧长度 */
    lea 4(%r13), %rsi            /* src = msg + 4 */
    mov %r15d, %ecx

    cld
    rep movsb
    mov %r12d, L_rx2_len(%rip)

    test %r14d, %r14d           /* flags bit0 = 末片 */
    jz L_tx_none

    /* 帧长须在 60..1514 */
    cmp $60, %r12d
    jb L_tx_drop
    cmp $1514, %r12d
    ja L_tx_drop
    mov %r12d, %eax
    jmp L_tx_out

L_tx_drop:
    movl $0, L_rx2_len(%rip)
L_tx_none:
    xor %eax, %eax
L_tx_out:
    pop %r15
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    ret

nic_send:
    push %rbx
    push %r12
    push %r13
    push %r14

    mov %eax, %r14d             /* 帧长 */
    mov L_tx_virt(%rip), %r13
    test %r13, %r13
    jz L_ns_fail
    mov L_io_base(%rip), %r12d

    /* 拷帧到 TX 缓冲 */
    mov L_rx2_buf(%rip), %rsi
    mov %r13, %rdi
    mov %r14d, %ecx
    cld
    rep movsb

    /* [fix] TX 描述符轮转: RTL8139 有 4 组 TSAD/TSD, QEMU 内部维护
     * 发送指针; 反复写同一组 (0) 在首次发送后不再触发发送 —
     * 实测第二次 ARP reply 的 TSD0 写回 60/TOK 未置, 帧不出网卡。
     * 按 0..3 轮转, 与 Linux 8139too 驱动一致。 */
    mov L_tx_desc(%rip), %ebx
    and $3, %ebx

    /* TSAD(n) = TX 缓冲物理地址 */
    lea RTL_TSAD0(%r12,%rbx,4), %edi
    mov L_tx_virt(%rip), %rax
    mov %eax, %esi
    call sys_outl

    /* TSD(n) = 长度 (低 13 位), 写长度即启动发送 */
    lea RTL_TSD0(%r12,%rbx,4), %edi
    mov %r14d, %esi
    call sys_outl

    incl L_tx_desc(%rip)        /* 推进到下一描述符 */

    mov $1, %eax
    jmp L_ns_out
L_ns_fail:
    xor %eax, %eax
L_ns_out:
    pop %r14
    pop %r13
    pop %r12
    pop %rbx
    ret

/* =========================================================================
 * 数据段
 * ======================================================================= */
    .section .data
    .align 8
L_io_base:   .long 0
L_dig_out:   .byte 0
L_cur_rx:    .long 0    /* 接收环读指针 (软件变量, 从 0 开始) */
L_dmaout:    .quad 0, 0
L_rx_virt:   .quad 0
L_tx_phys:   .quad 0
L_tx_virt:   .quad 0
L_buf:       .quad 0
L_msgbuf:    .quad 0
L_tx_ep:     .quad 0        /* 帧通道 TX 方向端点 (协议栈→驱动) */
L_rx_ep:     .long 0        /* [fix] RX 端点全局副本 */
L_fw_total:  .long 0        /* [fix] frame_forward 总长 (避免被 IPC 消息大小覆盖) */
L_tx_desc:   .long 0        /* [fix] TX 描述符轮转游标 0..3 */
L_rx2_buf:   .quad 0        /* 重组缓冲: 协议栈→驱动 方向收到的整帧 */
L_rx2_len:   .long 0        /* 已拼出的字节数 */
L_tx_frame_len: .long 0     /* tx_poll 帧长暂存 (调试写屏会改 rax) */
L_rx2_msg:   .quad 0        /* 收消息缓冲 */
L_rx2_len_tmp: .quad 0       /* 接收长度输出 */
L_rx2_cap_tmp: .quad 0       /* 接收能力输出 */

L_mac:       .space 6
L_brk_base:  .quad 0     /* 内核写: 用户态堆基址 */
L_ptrbuf:    .space 8
L_msg_ok:    .ascii "NETDRV READY"
L_msg_ok_len = . - L_msg_ok
L_msg_fail:  .ascii "NETDRV FAIL"
L_msg_fail_len = . - L_msg_fail
L_msg_noTok: .ascii "NETDRV NO TOKEN"
L_msg_noTok_len = . - L_msg_noTok
L_msg_noNic: .ascii "NETDRV NO NIC"
L_msg_noNic_len = . - L_msg_noNic
L_msg_noBrk: .ascii "NETDRV NO BRK"
L_msg_noBrk_len = . - L_msg_noBrk
    .section .netdrv_tokens,"a"
    .align 8
    /* [fix] 令牌槽: 内核 spawn 时写 IO 能力与帧通道端点 (各 4 字节)。
     * 段必须非空, 否则链接器丢弃 → 内核硬编码偏移补丁到代码区。 */
    .long 0                  /* 槽 0: I/O 能力令牌 (NETDRV_TOKEN_OFF+0) */
    .long 0                  /* 槽 1: 帧通道端点令牌 (NETDRV_TOKEN_OFF+4) */

    .section .rodata

    .section .note.GNU-stack,"",@progbits

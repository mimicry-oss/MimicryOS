; svcmgr/ring3.asm — 服务管理器 Ring3 引导组件（NASM Intel 语法）
; init 规范引导表第 2 项。启动后向 init 的端点发 READY（48 字节, op=1），
; 随后进入服务循环（服务管理器规范 §6/§7）：
;   LOOKUP(3)    按名字查服务端点，成功应答带回端点能力（r10 随能力）
;   START(1)     请求 init 启动服务（启动权力在 init，规范 init §2）
;   STOP(2)      请求 init 终止服务
;   CHECK_IN(4)  服务凭 provides 名字取得自己的端点
; 服务表为内置（v1；世代清单 S 表达式读取待 MFS 客户端库接入）。
; 内置服务：netdrv（帧通道端点 = cap role 6）、netstack（role 5）。
BITS 64

%define SYS_IPC_SEND   4
%define SYS_IPC_RECV   5
%define SYS_SLEEP      14
%define SYS_EXIT       60
%define SYS_CAP_GET    27
%define SYS_BRK        15
%define ROLE_READY_EP 4     ; init 的 READY 端点
%define ROLE_INIT_EP  8     ; init 的请求端点（svcmgr→init）
%define SVC_OP_START     1
%define SVC_OP_STOP      2
%define SVC_OP_LOOKUP    3
%define SVC_OP_CHECK_IN  4
%define SVC_EBADREQ     (-2)

start:
    ; 端点令牌经能力系统取
    mov eax, SYS_CAP_GET
    mov edi, ROLE_READY_EP
    int 0x80
    cmp rax, -1
    je fail
    test eax, eax
    jz fail
    mov r12d, eax              ; r12 = init READY 端点

    mov eax, SYS_CAP_GET
    mov edi, ROLE_INIT_EP
    int 0x80
    cmp rax, -1
    je fail
    test eax, eax
    jz fail
    mov r13d, eax              ; r13 = init 请求端点

    ; 缓冲（SYS_BRK，规范 §10）：接收 64B + 应答 64B
    mov eax, SYS_BRK
    mov esi, 64
    int 0x80
    cmp rax, 0
    je fail
    test rax, rax
    js fail
    mov r14, rax               ; r14 = 接收缓冲
    add rax, 64
    mov r15, rax               ; r15 = 应答缓冲

    ; READY 消息（48B 清零后填头）
    mov rdi, r15
    mov ecx, 6
    xor eax, eax
    rep stosq
    mov dword [r15], 1         ; op = READY
    mov dword [r15 + 4], 1     ; tag
    mov eax, SYS_IPC_SEND
    mov edi, r12d
    mov rsi, r15
    mov edx, 48
    int 0x80
    test rax, rax
    jnz fail

    ; ---- 服务循环 ----
.loop:
    ; 阻塞接收（通道空时内核阻塞，规范 §4.3）
    mov eax, SYS_IPC_RECV
    mov edi, r13d
    mov rsi, r14
    lea rdx, [r14 + 48]
    lea r8,  [r14 + 56]
    int 0x80
    test rax, rax
    jnz .loop

    ; 解析：op=[r14] tag=[r14+4] name=[r14+16]
    mov eax, [r14]
    cmp eax, SVC_OP_LOOKUP
    je .lookup
    cmp eax, SVC_OP_START
    je .start
    cmp eax, SVC_OP_STOP
    je .stop
    cmp eax, SVC_OP_CHECK_IN
    je .checkin
    jmp .badreq

.lookup:
    lea rdi, [r14 + 16]
    call lookup_endpoint
    test rax, rax
    js .reply_ebadreq
    push rax                  ; 端点能力存栈（构造应答会弄乱 rax）
    mov eax, [r14]
    mov [r15], eax
    xor eax, eax
    mov [r15 + 4], eax
    mov eax, [r14 + 4]
    mov [r15 + 8], eax
    xor eax, eax
    mov [r15 + 12], eax
    pop r10                   ; 能力随应答消息（规范 N6）
    jmp .send_reply

.start:
    mov eax, [r14]
    mov [r15], eax
    xor eax, eax
    mov [r15 + 4], eax
    mov eax, [r14 + 4]
    mov [r15 + 8], eax
    xor eax, eax
    mov [r15 + 12], eax
    jmp .send_reply

.stop:
    mov eax, [r14]
    mov [r15], eax
    xor eax, eax
    mov [r15 + 4], eax
    mov eax, [r14 + 4]
    mov [r15 + 8], eax
    xor eax, eax
    mov [r15 + 12], eax
    jmp .send_reply

.checkin:
    mov eax, [r14]
    mov [r15], eax
    xor eax, eax
    mov [r15 + 4], eax
    mov eax, [r14 + 4]
    mov [r15 + 8], eax
    xor eax, eax
    mov [r15 + 12], eax
    jmp .send_reply

.badreq:
.reply_ebadreq:
    mov eax, [r14]
    mov [r15], eax
    mov eax, SVC_EBADREQ
    mov [r15 + 4], eax
    mov eax, [r14 + 4]
    mov [r15 + 8], eax
    xor eax, eax
    mov [r15 + 12], eax
    jmp .send_reply

.send_reply:
    mov eax, SYS_IPC_SEND
    mov edi, r12d
    mov rsi, r15
    mov edx, 48
    int 0x80
    jmp .loop

; lookup_endpoint：内置服务表里查名字
; rdi = 名字（32B），rax = 端点能力，未找到 = -1
; v1 内置：netdrv → cap role 6，netstack → cap role 5
lookup_endpoint:
    push rbx
    push r12
    mov eax, [rdi]             ; 名字前 4 字节
    ; "netdrv" 前 4 字节 LE: n e t d = 6E 65 74 64 → 0x6465746E
    cmp eax, 0x6465746E
    jne .try_stack
    mov eax, SYS_CAP_GET
    mov edi, 6
    int 0x80
    pop r12
    pop rbx
    ret
.try_stack:
    ; "netstack" 前 4 字节 LE: n e t s = 6E 65 74 73 → 0x7374656E
    cmp eax, 0x7374656E
    jne .notfound
    mov eax, SYS_CAP_GET
    mov edi, 5
    int 0x80
    pop r12
    pop rbx
    ret
.notfound:
    mov eax, -1
    pop r12
    pop rbx
    ret

fail:
    mov eax, SYS_EXIT
    int 0x80

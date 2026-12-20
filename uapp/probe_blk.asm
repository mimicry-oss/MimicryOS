; uapp/probe_blk.asm — 块设备系统调用探针 (NASM -f bin)
; 从 0x3FF000 取令牌, 调 SYS_BLKRD(17) 读 LBA 20000 一扇区到 0x420000,
; 成功写 'O' 到 fd4(行21), 失败写 'E'。用于隔离 SYS_BLKR* 是否可用。
BITS 64

start:
    mov rdi, [0x3FF000]         ; 令牌 (内核写在固定页)
    mov esi, 20000              ; lba
    mov edx, 1                  ; 扇区数
    mov r8, 0x420000            ; 用户缓冲 (已放行)
    mov eax, 17                 ; SYS_BLKRD
    int 0x80

    test rax, rax
    jnz .done            ; 失败: 不打印, 有像素即代表成功
    lea rsi, [rel msg_ok]
.ok:
    mov eax, 1                  ; SYS_WRITE
    mov edi, 4                  ; fd 4 → 行 21
    mov edx, 1
    int 0x80
.done:
    mov eax, 60                 ; SYS_EXIT
    int 0x80

msg_ok:  db "O"
msg_err: db "E"

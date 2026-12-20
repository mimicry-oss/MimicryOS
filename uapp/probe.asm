; uapp/probe.asm — 装载路径探针 (NASM -f bin)
; 用与 MFS 相同的装载方式 (固定地址 + 静态内核栈) 验证 ring3 帧是否可用。
; 行为: write(4, "PROBE OK") → 屏幕第 21 行, 然后 SYS_EXIT(0)。
BITS 64

start:
    mov eax, 1                  ; SYS_WRITE
    mov edi, 4                  ; fd 4 → 行 21
    lea rsi, [rel msg]
    mov edx, msg.len
    int 0x80
    mov eax, 60                 ; SYS_EXIT
    int 0x80

msg: db "PROBE OK"
.len equ $ - msg

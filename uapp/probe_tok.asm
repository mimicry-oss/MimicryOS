; uapp/probe_tok.asm — 显示令牌页内容 (两位十六进制) 到 fd4 行21
BITS 64

start:
    mov rdi, [0x3FF000]         ; 令牌值
    mov r9, rdi                 ; 原值留一份
    shr rdi, 4
    and rdi, 0x0F
    lea rsi, [rel hexmap]
    mov al, [rsi + rdi]
    mov [rel out], al
    mov rdi, r9
    and rdi, 0x0F
    mov al, [rsi + rdi]
    mov [rel out + 1], al

    mov eax, 1                  ; SYS_WRITE
    mov edi, 4                  ; fd4 → 行21
    lea rsi, [rel out]
    mov edx, 2
    int 0x80
    mov eax, 60
    int 0x80

hexmap: db "0123456789ABCDEF"
out:    db 0, 0

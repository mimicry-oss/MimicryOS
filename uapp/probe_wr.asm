; uapp/probe_wr.asm — 块设备写探针: 写 1 扇区 0xAA 到 LBA 25000
BITS 64

start:
    ; 填 512 字节 0xAA 到 0x420000
    mov rdi, 0x420000
    mov ecx, 512
    mov al, 0xAA
    rep stosb

    mov rdi, [0x3FF000]         ; 令牌
    mov esi, 25000              ; lba
    mov edx, 1                  ; 扇区数
    mov r8, 0x420000            ; 缓冲
    mov eax, 18                 ; SYS_BLKWR
    int 0x80

    mov rsi, msgE
    test rax, rax
    jnz .out
    lea rsi, [rel msgW]
.out:
    mov eax, 1
    mov edi, 4
    mov edx, 1
    int 0x80
    mov eax, 60
    int 0x80

msgW: db "W"
msgE: db "E"

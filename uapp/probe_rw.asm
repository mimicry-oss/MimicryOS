; uapp/probe_rw.asm — 写后读回比对: LBA 25000 写 0xAA, 读回比对
; 一致 → 'Y', 不一致 → 'N'
BITS 64

start:
    ; 填 512B 0xAA
    mov rdi, 0x420000
    mov ecx, 512
    mov al, 0xAA
    rep stosb
    ; 写
    mov rdi, [0x3FF000]
    mov esi, 25000
    mov edx, 1
    mov r8, 0x420000
    mov eax, 18
    int 0x80
    test rax, rax
    jnz .no
    ; 清缓冲再读回
    mov rdi, 0x420000
    mov ecx, 512
    xor al, al
    rep stosb
    mov rdi, [0x3FF000]
    mov esi, 25000
    mov edx, 1
    mov r8, 0x420000
    mov eax, 17
    int 0x80
    test rax, rax
    jnz .no
    cmp byte [0x420000], 0xAA
    jne .no
    cmp byte [0x4201FF], 0xAA
    jne .no
    lea rsi, [rel msgY]
    jmp .out
.no:
    lea rsi, [rel msgN]
.out:
    mov eax, 1
    mov edi, 4
    mov edx, 1
    int 0x80
    mov eax, 60
    int 0x80

msgY: db "Y"
msgN: db "N"

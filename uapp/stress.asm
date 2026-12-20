; uapp/stress.asm — syscall 压力测试 (NASM -f bin 裸二进制)
; 行为: 连续执行 SYS_SLEEP(1) 若干次, 每轮用 fd8(行25) 写一个标记,
; 循环结束用 fd6(行23) 输出 "DONE"。定位多轮 syscall 后的崩溃点。
BITS 64

%define SYS_WRITE 1
%define SYS_SLEEP 14
%define SYS_EXIT  60

start:
    mov r12, 200                ; 循环次数

.loop:
    mov eax, SYS_SLEEP
    xor edi, edi
    mov esi, 1
    int 0x80

    ; fd8 写单字符进度 (同一个字母覆盖同一格, 只看是否有输出)
    mov eax, SYS_WRITE
    mov edi, 8
    mov esi, progress
    mov edx, 1
    int 0x80

    dec r12
    jnz .loop

    mov eax, SYS_WRITE
    mov edi, 6
    mov esi, done
    mov edx, 4
    int 0x80

    mov eax, SYS_EXIT
    int 0x80

progress:   db 'X'
done: db "DONE"

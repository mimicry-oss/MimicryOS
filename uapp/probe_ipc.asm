; uapp/probe_ipc.asm -- N5/N6 runtime self-test (NASM -f bin)
; Self-contained: no dependency on any pre-existing token.
;   1. SYS_EP_CREATE x2 -> T1, T2          (N5 dynamic endpoints)
;   2. send "hi" on T2, handing over a copy of T1  (N6 cap travels with IPC)
;   3. recv on T2, verify payload "hi" and a received cap
;   4. send "back" using the received endpoint token (proves it is usable)
; Result written to fd7 (row 24): 'E'=endpoints created, '6'=N5+N6 ok, 'N'=fail
BITS 64

%define SYS_EP_CREATE 28
%define SYS_IPC_SEND   4
%define SYS_IPC_RECV   5

start:
    mov qword [0x02010000], 0     ; len_out (u64)
    mov qword [0x02010008], 0     ; cap_out (u32)

    ; --- N5: create two endpoints on demand ---
    mov eax, SYS_EP_CREATE
    xor edi, edi
    int 0x80
    mov r12, rax                   ; T1
    test rax, rax
    jz .n5fail

    mov eax, SYS_EP_CREATE
    xor edi, edi
    int 0x80
    mov r13, rax                   ; T2
    test rax, rax
    jz .n5fail

    mov byte [0x02010200], 'E'    ; N5 passed

    ; --- N6: send on T2, handing over a copy of T1 ---
    mov eax, SYS_IPC_SEND
    mov edi, r13d                  ; endpoint = T2
    lea rsi, [rel payload]
    mov edx, 2
    mov r10, r12                   ; send_cap = T1
    int 0x80
    test rax, rax
    jnz .n6fail

    ; --- N6: recv on T2 ---
    mov eax, SYS_IPC_RECV
    mov edi, r13d                  ; endpoint = T2
    mov rsi, 0x02010100
    mov rdx, 0x02010000            ; &len_out
    mov r8, 0x02010008             ; &cap_out
    int 0x80
    test rax, rax
    jnz .n6fail
    cmp byte [0x02010100], 'h'
    jne .n6fail
    cmp byte [0x02010101], 'i'
    jne .n6fail
    cmp dword [0x02010008], 0
    je .n6fail                     ; received cap must not be 0
    mov r14d, [0x02010008]         ; received endpoint token

    ; --- N6: send again using the received endpoint ---
    mov eax, SYS_IPC_SEND
    mov edi, r14d                  ; endpoint = received token
    lea rsi, [rel payload2]
    mov edx, 4
    xor r10, r10                   ; hand over nothing
    int 0x80
    test rax, rax
    jnz .n6fail

    mov byte [0x02010201], '6'
    jmp .out
.n5fail:
    mov byte [0x02010200], 'N'
    jmp .out
.n6fail:
    mov byte [0x02010201], 'N'
.out:
    mov eax, 1
    mov edi, 7                     ; fd7 -> row 24 (init row, currently empty)
    lea rsi, [0x02010200]
    mov edx, 2
    int 0x80
    mov eax, 60
    int 0x80

payload:  db "hi"
payload2: db "back"
/* init/rs/mini.S — memset/memcpy 桩 (GAS 语法)
 * Init::new 的数组初始化需要; 逐字节实现, 正确性优先
 */
    .code64
    .text
    .globl memset
    .globl memcpy

/* memset: rdi=dst, rsi=val, rdx=len → rax=dst */
memset:
    testq %rdx, %rdx
    jz 2f
1:
    movb %sil, (%rdi)
    incq %rdi
    decq %rdx
    jnz 1b
2:
    movq %rdi, %rax
    ret

/* memcpy: rdi=dst, rsi=src, rdx=len → rax=dst */
memcpy:
    pushq %rdi
    testq %rdx, %rdx
    jz 3f
4:
    movzbq (%rsi), %rax
    movb %al, (%rdi)
    incq %rsi
    incq %rdi
    decq %rdx
    jnz 4b
3:
    popq %rdi
    movq %rdi, %rax
    ret

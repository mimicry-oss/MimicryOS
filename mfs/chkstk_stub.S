/* ___chkstk_ms 桩: mingw 对大栈帧自动插入的栈探测调用。
 * MSVC 构建用 /Gs9999999 禁掉了它; GCC 没有等价开关, 链接缺符号。
 * 本内核的 ring3 栈全部预映射 (静态区或 BRK), 无需增长探测 —
 * 探测语义 = 分配 rax 字节并逐页触碰, 这里只保留分配部分。 */
    .text
    .globl ___chkstk_ms
___chkstk_ms:
    testq %rax, %rax
    jz 1f
    subq %rax, %rsp
1:  ret

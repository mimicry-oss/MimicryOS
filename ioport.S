/* ioport.S — 32 位端口 I/O 原语（内核侧）
 *
 * 内核替用户态驱动服务执行端口访问时用（网络规范 N2）。
 * 纯 GAS / AT&T 语法。
 *
 * 导出：
 *   unsigned int  port_inl(unsigned short port);
 *   void          port_outl(unsigned short port, unsigned int val);
 */

    .section .text
    .globl port_inl
port_inl:
    mov %di, %dx
    inl %dx, %eax
    ret

    .globl port_outl
port_outl:
    mov %di, %dx
    mov %esi, %eax
    outl %eax, %dx
    ret

    .section .note.GNU-stack,"",@progbits

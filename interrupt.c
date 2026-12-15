/* interrupt.c - 中断分发器（他的，frame 字段 32→64 位改名） */
#include "idt.h"
#include "console.h"
#include "pic.h"

extern interrupt_handler_t interrupt_handlers[];
static const char* exception_names[] = {
    "Division by zero", "Debug", "NMI", "Breakpoint",
    "Overflow", "Bound range", "Invalid opcode", "Device not available",
    "Double fault", "Coprocessor", "Invalid TSS", "Segment not present",
    "Stack fault", "GPF", "Page fault", "Reserved",
    "x87 FPU", "Alignment check", "Machine check", "SIMD FP",
    "Virtualization", "Control protection", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved",
    "Reserved", "Reserved", "Security", "Reserved"
};

/* [test] 返回新 rsp (0=不切换): ring3 异常杀任务继续跑, 机关同 IRQ 抢占 */
unsigned long long interrupt_dispatcher(interrupt_frame_t* frame) {
    if (frame->int_no < 32) {
        /* [test] 钩子: ring3 故障不拖垮内核 (MFS 规范 §2), ring0 仍停机 */
        {
            extern unsigned long long rust_fault_kill(interrupt_frame_t* frame);
            unsigned long long nrsp = rust_fault_kill(frame);
            if (nrsp != 0) {
                return nrsp;
            }
        }
        print("\n!!! CPU Exception !!!\n  ");
        print(exception_names[frame->int_no]);
        print("\n  RIP: ");
        print_hex((unsigned int)(frame->rip >> 32));  /* 高 32 位先顶着, 反正内核住在高地址 */
        print_hex((unsigned int)frame->rip);
        if (frame->int_no == 14) {
            /* 调试: 页错误故障地址 CR2 (定位用户态页错误) */
            unsigned long long cr2;
            __asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
            print("\n  CR2: ");
            print_hex((unsigned int)(cr2 >> 32));
            print_hex((unsigned int)cr2);
        }
        print("\n  System halted!\n");
        while(1) { __asm__ volatile("hlt"); }
    }
    return 0;
}

unsigned long long irq_dispatcher(interrupt_frame_t* frame) {
    int irq = (int)frame->int_no - IRQ_BASE;
    pic_send_eoi((unsigned char)irq);
    if (interrupt_handlers[frame->int_no]) {
        return interrupt_handlers[frame->int_no](frame);
    }
    return 0;
}

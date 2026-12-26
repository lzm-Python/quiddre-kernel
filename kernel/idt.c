#include "k.h"
#include "io.h"

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t type_attr;
    uint16_t offset_mid;
    uint32_t offset_high;
    uint32_t zero;
} __attribute__((packed));

struct idt_ptr {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

static struct idt_entry g_idt[256];
static struct idt_ptr g_idtr;
static void (*g_hooks[16])(struct regs *);

extern void idt_load(void *idtr);
extern void isr0(void);  extern void isr1(void);  extern void isr2(void);  extern void isr3(void);
extern void isr4(void);  extern void isr5(void);  extern void isr6(void);  extern void isr7(void);
extern void isr8(void);  extern void isr9(void);  extern void isr10(void); extern void isr11(void);
extern void isr12(void); extern void isr13(void); extern void isr14(void); extern void isr15(void);
extern void isr16(void); extern void isr17(void); extern void isr18(void); extern void isr19(void);
extern void isr20(void); extern void isr21(void); extern void isr22(void); extern void isr23(void);
extern void isr24(void); extern void isr25(void); extern void isr26(void); extern void isr27(void);
extern void isr28(void); extern void isr29(void); extern void isr30(void); extern void isr31(void);
extern void isr32(void); extern void isr33(void); extern void isr34(void); extern void isr35(void);
extern void isr36(void); extern void isr37(void); extern void isr38(void); extern void isr39(void);
extern void isr40(void); extern void isr41(void); extern void isr42(void); extern void isr43(void);
extern void isr44(void); extern void isr45(void); extern void isr46(void); extern void isr47(void);
extern void isr128(void);
extern void isr129(void);

static void *const g_stubs[48] = {
    (void *)isr0,  (void *)isr1,  (void *)isr2,  (void *)isr3,
    (void *)isr4,  (void *)isr5,  (void *)isr6,  (void *)isr7,
    (void *)isr8,  (void *)isr9,  (void *)isr10, (void *)isr11,
    (void *)isr12, (void *)isr13, (void *)isr14, (void *)isr15,
    (void *)isr16, (void *)isr17, (void *)isr18, (void *)isr19,
    (void *)isr20, (void *)isr21, (void *)isr22, (void *)isr23,
    (void *)isr24, (void *)isr25, (void *)isr26, (void *)isr27,
    (void *)isr28, (void *)isr29, (void *)isr30, (void *)isr31,
    (void *)isr32, (void *)isr33, (void *)isr34, (void *)isr35,
    (void *)isr36, (void *)isr37, (void *)isr38, (void *)isr39,
    (void *)isr40, (void *)isr41, (void *)isr42, (void *)isr43,
    (void *)isr44, (void *)isr45, (void *)isr46, (void *)isr47,
};

static const char *const g_exc_name[32] = {
    "divide error", "debug", "NMI", "breakpoint", "overflow", "bound range",
    "invalid opcode", "device not available", "double fault", "coprocessor segment",
    "invalid TSS", "segment not present", "stack fault", "general protection",
    "page fault", "reserved", "x87 FP", "alignment check", "machine check",
    "SIMD FP", "virtualization", "control protection", "reserved", "reserved",
    "reserved", "reserved", "reserved", "reserved", "hypervisor injection",
    "VMM communication", "security", "reserved",
};

/* ist: 0 = keep current stack, N = TSS.istN; attr 0x8E = ring0 int gate */
static void set_gate_attr(int vec, void *handler, uint8_t ist, uint8_t attr) {
    uint64_t addr = (uint64_t)handler;
    g_idt[vec].offset_low = (uint16_t)(addr & 0xFFFF);
    g_idt[vec].selector = 0x08;
    g_idt[vec].ist = ist;
    g_idt[vec].type_attr = attr;
    g_idt[vec].offset_mid = (uint16_t)((addr >> 16) & 0xFFFF);
    g_idt[vec].offset_high = (uint32_t)(addr >> 32);
    g_idt[vec].zero = 0;
}

static void set_gate(int vec, void *handler, uint8_t ist) {
    set_gate_attr(vec, handler, ist, 0x8E);
}

static void pic_remap(void) {
    outb(0x20, 0x11); io_wait();
    outb(0xA0, 0x11); io_wait();
    outb(0x21, 0x20); io_wait();
    outb(0xA1, 0x28); io_wait();
    outb(0x21, 0x04); io_wait();
    outb(0xA1, 0x02); io_wait();
    outb(0x21, 0x01); io_wait();
    outb(0xA1, 0x01); io_wait();
    outb(0x21, 0xFF); /* mask everything; drivers unmask */
    outb(0xA1, 0xFF);
}

void irq_register(int irq, void (*fn)(struct regs *)) {
    if (irq < 0 || irq > 15) {
        return;
    }
    g_hooks[irq] = fn;
    if (apic_on()) {
        apic_route_irq(irq); /* IOAPIC 模式：不碰 8259 的屏蔽字 */
        return;
    }
    if (irq < 8) {
        outb(0x21, inb(0x21) & (uint8_t)~(1 << irq));
    } else {
        outb(0xA1, inb(0xA1) & (uint8_t)~(1 << (irq - 8)));
        outb(0x21, inb(0x21) & (uint8_t)~(1 << 2)); /* cascade */
    }
}

void irq_mask(int irq) {
    if (irq < 0 || irq > 15) {
        return;
    }
    if (apic_on()) {
        apic_route_irq_mask(irq, 1);
        return;
    }
    if (irq < 8) {
        outb(0x21, inb(0x21) | (uint8_t)(1 << irq));
    } else {
        outb(0xA1, inb(0xA1) | (uint8_t)(1 << (irq - 8)));
    }
}

void irq_unmask(int irq) {
    if (irq < 0 || irq > 15) {
        return;
    }
    if (apic_on()) {
        apic_route_irq_mask(irq, 0);
        return;
    }
    if (irq < 8) {
        outb(0x21, inb(0x21) & (uint8_t)~(1 << irq));
    } else {
        outb(0xA1, inb(0xA1) & (uint8_t)~(1 << (irq - 8)));
        outb(0x21, inb(0x21) & (uint8_t)~(1 << 2));
    }
}

/* without IST a fault inside a fault handler triple-faults and reboots the box.
 * with IST1 the CPU always has a sane stack, so we can actually talk about it. */
static void double_fault(struct regs *r) {
    kprintf("\n*** EXCEPTION 8: double fault (caught on IST stack) ***\n");
    kprintf("this would have been a triple fault and a silent reboot\n");
    kprintf("err  = %p\n", (void *)r->err);
    kprintf("rip  = %p  cs = %p  rflags = %p\n", (void *)r->rip, (void *)r->cs, (void *)r->rflags);
    kprintf("rsp  = %p  ss = %p  cr2 = %p\n", (void *)r->rsp, (void *)r->ss, (void *)read_cr2());
    kprintf("machine halted, press nothing: fix the handler and reboot\n");
    cpu_cli();
    for (;;) {
        cpu_halt();
    }
}

void isr_dispatch(struct regs *r) {
    uint64_t vec = r->vector;
    if (vec == 128) {
        syscall_dispatch(r);
        return;
    }
    if (vec == 129) {
        sched_switch_from(r); /* 自愿让出，落地在调度器里 */
        return;
    }
    if (vec == 14 && r->cs == 0x2B) {
        /* 用户态缺页：栈往下长、用户堆往上长，都按需补页；
         * err bit0=1 说明页存在但权限不对，那才是真犯规。 */
        uint64_t cr2 = read_cr2();
        uint64_t page = cr2 & ~0xFFFull;
        /* QK 0.3：写到一个共享页上——先复制一页再让它写，这就是 CoW */
        if ((r->err & 1) && (r->err & 2)) {
            if (cow_break_virt(read_cr3(), page) == 0) {
                return;
            }
        }
        int want_stack = ((page < USER_DEMO_STACK_TOP && page + USER_STACK_BAND >= USER_DEMO_STACK_TOP) ||
                          (page < USER_ELF_STACK_TOP && page + USER_STACK_BAND >= USER_ELF_STACK_TOP));
        int want_heap = (page >= USER_HEAP_BASE && page < USER_HEAP_END);
        if (!(r->err & 1) && (want_stack || want_heap)) {
            uint64_t pml4 = read_cr3();
            if (vmm_user_phys_at(pml4, page) == 0) {
                uint64_t phys = pmm_alloc_page();
                if (phys) {
                    uint8_t *z = (uint8_t *)(phys + hhdm_offset());
                    for (int i = 0; i < 4096; i++) {
                        z[i] = 0;
                    }
                    vmm_map_user_flags(pml4, page, phys, VMM_UP_RW | VMM_UP_NX);
                }
            }
            if (vmm_user_phys_at(pml4, page) != 0) {
                return; /* 回去重跑这条指令 */
            }
        }
        kprintf("\n[user] PAGE FAULT at %p err=%p rip=%p\n",
                (void *)cr2, (void *)r->err, (void *)r->rip);
        proc_kill("unmapped user page");
    }
    if (vec < 32) {
        /* 从 CPL3 进来的异常不是内核 bug，是用户程序犯规：杀掉它，回 shell */
        if (r->cs == 0x2B) {
            kprintf("\n[user] EXCEPTION %u (%s) at CPL3\n",
                    (unsigned)vec, g_exc_name[vec]);
            kprintf("[user] rip=%p err=%p cr2=%p rsp=%p\n",
                    (void *)r->rip, (void *)r->err, (void *)read_cr2(), (void *)r->rsp);
            proc_kill("usermode fault, not a kernel panic");
        }
        if (vec == 8) {
            double_fault(r);
        }
        kprintf("\n*** EXCEPTION %u: %s ***\n", (unsigned)vec, g_exc_name[vec]);
        if (vec == 14) {
            kprintf("cr2 = %p\n", (void *)read_cr2());
        }
        panic_regs("unhandled CPU exception", r);
    }
    if (vec >= 32 && vec < 48) {
        int irq = (int)(vec - 32);
        /* EOI 必须在钩子之前发：调度器可能在里面换栈离开，永远不回来 */
        if (apic_on()) {
            apic_eoi();
        } else {
            if (irq >= 8) {
                outb(0xA0, 0x20);
            }
            outb(0x20, 0x20);
        }
        if (g_hooks[irq]) {
            g_hooks[irq](r);
        }
    }
}

void idt_init(void) {
    for (int i = 0; i < 256; i++) {
        set_gate(i, g_stubs[0], 0);
    }
    for (int i = 0; i < 48; i++) {
        set_gate(i, g_stubs[i], 0);
    }
    set_gate(2, g_stubs[2], 2);  /* NMI on IST2 */
    set_gate(8, g_stubs[8], 1);  /* double fault on IST1 */
    set_gate(18, g_stubs[18], 1); /* machine check shares the DF stack */
    /* 0x80 是唯一对 CPL3 开放的门：DPL=3 的 64 位中断门 */
    set_gate_attr(128, (void *)isr128, 0, 0xEE);
    set_gate(129, (void *)isr129, 0); /* 0x81：ring0 自愿让出 */
    g_idtr.limit = sizeof(g_idt) - 1;
    g_idtr.base = (uint64_t)&g_idt[0];
    pic_remap();
    idt_load(&g_idtr);
}

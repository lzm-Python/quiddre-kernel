#include "k.h"
#include "io.h"

/*
 * 第十八批：APIC / IOAPIC
 *
 * 目的只有一条：把中断从 8259 搬到 IOAPIC 上。tick 源还是 PIT（IRQ0 → GSI2，
 * 由 MADT 的中断源覆盖表给），所以定时器行为不变，但路由换了，多核时代的地基
 * 也就有了。任何一步拿不到信息就整体退回 8259，系统照常启动。
 */

#define LAPIC_OFF_SVR   0x0F0
#define LAPIC_OFF_EOI   0x0B0
#define LAPIC_OFF_LVT_TIMER 0x320
#define LAPIC_OFF_LVT_LINT0 0x350
#define LAPIC_OFF_LVT_LINT1 0x360
#define LAPIC_OFF_LVT_ERR   0x370
#define LAPIC_OFF_TPR   0x080

#define IOAPIC_OFF_SEL  0x00
#define IOAPIC_OFF_WIN  0x10

static volatile uint32_t *g_lapic;
static volatile uint32_t *g_ioapic;
static int g_on;
static int g_irq_gsi[16];


static void lapic_write(uint32_t off, uint32_t v) {
    g_lapic[off / 4] = v;
}

static uint32_t ioapic_read(uint8_t reg) {
    g_ioapic[IOAPIC_OFF_SEL / 4] = reg;
    return g_ioapic[IOAPIC_OFF_WIN / 4];
}

static void ioapic_write(uint8_t reg, uint32_t v) {
    g_ioapic[IOAPIC_OFF_SEL / 4] = reg;
    g_ioapic[IOAPIC_OFF_WIN / 4] = v;
}

static void ioapic_route(int gsi, int vec, int masked) {
    uint8_t lo_reg = (uint8_t)(0x10 + gsi * 2);
    uint8_t hi_reg = (uint8_t)(0x11 + gsi * 2);
    ioapic_write(hi_reg, 0); /* 目标 APIC = 0（BSP） */
    uint32_t lo = (uint32_t)(vec & 0xFF);
    if (masked) {
        lo |= (1u << 16);
    }
    ioapic_write(lo_reg, lo); /* 固定投递、物理目标、高电平有效 */
}

int apic_on(void) {
    return g_on;
}

void apic_eoi(void) {
    if (g_on) {
        lapic_write(LAPIC_OFF_EOI, 0);
    }
}

int apic_route_irq_mask(int irq, int masked) {
    if (!g_on || irq < 0 || irq > 15) {
        return -1;
    }
    int gsi = g_irq_gsi[irq];
    if (gsi < 0 || gsi > 23) {
        return -1;
    }
    ioapic_route(gsi, 32 + irq, masked);
    return 0;
}

int apic_route_irq(int irq) { return apic_route_irq_mask(irq, 0); }

int apic_init(void) {
    struct acpi_madt mi;
    if (acpi_madt(&mi) != 0 || !mi.have_ioapic || mi.lapic == 0) {
        kprintf("[apic] no MADT info, staying on 8259\n");
        return -1;
    }

    if (mi.lapic == 0 || mi.ioapic == 0) {
        kprintf("[apic] MADT has no usable address (lapic %p ioapic %p)\n",
                (void *)mi.lapic, (void *)mi.ioapic);
        return -1;
    }
    uint64_t base = vmm_map_mmio(mi.lapic, 0x1000);
    uint64_t iob = vmm_map_mmio(mi.ioapic, 0x1000);
    if (!base || !iob) {
        kprintf("[apic] cannot map mmio, staying on 8259\n");
        return -1;
    }
    g_lapic = (volatile uint32_t *)base;
    g_ioapic = (volatile uint32_t *)iob;
    for (int i = 0; i < 16; i++) {
        g_irq_gsi[i] = mi.irq_gsi[i];
    }

    /* 先把 8259 全屏蔽，再从 IOAPIC 重新开我们需要的线 */
    outb(0x21, 0xFF);
    outb(0xA1, 0xFF);

    /* 打开 Local APIC：SVR bit8 = 使能，低 8 位是 spurious vector */
    lapic_write(LAPIC_OFF_TPR, 0);
    lapic_write(LAPIC_OFF_SVR, 0x1FF);
    lapic_write(LAPIC_OFF_LVT_TIMER, (1u << 16)); /* 定时器不用，屏蔽 */
    lapic_write(LAPIC_OFF_LVT_LINT0, (1u << 16));
    lapic_write(LAPIC_OFF_LVT_LINT1, (1u << 16));
    lapic_write(LAPIC_OFF_LVT_ERR, (1u << 16));

    /* IOAPIC 版本与表长，顺便把 24 条线全屏蔽 */
    uint32_t ver = ioapic_read(0x01);
    int maxred = (int)((ver >> 16) & 0xFF) + 1;
    for (int i = 0; i < maxred && i < 24; i++) {
        ioapic_write((uint8_t)(0x11 + i * 2), 0);
        ioapic_write((uint8_t)(0x10 + i * 2), 1u << 16);
    }

    g_on = 1;
    kprintf("[apic] lapic %p ioapic %p, %d lines, gsi base %d, irq0->gsi%d\n",
            (void *)mi.lapic, (void *)mi.ioapic, maxred, (int)mi.gsi_base,
            mi.irq_gsi[0]);
    return 0;
}

/* 网卡中断（b57）：e1000 收到帧 -> 内核叫醒 netd，netd 的空转就可以去掉 */

#include "k.h"
#include "io.h"

static volatile uint8_t *g_mmio;
static int g_line = -1;
static unsigned g_count;
static unsigned g_storm;


static void nic_irq(struct regs *r) {
    (void)r;
    unsigned icr = 0;
    (void)icr;
    if (g_mmio) {
        /* ICR 是读清的：读一次就把所有挂起的中断摘掉，
         * 不摘会一直拉中断线，机器就卡在中断里出不来 */
        icr = *(volatile uint32_t *)(g_mmio + 0x00C0);
    }
    if (++g_count > 200000u) {
        g_storm++;
        g_count = 0;
    }
    int woke = sched_wake(netring_chan());
    netring_note_wake(woke);
}

int netirq_install(void) {
    struct pci_dev d;
    if (!pci_find_nic(&d)) {
        return 0;
    }
    uint32_t bar0 = d.bar[0];
    if (bar0 & 1u) {
        return 0;
    }
    g_mmio = (volatile uint8_t *)vmm_map_mmio(bar0 & ~0xFu, 0x10000);
    if (!g_mmio) {
        return 0;
    }
    int line = (int)(pci_cfg_read(d.bus, d.slot, d.func, 0x3C) & 0xFF);
    if (line <= 0 || line > 15) {
        /* 没接线：老路子照走，netd 靠超时轮询 */
        return 0;
    }
    irq_register(line, nic_irq);
    g_line = line;
    kprintf("[netirq] irq %d hooked for %04x:%04x (mmio %p)\n", line, d.vendor, d.device,
            (void *)g_mmio);
    return 1;
}

int netirq_line(void) { return g_line; }
unsigned netirq_count(void) { return g_count; }

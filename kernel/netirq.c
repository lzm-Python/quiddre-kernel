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

static int g_rtl_io = -1;

static void rtl_irq(struct regs *r) {
    (void)r;
    rtl8139_irq_ack();       /* 先摘中断，不然一直拉线 */
    if (++g_count > 200000u) {
        g_storm++;
        g_count = 0;
    }
    int woke = sched_wake(netring_chan());
    netring_note_wake(woke);
}

/* b64：8139 这条退化路径以前是纯轮询（IMR 写 0），网卡来了帧只能等下一次 20 ms 的睡醒。
 * 这里把它的中断线也挂上，和 e1000 一样"来帧就叫人"。 */
static int rtl_install_irq(void) {
    struct pci_dev d;
    if (!pci_find_rtl(&d)) {
        return 0;
    }
    if (!(d.bar[0] & 1u)) {
        return 0;
    }
    int line = (int)(pci_cfg_read(d.bus, d.slot, d.func, 0x3C) & 0xFF);
    if (line <= 0 || line > 15) {
        kprintf("[netirq] 8139 没接线，继续轮询\n");
        return 0;
    }
    g_rtl_io = (int)(d.bar[0] & 0xFFFCu);
    rtl8139_bind((uint16_t)g_rtl_io);
    irq_register(line, rtl_irq);
    g_line = line;
    kprintf("[netirq] irq %d hooked for 8139 (io %x)\n", line, g_rtl_io);
    return 1;
}

int netirq_rtl_ready(void) { return g_rtl_io > 0; }

int netirq_install(void) {
    struct pci_dev d;
    if (!pci_find_nic(&d)) {
        return rtl_install_irq();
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

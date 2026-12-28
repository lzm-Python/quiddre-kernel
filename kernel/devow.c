/* QK 0.3 第一刀：设备所有权（device ownership）
 *
 * 内核在这件事上只做三样：
 *   1. 开机把 PCI 上的设备列出来（谁在哪、什么型号、哪个中断、几个寄存器窗）；
 *   2. 谁认领谁独占：一个设备只能有一个属主，映射寄存器的口子只对属主开；
 *   3. 中断变成事件：设备的中断由内核接住，往属主的管道里写一个字节叫醒它，
 *      同时把这条线先屏蔽掉，等驱动确认（ack）再放开，避免电平触发打成一团。
 *
 * 驱动本体不再进内核：ring3 的 .qe 认领设备、映射窗口、收中断、自己 ack。
 * 换一块网卡只要换一个 .qe，内核不用重编。
 */

#include "k.h"

#define DEVOW_MAX 24
#define DEVOW_WIN 0x100000ull /* 一个寄存器窗按 1 MiB 兜底，BAR 精确尺寸等 b124 */

struct devow_ent {
    int used;
    int owner;   /* -1 空闲；否则是任务号 */
    uint8_t bus, slot, func;
    uint16_t vendor, device;
    uint8_t cls, sub, prg, rev, irq;
    uint32_t bar[6];
    struct pipe *irqp;
};

static struct devow_ent g_dev[DEVOW_MAX];
static int g_devn;
static unsigned g_irq_fired;
static unsigned g_claim_sold;

static int ap(char *b, int max, int n, const char *s) {
    while (*s && n < max - 1) {
        b[n++] = *s++;
    }
    return n;
}

static int aphex(char *b, int max, int n, unsigned v, int digits) {
    static const char *h = "0123456789abcdef";
    if (digits < 1) {
        digits = 1;
    }
    for (int i = digits - 1; i >= 0; i--) {
        if (n < max - 1) {
            b[n++] = h[(v >> (i * 4)) & 0xF];
        }
    }
    return n;
}

static int apdec(char *b, int max, int n, int v) {
    char t[12];
    int k = 0;
    if (v < 0) {
        if (n < max - 1) {
            b[n++] = '-';
        }
        v = -v;
    }
    if (v == 0) {
        t[k++] = '0';
    }
    while (v > 0 && k < 11) {
        t[k++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (k > 0 && n < max - 1) {
        b[n++] = t[--k];
    }
    return n;
}

void devow_init(void) {
    g_devn = 0;
    for (int i = 0; i < DEVOW_MAX; i++) {
        g_dev[i].used = 0;
        g_dev[i].owner = -1;
        g_dev[i].irqp = 0;
    }
    for (int bus = 0; bus < 8 && g_devn < DEVOW_MAX; bus++) {
        for (int slot = 0; slot < 32 && g_devn < DEVOW_MAX; slot++) {
            for (int func = 0; func < 8 && g_devn < DEVOW_MAX; func++) {
                uint32_t id = pci_cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x00);
                uint16_t vendor = (uint16_t)(id & 0xFFFF);
                if (vendor == 0xFFFF) {
                    if (func == 0) {
                        break; /* 这个槽上没有设备，后面的功能号也不会有 */
                    }
                    continue;
                }
                struct devow_ent *e = &g_dev[g_devn];
                e->used = 1;
                e->bus = (uint8_t)bus;
                e->slot = (uint8_t)slot;
                e->func = (uint8_t)func;
                e->vendor = vendor;
                e->device = (uint16_t)(id >> 16);
                uint32_t cc = pci_cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x08);
                e->rev = (uint8_t)(cc & 0xFF);
                e->prg = (uint8_t)((cc >> 8) & 0xFF);
                e->sub = (uint8_t)((cc >> 16) & 0xFF);
                e->cls = (uint8_t)((cc >> 24) & 0xFF);
                for (int b = 0; b < 6; b++) {
                    e->bar[b] = pci_cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                                             (uint8_t)(0x10 + b * 4));
                }
                e->irq = (uint8_t)(pci_cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x3C) & 0xFF);
                e->owner = -1;
                e->irqp = 0;
                g_devn++;
            }
        }
    }
    kprintf("[devow] %d 个 PCI 设备交给 ring3 认领（内核不再替它们写驱动）\n", g_devn);
}

int devow_count(void) { return g_devn; }
unsigned devow_irq_events(void) { return g_irq_fired; }
unsigned devow_claims(void) { return g_claim_sold; }

/* 机器可读的一张表，一行一个设备：
   idx bus slot func vend dev class sub prg rev irq owner bar0..bar5 */
int devow_enum(char *b, int max) {
    int n = 0;
    for (int i = 0; i < g_devn; i++) {
        struct devow_ent *e = &g_dev[i];
        n = apdec(b, max, n, i);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->bus, 2);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->slot, 2);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->func, 2);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->vendor, 4);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->device, 4);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->cls, 2);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->sub, 2);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->prg, 2);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->rev, 2);
        n = ap(b, max, n, " ");
        n = aphex(b, max, n, e->irq, 2);
        n = ap(b, max, n, " ");
        n = apdec(b, max, n, e->owner);
        for (int k = 0; k < 6; k++) {
            n = ap(b, max, n, " ");
            n = aphex(b, max, n, e->bar[k], 8);
        }
        n = ap(b, max, n, "\n");
    }
    if (n < max) {
        b[n] = 0;
    } else if (max > 0) {
        b[max - 1] = 0;
    }
    return n;
}

int devow_find(int idx) {
    if (idx < 0 || idx >= g_devn) {
        return -1;
    }
    return g_dev[idx].used ? idx : -1;
}

/* 认领：先到先得，别人已经拿着就 -2，不抢 */
int devow_claim(int task, int idx) {
    if (idx < 0 || idx >= g_devn) {
        return -1;
    }
    struct devow_ent *e = &g_dev[idx];
    if (!e->used) {
        return -1;
    }
    if (e->owner >= 0 && e->owner != task) {
        return -2;
    }
    e->owner = task;
    /* 网卡交给 ring3 之后，总线和内存窗口得先开着，否则驱动摸不到寄存器、
       也发不出 DMA。以前是内核驱动自己开，现在属主不在内核了，在这儿开。 */
    if (e->cls == 0x02) {
        uint32_t cmd = pci_cfg_read(e->bus, e->slot, e->func, 0x04);
        pci_cfg_write(e->bus, e->slot, e->func, 0x04, (cmd & ~0u) | 0x6u);
        /* 老网卡（8139 这一档）寄存器在 I/O 端口，ring3 没有 IOPL，
           只能靠 TSS 的 I/O 位图放行，所以认领时顺手把那段口子给它。 */
        if (e->bar[0] & 1u) {
            uint16_t base = (uint16_t)(e->bar[0] & ~0x3u);
            ioport_grant(task, base, (uint16_t)(base + 0xFF));
            /* 位图存进 by-task 表还不够，TSS 里那份要当场换过来，
               否则属主这次 ring3 返回时用的还是旧位图，in/out 直接捅 #GP */
            ioport_switch(task);
        }
    }
    g_claim_sold++;
    /* b141：内核已经没有 usbx 了，xHCI 从认领起只有 ring3 一个属主 */
    kprintf("[devow] task %d 认领 %02x:%02x.%x %04x:%04x (class %02x)\n",
            task, e->bus, e->slot, e->func, e->vendor, e->device, e->cls);
    return 0;
}

int devow_owner(int idx) {
    if (idx < 0 || idx >= g_devn) {
        return -1;
    }
    return g_dev[idx].owner;
}

/* 任务死了，它认领的设备自动放回去——插拔驱动的前提 */
void devow_release_task(int task) {
    if (task < 0) {
        return;
    }
    for (int i = 0; i < g_devn; i++) {
        struct devow_ent *e = &g_dev[i];
        if (e->owner == task) {
            e->owner = -1;
            e->irqp = 0;
            kprintf("[devow] task %d 退出，%02x:%02x.%x 释放\n", task, e->bus, e->slot, e->func);
        }
    }
}

/* 映射寄存器的口子：只认同领者，范围必须落在它自己的 BAR 里 */
int devow_map_ok(int task, uint64_t phys, uint64_t len) {
    if (len == 0) {
        return 0;
    }
    for (int i = 0; i < g_devn; i++) {
        struct devow_ent *e = &g_dev[i];
        if (e->owner != task) {
            continue;
        }
        for (int k = 0; k < 6; k++) {
            uint32_t bar = e->bar[k];
            if ((bar & 1u) || bar == 0) {
                continue; /* I/O 窗和空窗不给映射 */
            }
            uint64_t base = (uint64_t)(bar & ~0xFu);
            if (phys >= base && phys + len <= base + DEVOW_WIN) {
                return 1;
            }
        }
    }
    return 0;
}

/* ---------------- 中断转发 ---------------- */

static void devow_fire(int line) {
    int hit = 0;
    for (int i = 0; i < g_devn; i++) {
        struct devow_ent *e = &g_dev[i];
        if (!e->irqp || e->irq != line) {
            continue;
        }
        uint8_t one = 1;
        pipe_write(e->irqp, &one, 1);
        hit = 1;
    }
    if (hit) {
        /* 电平触发：不清掉就一直来。先屏蔽，等驱动 ack 再放开，
           这样中断不会把整机按在中断里出不来（b57 网卡那条线学过这一课）。 */
        irq_mask(line);
        g_irq_fired++;
    }
}

#define DEVOW_ISR(n) static void devow_isr##n(struct regs *r) { (void)r; devow_fire(n); }
DEVOW_ISR(0)
DEVOW_ISR(1)
DEVOW_ISR(2)
DEVOW_ISR(3)
DEVOW_ISR(4)
DEVOW_ISR(5)
DEVOW_ISR(6)
DEVOW_ISR(7)
DEVOW_ISR(8)
DEVOW_ISR(9)
DEVOW_ISR(10)
DEVOW_ISR(11)
DEVOW_ISR(12)
DEVOW_ISR(13)
DEVOW_ISR(14)
DEVOW_ISR(15)

static void (*const g_isr[16])(struct regs *) = {
    devow_isr0, devow_isr1, devow_isr2, devow_isr3,
    devow_isr4, devow_isr5, devow_isr6, devow_isr7,
    devow_isr8, devow_isr9, devow_isr10, devow_isr11,
    devow_isr12, devow_isr13, devow_isr14, devow_isr15,
};

/* 开中断事件口：返回一个只读 fd，中断来一次读到 1 个字节 */
int devow_irq_open(int task, int idx) {
    if (idx < 0 || idx >= g_devn) {
        return -1;
    }
    struct devow_ent *e = &g_dev[idx];
    if (e->owner != task) {
        return -2;
    }
    if (e->irq == 0 || e->irq > 15) {
        return -6; /* 这根线没接，或者用了 MSI，等 b124 */
    }
    if (e->irqp) {
        return -7; /* 已经开过 */
    }
    struct pipe *p = pipe_create();
    if (!p) {
        return -1;
    }
    pipe_add_writer(p); /* 内核这边一直握着写端，读到 EOF 就不是"设备没了" */
    int fd = kfile_attach_pipe(p, 0);
    if (fd < 0) {
        return -1;
    }
    e->irqp = p;
    irq_register(e->irq, g_isr[e->irq]);
    kprintf("[devow] %02x:%02x.%x 的中断 %d 转给 task %d（fd %d）\n",
            e->bus, e->slot, e->func, e->irq, task, fd);
    return fd;
}

/* 驱动处理完了：放开这条线 */
int devow_irq_ack(int task, int idx) {
    if (idx < 0 || idx >= g_devn) {
        return -1;
    }
    struct devow_ent *e = &g_dev[idx];
    if (e->owner != task) {
        return -2;
    }
    if (e->irq == 0 || e->irq > 15) {
        return -6;
    }
    irq_unmask(e->irq);
    return 0;
}

/* 映射闸门：1 = 放行（自己的设备），-1 = 别人拿着，-2 = 没设备认这块（旧路子） */
int devow_map_gate(int task, uint64_t phys, uint64_t len) {
    int seen_dev = 0;
    int other = 0;
    if (len == 0) {
        return -2;
    }
    for (int i = 0; i < g_devn; i++) {
        struct devow_ent *e = &g_dev[i];
        for (int k = 0; k < 6; k++) {
            uint32_t bar = e->bar[k];
            if ((bar & 1u) || bar == 0) {
                continue;
            }
            uint64_t base = (uint64_t)(bar & ~0xFu);
            if (phys < base || phys + len > base + DEVOW_WIN) {
                continue;
            }
            seen_dev = 1;
            if (e->owner == task) {
                return 1;
            }
            if (e->owner >= 0) {
                other = 1;
            }
        }
    }
    if (!seen_dev) {
        return -2;
    }
    return other ? -1 : -2;
}

/* 主动交还（驱动卸载或者热拔的时候用） */
int devow_release(int task, int idx) {
    if (idx < 0 || idx >= g_devn) {
        return -1;
    }
    struct devow_ent *e = &g_dev[idx];
    if (e->owner != task) {
        return -2;
    }
    e->owner = -1;
    e->irqp = 0;
    return 0;
}

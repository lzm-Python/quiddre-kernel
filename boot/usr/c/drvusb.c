/* b137：xHCI 在 ring3 开环（drvusb.qe）
 *
 * b136 证明了"认领 + 映射 + 读登记位"对真实 PCI 设备可用。这一版往下一层：
 * 在用户态把控制器停下来、软复位、重建命令环与事件环，然后发一条 No-Op 命令，
 * 等硬件把命令完成事件写进我们自己分配的事件环里。
 *
 * 只要这条命令回来，就说明 ring3 不光能读寄存器，也已经真正在驱动控制器：
 * DMA 页是我们自己 dma_alloc 的，ERST / CRCR / DCBAAP 是我们自己填的，
 * 事件是我们自己从环里取的。端口复位与设备枚举留给下一刀。
 *
 * 内核里那套 usbx 在本程序认领控制器之后就停手（devow_claim 里会叫它让位），
 * 免得两个驱动同时写同一组寄存器。
 */
#include "libc.h"

/* ---------------- 寄存器偏移 ---------------- */
#define OP_USBCMD   0x00
#define OP_USBSTS   0x04
#define OP_PAGESIZE 0x08
#define OP_CRCR     0x18
#define OP_DCBAAP   0x30
#define OP_CONFIG   0x38
#define PORT_BASE   0x400
#define PORT_STRIDE 0x10

#define CMD_RUN  (1u << 0)
#define CMD_RST  (1u << 1)
#define STS_HALT (1u << 0)
#define STS_CNR  (1u << 11)

#define PS_CCS (1u << 0)
#define PS_PED (1u << 1)

#define TRB_LINK   6
#define TRB_NOOP   23
#define TRB_EV_CMD 33

struct trb {
    unsigned p0, p1, st, fl;
};

struct dev {
    int idx, bus, slot, func, vend, dev, cls, sub, prg, rev, irq;
    unsigned long owner, bar[6];
};

static volatile unsigned char *g_mm;
static volatile unsigned char *g_op;   /* Operational 寄存器从 caplen 起，不是 0 */
static unsigned g_ports, g_slots;

/* Runtime 空间独立于 Operational，必须用它的基址写 */
static void rt_w64(unsigned off, unsigned long v) {
    *(volatile unsigned *)(g_mm + off) = (unsigned)v;
    *(volatile unsigned *)(g_mm + off + 4) = (unsigned)(v >> 32);
}

static unsigned rt_r(unsigned off) {
    return *(volatile unsigned *)(g_mm + off);
}

static unsigned cap_r(unsigned off) {
    return *(volatile unsigned *)(g_mm + off);
}

static unsigned reg_r(unsigned off) {
    return *(volatile unsigned *)(g_op + off);
}

static void reg_w(unsigned off, unsigned v) {
    *(volatile unsigned *)(g_op + off) = v;
}

static void reg_w64(unsigned off, unsigned long v) {
    *(volatile unsigned *)(g_op + off) = (unsigned)v;
    *(volatile unsigned *)(g_op + off + 4) = (unsigned)(v >> 32);
}

/* ---------------- 解析设备表 ---------------- */
static unsigned long hexul(const char *s, int n) {
    unsigned long v = 0;
    for (int i = 0; i < n; i++) {
        char c = s[i];
        unsigned long d;
        if (c >= '0' && c <= '9') {
            d = (unsigned long)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (unsigned long)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (unsigned long)(c - 'A' + 10);
        } else {
            return 0;
        }
        v = v * 16 + d;
    }
    return v;
}

static int decv(const char *s, int n) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return -1;
        }
        v = v * 10 + (s[i] - '0');
    }
    return v;
}

static int parse_line(const char *s, int n, struct dev *d) {
    const char *t[17];
    int tl[17];
    int c = 0, i = 0;
    while (i < n && c < 17) {
        while (i < n && s[i] == ' ') {
            i++;
        }
        if (i >= n) {
            break;
        }
        int j = i;
        while (j < n && s[j] != ' ') {
            j++;
        }
        t[c] = s + i;
        tl[c] = j - i;
        c++;
        i = j;
    }
    if (c < 17) {
        return 0;
    }
    d->idx = decv(t[0], tl[0]);
    d->bus = (int)hexul(t[1], tl[1]);
    d->slot = (int)hexul(t[2], tl[2]);
    d->func = (int)hexul(t[3], tl[3]);
    d->vend = (int)hexul(t[4], tl[4]);
    d->dev = (int)hexul(t[5], tl[5]);
    d->cls = (int)hexul(t[6], tl[6]);
    d->sub = (int)hexul(t[7], tl[7]);
    d->prg = (int)hexul(t[8], tl[8]);
    d->rev = (int)hexul(t[9], tl[9]);
    d->irq = (int)hexul(t[10], tl[10]);
    d->owner = (unsigned long)decv(t[11], tl[11]);
    for (int k = 0; k < 6; k++) {
        d->bar[k] = hexul(t[12 + k], tl[12 + k]);
    }
    return d->idx >= 0;
}

/* ---------------- 环 ---------------- */
static struct trb *g_cmd;
static unsigned g_cmd_idx, g_cmd_cyc;
static struct trb *g_ev;
static unsigned g_ev_idx, g_ev_cyc;
static unsigned g_db_off, g_rt_off;
static unsigned long g_ev_phys;

static void ring_init(struct trb *t, unsigned long phys, int cap) {
    g_cmd = t;
    g_cmd_idx = 0;
    g_cmd_cyc = 1;
    struct trb *l = &t[cap - 1];
    l->p0 = (unsigned)phys;
    l->p1 = (unsigned)(phys >> 32);
    l->st = 0;
    l->fl = (TRB_LINK << 10) | (1u << 1) | 1u;
}

static struct trb *ring_next(void) {
    if (g_cmd_idx >= 62) {
        g_cmd[63].fl = (TRB_LINK << 10) | (1u << 1) | g_cmd_cyc;
        g_cmd_idx = 0;
        g_cmd_cyc ^= 1u;
    }
    return &g_cmd[g_cmd_idx++];
}

static void db_ring(int slot, int target) {
    *(volatile unsigned *)(g_mm + g_db_off + (unsigned)slot * 4) = (unsigned)target;
}

static int ev_poll(struct trb *out, int budget) {
    for (int n = 0; n < budget; n++) {
        unsigned fl = g_ev[g_ev_idx].fl;
        if ((fl & 1u) == g_ev_cyc) {
            *out = g_ev[g_ev_idx];
            g_ev_idx++;
            if (g_ev_idx >= 64) {
                g_ev_idx = 0;
                g_ev_cyc ^= 1u;
            }
            /* 告诉硬件读到哪了，顺带清 EHB */
            rt_w64(g_rt_off + 0x20 + 0x18, g_ev_phys + (unsigned long)g_ev_idx * 16);
            return 1;
        }
        __asm__ volatile("pause");
    }
    return 0;
}

static int cmd_submit(unsigned type, unsigned *code_out) {
    struct trb *t = ring_next();
    t->p0 = 0;
    t->p1 = 0;
    t->st = 0;
    t->fl = (type << 10) | g_cmd_cyc;
    __sync_synchronize();
    db_ring(0, 0);
    for (int n = 0; n < 200000; n++) {
        struct trb ev;
        if (ev_poll(&ev, 64)) {
            unsigned et = (ev.fl >> 10) & 0x3F;
            if (et == TRB_EV_CMD) {
                *code_out = (ev.st >> 24) & 0xFF;
                return 1;
            }
        }
    }
    return 0;
}

int main(void) {
    static char tab[2048];
    long n = sys_dev_enum(tab, (long)sizeof(tab) - 1);
    if (n <= 0) {
        puts("[drvusb] 没有 PCI 设备表\n");
        return 1;
    }
    struct dev d, pick;
    int found = 0, k = 0;
    while (k < (int)n) {
        int j = k;
        while (j < (int)n && tab[j] != '\n') {
            j++;
        }
        if (parse_line(tab + k, j - k, &d)) {
            if (d.cls == 0x0C && d.prg == 0x30) {
                pick = d;
                found = 1;
                break;
            }
        }
        k = j + 1;
    }
    if (!found) {
        printf("[drvusb] 没找到 xHCI 控制器（class 0C progIF 30）\n");
        return 0;
    }
    printf("[drvusb] xHCI %02x:%02x.%x %04x:%04x BAR0=%08x\n", pick.bus, pick.slot, pick.func,
           pick.vend, pick.dev, (unsigned)pick.bar[0]);

    long rc = sys_dev_claim(pick.idx);
    printf("[drvusb] claim -> %d\n", (int)rc);
    if (rc != 0) {
        return 1;
    }
    unsigned long base = pick.bar[0] & ~0xFul;
    long va = sys_mmio_map(base, 0x10000);
    if (va < 0) {
        printf("[drvusb] mmio_map -> %d\n", (int)va);
        return 1;
    }
    g_mm = (volatile unsigned char *)(unsigned long)va;

    unsigned cap = g_mm[0x00];
    unsigned ver = (cap_r(0x00) >> 16) & 0xFFFF;
    unsigned hcs1 = cap_r(0x04);
    unsigned hcs2 = cap_r(0x08);
    unsigned hcc1 = cap_r(0x10);
    unsigned dboff = cap_r(0x14) & 0xFFFFFFFCu;
    unsigned rtsoff = cap_r(0x18) & 0xFFFFFFE0u;
    g_op = g_mm + cap;
    g_ports = (hcs1 >> 24) & 0xFF;
    g_slots = hcs1 & 0xFF;
    g_db_off = dboff;
    g_rt_off = rtsoff;
    int nsp_hi = (int)((hcs2 >> 21) & 0x1F);
    int nsp_lo = (int)((hcs2 >> 27) & 0x1F);
    int nsp = nsp_hi | (nsp_lo << 5);
    printf("[drvusb] CAPLENGTH=%u HCIVERSION=%04x ports=%d slots=%d ctx=%dB dboff=%x rtsoff=%x sp=%d\n",
           cap, ver, g_ports, g_slots, (hcc1 & 4) ? 64 : 32, dboff, rtsoff, nsp);

    /* ---- 停控制器 ---- */
    reg_w(OP_USBCMD, 0);
    int halt = 0;
    for (int i = 0; i < 10000; i++) {
        if (reg_r(OP_USBSTS) & STS_HALT) {
            halt = 1;
            break;
        }
        __asm__ volatile("pause");
    }
    if (!halt) {
        printf("[drvusb] 控制器停不下来 sts=%08x\n", reg_r(OP_USBSTS));
        return 1;
    }
    /* ---- 软复位 ---- */
    reg_w(OP_USBCMD, CMD_RST);
    for (int i = 0; i < 10000; i++) {
        if (!(reg_r(OP_USBCMD) & CMD_RST)) {
            break;
        }
        __asm__ volatile("pause");
    }
    for (int i = 0; i < 10000; i++) {
        if (!(reg_r(OP_USBSTS) & STS_CNR)) {
            break;
        }
        __asm__ volatile("pause");
    }
    printf("[drvusb] 复位完成 sts=%08x\n", reg_r(OP_USBSTS));
    if (!(reg_r(OP_PAGESIZE) & 1u)) {
        printf("[drvusb] 控制器不支持 4K 页\n");
        return 1;
    }

    if (g_slots > 32) {
        g_slots = 32;
    }
    reg_w(OP_CONFIG, g_slots);

    /* ---- DMA 页：DCBAA / 命令环 / 事件环 / ERST ---- */
    unsigned long dcbaa_p = 0, cmd_p = 0, ev_p = 0, erst_p = 0;
    void *dcbaa = sys_dma_alloc(1, &dcbaa_p);
    void *cmdpg = sys_dma_alloc(1, &cmd_p);
    void *evpg = sys_dma_alloc(1, &ev_p);
    void *erstpg = sys_dma_alloc(1, &erst_p);
    if (!dcbaa || !cmdpg || !evpg || !erstpg) {
        printf("[drvusb] DMA 页分配失败\n");
        return 1;
    }
    printf("[drvusb] DMA dcbaa=%x cmd=%x ev=%x erst=%x\n", (unsigned)dcbaa_p, (unsigned)cmd_p,
           (unsigned)ev_p, (unsigned)erst_p);

    if (nsp > 0) {
        printf("[drvusb] 这个控制器要 %d 个 scratchpad 页，本版没配（下一版补）\n", nsp);
    }

    ring_init((struct trb *)cmdpg, cmd_p, 64);
    g_ev = (struct trb *)evpg;
    g_ev_idx = 0;
    g_ev_cyc = 1;
    g_ev_phys = ev_p;
    unsigned long *erst = (unsigned long *)erstpg;
    erst[0] = ev_p;
    erst[1] = 64;

    /* 事件环寄存器在 Runtime 空间，Interrupter 0 从 rtsoff+0x20 起 */
    *(volatile unsigned *)(g_mm + rtsoff + 0x20 + 0x00) = 0;  /* IMAN：不开中断，靠轮询 */
    *(volatile unsigned *)(g_mm + rtsoff + 0x20 + 0x08) = 1;  /* ERSTSZ：一段 */
    rt_w64(rtsoff + 0x20 + 0x10, erst_p);                     /* ERSTBA */
    rt_w64(rtsoff + 0x20 + 0x18, ev_p);                       /* ERDP，EHB=0 */
    reg_w64(OP_CRCR, cmd_p | 1u);
    reg_w64(OP_DCBAAP, dcbaa_p);

    __sync_synchronize();
    reg_w(OP_USBCMD, CMD_RUN);
    int run = 0;
    for (int i = 0; i < 10000; i++) {
        if (!(reg_r(OP_USBSTS) & STS_HALT)) {
            run = 1;
            break;
        }
        __asm__ volatile("pause");
    }
    if (!run) {
        printf("[drvusb] 控制器没起来 sts=%08x\n", reg_r(OP_USBSTS));
        return 1;
    }
    printf("[drvusb] 控制器在 ring3 跑起来了 sts=%08x\n", reg_r(OP_USBSTS));
    reg_w(OP_USBSTS, 0xFFFFFFFFu);

    /* DMA 页可能是脏的，事件环的 cycle 位必须先清零 */
    {
        unsigned char *z = (unsigned char *)cmdpg;
        for (int i = 0; i < 4096; i++) z[i] = 0;
        z = (unsigned char *)evpg;
        for (int i = 0; i < 4096; i++) z[i] = 0;
        z = (unsigned char *)dcbaa;
        for (int i = 0; i < 4096; i++) z[i] = 0;
    }
    ring_init((struct trb *)cmdpg, cmd_p, 64);

    /* ---- No-Op：证明命令环 + 事件环真的通了 ---- */
    unsigned code = 0xEE;
    int ok = cmd_submit(TRB_NOOP, &code);
    if (!ok) {
        printf("[drvusb] No-Op 没有完成事件 sts=%08x\n", reg_r(OP_USBSTS));
        printf("[drvusb] dbg crcr=%08x:%08x erdp=%08x:%08x iman=%08x ev=%08x %08x %08x %08x\n",
               *(volatile unsigned *)(g_op + OP_CRCR + 4), *(volatile unsigned *)(g_op + OP_CRCR),
               rt_r(g_rt_off + 0x20 + 0x1C), rt_r(g_rt_off + 0x20 + 0x18),
               rt_r(g_rt_off + 0x20 + 0x00),
               g_ev[0].p0, g_ev[0].p1, g_ev[0].st, g_ev[0].fl);
    } else {
        printf("[drvusb] No-Op 完成码 %u（1 = 成功）\n", code);
    }

    /* ---- 端口现场 ---- */
    printf("[drvusb] 端口:");
    for (int p = 1; p <= g_ports; p++) {
        unsigned sc = *(volatile unsigned *)(g_op + PORT_BASE + (unsigned)(p - 1) * PORT_STRIDE);
        printf(" %d:%s%s", p, (sc & PS_CCS) ? "有设备" : "空", (sc & PS_PED) ? "+已使能" : "");
    }
    printf("\n");

    sys_dev_release(pick.idx);
    return (ok && code == 1) ? 0 : 2;
}

/* b138：xHCI 在 ring3 枚举设备（drvusb.qe）
 *
 * b137 已经在用户态把控制器开起来了（No-Op 命令能回来）。这一版再往下：
 * 扫根端口 → 复位端口 → ENABLE_SLOT → 填输入上下文 → ADDRESS_DEVICE
 * → 用 EP0 控制传输读设备描述符和配置描述符。
 *
 * 读得到 VID/PID 和配置里的接口数，说明 ring3 不光能开环，还能真的跟设备通信。
 * HID 报告翻译与事件交接留给下一刀（b139）。
 *
 * 内核里那套 usbx 在认领后就被叫停（usb_yield_to_ring3），寄存器窗只有一个属主。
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
#define PS_PR  (1u << 4)
#define PS_PRC (1u << 21)
#define PS_CSC (1u << 17)
#define PS_PEC (1u << 18)
#define PS_PLC (1u << 22)
#define PS_CEC (1u << 23)

#define TRB_NORMAL      1
#define TRB_SETUP       2
#define TRB_DATA        3
#define TRB_STATUS      4
#define TRB_LINK        6
#define TRB_ENABLE_SLOT 9
#define TRB_ADDRESS_DEV 11
#define TRB_EV_XFER     32
#define TRB_EV_CMD      33
#define TRB_NOOP        23

struct trb {
    unsigned p0, p1, st, fl;
};

struct ring {
    struct trb *t;
    unsigned long phys;
    unsigned idx, cyc, cap;
};

struct dev {
    int idx, bus, slot, func, vend, dev, cls, sub, prg, rev, irq;
    unsigned long owner, bar[6];
};

static volatile unsigned char *g_mm;
static volatile unsigned char *g_op;
static unsigned g_ports, g_slots, g_ctxdw;
static unsigned g_db_off, g_rt_off;
static struct ring g_cr, g_ep0;
static struct trb *g_ev;
static unsigned g_ev_idx, g_ev_cyc;
static unsigned long g_ev_phys, g_dcbaa_phys;
static unsigned *g_dcbaa;

/* ---------------- 寄存器 ---------------- */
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

static void db_ring(int slot, int target) {
    *(volatile unsigned *)(g_mm + g_db_off + (unsigned)slot * 4) = (unsigned)target;
}

static void *dpage(unsigned long *phys) {
    void *v = sys_dma_alloc(1, phys);
    if (!v) {
        return 0;
    }
    unsigned char *p = (unsigned char *)v;
    for (int i = 0; i < 4096; i++) {
        p[i] = 0;
    }
    return v;
}

/* ---------------- 环 ---------------- */
static void ring_init(struct ring *r, struct trb *t, unsigned long phys, int cap) {
    r->t = t;
    r->phys = phys;
    r->idx = 0;
    r->cyc = 1;
    r->cap = (unsigned)cap;
    struct trb *l = &t[cap - 1];
    l->p0 = (unsigned)phys;
    l->p1 = (unsigned)(phys >> 32);
    l->st = 0;
    l->fl = (TRB_LINK << 10) | (1u << 1) | 1u;
}

static struct trb *ring_next(struct ring *r) {
    if (r->idx >= r->cap - 2) {
        r->t[r->cap - 1].fl = (TRB_LINK << 10) | (1u << 1) | r->cyc;
        r->idx = 0;
        r->cyc ^= 1u;
    }
    return &r->t[r->idx++];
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
            rt_w64(g_rt_off + 0x20 + 0x18, g_ev_phys + (unsigned long)g_ev_idx * 16);
            return 1;
        }
        __asm__ volatile("pause");
    }
    return 0;
}

static int cmd_submit(unsigned long p0, unsigned long p1, unsigned type, int slot,
                      unsigned *code_out, unsigned *slot_out) {
    struct trb *t = ring_next(&g_cr);
    t->p0 = (unsigned)p0;
    t->p1 = (unsigned)(p0 >> 32);
    t->st = (unsigned)p1;
    t->fl = (type << 10) | ((unsigned)slot << 24) | g_cr.cyc;
    __sync_synchronize();
    db_ring(0, 0);
    for (int n = 0; n < 200000; n++) {
        struct trb ev;
        if (ev_poll(&ev, 64)) {
            unsigned et = (ev.fl >> 10) & 0x3F;
            if (et == TRB_EV_CMD) {
                if (code_out) {
                    *code_out = (ev.st >> 24) & 0xFF;
                }
                if (slot_out) {
                    *slot_out = (ev.fl >> 24) & 0xFF;
                }
                return 1;
            }
        }
    }
    return 0;
}

/* ---------------- 控制传输 ---------------- */
static int ctrl_xfer(int slot, unsigned char *buf, unsigned long bphys, int bm, int br, int val,
                     int idx, int len, int mps) {
    int in = (bm & 0x80) != 0;
    unsigned long setup = (unsigned long)bm | ((unsigned long)br << 8) | ((unsigned long)val << 16) |
                          ((unsigned long)idx << 32) | ((unsigned long)(unsigned short)len << 48);

    struct trb *t = ring_next(&g_ep0);
    t->p0 = (unsigned)setup;
    t->p1 = (unsigned)(setup >> 32);
    t->st = 8;
    t->fl = (TRB_SETUP << 10) | (1u << 6) | ((in ? 3u : 2u) << 16) |
            ((len > mps ? 1u : 0u) << 1) | g_ep0.cyc;

    int left = len;
    while (left > 0) {
        int chunk = left > mps ? mps : left;
        left -= chunk;
        unsigned long a = bphys + (unsigned long)(len - left - chunk);
        t = ring_next(&g_ep0);
        t->p0 = (unsigned)a;
        t->p1 = (unsigned)(a >> 32);
        t->st = (unsigned)chunk;
        t->fl = (TRB_DATA << 10) | (in ? (1u << 16) : 0u) | ((left > 0 ? 1u : 0u) << 1) |
                (left > 0 ? 0u : (1u << 5)) | g_ep0.cyc;
    }

    t = ring_next(&g_ep0);
    t->p0 = 0;
    t->p1 = 0;
    t->st = 0;
    t->fl = (TRB_STATUS << 10) | (in ? 0u : (1u << 16)) | (1u << 5) | g_ep0.cyc;

    __sync_synchronize();
    db_ring(slot, 1);
    for (int n = 0; n < 200000; n++) {
        struct trb ev;
        if (ev_poll(&ev, 64)) {
            unsigned et = (ev.fl >> 10) & 0x3F;
            if (et == TRB_EV_XFER && (int)((ev.fl >> 24) & 0xFF) == slot) {
                unsigned code = (ev.st >> 24) & 0xFF;
                if (code == 1 || code == 13) {
                    return 0;
                }
                return -(int)code;
            }
        }
    }
    return -1000;
}

/* ---------------- 设备表解析 ---------------- */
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

/* ---------------- 端口 ---------------- */
static int port_reset(int port, int *speed_out) {
    unsigned sc = *(volatile unsigned *)(g_op + PORT_BASE + (unsigned)(port - 1) * PORT_STRIDE);
    if (!(sc & PS_CCS)) {
        return 0;
    }
    *(volatile unsigned *)(g_op + PORT_BASE + (unsigned)(port - 1) * PORT_STRIDE) =
        PS_CSC | PS_PEC | PS_PRC | PS_PLC | PS_CEC;
    sc = *(volatile unsigned *)(g_op + PORT_BASE + (unsigned)(port - 1) * PORT_STRIDE);
    if (!(sc & PS_PED)) {
        *(volatile unsigned *)(g_op + PORT_BASE + (unsigned)(port - 1) * PORT_STRIDE) = PS_PR;
        for (int i = 0; i < 50000; i++) {
            sc = *(volatile unsigned *)(g_op + PORT_BASE + (unsigned)(port - 1) * PORT_STRIDE);
            if (sc & PS_PRC) {
                break;
            }
            if (!(sc & PS_PR)) {
                break;
            }
            __asm__ __volatile__("pause");
        }
        *(volatile unsigned *)(g_op + PORT_BASE + (unsigned)(port - 1) * PORT_STRIDE) =
            PS_PRC | PS_CSC | PS_PLC;
        sc = *(volatile unsigned *)(g_op + PORT_BASE + (unsigned)(port - 1) * PORT_STRIDE);
        if (!(sc & PS_PED)) {
            return 0;
        }
    }
    *speed_out = (int)((sc >> 10) & 0xF);
    return 1;
}

/* 一个设备：ENABLE_SLOT → 输入上下文 → ADDRESS_DEVICE → 读描述符 */
static int bring_up(int port, int speed, unsigned long buf_phys, unsigned char *buf) {
    unsigned code = 0, got_slot = 0;
    if (!cmd_submit(0, 0, TRB_ENABLE_SLOT, 0, &code, &got_slot)) {
        printf("[drvusb] 端口 %d：ENABLE_SLOT 没有事件\n", port);
        return 0;
    }
    if (code != 1 || got_slot == 0 || got_slot > 32) {
        printf("[drvusb] 端口 %d：ENABLE_SLOT 失败码 %u\n", port, code);
        return 0;
    }
    printf("[drvusb] 端口 %d 拿到 slot %u（speed %d）\n", port, got_slot, speed);

    unsigned long ic_p = 0, dc_p = 0, ep0_p = 0;
    unsigned *ic = (unsigned *)dpage(&ic_p);
    unsigned *dc = (unsigned *)dpage(&dc_p);
    struct trb *ep0t = (struct trb *)dpage(&ep0_p);
    if (!ic || !dc || !ep0t) {
        printf("[drvusb] 上下文页不够\n");
        return 0;
    }
    ring_init(&g_ep0, ep0t, ep0_p, 64);

    ic[0] = 0;
    ic[1] = 3; /* A0 + A1：slot context + EP0 */
    unsigned *slotc = ic + g_ctxdw;
    slotc[0] = ((unsigned)speed << 20) | (1u << 27);
    slotc[1] = (unsigned)port << 16;
    slotc[2] = (unsigned)port & 0xFF;
    slotc[3] = 0;
    unsigned *ep0 = ic + g_ctxdw * 2;
    ep0[0] = 0;
    ep0[1] = (3u << 1) | (4u << 3) | (8u << 16);
    ep0[2] = (unsigned)ep0_p | 1u;
    ep0[3] = (unsigned)(ep0_p >> 32);
    ep0[4] = 8;

    g_dcbaa[got_slot] = (unsigned)dc_p;

    if (!cmd_submit(ic_p, 0, TRB_ADDRESS_DEV, (int)got_slot, &code, 0)) {
        printf("[drvusb] slot %u：ADDRESS_DEVICE 没有事件\n", got_slot);
        return 0;
    }
    if (code != 1) {
        printf("[drvusb] slot %u：ADDRESS_DEVICE 失败码 %u\n", got_slot, code);
        return 0;
    }
    printf("[drvusb] slot %u 地址分配成功\n", got_slot);

    int mps = 8;
    if (ctrl_xfer((int)got_slot, buf, buf_phys, 0x80, 6, 0x0100, 0, 8, mps) < 0) {
        printf("[drvusb] slot %u：读设备描述符(8)失败\n", got_slot);
        return 0;
    }
    mps = buf[7];
    if (mps != 8 && mps != 16 && mps != 32 && mps != 64) {
        mps = 8;
    }
    if (ctrl_xfer((int)got_slot, buf, buf_phys, 0x80, 6, 0x0100, 0, 18, mps) < 0) {
        printf("[drvusb] slot %u：读设备描述符(18)失败\n", got_slot);
        return 0;
    }
    unsigned vid = (unsigned)buf[8] | ((unsigned)buf[9] << 8);
    unsigned pid = (unsigned)buf[10] | ((unsigned)buf[11] << 8);
    printf("[drvusb] 设备 %04x:%04x USB %x.%x class %02x mps0 %d\n", vid, pid, buf[3] >> 4,
           buf[3] & 0xF, buf[4], buf[7]);

    if (ctrl_xfer((int)got_slot, buf, buf_phys, 0x80, 6, 0x0200, 0, 9, mps) < 0) {
        printf("[drvusb] slot %u：读配置描述符失败\n", got_slot);
        return 0;
    }
    printf("[drvusb] 配置描述符：总长 %u 字节，接口数 %d，配置值 %d\n",
           (unsigned)buf[2] | ((unsigned)buf[3] << 8), buf[4], buf[5]);
    return 1;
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
    g_ports = (hcs1 >> 24) & 0xFF;
    g_slots = hcs1 & 0xFF;
    g_ctxdw = (hcc1 & 4) ? 16 : 8;
    g_db_off = dboff;
    g_rt_off = rtsoff;
    g_op = g_mm + cap;
    int nsp = (int)((hcs2 >> 21) & 0x1F) | ((int)((hcs2 >> 27) & 0x1F) << 5);
    printf("[drvusb] CAPLENGTH=%u HCIVERSION=%04x ports=%d slots=%d ctx=%dB sp=%d\n", cap, ver,
           g_ports, g_slots, g_ctxdw * 4, nsp);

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
    if (!(reg_r(OP_PAGESIZE) & 1u)) {
        printf("[drvusb] 控制器不支持 4K 页\n");
        return 1;
    }
    if (g_slots > 32) {
        g_slots = 32;
    }
    reg_w(OP_CONFIG, g_slots);

    unsigned long dcbaa_p = 0, cmd_p = 0, ev_p = 0, erst_p = 0;
    void *dcbaa = dpage(&dcbaa_p);
    void *cmdpg = dpage(&cmd_p);
    void *evpg = dpage(&ev_p);
    void *erstpg = dpage(&erst_p);
    if (!dcbaa || !cmdpg || !evpg || !erstpg) {
        printf("[drvusb] DMA 页分配失败\n");
        return 1;
    }
    g_dcbaa = (unsigned *)dcbaa;
    g_dcbaa_phys = dcbaa_p;
    if (nsp > 0) {
        printf("[drvusb] 控制器要 %d 个 scratchpad 页，本版没配\n", nsp);
    }

    ring_init(&g_cr, (struct trb *)cmdpg, cmd_p, 64);
    g_ev = (struct trb *)evpg;
    g_ev_idx = 0;
    g_ev_cyc = 1;
    g_ev_phys = ev_p;
    unsigned long *erst = (unsigned long *)erstpg;
    erst[0] = ev_p;
    erst[1] = 64;

    *(volatile unsigned *)(g_mm + rtsoff + 0x20 + 0x00) = 0;
    *(volatile unsigned *)(g_mm + rtsoff + 0x20 + 0x08) = 1;
    rt_w64(rtsoff + 0x20 + 0x10, erst_p);
    rt_w64(rtsoff + 0x20 + 0x18, ev_p);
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

    unsigned code = 0xEE;
    if (!cmd_submit(0, 0, TRB_NOOP, 0, &code, 0) || code != 1) {
        printf("[drvusb] No-Op 失败（码 %u）\n", code);
        return 1;
    }
    printf("[drvusb] No-Op 完成码 1\n");

    /* ---- 枚举根端口 ---- */
    unsigned long buf_p = 0;
    unsigned char *buf = (unsigned char *)dpage(&buf_p);
    if (!buf) {
        printf("[drvusb] 报告缓冲区页不够\n");
        return 1;
    }
    int devs = 0, plugged = 0;
    for (int p = 1; p <= g_ports; p++) {
        unsigned sc = *(volatile unsigned *)(g_op + PORT_BASE + (unsigned)(p - 1) * PORT_STRIDE);
        if (sc & PS_CCS) {
            plugged++;
        }
    }
    if (!plugged) {
        printf("[drvusb] 根端口上没有设备（%d 个口全空）\n", g_ports);
        sys_dev_release(pick.idx);
        return 0;
    }
    printf("[drvusb] 有 %d 个端口插着设备，开始复位\n", plugged);
    for (int p = 1; p <= g_ports; p++) {
        int speed = 0;
        if (!port_reset(p, &speed)) {
            continue;
        }
        printf("[drvusb] 端口 %d 复位完成，speed id %d\n", p, speed);
        if (bring_up(p, speed, buf_p, buf)) {
            devs++;
        }
    }
    printf("[drvusb] 一共枚举出 %d 个设备\n", devs);
    sys_dev_release(pick.idx);
    return devs > 0 ? 0 : 2;
}

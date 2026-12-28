/*
 * kernel/usbx.c —— xHCI 主机控制器驱动（第一版）
 *
 * 覆盖：控制器复位 → 命令环 / 事件环 → 端口复位 → ENABLE_SLOT →
 *      ADDRESS_DEVICE → 控制传输 → SET_CONFIGURATION → SET_PROTOCOL(boot)
 *      → CONFIGURE_ENDPOINT → 中断端点轮询。
 * HID 键盘报告翻成 PS/2 set1 扫描码、HID 鼠标报告翻成 PS/2 三字节包，
 * 直接写进 keyboard.c / mouse.c 的那两根管道——ring3 的 kbdsvc/moused
 * 不需要知道设备来自 USB 还是 PS/2。
 *
 * 硬约束：只碰 PCI 配置空间、自己的 MMIO 窗口和自分配 DMA 页。
 * 不碰显示，不动调度，失败就安静 return，桌面照常。
 */

#include "k.h"
#include "io.h"

/* ---------------- 寄存器偏移 ---------------- */
#define OP_USBCMD   0x00
#define OP_USBSTS   0x04
#define OP_PAGESIZE 0x08
#define OP_DNCTRL   0x14
#define OP_CRCR     0x18
#define OP_DCBAAP   0x30
#define OP_CONFIG   0x38
#define OP_ERSTSZ   0x30
#define OP_ERSTBA   0x38
#define OP_ERDP     0x40

#define PORT_BASE   0x400
#define PORT_STRIDE 0x10

#define CMD_RUN   (1u << 0)
#define CMD_RST   (1u << 1)
#define STS_HALT  (1u << 0)
#define STS_CNR   (1u << 11)

/* PORTSC 位 */
#define PS_CCS  (1u << 0)
#define PS_PED  (1u << 1)
#define PS_PR   (1u << 4)
#define PS_PRC  (1u << 21)
#define PS_CSC  (1u << 17)
#define PS_PEC  (1u << 18)
#define PS_WRC  (1u << 19)
#define PS_OCC  (1u << 20)
#define PS_PLC  (1u << 22)
#define PS_CEC  (1u << 23)

/* TRB 类型 */
#define TRB_NORMAL  1
#define TRB_SETUP   2
#define TRB_DATA    3
#define TRB_STATUS  4
#define TRB_LINK    6
#define TRB_ENABLE_SLOT 9
#define TRB_ADDRESS_DEV 11
#define TRB_CONFIG_EP   12
#define TRB_EV_XFER 32
#define TRB_EV_CMD  33
#define TRB_EV_PORT 34

#define MAX_SLOT 16

struct trb {
    uint32_t p0, p1, st, fl;
};

struct ring {
    uint64_t phys;
    struct trb *t;
    uint32_t cap;   /* TRB 总槽数，最后一个是 LINK */
    uint32_t idx;
    uint32_t cyc;
};

struct uslot {
    int used;
    int slot;       /* 控制器给的 slot id */
    int port;
    int speed;
    int kind;       /* 1 = 键盘，2 = 鼠标 */
    int ep_in;      /* 中断 IN 端点号 */
    int dci;        /* 该端点的 DCI：EPn IN = 2n+1 */
    int mps_in;
    uint64_t dc;    /* 设备上下文页物理 */
    uint64_t ic;    /* 输入上下文页物理 */
    uint64_t buf;   /* 报告缓冲区页物理 */
    struct ring ep0;
    struct ring inr;
    uint8_t prev[8];
};

static volatile uint8_t *g_mm;    /* MMIO 基址（虚拟） */
static volatile uint8_t *g_cap8;
static volatile uint8_t *g_op8;
static volatile uint32_t *g_db;
static volatile uint8_t *g_int8;   /* Runtime 空间里 Interrupter 0 的基址 */
static int g_caplen;
static int g_ctxdw;               /* 一个 context 的 dword 数：8 或 16 */
static int g_ports;
static int g_slots;
static uint64_t g_dcbaa;
static struct ring g_cmd;
static uint64_t g_ev_phys;
static volatile uint8_t *g_evp;
static uint32_t g_evi;
static uint32_t g_evc;
static struct uslot g_slot[MAX_SLOT + 1];
static int g_ok;
static volatile int g_yield;   /* ring3 驱动认领控制器后置 1，内核不再碰它 */

/* ---------------- 基础访问 ---------------- */
static uint32_t op_r(uint32_t off) { return *(volatile uint32_t *)(g_op8 + off); }
static void op_w(uint32_t off, uint32_t v) { *(volatile uint32_t *)(g_op8 + off) = v; }
static void op_w64(uint32_t off, uint64_t v) {
    *(volatile uint32_t *)(g_op8 + off) = (uint32_t)v;
    *(volatile uint32_t *)(g_op8 + off + 4) = (uint32_t)(v >> 32);
}

static uint32_t int_r(uint32_t off) { return *(volatile uint32_t *)(g_int8 + off); }
static void int_w(uint32_t off, uint32_t v) { *(volatile uint32_t *)(g_int8 + off) = v; }
static void int_w64(uint32_t off, uint64_t v) {
    *(volatile uint32_t *)(g_int8 + off) = (uint32_t)v;
    *(volatile uint32_t *)(g_int8 + off + 4) = (uint32_t)(v >> 32);
}

static uint32_t port_r(int i) { return *(volatile uint32_t *)(g_op8 + PORT_BASE + (i - 1) * PORT_STRIDE); }
static void port_w(int i, uint32_t v) { *(volatile uint32_t *)(g_op8 + PORT_BASE + (i - 1) * PORT_STRIDE) = v; }

static void dbg_fail(void) {
    uint32_t e0 = *(volatile uint32_t *)(g_evp);
    uint32_t e1 = *(volatile uint32_t *)(g_evp + 4);
    uint32_t e2 = *(volatile uint32_t *)(g_evp + 8);
    uint32_t e3 = *(volatile uint32_t *)(g_evp + 12);
    kprintf("[usb] dbg sts=%08x crcr=%08x:%08x evi=%d evc=%d ev0=%08x %08x %08x %08x\n",
            op_r(OP_USBSTS), *(volatile uint32_t *)(g_op8 + OP_CRCR + 4),
            *(volatile uint32_t *)(g_op8 + OP_CRCR), (int)g_evi, (int)g_evc, e0, e1, e2, e3);
}

static void db_ring(int slot, int target) {
    *(volatile uint32_t *)((volatile uint8_t *)g_db + slot * 4) = (uint32_t)target;
}

static void *pv(uint64_t phys) { return (void *)(phys + hhdm_offset()); }

static uint64_t page(void) {
    uint64_t p = pmm_alloc_page();
    if (!p) {
        return 0;
    }
    uint8_t *v = (uint8_t *)pv(p);
    for (int i = 0; i < 4096; i++) {
        v[i] = 0;
    }
    return p;
}

static int wait_reg(uint32_t off, uint32_t mask, uint32_t want, int loops) {
    for (int i = 0; i < loops; i++) {
        if ((op_r(off) & mask) == want) {
            return 1;
        }
        __asm__ volatile("pause");
    }
    return 0;
}

/* ---------------- 环 ---------------- */
static void ring_init(struct ring *r, uint64_t phys, uint32_t cap) {
    r->phys = phys;
    r->t = (struct trb *)pv(phys);
    r->cap = cap;
    r->idx = 0;
    r->cyc = 1;
    /* 末尾 LINK 指回自己，TC=1 */
    struct trb *l = &r->t[cap - 1];
    l->p0 = (uint32_t)phys;
    l->p1 = (uint32_t)(phys >> 32);
    l->st = 0;
    l->fl = (TRB_LINK << 10) | (1u << 1) | 1u;
}

static struct trb *ring_next(struct ring *r) {
    if (r->idx >= r->cap - 1) {
        /* 翻 LINK 的 cycle，回到环首 */
        r->t[r->cap - 1].fl = (TRB_LINK << 10) | (1u << 1) | r->cyc;
        r->idx = 0;
        r->cyc ^= 1u;
    }
    return &r->t[r->idx++];
}

/* ---------------- 事件环 ---------------- */
static int ev_poll(struct trb *out, int budget) {
    for (int n = 0; n < budget; n++) {
        uint32_t fl = *(volatile uint32_t *)(g_evp + g_evi * 16 + 12);
        if ((fl & 1u) == g_evc) {
            uint8_t *p = (uint8_t *)(g_evp + g_evi * 16);
            out->p0 = *(volatile uint32_t *)p;
            out->p1 = *(volatile uint32_t *)(p + 4);
            out->st = *(volatile uint32_t *)(p + 8);
            out->fl = fl;
            g_evi++;
            if (g_evi >= 64) {
                g_evi = 0;
                g_evc ^= 1u;
            }
            /* 告诉硬件我读到哪了，顺便清 EHB */
            int_w64(0x18, g_ev_phys + (uint64_t)g_evi * 16 | (1ull << 3));
            return 1;
        }
        __asm__ volatile("pause");
    }
    return 0;
}

/* 提交一条命令并等命令完成事件；返回 (completion code, slot) */
static int cmd_submit(uint64_t p0, uint64_t p1, uint32_t type, int slot, uint32_t *code_out,
                      uint32_t *slot_out) {
    struct trb *t = ring_next(&g_cmd);
    t->p0 = (uint32_t)p0;
    t->p1 = (uint32_t)(p0 >> 32);
    t->st = (uint32_t)p1;
    t->fl = (type << 10) | ((uint32_t)slot << 24) | g_cmd.cyc;
    __sync_synchronize();
    db_ring(0, 0);

    for (int n = 0; n < 20000; n++) {
        struct trb ev;
        if (ev_poll(&ev, 64)) {
            uint32_t et = (ev.fl >> 10) & 0x3F;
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
    dbg_fail();
    return 0;
}

/* ---------------- 控制传输 ---------------- */
static int ctrl_xfer(struct uslot *u, uint8_t bm, uint8_t br, uint16_t val, uint16_t idx, int len,
                     uint64_t bphys, int in, int mps) {
    uint8_t rt = (uint8_t)(bm | (in ? 0x80 : 0x00));
    uint64_t setup = (uint64_t)rt | ((uint64_t)br << 8) | ((uint64_t)val << 16) |
                     ((uint64_t)idx << 32) | ((uint64_t)(uint16_t)len << 48);

    struct trb *t = ring_next(&u->ep0);
    t->p0 = (uint32_t)setup;
    t->p1 = (uint32_t)(setup >> 32);
    t->st = 8;
    t->fl = (TRB_SETUP << 10) | (1u << 6) | ((in ? 3u : 2u) << 16) |
            ((len > mps ? 1u : 0u) << 1) | u->ep0.cyc;

    int left = len;
    while (left > 0) {
        int chunk = left > mps ? mps : left;
        left -= chunk;
        t = ring_next(&u->ep0);
        t->p0 = (uint32_t)(bphys + (uint64_t)(len - left - chunk));
        t->p1 = (uint32_t)((bphys + (uint64_t)(len - left - chunk)) >> 32);
        t->st = (uint32_t)chunk;
        t->fl = (TRB_DATA << 10) | (in ? 1u << 16 : 0u) | (left > 0 ? 1u : 0u) << 1 |
                (left > 0 ? 0u : (1u << 5)) | u->ep0.cyc;
    }

    t = ring_next(&u->ep0);
    t->p0 = 0;
    t->p1 = 0;
    t->st = 0;
    t->fl = (TRB_STATUS << 10) | (in ? 0u : 1u << 16) | (1u << 5) | u->ep0.cyc;

    __sync_synchronize();
    db_ring(u->slot, 1);

    for (int n = 0; n < 20000; n++) {
        struct trb ev;
        if (ev_poll(&ev, 64)) {
            uint32_t et = (ev.fl >> 10) & 0x3F;
            if (et == TRB_EV_XFER && (int)((ev.fl >> 24) & 0xFF) == u->slot) {
                uint32_t code = (ev.st >> 24) & 0xFF;
                if (code == 1 || code == 13) {
                    return 0;
                }
                return -(int)code;
            }
        }
    }
    return -1000;
}

/* ---------------- HID 报告 -> PS/2 字节流 ---------------- */
static const uint8_t g_alpha[26] = {0x1E, 0x30, 0x2E, 0x20, 0x12, 0x21, 0x22,
                                    0x23, 0x17, 0x24, 0x25, 0x26, 0x32, 0x31,
                                    0x18, 0x19, 0x10, 0x13, 0x1F, 0x14, 0x16,
                                    0x2F, 0x11, 0x2D, 0x15, 0x2C};
static const uint8_t g_digit[10] = {0x02, 0x03, 0x04, 0x05, 0x06,
                                    0x07, 0x08, 0x09, 0x0A, 0x0B};

/* 返回 0 表示认识这个键；*sc 是 set1 码，*e0 表示要不要 0xE0 前缀 */
static int hid_sc(uint8_t u, uint8_t *sc, int *e0) {
    *e0 = 0;
    if (u >= 0x04 && u <= 0x1D) {
        *sc = g_alpha[u - 0x04];
        return 0;
    }
    if (u >= 0x1E && u <= 0x27) {
        *sc = g_digit[u - 0x1E];
        return 0;
    }
    if (u >= 0x3A && u <= 0x45) {
        *sc = (uint8_t)(0x3B + (u - 0x3A));
        return 0;
    }
    switch (u) {
    case 0x28: *sc = 0x1C; return 0;
    case 0x29: *sc = 0x01; return 0;
    case 0x2A: *sc = 0x0E; return 0;
    case 0x2B: *sc = 0x0F; return 0;
    case 0x2C: *sc = 0x39; return 0;
    case 0x2D: *sc = 0x0C; return 0;
    case 0x2E: *sc = 0x0D; return 0;
    case 0x2F: *sc = 0x1A; return 0;
    case 0x30: *sc = 0x1B; return 0;
    case 0x31: *sc = 0x2B; return 0;
    case 0x33: *sc = 0x27; return 0;
    case 0x34: *sc = 0x28; return 0;
    case 0x35: *sc = 0x29; return 0;
    case 0x36: *sc = 0x33; return 0;
    case 0x37: *sc = 0x34; return 0;
    case 0x38: *sc = 0x35; return 0;
    case 0x39: *sc = 0x3A; return 0;
    case 0x49: *sc = 0x52; *e0 = 1; return 0;   /* Insert */
    case 0x4A: *sc = 0x53; *e0 = 1; return 0;   /* Delete */
    case 0x4B: *sc = 0x47; *e0 = 1; return 0;   /* Home */
    case 0x4C: *sc = 0x4F; *e0 = 1; return 0;   /* End */
    case 0x4D: *sc = 0x49; *e0 = 1; return 0;   /* PageUp */
    case 0x4E: *sc = 0x51; *e0 = 1; return 0;   /* PageDown */
    case 0x4F: *sc = 0x4D; *e0 = 1; return 0;   /* Right */
    case 0x50: *sc = 0x4B; *e0 = 1; return 0;   /* Left */
    case 0x51: *sc = 0x50; *e0 = 1; return 0;   /* Down */
    case 0x52: *sc = 0x48; *e0 = 1; return 0;   /* Up */
    default: return -1;
    }
}

static void kbd_put(uint8_t v) {
    struct pipe *p = keyboard_pipe();
    if (p) {
        pipe_write(p, &v, 1);
    }
}

static void kbd_key(uint8_t usage, int brk) {
    uint8_t sc;
    int e0;
    if (hid_sc(usage, &sc, &e0) < 0) {
        return;
    }
    if (e0) {
        kbd_put(0xE0);
    }
    kbd_put(brk ? (uint8_t)(sc | 0x80) : sc);
}

static int rep_has(const uint8_t *six, uint8_t k) {
    for (int i = 0; i < 6; i++) {
        if (six[i] == k) {
            return 1;
        }
    }
    return 0;
}

static void kbd_report(struct uslot *u) {
    uint8_t *r = (uint8_t *)pv(u->buf);
    uint8_t m = r[0], pm = u->prev[0];
    static const uint8_t modbit[4] = {0, 1, 2, 5};
    static const uint8_t modsc[4] = {0x1D, 0x2A, 0x38, 0x36};
    for (int i = 0; i < 4; i++) {
        int now = (m >> modbit[i]) & 1;
        int was = (pm >> modbit[i]) & 1;
        if (now && !was) {
            kbd_put(modsc[i]);
        } else if (!now && was) {
            kbd_put((uint8_t)(modsc[i] | 0x80));
        }
    }
    for (int i = 0; i < 6; i++) {
        uint8_t old = u->prev[2 + i];
        if (old && !rep_has(r + 2, old)) {
            kbd_key(old, 1);
        }
    }
    for (int i = 0; i < 6; i++) {
        uint8_t k = r[2 + i];
        if (k && !rep_has(u->prev + 2, k)) {
            kbd_key(k, 0);
        }
    }
    for (int i = 0; i < 8; i++) {
        u->prev[i] = r[i];
    }
}

static void mouse_report(struct uslot *u) {
    uint8_t *r = (uint8_t *)pv(u->buf);
    struct pipe *p = mouse_pipe();
    if (!p) {
        return;
    }
    /* PS/2 三字节包：bit3 必须为 1；HID 的 y 轴向下为正，PS/2 向上为正 */
    uint8_t b0 = (uint8_t)(0x08 | (r[0] & 0x07));
    uint8_t b1 = (uint8_t)(int8_t)r[1];
    uint8_t b2 = (uint8_t)(-(int8_t)r[2]);
    pipe_write(p, &b0, 1);
    pipe_write(p, &b1, 1);
    pipe_write(p, &b2, 1);
}

static void arm_in(struct uslot *u) {
    struct trb *t = ring_next(&u->inr);
    t->p0 = (uint32_t)u->buf;
    t->p1 = (uint32_t)(u->buf >> 32);
    t->st = (uint32_t)u->mps_in;
    t->fl = (TRB_NORMAL << 10) | (1u << 5) | u->inr.cyc;
    __sync_synchronize();
    db_ring(u->slot, u->dci);
}

/* ---------------- 端口 / 设备 ---------------- */
static int port_reset(int port, int *speed_out) {
    uint32_t sc = port_r(port);
    if (!(sc & PS_CCS)) {
        return 0;
    }
    /* 先清掉上一次留下的变化位 */
    port_w(port, PS_CSC | PS_PEC | PS_PRC | PS_PLC | PS_CEC);
    sc = port_r(port);
    if (!(sc & PS_PED)) {
        port_w(port, PS_PR);
        for (int i = 0; i < 20000; i++) {
            sc = port_r(port);
            if (sc & PS_PRC) {
                break;
            }
            if (!(sc & PS_PR)) {
                break;
            }
            __asm__ volatile("pause");
        }
        sc = port_r(port);
        port_w(port, PS_PRC | PS_CSC | PS_PLC);
        sc = port_r(port);
        if (!(sc & PS_PED)) {
            return 0;
        }
    }
    *speed_out = (int)((sc >> 10) & 0xF);
    return 1;
}

static int ep0_setup(struct uslot *u, int speed, int port) {
    u->ic = page();
    u->dc = page();
    uint64_t ep0r = page();
    if (!u->ic || !u->dc || !ep0r) {
        return 0;
    }
    ring_init(&u->ep0, ep0r, 64);
    u->port = port;
    u->speed = speed;

    uint32_t *ic = (uint32_t *)pv(u->ic);
    ic[0] = 0;   /* Address Device 的 Input Control 必须是 0 */
    ic[1] = 3;   /* add：slot context + EP0 */
    uint32_t *slot = ic + g_ctxdw;
    slot[0] = ((uint32_t)speed << 20) | (1u << 27);  /* Context Entries = 1：到 EP0 为止 */
    slot[1] = (uint32_t)port << 16;    /* 有些实现（含 QEMU）从 dword1 的 16-23 取端口 */
    slot[2] = (uint32_t)port & 0xFF;   /* 规范位置：dword2 低 8 位 */
    slot[3] = 0;
    uint32_t *ep0 = ic + g_ctxdw * 2;
    ep0[0] = 0;
    ep0[1] = (3u << 1) | (4u << 3) | (8u << 16);
    ep0[2] = (uint32_t)(ep0r) | 1u;
    ep0[3] = (uint32_t)(ep0r >> 32);
    ep0[4] = 8;

    ((uint64_t *)pv(g_dcbaa))[u->slot] = u->dc;
    return 1;
}

/* 读设备/配置描述符，找出 HID 键盘或鼠标的端点 */
static int probe_device(struct uslot *u, int port, int speed, int *slot_out) {
    uint32_t code = 0, got_slot = 0;
    if (!cmd_submit(0, 0, TRB_ENABLE_SLOT, 0, &code, &got_slot)) {
        kprintf("[usb] port %d: enable slot timeout\n", port);
        return 0;
    }
    if (code != 1 || got_slot == 0 || got_slot > MAX_SLOT) {
        kprintf("[usb] port %d: enable slot failed code %d\n", port, code);
        return 0;
    }
    u->slot = (int)got_slot;
    u->used = 1;

    if (!ep0_setup(u, speed, port)) {
        kprintf("[usb] port %d: no memory for contexts\n", port);
        return 0;
    }
    if (!cmd_submit(u->ic, 0, TRB_ADDRESS_DEV, u->slot, &code, 0)) {
        kprintf("[usb] slot %d: address device timeout\n", u->slot);
        return 0;
    }
    if (code != 1) {
        kprintf("[usb] slot %d: address device failed code %d\n", u->slot, code);
        return 0;
    }

    uint64_t dbuf = page();
    if (!dbuf) {
        return 0;
    }
    /* 设备描述符前 8 字节，拿 bMaxPacketSize0 */
    uint8_t *d = (uint8_t *)pv(dbuf);
    if (ctrl_xfer(u, 0x80, 6, 0x0100, 0, 8, dbuf, 1, 8) < 0) {
        kprintf("[usb] slot %d: get desc(8) failed\n", u->slot);
        return 0;
    }
    int mps0 = d[7];
    if (mps0 != 8 && mps0 != 16 && mps0 != 32 && mps0 != 64) {
        mps0 = 8;
    }
    if (ctrl_xfer(u, 0x80, 6, 0x0100, 0, 18, dbuf, 1, mps0) < 0) {
        kprintf("[usb] slot %d: get desc(18) failed\n", u->slot);
        return 0;
    }
    uint16_t vid = (uint16_t)(d[8] | (d[9] << 8));
    uint16_t pid = (uint16_t)(d[10] | (d[11] << 8));
    kprintf("[usb] port %d slot %d speed %d: %04x:%04x mps0=%d\n", port, u->slot, speed,
            (unsigned)vid, (unsigned)pid, mps0);

    /* 配置描述符：先取 9 字节拿总长 */
    if (ctrl_xfer(u, 0x80, 6, 0x0200, 0, 9, dbuf, 1, mps0) < 0) {
        kprintf("[usb] slot %d: get config(9) failed\n", u->slot);
        return 0;
    }
    int total = (int)(d[2] | (d[3] << 8));
    if (total < 9 || total > 4096) {
        return 0;
    }
    if (ctrl_xfer(u, 0x80, 6, 0x0200, 0, total, dbuf, 1, mps0) < 0) {
        kprintf("[usb] slot %d: get config(%d) failed\n", u->slot, total);
        return 0;
    }

    int iface = -1, cls = 0, proto = 0, epaddr = 0, epmps = 0, epint = 8;
    int off = 0;
    while (off + 2 <= total) {
        int len = d[off];
        int type = d[off + 1];
        if (len <= 0) {
            break;
        }
        if (type == 4 && len >= 9) {
            iface = d[off + 2];
            cls = d[off + 5];
            proto = d[off + 7];
        } else if (type == 5 && len >= 7) {
            int addr = d[off + 2];
            if ((d[off + 3] & 0x03) == 0x03 && (addr & 0x80)) {
                epaddr = addr & 0x0F;
                epmps = d[off + 4] | (d[off + 5] << 8);
                epmps &= 0x7FF;
                epint = d[off + 6];
            }
        }
        off += len;
    }
    if (cls != 3 || iface < 0 || !epaddr) {
        kprintf("[usb] slot %d: not a HID input device (cls %d)\n", u->slot, cls);
        return 0;
    }
    u->kind = (proto == 2) ? 2 : 1;
    u->ep_in = epaddr;
    u->mps_in = epmps ? epmps : (u->kind == 2 ? 4 : 8);
    kprintf("[usb] slot %d: HID %s ep 0x%02x mps %d\n", u->slot,
            u->kind == 2 ? "mouse" : "keyboard", 0x80 | epaddr, u->mps_in);

    /* SET_CONFIGURATION(1) */
    if (ctrl_xfer(u, 0x00, 9, 1, 0, 0, 0, 0, mps0) < 0) {
        kprintf("[usb] slot %d: set config failed\n", u->slot);
        return 0;
    }
    /* SET_PROTOCOL(boot) —— 让键盘只发 8 字节固定格式 */
    ctrl_xfer(u, 0x21, 0x0B, 0, (uint16_t)iface, 0, 0, 0, mps0);

    /* CONFIGURE_ENDPOINT：中断 IN */
    uint64_t inr = page();
    u->buf = page();
    if (!inr || !u->buf) {
        return 0;
    }
    ring_init(&u->inr, inr, 64);
    uint32_t *ic = (uint32_t *)pv(u->ic);
    for (int i = 0; i < 4096 / 4; i++) {
        ic[i] = 0;
    }
    u->dci = 2 * u->ep_in + 1;   /* EPn IN 的 DCI = 2n+1 */
    ic[0] = 0;
    ic[1] = 1 | (1u << u->dci);   /* slot context + 该中断端点 */
    uint32_t *sctx = ic + g_ctxdw;
    const uint32_t *dc = (const uint32_t *)pv(u->dc);
    for (int i = 0; i < g_ctxdw; i++) {
        sctx[i] = dc[i];   /* slot context 原样从设备上下文搬进输入上下文 */
    }
    uint32_t *ep = ic + g_ctxdw * (u->dci + 1);   /* DCI 号 context 在 DCI+1 块 */
    ep[0] = ((uint32_t)(epint & 0xFF)) << 16;
    ep[1] = (3u << 1) | (7u << 3) | ((uint32_t)u->mps_in << 16);
    ep[2] = (uint32_t)inr | 1u;
    ep[3] = (uint32_t)(inr >> 32);
    ep[4] = (uint32_t)u->mps_in;

    if (!cmd_submit(u->ic, 0, TRB_CONFIG_EP, u->slot, &code, 0) || code != 1) {
        kprintf("[usb] slot %d: configure endpoint failed code %d\n", u->slot, code);
        return 0;
    }
    kprintf("[usb] slot %d: ready, reports go to the ring3 driver\n", u->slot);
    arm_in(u);
    return 1;
}

/* ---------------- 控制器初始化 ---------------- */
static uint16_t pci_read16(uint8_t b, uint8_t s, uint8_t f, uint8_t off) {
    uint32_t v = pci_cfg_read(b, s, f, off & 0xFC);
    return (uint16_t)((off & 2) ? (v >> 16) : (v & 0xFFFF));
}

static void bios_handoff(volatile uint8_t *mm, uint32_t xecp_off) {
    uint32_t off = xecp_off;
    for (int guard = 0; guard < 32 && off; guard++) {
        uint32_t d0 = *(volatile uint32_t *)(mm + off);
        uint8_t id = (uint8_t)(d0 & 0xFF);
        uint8_t nxt = (uint8_t)((d0 >> 8) & 0xFF);
        if (id == 1 && (d0 & (1u << 16))) {
            /* BIOS 占着，抢过来 */
            *(volatile uint32_t *)(mm + off) = d0 | (1u << 24);
            for (int i = 0; i < 1000; i++) {
                if (!(*(volatile uint32_t *)(mm + off) & (1u << 16))) {
                    break;
                }
                __asm__ volatile("pause");
            }
            kprintf("[usb] legacy handoff %s\n",
                    (*(volatile uint32_t *)(mm + off) & (1u << 16)) ? "stuck" : "done");
        }
        if (!nxt) {
            break;
        }
        off += (uint32_t)nxt << 3;
    }
}

static int xhci_init(void) {
    uint8_t bus = 0, slot = 0, fn = 0;
    int found = 0;
    for (int b = 0; b < 256 && !found; b++) {
        for (int s = 0; s < 32 && !found; s++) {
            for (int f = 0; f < 8 && !found; f++) {
                uint32_t id = pci_cfg_read((uint8_t)b, (uint8_t)s, (uint8_t)f, 0);
                if ((id & 0xFFFF) == 0xFFFF) {
                    continue;
                }
                uint32_t cc = pci_cfg_read((uint8_t)b, (uint8_t)s, (uint8_t)f, 0x08);
                if ((cc >> 24) == 0x0C && ((cc >> 16) & 0xFF) == 0x03 && ((cc >> 8) & 0xFF) == 0x30) {
                    bus = (uint8_t)b;
                    slot = (uint8_t)s;
                    fn = (uint8_t)f;
                    found = 1;
                }
            }
        }
    }
    if (!found) {
        kprintf("[usb] no xHCI on this machine\n");
        return 0;
    }

    /* mem space + bus master */
    uint16_t cmd = pci_read16(bus, slot, fn, 4);
    uint32_t cmd32 = pci_cfg_read(bus, slot, fn, 4);
    cmd32 = (cmd32 & 0xFFFF0000u) | (uint32_t)(cmd | 0x6);
    pci_cfg_write(bus, slot, fn, 4, cmd32);
    (void)cmd;

    uint32_t bar0 = pci_cfg_read(bus, slot, fn, 0x10);
    uint64_t base = (uint64_t)(bar0 & 0xFFFFFFF0u);
    if (bar0 & 0x4) {
        uint32_t hi = pci_cfg_read(bus, slot, fn, 0x14);
        base |= (uint64_t)hi << 32;
    }
    if (!base) {
        kprintf("[usb] xHCI BAR0 is zero, skip\n");
        return 0;
    }
    uint64_t va = vmm_map_mmio(base, 0x8000);
    if (!va) {
        kprintf("[usb] xHCI MMIO %p map failed\n", (void *)base);
        return 0;
    }
    g_mm = (volatile uint8_t *)va;
    g_cap8 = g_mm;
    g_caplen = (int)(g_mm[0] & 0xFF);
    if (g_caplen < 0x20 || g_caplen > 0x100) {
        kprintf("[usb] bad caplen %d, skip\n", g_caplen);
        return 0;
    }
    g_op8 = g_mm + g_caplen;
    uint32_t hcs1 = *(volatile uint32_t *)(g_mm + 4);
    uint32_t hcs2 = *(volatile uint32_t *)(g_mm + 8);
    uint32_t hcc1 = *(volatile uint32_t *)(g_mm + 0x10);
    uint32_t dboff = *(volatile uint32_t *)(g_mm + 0x14);
    uint32_t rtsoff = *(volatile uint32_t *)(g_mm + 0x18);
    g_slots = (int)(hcs1 & 0xFF);
    g_ports = (int)((hcs1 >> 24) & 0xFF);
    g_ctxdw = (hcc1 & 0x4) ? 16 : 8;
    if (g_slots > MAX_SLOT) {
        g_slots = MAX_SLOT;
    }
    g_db = (volatile uint32_t *)(g_mm + (dboff & 0xFFFFFFFCu));
    g_int8 = g_mm + rtsoff + 0x20;   /* Runtime 空间，Interrupter 0 */
    int sp_hi = (int)((hcs2 >> 21) & 0x1F);
    int sp_lo = (int)((hcs2 >> 27) & 0x1F);
    int nsp = sp_hi | (sp_lo << 5);
    kprintf("[usb] xHCI %04x:%04x caplen %d ports %d slots %d ctx %dB sp %d hcc1 %08x dboff %x rtsoff %x\n",
            (unsigned)pci_cfg_read(bus, slot, fn, 0) & 0xFFFF,
            (unsigned)(pci_cfg_read(bus, slot, fn, 0) >> 16), g_caplen, g_ports, g_slots,
            g_ctxdw * 4, nsp, hcc1, dboff, rtsoff);

    bios_handoff(g_mm, (hcc1 >> 16) & 0xFFFF);

    /* 停控制器 */
    op_w(OP_USBCMD, 0);
    wait_reg(OP_USBSTS, STS_HALT, STS_HALT, 1000);

    /* 软复位 */
    op_w(OP_USBCMD, CMD_RST);
    wait_reg(OP_USBCMD, CMD_RST, 0, 10000);
    wait_reg(OP_USBSTS, STS_CNR, 0, 10000);
    if (!wait_reg(OP_USBSTS, STS_HALT, STS_HALT, 1000)) {
        kprintf("[usb] controller did not halt after reset\n");
        return 0;
    }
    if (!(op_r(OP_PAGESIZE) & 1u)) {
        kprintf("[usb] controller does not do 4K pages\n");
        return 0;
    }

    op_w(OP_CONFIG, (uint32_t)g_slots);

    /* DMA 区 */
    g_dcbaa = page();
    uint64_t cmd_p = page();
    g_ev_phys = page();
    uint64_t erst_p = page();
    if (!g_dcbaa || !cmd_p || !g_ev_phys || !erst_p) {
        return 0;
    }
    /* scratchpad：硬件要就给它，一页一个 */
    if (nsp > 0 && nsp < 1024) {
        uint64_t arr = page();
        if (arr) {
            for (int i = 0; i < nsp; i++) {
                uint64_t sp = page();
                if (!sp) {
                    break;
                }
                ((uint64_t *)pv(arr))[i] = sp;
            }
            ((uint64_t *)pv(g_dcbaa))[0] = arr;
            kprintf("[usb] scratchpad array ready for %d buffers\n", nsp);
        }
    }

    ring_init(&g_cmd, cmd_p, 64);
    g_evp = (volatile uint8_t *)pv(g_ev_phys);
    g_evi = 0;
    g_evc = 1;

    uint64_t *erst = (uint64_t *)pv(erst_p);
    erst[0] = g_ev_phys;   /* 段基址 */
    erst[1] = 64;          /* 这一段有多少个事件 TRB */

    /* 事件环的三个寄存器住在 Runtime 空间，不在 Operational：ERSTSZ +0x08、
       ERSTBA +0x10、ERDP +0x18，相对 Interrupter 0 的基址（RTSOFF + 0x20）。 */
    int_w(0x08, 1);        /* 先声明只有一段，此时 ERSTBA 还是 0，硬件当 disabled */
    int_w64(0x10, erst_p); /* 再写表地址：这一步才真正让硬件去解析那张表 */
    int_w64(0x18, g_ev_phys);   /* 初始 EHB=0：没有待处理事件 */
    op_w64(OP_CRCR, cmd_p | 1u);
    op_w64(OP_DCBAAP, g_dcbaa);

    __sync_synchronize();
    op_w(OP_USBCMD, CMD_RUN);
    if (!wait_reg(OP_USBSTS, STS_HALT, 0, 10000)) {
        kprintf("[usb] controller did not start\n");
        return 0;
    }
    g_ok = 1;
    kprintf("[usb] controller running, sts=%08x\n", op_r(OP_USBSTS));
    op_w(OP_USBSTS, 0xFFFFFFFFu);   /* 清掉粘住的状态位 */
    uint32_t code = 0;
    if (cmd_submit(0, 0, 23, 0, &code, 0)) {
        kprintf("[usb] noop ok, code %d, sts=%08x\n", (int)code, op_r(OP_USBSTS));
    } else {
        kprintf("[usb] noop failed, sts=%08x\n", op_r(OP_USBSTS));
    }
    return 1;
}

static void scan_ports(void) {
    for (int p = 1; p <= g_ports; p++) {
        uint32_t sc = port_r(p);
        if (!(sc & PS_CCS)) {
            continue;
        }
        kprintf("[usb] port %d has a device (portsc %08x)\n", p, sc);
        int speed = 0;
        if (!port_reset(p, &speed)) {
            kprintf("[usb] port %d: reset failed\n", p);
            continue;
        }
        kprintf("[usb] port %d: reset ok, speed id %d\n", p, speed);
        /* 找一个空槽位记录 */
        struct uslot *u = 0;
        for (int s = 1; s <= MAX_SLOT; s++) {
            if (!g_slot[s].used) {
                u = &g_slot[s];
                break;
            }
        }
        if (!u) {
            kprintf("[usb] no free slot record\n");
            continue;
        }
        if (!probe_device(u, p, speed, 0)) {
            u->used = 0;
        }
    }
}

/* 把控制器让给 ring3 驱动：之后内核对 xHCI 的所有读写都停，避免两个驱动抢同一组寄存器 */
void usb_yield_to_ring3(void) {
    g_yield = 1;
    kprintf("[usb] 控制器交给 ring3 驱动，内核停止驱动 xHCI\n");
}

/* ---------------- 轮询 ---------------- */
static void usb_poll(void) {
    if (g_yield) {
        return;
    }
    struct trb ev;
    for (int n = 0; n < 8; n++) {
        if (!ev_poll(&ev, 32)) {
            break;
        }
        uint32_t type = (ev.fl >> 10) & 0x3F;
        int slot = (int)((ev.fl >> 24) & 0xFF);
        if (type == TRB_EV_XFER) {
            int ep = (int)((ev.fl >> 16) & 0x1F);
            uint32_t code = (ev.st >> 24) & 0xFF;
            struct uslot *u = &g_slot[slot];
            if (u->used && ep == u->dci) {
                if (code == 1 || code == 13) {
                    if (u->kind == 1) {
                        kbd_report(u);
                    } else {
                        mouse_report(u);
                    }
                }
                /* 中断 IN 传输完成一次就结束，必须立刻重新武装，
                   否则只能收到第一条报告（这是"只出一个 a"的原因） */
                arm_in(u);
            }
        } else if (type == TRB_EV_PORT) {
            int port = (int)((ev.p0 >> 24) & 0xFF);
            kprintf("[usb] port %d status change\n", port);
            port_w(port, PS_CSC | PS_PLC | PS_PRC | PS_PEC);
        }
    }
}

void usb_task(void) {
    if (!g_ok) {
        /* 没控制器：内核任务函数绝不能 return（返回地址是 0，会直接崩），只能挂死睡眠 */
        for (;;) {
            sched_sleep(1000);
        }
    }
    for (;;) {
        usb_poll();
        sched_sleep(3);
    }
}

/* main.c 调这个；返回 1 表示 xHCI 起来了 */
int usb_hid_init(void) {
    if (!xhci_init()) {
        return 0;
    }
    scan_ports();
    int devs = 0;
    for (int s = 1; s <= MAX_SLOT; s++) {
        if (g_slot[s].used) {
            devs++;
        }
    }
    kprintf("[usb] %d HID device(s) attached through xHCI\n", devs);
    return 1;
}

#include "k.h"
#include "io.h"

/*
 * b59：第一块真正的显卡驱动 —— VMware SVGA II 的 2D 部分。
 *
 * 内核只做"寄存器 + FIFO 命令"这一层，画什么由 ring3 决定：
 *   disp_fill(x,y,w,h,color)  硬件矩形填充
 *   disp_copy(sx,sy,dx,dy,w,h) 硬件矩形拷贝
 *   disp_flush(x,y,w,h)       告诉宿主刷新（不刷等于白画）
 * 没有 SVGA 设备（比如 QEMU 的标准 VGA）时全部走 CPU 内存路径，
 * 对外行为一样，只是慢一点。
 *
 * 协议来自 VMware SVGA II 公开寄存器表（svga_reg.h）：
 *   ID 0 / ENABLE 1 / WIDTH 2 / HEIGHT 3 / BPP 7 / BYTES_PER_LINE 12
 *   FB_START 13 / FB_OFFSET 14 / VRAM_SIZE 15 / FB_SIZE 16 / CAPABILITIES 17
 *   FIFO_START 18 / FIFO_SIZE 19 / CONFIG_DONE 20 / SYNC 21 / BUSY 22
 *   MEM_REGS 30 / PITCHLOCK 32
 * FIFO 头四个字：MIN / MAX / NEXT / STOP。
 */

enum {
    SVGA_REG_ID = 0, SVGA_REG_ENABLE = 1, SVGA_REG_WIDTH = 2, SVGA_REG_HEIGHT = 3,
    SVGA_REG_MAX_WIDTH = 4, SVGA_REG_MAX_HEIGHT = 5, SVGA_REG_DEPTH = 6,
    SVGA_REG_BPP = 7, SVGA_REG_BYTES_PER_LINE = 12, SVGA_REG_FB_START = 13,
    SVGA_REG_FB_OFFSET = 14, SVGA_REG_VRAM_SIZE = 15, SVGA_REG_FB_SIZE = 16,
    SVGA_REG_CAPABILITIES = 17, SVGA_REG_FIFO_START = 18, SVGA_REG_FIFO_SIZE = 19,
    SVGA_REG_CONFIG_DONE = 20, SVGA_REG_SYNC = 21, SVGA_REG_BUSY = 22,
    SVGA_REG_MEM_REGS = 30, SVGA_REG_PITCHLOCK = 32
};

enum {
    SVGA_FIFO_MIN = 0, SVGA_FIFO_MAX = 1, SVGA_FIFO_NEXT = 2, SVGA_FIFO_STOP = 3
};

enum {
    SVGA_CMD_UPDATE = 1, SVGA_CMD_RECT_FILL = 2, SVGA_CMD_RECT_COPY = 3, SVGA_CMD_FENCE = 30
};

#define SVGA_ID_2 0x90000002u
#define SVGA_CAP_RECT_COPY 0x00000002u
#define SVGA_FIFO_MAP_MAX (1024u * 1024u)

static uint16_t g_idx_port, g_val_port;
static volatile uint32_t *g_fifo;
static uint32_t g_fifo_len;
static uint32_t g_next;
static int g_hw;
static uint32_t g_caps;
static uint32_t g_dummy;

static void svga_w(uint32_t reg, uint32_t v) {
    outl(g_idx_port, reg);
    outl(g_val_port, v);
}

static uint32_t svga_r(uint32_t reg) {
    outl(g_idx_port, reg);
    return inl(g_val_port);
}

static int fifo_room(uint32_t words) {
    if (!g_fifo) {
        return 0;
    }
    uint32_t stop = g_fifo[SVGA_FIFO_STOP];
    uint32_t max = g_fifo[SVGA_FIFO_MAX];
    uint32_t min = g_fifo[SVGA_FIFO_MIN];
    uint32_t need = words * 4;
    if (g_next >= stop) {
        return (g_next - stop) >= need;
    }
    return (max - stop) + (g_next - min) >= need;
}

static void fifo_sync(void) {
    if (!g_fifo) {
        return;
    }
    svga_w(SVGA_REG_SYNC, 1);
    for (int i = 0; i < 2000000; i++) {
        if (svga_r(SVGA_REG_BUSY) == 0) {
            return;
        }
    }
}

static void fifo_put(uint32_t v) {
    g_fifo[g_next / 4] = v;
    g_next += 4;
    if (g_next >= g_fifo[SVGA_FIFO_MAX]) {
        g_next = g_fifo[SVGA_FIFO_MIN];
    }
}

static void fifo_commit(void) {
    g_fifo[SVGA_FIFO_NEXT] = g_next;
}

/* ---------------- 对外 ---------------- */

int disp_hw(void) {
    return g_hw;
}

int disp_init(void) {
    uint32_t w = 0, h = 0;
    uint32_t *px = 0;
    /* 当前画布尺寸（limine 给的 VBE 模式） */
    uint64_t cw = 0, ch = 0, cp = 0;
    fb_get_screen(&px, &cw, &ch, &cp);
    if (cw == 0 || ch == 0) {
        return 0;
    }

    /* 找 15AD:0405 */
    struct pci_dev d;
    int found = 0;
    for (int bus = 0; bus < 256 && !found; bus++) {
        for (int slot = 0; slot < 32 && !found; slot++) {
            for (int fn = 0; fn < 8 && !found; fn++) {
                uint32_t id = pci_cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)fn, 0);
                uint16_t ven = (uint16_t)(id & 0xFFFF);
                uint16_t dev = (uint16_t)(id >> 16);
                if (ven == 0x15AD && dev == 0x0405) {
                    d.bus = (uint8_t)bus;
                    d.slot = (uint8_t)slot;
                    d.func = (uint8_t)fn;
                    d.vendor = ven;
                    d.device = dev;
                    for (int b = 0; b < 6; b++) {
                        d.bar[b] = pci_cfg_read(d.bus, d.slot, d.func, (uint8_t)(0x10 + b * 4));
                    }
                    found = 1;
                }
            }
        }
    }
    if (!found) {
        kprintf("[disp] no SVGA II, using boot framebuffer %dx%d\n", (int)cw, (int)ch);
        return 0;
    }

    /* 打开 I/O + 内存 + 总线主控 */
    uint32_t cmd = pci_cfg_read(d.bus, d.slot, d.func, 4);
    pci_cfg_write(d.bus, d.slot, d.func, 4, cmd | 0x7);

    g_idx_port = (uint16_t)((d.bar[0] & 0xFFFFFFFCu) + 0);
    g_val_port = (uint16_t)((d.bar[0] & 0xFFFFFFFCu) + 1);

    svga_w(SVGA_REG_ID, SVGA_ID_2);
    uint32_t id = svga_r(SVGA_REG_ID);
    if (id != SVGA_ID_2 && id != 0x90000001u && id != 0x90000000u) {
        kprintf("[disp] SVGA id mismatch %x, staying on boot framebuffer\n", (int)id);
        return 0;
    }

    uint32_t maxw = svga_r(SVGA_REG_MAX_WIDTH);
    uint32_t maxh = svga_r(SVGA_REG_MAX_HEIGHT);
    if (maxw == 0 || maxh == 0) {
        maxw = (uint32_t)cw;
        maxh = (uint32_t)ch;
    }
    /* 不改分辨率：就沿用开机时的尺寸，少一次宿主窗口抖动 */
    w = (uint32_t)cw;
    h = (uint32_t)ch;
    if (w > maxw) w = maxw;
    if (h > maxh) h = maxh;

    svga_w(SVGA_REG_WIDTH, w);
    svga_w(SVGA_REG_HEIGHT, h);
    svga_w(SVGA_REG_BPP, 32);

    /* FIFO 位置与大小 */
    uint32_t fstart = svga_r(SVGA_REG_FIFO_START);
    uint32_t fsize = svga_r(SVGA_REG_FIFO_SIZE);
    uint32_t mregs = svga_r(SVGA_REG_MEM_REGS);
    if (mregs == 0 || mregs > 512) {
        mregs = 30;
    }
    if (fsize > SVGA_FIFO_MAP_MAX) {
        fsize = SVGA_FIFO_MAP_MAX;
    }
    if (fstart && fsize > 4096) {
        uint64_t va = vmm_map_mmio((uint64_t)fstart, fsize);
        if (va) {
            g_fifo = (volatile uint32_t *)va;
            g_fifo_len = fsize;
            uint32_t min = mregs * 4;
            g_fifo[SVGA_FIFO_MIN] = min;
            g_fifo[SVGA_FIFO_MAX] = fsize;
            g_fifo[SVGA_FIFO_NEXT] = min;
            g_fifo[SVGA_FIFO_STOP] = min;
            g_next = min;
            svga_w(SVGA_REG_CONFIG_DONE, 1);
        }
    }

    svga_w(SVGA_REG_ENABLE, 1);
    g_caps = svga_r(SVGA_REG_CAPABILITIES);
    uint32_t fbstart = svga_r(SVGA_REG_FB_START);
    uint32_t fboff = svga_r(SVGA_REG_FB_OFFSET);
    uint32_t bpl = svga_r(SVGA_REG_BYTES_PER_LINE);
    if (bpl == 0) {
        bpl = w * 4;
    }
    uint32_t realw = svga_r(SVGA_REG_WIDTH);
    uint32_t realh = svga_r(SVGA_REG_HEIGHT);
    if (realw) w = realw;
    if (realh) h = realh;

    if (!fbstart) {
        kprintf("[disp] SVGA enabled but FB_START=0, keeping boot framebuffer\n");
        return 0;
    }
    if (fb_override((uint64_t)fbstart + fboff, w, h, bpl) != 0) {
        kprintf("[disp] fb_override rejected %dx%d bpl=%d\n", (int)w, (int)h, (int)bpl);
        return 0;
    }
    g_hw = 1;
    kprintf("[disp] SVGA II on %x:%x.%x %dx%d bpl=%d fb=%p fifo=%p caps=%x\n",
            d.bus, d.slot, d.func, (int)w, (int)h, (int)bpl, (void *)fbstart, (void *)g_fifo,
            (int)g_caps);
    disp_fill(0, 0, (int)w, (int)h, 0x000A101E);
    disp_flush(0, 0, (int)w, (int)h);
    return 1;
}

/* 没有硬件就自己写内存——反正那块内存就是屏幕 */
static int clip(int *x, int *y, int *w, int *h) {
    uint64_t sw = 0, sh = 0, sp = 0;
    uint32_t *px = 0;
    fb_get_screen(&px, &sw, &sh, &sp);
    if (*x < 0) { *w += *x; *x = 0; }
    if (*y < 0) { *h += *y; *y = 0; }
    if (*x + *w > (int)sw) *w = (int)sw - *x;
    if (*y + *h > (int)sh) *h = (int)sh - *y;
    return (*w > 0 && *h > 0);
}

void disp_fill(int x, int y, int w, int h, uint32_t color) {
    if (!clip(&x, &y, &w, &h)) {
        return;
    }
    if (g_hw && g_fifo && fifo_room(6)) {
        fifo_put(SVGA_CMD_RECT_FILL);
        fifo_put((uint32_t)x);
        fifo_put((uint32_t)y);
        fifo_put((uint32_t)w);
        fifo_put((uint32_t)h);
        fifo_put(color);
        fifo_commit();
        return;
    }
    uint32_t *px = 0;
    uint64_t sw = 0, sh = 0, sp = 0;
    fb_get_screen(&px, &sw, &sh, &sp);
    for (int j = 0; j < h; j++) {
        uint32_t *row = px + (uint64_t)(y + j) * sp + x;
        for (int i = 0; i < w; i++) {
            row[i] = color;
        }
    }
}

void disp_copy(int sx, int sy, int dx, int dy, int w, int h) {
    int cx = dx, cy = dy, cw = w, chh = h;
    if (!clip(&cx, &cy, &cw, &chh)) {
        return;
    }
    if (g_hw && g_fifo && (g_caps & SVGA_CAP_RECT_COPY) && fifo_room(7)) {
        fifo_put(SVGA_CMD_RECT_COPY);
        fifo_put((uint32_t)(sx + (cx - dx)));
        fifo_put((uint32_t)(sy + (cy - dy)));
        fifo_put((uint32_t)cx);
        fifo_put((uint32_t)cy);
        fifo_put((uint32_t)cw);
        fifo_put((uint32_t)chh);
        fifo_commit();
        return;
    }
    uint32_t *px = 0;
    uint64_t sw = 0, sh = 0, sp = 0;
    fb_get_screen(&px, &sw, &sh, &sp);
    uint64_t rowbytes = (uint64_t)cw * 4;
    if (dy < sy) {
        for (int j = 0; j < chh; j++) {
            uint32_t *src = px + (uint64_t)(sy + j) * sp + sx;
            uint32_t *dst = px + (uint64_t)(dy + j) * sp + dx;
            for (uint64_t k = 0; k < rowbytes / 4; k++) {
                dst[k] = src[k];
            }
        }
    } else {
        for (int j = chh - 1; j >= 0; j--) {
            uint32_t *src = px + (uint64_t)(sy + j) * sp + sx;
            uint32_t *dst = px + (uint64_t)(dy + j) * sp + dx;
            for (uint64_t k = 0; k < rowbytes / 4; k++) {
                dst[k] = src[k];
            }
        }
    }
}

void disp_flush(int x, int y, int w, int h) {
    if (!g_hw || !g_fifo) {
        return;
    }
    if (!clip(&x, &y, &w, &h)) {
        return;
    }
    if (!fifo_room(5)) {
        fifo_sync();
    }
    fifo_put(SVGA_CMD_UPDATE);
    fifo_put((uint32_t)x);
    fifo_put((uint32_t)y);
    fifo_put((uint32_t)w);
    fifo_put((uint32_t)h);
    fifo_commit();
}

/* 谁想看寄存器值就给它（设置面板"设备"页用） */
uint32_t disp_reg(uint32_t reg) {
    if (!g_idx_port) {
        return 0;
    }
    if (reg == SVGA_REG_BUSY) {
        return svga_r(reg);
    }
    return svga_r(reg);
}

void disp_diag(char *buf, int max) {
    int n = 0;
    if (!g_idx_port) {
        const char *s = "SVGA: none";
        while (s[n] && n < max - 1) { buf[n] = s[n]; n++; }
        buf[n] = 0;
        return;
    }
    /* 简单拼一行人能看的字 */
    const char *name = "SVGA II: enabled";
    int k = 0;
    while (name[k] && n < max - 20) { buf[n++] = name[k++]; }
    buf[n++] = ' ';
    uint32_t vram = svga_r(SVGA_REG_VRAM_SIZE);
    /* MB */
    uint32_t mb = vram / (1024u * 1024u);
    const char *u = "MB vram";
    k = 0;
    while (u[k] && n < max - 12) { buf[n++] = u[k++]; }
    if (mb >= 10) buf[n++] = (char)('0' + (mb / 10) % 10);
    buf[n++] = (char)('0' + mb % 10);
    buf[n] = 0;
    (void)g_dummy;
}

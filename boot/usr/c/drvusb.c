/* b136：USB 控制器探针（drvusb.qe）
 *
 * QK 0.3 的最终目标是"换硬件只换 .qe"。键盘鼠标已经交出去了，下一块最难的是 USB：
 * xHCI 的控制寄存器在 BAR0 里，以前只有内核碰得到。
 *
 * 这一版先做窄的一步：在 ring3 里认领 xHCI 控制器、把 BAR0 映射进来、读回
 * CAPLENGTH / HCIVERSION / HCSPARAMS1 这几个只读登记位，证明这套"认领 + 映射窗口"
 * 的组合对真实 PCI 设备也能用，而不是只能在探针程序里演一遍。
 *
 * 只读、不复位、不碰运行环，所以和内核里那套 xHCI 初始化互不干扰；
 * 真正的队列与枚举留到下一刀。
 */
#include "libc.h"

struct dev {
    int idx, bus, slot, func, vend, dev, cls, sub, prg, rev, irq;
    unsigned long owner, bar[6];
};

static int hexv(const char *s, int n) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        char c = s[i];
        int d;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'f') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'F') {
            d = c - 'A' + 10;
        } else {
            return -1;
        }
        v = v * 16 + d;
    }
    return v;
}

/* BAR 是 0x80000000 以上的地址，用 int 接会符号扩展成 0xfffffffffebf0000 */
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
    d->bus = hexv(t[1], tl[1]);
    d->slot = hexv(t[2], tl[2]);
    d->func = hexv(t[3], tl[3]);
    d->vend = hexv(t[4], tl[4]);
    d->dev = hexv(t[5], tl[5]);
    d->cls = hexv(t[6], tl[6]);
    d->sub = hexv(t[7], tl[7]);
    d->prg = hexv(t[8], tl[8]);
    d->rev = hexv(t[9], tl[9]);
    d->irq = hexv(t[10], tl[10]);
    d->owner = (unsigned)decv(t[11], tl[11]);
    for (int k = 0; k < 6; k++) {
        d->bar[k] = hexul(t[12 + k], tl[12 + k]);
    }
    return d->idx >= 0;
}

static unsigned read32(unsigned long base, int off) {
    return *(volatile unsigned *)(base + off);
}

static unsigned read8(unsigned long base, int off) {
    return *(volatile unsigned char *)(base + off);
}

int main(void) {
    static char tab[2048];
    long n = sys_dev_enum(tab, (long)sizeof(tab) - 1);
    if (n <= 0) {
        puts("[drvusb] 没有 PCI 设备表\n");
        return 1;
    }
    struct dev d;
    struct dev pick;
    int found = 0;
    int k = 0;
    while (k < (int)n) {
        int j = k;
        while (j < (int)n && tab[j] != '\n') {
            j++;
        }
        if (parse_line(tab + k, j - k, &d)) {
            /* class 0C / programming interface 30 = xHCI */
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
    long va = sys_mmio_map(base, 0x4000);
    printf("[drvusb] mmio_map -> %d\n", (int)va);
    if (va < 0) {
        return 1;
    }
    unsigned cap = read8((unsigned long)va, 0x00); /* CAPLENGTH */
    unsigned ver = (read32((unsigned long)va, 0x00) >> 16) & 0xFFFF;
    unsigned sp1 = read32((unsigned long)va, 0x04);
    unsigned sp2 = read32((unsigned long)va, 0x08);
    printf("[drvusb] CAPLENGTH=%u HCIVERSION=%04x HCSPARAMS1=%08x HCSPARAMS2=%08x\n", cap, ver, sp1, sp2);
    /* 合理性判定：CAPLENGTH 必须 >= 0x20 且 8 字节对齐；HCIVERSION 必须非零非全一 */
    int ok = (cap >= 0x20) && ((cap & 7) == 0) && ver != 0 && ver != 0xFFFF;
    printf("[drvusb] 读回的登记位%s\n", ok ? "是 xHCI 的（cap/版本都对）" : "不像 xHCI，映射可能没对");
    sys_dev_release(pick.idx);
    return ok ? 0 : 2;
}

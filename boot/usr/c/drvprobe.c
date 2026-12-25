/* drvprobe.qe —— QK 0.3 的"驱动 demo"：证明驱动可以完全活在 ring3
 *
 * 这个程序不叫驱动，它是驱动的模板：枚举 → 认领 → 映射寄存器窗 → 开中断事件口
 * → 读一个寄存器 → ack → 交还。全程一行内核代码都没替它写设备寄存器。
 */

#include "libc.h"

static void p(const char *s) {
    int n = 0;
    while (s[n]) {
        n++;
    }
    sys_write(1, s, (size_t)n);
}

static void phex(unsigned long v, int digits) {
    char b[20];
    int n = 0;
    static const char *h = "0123456789abcdef";
    for (int i = digits - 1; i >= 0; i--) {
        b[n++] = h[(v >> (i * 4)) & 0xF];
    }
    sys_write(1, b, (size_t)n);
}

static void pdec(int v) {
    char b[16];
    int n = 0;
    if (v < 0) {
        b[n++] = '-';
        v = -v;
    }
    char t[12];
    int k = 0;
    if (v == 0) {
        t[k++] = '0';
    }
    while (v > 0 && k < 11) {
        t[k++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (k > 0) {
        b[n++] = t[--k];
    }
    sys_write(1, b, (size_t)n);
}

struct dev {
    int idx;
    int bus, slot, func;
    unsigned vend, dev, cls, irq, owner;
    unsigned long bar[6];
};

static int hexv(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return 0;
}

/* 解析 dev_enum 的一行：idx bus slot func vend dev cls sub prg rev irq owner bar0..bar5 */
static int parse_line(const char *s, int n, struct dev *d) {
    int i = 0;
    int f = 0;
    int val[20];
    while (i < n && f < 20) {
        int v = 0;
        int neg = 0;
        if (s[i] == '-') {
            neg = 1;
            i++;
        }
        while (i < n && s[i] != ' ' && s[i] != '\n') {
            int hv = hexv(s[i]);
            if (f == 0) {
                v = v * 10 + hv;
            } else {
                v = v * 16 + hv;
            }
            i++;
        }
        val[f++] = neg ? -v : v;
        if (i < n && s[i] == ' ') {
            i++;
        }
    }
    if (f < 13) {
        return 0;
    }
    d->idx = val[0];
    d->bus = val[1];
    d->slot = val[2];
    d->func = val[3];
    d->vend = (unsigned)val[4];
    d->dev = (unsigned)val[5];
    d->cls = (unsigned)val[6];
    d->irq = (unsigned)val[10];
    d->owner = (unsigned)val[11];
    for (int k = 0; k < 6; k++) {
        d->bar[k] = (unsigned long)(unsigned)val[12 + k];
    }
    return 1;
}

static char tab[1200];

int main(void) {
    p("[drvprobe] 我是 ring3 的驱动，先看看内核把哪些设备交出来了\n");

    long n = sys_dev_enum(tab, (long)sizeof(tab) - 1);
    if (n <= 0) {
        p("[drvprobe] 枚举失败\n");
        return 1;
    }
    p("[drvprobe] 表长 ");
    pdec((int)n);
    p(" 字节\n");

    /* 挑一个：有中断线、没人认领、不是网卡（网卡归 netd）、有内存窗 */
    struct dev pick;
    int pick_bar = -1;
    int got = 0;
    struct dev scan;
    int i = 0;
    while (i < (int)n) {
        int j = i;
        while (j < (int)n && tab[j] != '\n') {
            j++;
        }
        if (parse_line(tab + i, j - i, &scan)) {
            /* owner 那列印的是十进制 -1，解析后落在 unsigned 里就是全 1 */
            if (scan.irq > 0 && scan.irq <= 15 && scan.owner == 0xFFFFFFFF && scan.cls != 0x02) {
                for (int k = 0; k < 6; k++) {
                    unsigned long bar = scan.bar[k];
                    if ((bar & 1ul) == 0 && (bar & ~0xFul) != 0) { /* 非零的内存窗 */
                        pick = scan;
                        pick_bar = k;
                        got = 1;
                        break;
                    }
                }
                if (got) {
                    break;
                }
            }
        }
        i = j + 1;
    }

    if (!got) {
        p("[drvprobe] 没找到空闲的有中断设备（都被认领了也算正常）\n");
    } else {
        p("[drvprobe] 选中设备 #");
        pdec(pick.idx);
        p("  ");
        phex((unsigned long)pick.bus, 2);
        p(":");
        phex((unsigned long)pick.slot, 2);
        p(".");
        phex((unsigned long)pick.func, 2);
        p("  ");
        phex(pick.vend, 4);
        p(":");
        phex(pick.dev, 4);
        p("  class ");
        phex(pick.cls, 2);
        p("  irq ");
        pdec((int)pick.irq);
        p("\n");

        long rc = sys_dev_claim(pick.idx);
        p("[drvprobe] claim -> ");
        pdec((int)rc);
        p("\n");
        if (rc == 0) {
            unsigned long base = pick.bar[pick_bar] & ~0xFul;
            p("[drvprobe] 用它第 ");
            pdec(pick_bar);
            p(" 个窗 ");
            phex(base, 8);
            p("\n");
            long va = sys_mmio_map(base, 0x1000);
            p("[drvprobe] mmio_map -> ");
            if (va < 0) {
                pdec((int)va);
                p("\n");
            } else {
                phex((unsigned long)va, 8);
                p("  读回第一个寄存器 = ");
                phex(*(volatile unsigned long *)va, 8);
                p("\n");
            }

            long fd = sys_dev_irq_open(pick.idx);
            p("[drvprobe] 中断事件口 fd = ");
            pdec((int)fd);
            p("\n");
            if (fd >= 0) {
                /* 真实驱动会在这里睡在 fd 上等中断；demo 只 ack 一次演示时序 */
                sys_dev_irq_ack(pick.idx);
                p("[drvprobe] ack 完成，中断线已放开\n");
            }

            /* 反证：拿别人（netd 的网卡）的窗口去映射，应该被拒 -13 */
            struct dev sc2;
            int k = 0;
            int tested = 0;
            while (k < (int)n) {
                int j = k;
                while (j < (int)n && tab[j] != '\n') {
                    j++;
                }
                if (parse_line(tab + k, j - k, &sc2)) {
                    if (sc2.idx != pick.idx && sc2.owner != 0xFFFFFFFF && (sc2.bar[0] & 1ul) == 0) {
                        long bad = sys_mmio_map(sc2.bar[0] & ~0xFul, 0x1000);
                        p("[drvprobe] 试映射别人手里的窗口 -> ");
                        pdec((int)bad);
                        p(bad == -13 ? "（被内核拒绝，符合预期）\n" : "（没被拒，说明还没有属主）\n");
                        tested = 1;
                        break;
                    }
                }
                k = j + 1;
            }
            if (!tested) {
                p("[drvprobe] 现在没有别的属主，跳过越界映射的反证\n");
            }

            sys_dev_release(pick.idx);
            p("[drvprobe] 设备已交还，换硬件只要换一个 .qe\n");
        }
    }

    /* 冻结的 ABI 表：ring3 自己就能查编号，不用翻内核源码 */
    {
        static char ab[1024];
        long m = sys_abi_info(ab, (long)sizeof(ab) - 1);
        if (m > 0) {
            ab[m] = 0;
            p("[drvprobe] ABI 表 ");
            pdec((int)m);
            p(" 字节，QK 0.3 新发的号：\n");
            int i2 = 0;
            while (i2 < (int)m) {
                int j2 = i2;
                while (j2 < (int)m && ab[j2] != '\n') {
                    j2++;
                }
                int nr = 0;
                int q = i2;
                while (q < j2 && ab[q] >= '0' && ab[q] <= '9') {
                    nr = nr * 10 + (ab[q] - '0');
                    q++;
                }
                if (nr >= 67 && nr <= 72) {
                    sys_write(1, ab + i2, (size_t)(j2 - i2 + 1));
                }
                i2 = j2 + 1;
            }
        }
    }

    p("[drvprobe] 完事，卸载\n");
    return 0;
}

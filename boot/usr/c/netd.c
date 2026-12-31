/* netd.qe —— 网卡真正接管的第二步（b51）
 *
 * b50 只证明"能摸到"：读 MAC、读链路、拿连续页做自检，全程只读，不抢内核。
 * 这一版反过来：复位、建环、开 RX/TX 全在这里做，内核彻底不再碰 e1000 的寄存器，
 * 只通过 netd.req / netd.rp 两条管道要"发一帧、取一帧"。
 *
 * 为什么这么切：内核那 1073 行里，只有 net_send_frame / net_recv_frame 这二十几行
 * 真的在跟硬件说话。把这两个原语换成服务调用，ARP/UDP/DHCP/DNS/TCP 一行都不用动，
 * 浏览器取页照旧——这是把"驱动"和"协议"分开最省事的一刀。
 *
 * 描述符用 16+16 个 2 KiB 缓冲（各 32 KiB = 8 页）。dma_alloc 只做整块连续，
 * 块越大越难找；16 个缓冲攒住 16 帧，DHCP/TLS 那种来回也够周转。
 */

#include "libc.h"
#include "qknet.h"
#include "qknetring.h"
#include "qktcp.h"
extern int qktcp_trace;

/* ---------- 寄存器 ---------- */
#define R_CTRL    0x0000
#define R_STATUS  0x0008
#define R_ICR     0x00C0
#define R_IMS     0x00D0
#define R_RCTL    0x0100
#define R_TCTL    0x0400
#define R_TIPG    0x0410
#define R_RDBAL   0x2800
#define R_RDBAH   0x2804
#define R_RDLEN   0x2808
#define R_RDH     0x2810
#define R_RDT     0x2818
#define R_TDBAL   0x3800
#define R_TDBAH   0x3804
#define R_TDLEN   0x3808
#define R_TDH     0x3810
#define R_TDT     0x3818
#define R_MTA     0x5200
#define R_RAL0    0x5400
#define R_RAH0    0x5404

#define CTRL_RST  (1u << 26)
#define CTRL_SLU  (1u << 6)
#define CTRL_ASDE (1u << 5)
#define RCTL_EN   (1u << 1)
#define RCTL_BAM  (1u << 15)
#define RCTL_SECRC (1u << 26)
#define TCTL_EN   (1u << 1)
#define TCTL_PSP  (1u << 3)
#define TCTL_CT   (0x10u << 4)
#define TCTL_COLD (0x40u << 12)

#define NDESC      16
#define BUF_SZ     2048

struct rx_desc {
    unsigned long long addr;
    unsigned short len;
    unsigned short csum;
    unsigned char status;
    unsigned char err;
    unsigned short sp;
} __attribute__((packed));

struct tx_desc {
    unsigned long long addr;
    unsigned short len;
    unsigned char cso;
    unsigned char cmd;
    unsigned char status;
    unsigned char css;
    unsigned short sp;
} __attribute__((packed));

_Static_assert(sizeof(struct rx_desc) == 16, "rx desc 必须 16 字节");
_Static_assert(sizeof(struct tx_desc) == 16, "tx desc 必须 16 字节");

struct pci_dev_u {
    unsigned char bus, slot, func;
    unsigned short vendor, device;
    unsigned int bar[6];
};

/* ---------- 状态 ---------- */
static unsigned char *g_mmio;
static unsigned char g_mac[6];
static int g_link;
static struct rx_desc *g_rxd;
static struct tx_desc *g_txd;
static unsigned char *g_rxbuf;
static unsigned char *g_txbuf;
static unsigned long long g_rxbuf_phys, g_txbuf_phys;
static int g_rx_cur, g_tx_cur;

static inline unsigned int reg_rd(unsigned int o) {
    return *(volatile unsigned int *)(g_mmio + o);
}

static inline void reg_wr(unsigned int o, unsigned int v) {
    *(volatile unsigned int *)(g_mmio + o) = v;
}

static void put(const char *s) {
    int n = 0;
    while (s[n]) n++;
    sys_write(1, s, (size_t)n);
}

static void put_dec(unsigned long v) {
    char buf[12];
    int n = 0;
    if (v == 0) {
        sys_write(1, "0", 1);
        return;
    }
    while (v && n < 12) {
        buf[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n > 0) {
        n--;
        sys_write(1, &buf[n], 1);
    }
}

static void put_hex(unsigned int v, int digits) {
    const char *h = "0123456789abcdef";
    for (int i = digits - 1; i >= 0; i--) {
        char c = h[(v >> (i * 4)) & 0xF];
        sys_write(1, &c, 1);
    }
}

static void spin_delay(void) {
    for (volatile int i = 0; i < 2000; i++) {
    }
}

/* ---------- 设备所有权（QK 0.3） ---------- */
/* 从 dev_enum 那一行一行的表里，按 bus/slot/func 找到设备号 */
static int dev_find(unsigned char bus, unsigned char slot, unsigned char func) {
    static char b[1200];
    long n = sys_dev_enum(b, (long)sizeof(b) - 1);
    if (n <= 0) {
        return -1;
    }
    b[n] = 0;
    int i = 0;
    while (i < n) {
        /* 每行：idx bb ss ff vend dev cls sub prg rev irq owner bar0..bar5 */
        int idx = 0, bb = 0, ss = 0, ff = 0;
        int f = 0;
        while (b[i] && b[i] != '\n') {
            int v = 0;
            int neg = 0;
            if (b[i] == '-') {
                neg = 1;
                i++;
            }
            while (b[i] && b[i] != ' ' && b[i] != '\n') {
                if (f == 0) {
                    /* 第一列是十进制设备号 */
                    if (b[i] >= '0' && b[i] <= '9') {
                        v = v * 10 + (b[i] - '0');
                    }
                } else if (b[i] >= '0' && b[i] <= '9') {
                    v = v * 16 + (b[i] - '0');
                } else if (b[i] >= 'a' && b[i] <= 'f') {
                    v = v * 16 + (b[i] - 'a' + 10);
                }
                i++;
            }
            if (neg) {
                v = -v;
            }
            if (f == 0) {
                idx = v;
            } else if (f == 1) {
                bb = v;
            } else if (f == 2) {
                ss = v;
            } else if (f == 3) {
                ff = v;
            }
            f++;
            if (b[i] == ' ') {
                i++;
            }
        }
        if (b[i] == '\n') {
            i++;
        }
        /* 十进制 idx 之后全是十六进制，第一列得单独按十进制读 */
        if (bb == bus && ss == slot && ff == func) {
            return idx;
        }
    }
    return -1;
}

/* ---------- 初始化 ---------- */
static int rtl8139_up(struct pci_dev_u *d);

static int nic_up(void) {
    struct pci_dev_u d;
    if (sys_pci_nic(&d) != 1) {
        put("[netd] 没有网卡\n");
        return 0;
    }
    /* rtl8139 走 MMIO BAR1，跟 e1000 的 BAR0 不是一回事，先分流 */
    if (d.vendor == 0x10EC && d.device == 0x8139) {
        if (!rtl8139_up(&d)) {
            return 0;
        }
        put("[netd] nic up: mac ");
        put_hex(g_mac[0], 2); put(":"); put_hex(g_mac[1], 2); put(":");
        put_hex(g_mac[2], 2); put(":"); put_hex(g_mac[3], 2); put(":");
        put_hex(g_mac[4], 2); put(":"); put_hex(g_mac[5], 2);
        put("  link up\n");
        return 1;
    }
    unsigned long bar0 = d.bar[0];
    if ((bar0 & 0x1) || !bar0) {
        put("[netd] BAR0 不是内存窗\n");
        return 0;
    }
    bar0 &= ~0xFul;

    /* QK 0.3：先认领，再映射。认领过以后这块窗口只属于 netd，
       别的进程想映射同一个窗口会被内核直接拒掉（-13）。 */
    int idx = dev_find(d.bus, d.slot, d.func);
    if (idx >= 0) {
        long rc = sys_dev_claim(idx);
        if (rc != 0) {
            put("[netd] 网卡认领失败\n");
            return 0;
        }
        put("[netd] 认领网卡 #");
        put_hex((unsigned)idx, 1);
        put("\n");
    }

    long va = sys_mmio_map(bar0, 0x20000);
    if (va < 0) {
        put("[netd] mmio_map 失败\n");
        return 0;
    }
    g_mmio = (unsigned char *)va;

    reg_wr(R_CTRL, reg_rd(R_CTRL) | CTRL_RST);
    for (int i = 0; i < 5000; i++) {
        if (!(reg_rd(R_CTRL) & CTRL_RST)) {
            break;
        }
        spin_delay();
    }
    reg_wr(R_CTRL, reg_rd(R_CTRL) | CTRL_SLU | CTRL_ASDE);
    reg_wr(R_IMS, 0);
    reg_wr(R_ICR, 0xFFFFFFFFu); /* 先清干净，等描述符都挂好再开中断 */
    for (int i = 0; i < 128; i++) {
        reg_wr(R_MTA + (unsigned)i * 4, 0);
    }

    unsigned int ral = reg_rd(R_RAL0);
    unsigned int rah = reg_rd(R_RAH0);
    g_mac[0] = (unsigned char)ral;
    g_mac[1] = (unsigned char)(ral >> 8);
    g_mac[2] = (unsigned char)(ral >> 16);
    g_mac[3] = (unsigned char)(ral >> 24);
    g_mac[4] = (unsigned char)rah;
    g_mac[5] = (unsigned char)(rah >> 8);
    int all_zero = 1;
    for (int i = 0; i < 6; i++) {
        if (g_mac[i]) {
            all_zero = 0;
            break;
        }
    }
    if (all_zero) {
        put("[netd] 出厂 MAC 全零\n");
        return 0;
    }
    reg_wr(R_RAL0, ral);
    reg_wr(R_RAH0, rah | 0x80000000u);

    unsigned long rings_phys = 0, rxb_phys = 0, txb_phys = 0;
    unsigned char *rings = (unsigned char *)sys_dma_alloc(2, &rings_phys);
    g_rxbuf = (unsigned char *)sys_dma_alloc(8, &rxb_phys);
    g_txbuf = (unsigned char *)sys_dma_alloc(8, &txb_phys);
    if ((long)rings < 0 || (long)g_rxbuf < 0 || (long)g_txbuf < 0) {
        put("[netd] dma_alloc 失败\n");
        return 0;
    }
    g_rxd = (struct rx_desc *)rings;
    g_txd = (struct tx_desc *)(rings + 4096);
    g_rxbuf_phys = rxb_phys;
    g_txbuf_phys = txb_phys;

    for (int i = 0; i < NDESC; i++) {
        g_rxd[i].addr = rxb_phys + (unsigned long long)i * BUF_SZ;
        g_rxd[i].len = 0;
        g_rxd[i].status = 0;
        g_rxd[i].err = 0;
        g_rxd[i].sp = 0;
        g_txd[i].addr = txb_phys + (unsigned long long)i * BUF_SZ;
        g_txd[i].len = 0;
        g_txd[i].cso = 0;
        g_txd[i].cmd = 0;
        g_txd[i].status = 1;
        g_txd[i].css = 0;
        g_txd[i].sp = 0;
    }
    g_rx_cur = 0;
    g_tx_cur = 0;

    reg_wr(R_RDBAL, (unsigned int)rings_phys);
    reg_wr(R_RDBAH, (unsigned int)(rings_phys >> 32));
    reg_wr(R_RDLEN, NDESC * 16);
    reg_wr(R_RDH, 0);
    reg_wr(R_RDT, NDESC - 1);
    reg_wr(R_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);

    unsigned long long tx_phys = rings_phys + 4096;
    reg_wr(R_TDBAL, (unsigned int)tx_phys);
    reg_wr(R_TDBAH, (unsigned int)(tx_phys >> 32));
    reg_wr(R_TDLEN, NDESC * 16);
    reg_wr(R_TDH, 0);
    reg_wr(R_TDT, 0);
    reg_wr(R_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD);
    reg_wr(R_TIPG, 0x0060200Au);

    g_link = (reg_rd(R_STATUS) & 2u) ? 1 : 0;
    for (int i = 0; i < 200 && !g_link; i++) {
        spin_delay();
        g_link = (reg_rd(R_STATUS) & 2u) ? 1 : 0;
    }
    /* b57：收完描述符、开好 RCTL 之后再放开接收中断：
     * RXT0(0x80) 收帧计时、RXO(0x40) 溢出、RXDMT0(0x10) 空闲描述符见底。
     * 中断进了内核（网卡由 netd 持有，但 IDT 只有内核有），内核读 ICR 清掉，
     * 再叫醒睡在环通道上的 netd。 */
    reg_wr(R_IMS, 0x80u | 0x40u | 0x10u);
    put("[netd] nic up: mac ");
    put_hex((ral >> 0) & 0xFF, 2);
    put(":");
    put_hex((ral >> 8) & 0xFF, 2);
    put(":");
    put_hex((ral >> 16) & 0xFF, 2);
    put(":");
    put_hex((ral >> 24) & 0xFF, 2);
    put(":");
    put_hex((rah >> 0) & 0xFF, 2);
    put(":");
    put_hex((rah >> 8) & 0xFF, 2);
    put(g_link ? "  link up\n" : "  link down\n");
    return 1;
}

/* ---------- rtl8139（MMIO 版） ----------
 *
 * QK 0.3 第二刀的最后一块：rtl8139 以前只有内核那份 I/O 端口驱动能跑，
 * netd 顶上去以后内核的 TCP 状态机才敢真删。8139 有两个 BAR，
 * BAR0 是 I/O（ring3 没有 in/out 权限），BAR1 是内存镜像，这里走 BAR1。 */
#define RTL_IDR0     0x00
#define RTL_TSAD0    0x20
#define RTL_RBSTART  0x30
#define RTL_CR       0x37
#define RTL_CAPR     0x38
#define RTL_CBR      0x3A
#define RTL_IMR      0x3C
#define RTL_ISR      0x3E
#define RTL_TCR      0x40
#define RTL_RCR      0x44
#define RTL_CONFIG1  0x51
#define RTL_9346     0x52
#define RTL_TSD0     0x10
#define RTL_RXSZ     8192
#define RTL_TXSLOTS  4

static int g_rtl;
static unsigned char *g_rtl_rx;
static unsigned char *g_rtl_tx[RTL_TXSLOTS];
static unsigned long g_rtl_txphys[RTL_TXSLOTS];
static unsigned int g_rtl_off;
static int g_rtl_txc;

static unsigned short g_rtl_io;

static unsigned char rb(int o) {
    unsigned char v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"((unsigned short)(g_rtl_io + o)));
    return v;
}
static void wb(int o, unsigned char v) {
    __asm__ volatile("outb %0, %1" ::"a"(v), "Nd"((unsigned short)(g_rtl_io + o)));
}
static unsigned short rw16(int o) {
    unsigned short v;
    __asm__ volatile("inw %1, %0" : "=a"(v) : "Nd"((unsigned short)(g_rtl_io + o)));
    return v;
}
static void ww16(int o, unsigned short v) {
    __asm__ volatile("outw %0, %1" ::"a"(v), "Nd"((unsigned short)(g_rtl_io + o)));
}
static unsigned int rq32(int o) {
    unsigned int v;
    __asm__ volatile("inl %1, %0" : "=a"(v) : "Nd"((unsigned short)(g_rtl_io + o)));
    return v;
}
static void wq32(int o, unsigned int v) {
    __asm__ volatile("outl %0, %1" ::"a"(v), "Nd"((unsigned short)(g_rtl_io + o)));
}

static int rtl8139_up(struct pci_dev_u *d) {
    unsigned long bar = d->bar[0];
    if (!(bar & 0x1) || !bar) {
        put("[netd] 8139 没有 I/O BAR\n");
        return 0;
    }
    g_rtl_io = (unsigned short)(bar & ~0x3ul);
    int idx = dev_find(d->bus, d->slot, d->func);
    if (idx >= 0 && sys_dev_claim(idx) != 0) {
        put("[netd] 8139 认领失败\n");
        return 0;
    }

    /* 解锁配置寄存器、把卡从省电态叫醒 */
    wb(RTL_9346, 0xC0);
    wb(RTL_CONFIG1, 0x00);
    wb(RTL_9346, 0x00);

    wb(RTL_CR, 0x10);
    for (int i = 0; i < 200000; i++) {
        if (!(rb(RTL_CR) & 0x10)) {
            break;
        }
        spin_delay();
    }
    for (int i = 0; i < 200000; i++) {
        if (!(rb(RTL_CR) & 0x10)) {
            break;
        }
        spin_delay();
    }
    if (rb(RTL_CR) & 0x10) {
        put("[netd] 8139 复位卡住\n");
        return 0;
    }

    for (int i = 0; i < 6; i++) {
        g_mac[i] = rb(RTL_IDR0 + i);
    }

    unsigned long rxphys = 0;
    g_rtl_rx = (unsigned char *)sys_dma_alloc(3, &rxphys);
    if ((long)g_rtl_rx < 0) {
        put("[netd] 8139 收环分配失败\n");
        return 0;
    }
    for (int i = 0; i < 12288; i++) {
        g_rtl_rx[i] = 0;
    }
    wq32(RTL_RBSTART, (unsigned int)rxphys);

    for (int i = 0; i < RTL_TXSLOTS; i++) {
        unsigned long phys = 0;
        g_rtl_tx[i] = (unsigned char *)sys_dma_alloc(1, &phys);
        if ((long)g_rtl_tx[i] < 0) {
            put("[netd] 8139 发槽分配失败\n");
            return 0;
        }
        g_rtl_txphys[i] = phys;
        for (int k = 0; k < 2048; k++) {
            g_rtl_tx[i][k] = 0;
        }
    }

    ww16(RTL_IMR, 0x0000);
    ww16(RTL_ISR, 0xFFFF);
    wq32(RTL_RCR, 0x0000000Fu);       /* 广播 + 组播 + 本机，不混杂 */
    wq32(RTL_TCR, 0x03000700u);
    g_rtl_off = 0;
    ww16(RTL_CAPR, 0xFFF0u);          /* 初值 -16：芯片内部 +0x10 才是 0 */
    wb(RTL_CR, 0x0C);                 /* 收 + 发一起开 */

    g_rtl = 1;
    g_link = 1;
    put("[netd] 8139 up（I/O 端口）mac ");
    put_hex(g_mac[0], 2); put(":"); put_hex(g_mac[1], 2); put(":");
    put_hex(g_mac[2], 2); put(":"); put_hex(g_mac[3], 2); put(":");
    put_hex(g_mac[4], 2); put(":"); put_hex(g_mac[5], 2); put("\n");
    return 1;
}

static void rtl_capr(unsigned int off) {
    g_rtl_off = off & 0x1FFFu;
    ww16(RTL_CAPR, (unsigned short)((off - 0x10u) & 0x1FFFu));
}

static int rtl_tx(const unsigned char *data, int len) {
    if (!g_rtl || len <= 0 || len > 1514) {
        return -2;
    }
    int i = g_rtl_txc;
    g_rtl_txc = (i + 1) % RTL_TXSLOTS;
    int n = len < 60 ? 60 : len;
    for (int k = 0; k < len; k++) {
        g_rtl_tx[i][k] = data[k];
    }
    for (int k = len; k < n; k++) {
        g_rtl_tx[i][k] = 0;
    }
    wq32(RTL_TSAD0 + i * 4, (unsigned int)g_rtl_txphys[i]);
    wq32(RTL_TSD0 + i * 4, (unsigned)n);
    for (int k = 0; k < 20000; k++) {
        if (rq32(RTL_TSD0 + i * 4) & 0x8000u) {
            return 0;
        }
        spin_delay();
    }
    put("[netd] 8139 tx 超时\n");
    return -1;
}

static int rtl_rx(unsigned char *out, int max) {
    if (!g_rtl || !g_rtl_rx) {
        return 0;
    }
    unsigned int cbr = (unsigned)rw16(RTL_CBR) & 0x1FFFu;
    if (cbr == g_rtl_off) {
        return 0;
    }
    unsigned int cur = g_rtl_off;
    if (cur >= RTL_RXSZ) {
        cur -= RTL_RXSZ;
    }
    unsigned char *p = g_rtl_rx + cur;
    unsigned short st = (unsigned short)(p[0] | ((unsigned)p[1] << 8));
    unsigned short hlen = (unsigned short)(p[2] | ((unsigned)p[3] << 8));
    int dlen = (int)hlen - 4;
    if (!(st & 1u) || dlen < 14 || dlen > 1514) {
        unsigned int skip = (dlen > 0 && dlen <= 1514) ? (unsigned)hlen : 4u;
        rtl_capr((cur + ((skip + 4 + 3) & ~3u)) & 0x1FFFu);
        return 0;
    }
    int n = dlen > max ? max : dlen;
    for (int k = 0; k < n; k++) {
        out[k] = p[4 + k];
    }
    rtl_capr((cur + (((unsigned)hlen + 4 + 3) & ~3u)) & 0x1FFFu);
    return dlen;
}

/* ---------- 收发 ---------- */
static int tx_frame(const unsigned char *data, int len) {
    if (g_rtl) {
        return rtl_tx(data, len);
    }
    if (!g_link) {
        return -3;
    }
    if (len <= 0 || len > QK_NET_MAX) {
        return -2;
    }
    int i = g_tx_cur;
    struct tx_desc *d = &g_txd[i];
    unsigned char *dst = g_txbuf + i * BUF_SZ;
    for (int k = 0; k < len; k++) {
        dst[k] = data[k];
    }
    d->len = (unsigned short)len;
    d->cso = 0;
    d->cmd = 0x0B;
    d->status = 0;
    d->css = 0;
    d->sp = 0;
    g_tx_cur = (i + 1) % NDESC;
    reg_wr(R_TDT, (unsigned int)g_tx_cur);
    for (int k = 0; k < 2000; k++) {
        if (g_txd[i].status & 1) {
            return 0;
        }
        spin_delay();
    }
    put("[netd] tx timeout\n");
    return -1;
}

static int rx_frame(unsigned char *out, int max) {
    if (g_rtl) {
        return rtl_rx(out, max);
    }
    struct rx_desc *d = &g_rxd[g_rx_cur];
    if (!(d->status & 1)) {
        return 0;
    }
    int len = (int)d->len;
    if (len > max) {
        len = max;
    }
    const unsigned char *src = g_rxbuf + g_rx_cur * BUF_SZ;
    for (int k = 0; k < len; k++) {
        out[k] = src[k];
    }
    d->status = 0;
    reg_wr(R_RDT, (unsigned int)g_rx_cur);
    g_rx_cur = (g_rx_cur + 1) % NDESC;
    return len;
}

/* ---------- IP 层（b52：从 kernel/net.c 搬过来的 ARP/UDP/DHCP/DNS/ICMP） ----------
 *
 * 搬过来的理由跟 b51 一样：这些协议只依赖"发一帧、取一帧"，而这两个原语
 * 现在就在本进程里。留在内核只会让 ring0 继续持有 IP 地址、ARP 表、DNS 事务号
 * 这些"网络状态"，kernel 那边就永远退不成纯协议层。
 *
 * 只有 TCP/TLS 还留在内核：它们依赖内核定时器与重传，netd 里没有时钟。
 */
static unsigned char g_ip[4], g_mask[4], g_gw[4], g_dns[4];
static unsigned int g_ip_id;

static void mzero(void *d, int n) {
    unsigned char *p = (unsigned char *)d;
    for (int i = 0; i < n; i++) p[i] = 0;
}

static void mcopy(void *d, const void *s, int n) {
    unsigned char *a = (unsigned char *)d;
    const unsigned char *b = (const unsigned char *)s;
    for (int i = 0; i < n; i++) a[i] = b[i];
}

static int meqn(const void *x, const void *y, int n) {
    const unsigned char *a = (const unsigned char *)x;
    const unsigned char *b = (const unsigned char *)y;
    for (int i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static unsigned short rd16(const unsigned char *p) {
    return (unsigned short)(((unsigned)p[0] << 8) | p[1]);
}

static void wr16(unsigned char *p, unsigned short v) {
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

static unsigned int rd32(const unsigned char *p) {
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) |
           ((unsigned int)p[2] << 8) | p[3];
}

static void wr32(unsigned char *p, unsigned int v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

static unsigned int sum16(const unsigned char *p, int n) {
    unsigned int s = 0;
    for (int i = 0; i + 1 < n; i += 2) {
        s += ((unsigned int)p[i] << 8) | p[i + 1];
    }
    if (n & 1) {
        s += (unsigned int)p[n - 1] << 8;
    }
    return s;
}

static unsigned short fold16(unsigned int s) {
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    return (unsigned short)~s;
}

/* ---------- ARP ---------- */
struct arp_ent {
    unsigned char ip[4];
    unsigned char mac[6];
    int valid;
};

static struct arp_ent g_arp[8];
static int g_arp_next;

static void arp_learn(const unsigned char *ip, const unsigned char *mac) {
    for (int i = 0; i < 8; i++) {
        if (g_arp[i].valid && meqn(g_arp[i].ip, ip, 4)) {
            mcopy(g_arp[i].mac, mac, 6);
            return;
        }
    }
    struct arp_ent *e = &g_arp[g_arp_next];
    g_arp_next = (g_arp_next + 1) % 8;
    mcopy(e->ip, ip, 4);
    mcopy(e->mac, mac, 6);
    e->valid = 1;
}

static int arp_lookup(const unsigned char *ip, unsigned char mac[6]) {
    for (int i = 0; i < 8; i++) {
        if (g_arp[i].valid && meqn(g_arp[i].ip, ip, 4)) {
            mcopy(mac, g_arp[i].mac, 6);
            return 1;
        }
    }
    return 0;
}

static void arp_send(unsigned short op, const unsigned char *tha, const unsigned char *tpa) {
    unsigned char f[42];
    static const unsigned char bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    mcopy(f, op == 1 ? bcast : tha, 6);
    mcopy(f + 6, g_mac, 6);
    wr16(f + 12, 0x0806);
    wr16(f + 14, 1);
    wr16(f + 16, 0x0800);
    f[18] = 6;
    f[19] = 4;
    wr16(f + 20, op);
    mcopy(f + 22, g_mac, 6);
    mcopy(f + 28, g_ip, 4);
    mcopy(f + 32, op == 1 ? bcast : tha, 6);
    mcopy(f + 38, tpa, 4);
    tx_frame(f, 42);
}

static void arp_in(const unsigned char *p, int n) {
    if (n < 28) {
        return;
    }
    unsigned short op = rd16(p + 6);
    const unsigned char *sha = p + 8;
    const unsigned char *spa = p + 14;
    if (op == 1) {
        if (meqn(spa, g_ip, 4)) {
            arp_send(2, sha, spa);
        }
        return;
    }
    if (op == 2) {
        arp_learn(spa, sha);
    }
}

/* ---------- IPv4 发送 ---------- */
static unsigned char g_frame[1600];

/* b155：真机上 TCP 一律超时，ICMP/UDP 都通。要判是「我们的段写错了」
 * 还是「网络不认」，只能把发出去的那几帧原样打出来，离线逐字节验校验和。 */
static int g_dump6;
static void put_hex2(unsigned char b) {
    const char *hx = "0123456789abcdef";
    char t[2];
    t[0] = hx[(b >> 4) & 0xF];
    t[1] = hx[b & 0xF];
    sys_write(1, t, 2);
}

static int ip_send(const unsigned char dm[6], const unsigned char dip[4],
                   unsigned char proto, const void *payload, int n) {
    int total = 20 + n;
    if (total > 1500) {
        return -1;
    }
    unsigned char *f = g_frame;
    mcopy(f, dm, 6);
    mcopy(f + 6, g_mac, 6);
    wr16(f + 12, 0x0800);
    unsigned char *ip = f + 14;
    mzero(ip, 20);
    ip[0] = 0x45;
    wr16(ip + 2, (unsigned short)total);
    wr16(ip + 4, (unsigned short)g_ip_id++);
    wr16(ip + 6, 0x4000);
    ip[8] = 64;
    ip[9] = proto;
    mcopy(ip + 12, g_ip, 4);
    mcopy(ip + 16, dip, 4);
    wr16(ip + 10, fold16(sum16(ip, 20)));
    mcopy(ip + 20, payload, n);
    if (proto == 6 && g_dump6 < 2) {
        g_dump6++;
        put("[netd] tcp 帧 ");
        put_dec(14 + total);
        put(" 字节：");
        for (int i = 0; i < 14 + total; i++) {
            put_hex2(f[i]);
        }
        put("\n");
    }
    return tx_frame(f, 14 + total);
}

static const unsigned char *next_hop(const unsigned char *dip) {
    for (int i = 0; i < 4; i++) {
        if ((dip[i] & g_mask[i]) != (g_ip[i] & g_mask[i])) {
            return g_gw;
        }
    }
    return dip;
}

/* b53：进程内定时器。以前"等多久"是按轮次估的（500 轮 × sleep 2ms），
 * 轮次与实际毫秒并不等价，机器快慢一变超时就跟着漂。现在问内核要开机毫秒数，
 * 所有超时按真正的时间算。 */
static unsigned long now_ms(void) { return sys_uptime(); }

static int ms_left(unsigned long since, int total_ms) {
    unsigned long el = now_ms() - since;
    return el < (unsigned long)total_ms ? (int)((unsigned long)total_ms - el) : 0;
}

static int rx_once(void);
static int arp_wait(const unsigned char *ip, unsigned char mac[6], int timeout_ms) {
    if (arp_lookup(ip, mac)) {
        return 1;
    }
    arp_send(1, ip, ip);
    unsigned long t0 = now_ms();
    while (ms_left(t0, timeout_ms) > 0) {
        rx_once();
        if (arp_lookup(ip, mac)) {
            return 1;
        }
        sys_net_ring_wait(2);
    }
    return arp_lookup(ip, mac);
}

static int udp_send(const unsigned char dm[6], const unsigned char dip[4],
                    unsigned short sport, unsigned short dport, const void *pl, int n) {
    unsigned char pkt[600];
    if (n > 560) {
        return -1;
    }
    int l = 8 + n;
    wr16(pkt, sport);
    wr16(pkt + 2, dport);
    wr16(pkt + 4, (unsigned short)l);
    wr16(pkt + 6, 0);
    mcopy(pkt + 8, pl, n);
    return ip_send(dm, dip, 17, pkt, l);
}

/* ---------- ICMP ---------- */
static volatile int g_ping_got;
static unsigned short g_ping_seq;

static void icmp_in(const unsigned char *src, const unsigned char *p, int n) {
    (void)src;
    if (n < 8 || p[0] != 0) {
        return;
    }
    if (rd16(p + 4) != 0x514B || rd16(p + 6) != g_ping_seq) {
        return;
    }
    g_ping_got = 1;
}

/* ---------- DHCP ---------- */
static volatile int g_dhcp_phase;
static unsigned int g_dhcp_xid;
static unsigned char g_dhcp_yi[4], g_dhcp_msk[4], g_dhcp_rtr[4], g_dhcp_dns[4], g_dhcp_srv[4];

static int dhcp_build(unsigned char *p, int type, const unsigned char *req_ip) {
    mzero(p, 300);
    p[0] = 1;
    p[1] = 1;
    p[2] = 6;
    wr32(p + 4, g_dhcp_xid);
    wr16(p + 10, 0x8000);
    mcopy(p + 28, g_mac, 6);
    wr32(p + 236, 0x63825363u);
    int i = 240;
    p[i++] = 53;
    p[i++] = 1;
    p[i++] = (unsigned char)type;
    if (type == 3 && req_ip) {
        p[i++] = 50;
        p[i++] = 4;
        mcopy(p + i, req_ip, 4);
        i += 4;
    }
    if (g_dhcp_srv[0] || g_dhcp_srv[1] || g_dhcp_srv[2] || g_dhcp_srv[3]) {
        p[i++] = 54;
        p[i++] = 4;
        mcopy(p + i, g_dhcp_srv, 4);
        i += 4;
    }
    p[i++] = 12;
    p[i++] = 8;
    mcopy(p + i, "QBROWSER", 8);
    i += 8;
    p[i++] = 255;
    return i;
}

static void dhcp_in(const unsigned char *p, int n) {
    if (n < 240 || !meqn(p + 28, g_mac, 6)) {
        return;
    }
    if (rd32(p + 236) != 0x63825363u) {
        return;
    }
    int type = 0;
    int i = 240;
    while (i < n) {
        unsigned char c = p[i++];
        if (c == 255) {
            break;
        }
        if (c == 0) {
            continue;
        }
        if (i >= n) {
            break;
        }
        unsigned char l = p[i++];
        if (i + l > n) {
            break;
        }
        const unsigned char *o = p + i;
        if (c == 53 && l >= 1) {
            type = o[0];
        } else if (c == 54 && l >= 4) {
            mcopy(g_dhcp_srv, o, 4);
        } else if (c == 1 && l >= 4) {
            mcopy(g_dhcp_msk, o, 4);
        } else if (c == 3 && l >= 4) {
            mcopy(g_dhcp_rtr, o, 4);
        } else if (c == 6 && l >= 4) {
            mcopy(g_dhcp_dns, o, 4);
        }
        i += l;
    }
    if (type == 2) {
        if (p[16] || p[17] || p[18] || p[19]) {
            mcopy(g_dhcp_yi, p + 16, 4);
            if (g_dhcp_phase < 2) {
                g_dhcp_phase = 2;
            }
        }
    } else if (type == 5) {
        mcopy(g_dhcp_yi, p + 16, 4);
        if (g_dhcp_phase < 1) {
            g_dhcp_phase = 1;
        }
    }
}

static int netd_dhcp(void) {
    static const unsigned char bcast_ip[4] = {255, 255, 255, 255};
    static const unsigned char bcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    unsigned char pkt[300];
    g_dhcp_xid = 0x514B5142u ^ (unsigned int)(g_ip_id * 2654435761u);
    mzero(g_dhcp_srv, 4);
    mzero(g_dhcp_msk, 4);
    mzero(g_dhcp_rtr, 4);
    mzero(g_dhcp_dns, 4);

    unsigned long dhcp_t0 = now_ms();
    g_dhcp_phase = 0;
    while (g_dhcp_phase == 0 && ms_left(dhcp_t0, 6000) > 0) {
        int l = dhcp_build(pkt, 1, 0);
        udp_send(bcast_mac, bcast_ip, 68, 67, pkt, l);
        unsigned long r0 = now_ms();
        while (g_dhcp_phase == 0 && ms_left(r0, 1000) > 0) {
            rx_once();
            sys_net_ring_wait(2);
        }
        if (g_dhcp_phase == 0) {
            put("[netd] dhcp: no offer, resend\n");
        }
    }
    if (g_dhcp_phase != 1 && g_dhcp_phase != 2) {
        return 0;
    }
    put("[netd] dhcp ");
    put(g_dhcp_phase == 2 ? "ack " : "offer ");
    for (int i = 0; i < 4; i++) {
        put_hex(g_dhcp_yi[i], 2);
        if (i < 3) put(".");
    }
    put(" (");
    put_dec(now_ms() - dhcp_t0);
    put(" ms)\n");

    if (g_dhcp_phase == 1) {
        unsigned long req_t0 = now_ms();
        g_dhcp_phase = 0;
        while (g_dhcp_phase != 2 && ms_left(req_t0, 6000) > 0) {
            int l = dhcp_build(pkt, 3, g_dhcp_yi);
            udp_send(bcast_mac, bcast_ip, 68, 67, pkt, l);
            g_dhcp_phase = 0;
            unsigned long r0 = now_ms();
            while (g_dhcp_phase != 2 && ms_left(r0, 1000) > 0) {
                rx_once();
                sys_net_ring_wait(2);
            }
        }
        if (g_dhcp_phase != 2) {
            return 0;
        }
    }

    mcopy(g_ip, g_dhcp_yi, 4);
    if (!g_dhcp_msk[0] && !g_dhcp_msk[1] && !g_dhcp_msk[2] && !g_dhcp_msk[3]) {
        static const unsigned char m24[4] = {255, 255, 255, 0};
        mcopy(g_mask, m24, 4);
    } else {
        mcopy(g_mask, g_dhcp_msk, 4);
    }
    mcopy(g_gw, g_dhcp_rtr, 4);
    mcopy(g_dns, g_dhcp_dns, 4);
    if (!g_gw[0] && !g_gw[1] && !g_gw[2] && !g_gw[3]) {
        g_gw[0] = g_ip[0];
        g_gw[1] = g_ip[1];
        g_gw[2] = g_ip[2];
        g_gw[3] = 1;
    }
    if (!g_dns[0] && !g_dns[1] && !g_dns[2] && !g_dns[3]) {
        mcopy(g_dns, g_gw, 4);
    }
    return 1;
}

/* ---------- DNS ---------- */
static volatile int g_dns_done;
static unsigned short g_dns_id;
static unsigned char g_dns_a[4];
/* b150：问题段的线上字节，用来认「这封是不是回给我的」，不再只靠事务号 */
static unsigned char g_dns_wire[64];
static int g_dns_wire_len;
static int g_dns_rcode;   /* 服务器给的 rcode，0 = 没有差错 */
static int g_dns_empty;   /* 服务器答了但一条 A 记录都没给 */

static int g_dns_trace;   /* 定义在后头，dns_in 要先用 */

static int dns_skip_name(const unsigned char *p, int n, int i) {
    while (i < n) {
        unsigned char c = p[i];
        if (c == 0) {
            return i + 1;
        }
        if ((c & 0xC0) == 0xC0) {
            return i + 2;
        }
        i += 1 + (int)c;
    }
    return -1;
}

static void dns_in(const unsigned char *p, int n) {
    if (g_dns_trace) {
        put("[netd] dns-in ");
        put_dec(n);
        put(" 字节");
        if (n >= 12) {
            put(" id ");
            put_dec(rd16(p));
            put("/");
            put_dec(g_dns_id);
            put(" qr ");
            put_dec(p[2] >> 7);
            put(" an ");
            put_dec(rd16(p + 6));
        }
        put("\n");
    }
    if (n < 12 || !(p[2] & 0x80)) {
        return;
    }
    /* 认包的规矩：事务号对上，或者问题段跟刚发出去的一模一样。
     * 有些 NAT 的 DNS 代理会改事务号、回得还晚，只认号会把真答复丢掉。 */
    int mine = rd16(p) == g_dns_id;
    if (!mine && g_dns_wire_len > 0 && n >= 12 + g_dns_wire_len) {
        int same = 1;
        for (int k = 0; k < g_dns_wire_len; k++) {
            if (p[12 + k] != g_dns_wire[k]) {
                same = 0;
                break;
            }
        }
        mine = same;
    }
    if (!mine) {
        return;
    }
    g_dns_rcode = p[3] & 0x0F;
    int qd = rd16(p + 4);
    int an = rd16(p + 6);
    if (an == 0) {
        g_dns_empty = 1;   /* 服务器答了，但没有 A 记录，别在这儿干等 */
        return;
    }
    int i = 12;
    for (int k = 0; k < qd; k++) {
        i = dns_skip_name(p, n, i);
        if (i < 0) return;
        i += 4;
    }
    for (int k = 0; k < an; k++) {
        i = dns_skip_name(p, n, i);
        if (i < 0) return;
        if (i + 10 > n) return;
        unsigned short type = rd16(p + i);
        unsigned short klass = rd16(p + i + 2);
        unsigned short rdlen = rd16(p + i + 8);
        int rdoff = i + 10;
        if (rdoff + rdlen > n) return;
        if (type == 1 && klass == 1 && rdlen == 4) {
            mcopy(g_dns_a, p + rdoff, 4);
            g_dns_done = 1;
            return;
        }
        i = rdoff + rdlen;
    }
}

static int dns_build(unsigned char *p, int max, const char *name) {
    mzero(p, max);
    wr16(p, g_dns_id);
    p[2] = 0x01;
    wr16(p + 4, 1);
    int i = 12;
    const char *s = name;
    while (*s) {
        const char *dot = s;
        while (*dot && *dot != '.') dot++;
        int l = (int)(dot - s);
        if (l <= 0 || l > 63 || i + 1 + l >= max - 6) {
            return -1;
        }
        p[i++] = (unsigned char)l;
        mcopy(p + i, s, l);
        i += l;
        s = (*dot == '.') ? dot + 1 : dot;
    }
    p[i++] = 0;
    wr16(p + i, 1);
    i += 2;
    wr16(p + i, 1);
    i += 2;
    return i;
}

static int g_dns_trace = 0; /* 排障开关：看 DNS 分项（arp / 收包 / 第几次应答）就把这里改 1 */

static void put_ip4(const unsigned char a[4]) {
    for (int i = 0; i < 4; i++) {
        put_dec(a[i]);
        if (i != 3) {
            put(".");
        }
    }
}

/* b150：换成"一次只问一台服务器"，per_ms 是每一发的等应答窗口。
 * 真机上 DHCP 给的解析器可能压根不应答（VMware NAT 的 192.168.x.2 就这样），
 * 所以换服务器这件事交给 netd_dns 决定。 */
static int dns_ask(const unsigned char srv[4], const char *name, unsigned char ip[4], int per_ms) {
    unsigned char pkt[512];
    unsigned char mac[6];
    unsigned long ta = now_ms();
    int ok_arp = arp_wait(next_hop(srv), mac, 1000);
    if (g_dns_trace) {
        put("[netd] dns: arp ");
        put_dec((int)(now_ms() - ta));
        put(" ms ");
        put(ok_arp ? "ok\n" : "failed\n");
    }
    if (!ok_arp) {
        return 0;
    }
    g_dns_id = (unsigned short)(g_ip_id * 40503u + 0x1234);
    g_dns_done = 0;
    int l = dns_build(pkt, sizeof(pkt), name);
    if (l < 0) {
        return 0;
    }
    /* 记下问题段（名字 + 末尾 0），后面 4 字节是类型与类，不用进比对 */
    g_dns_wire_len = l - 12 - 4;
    if (g_dns_wire_len > 0 && g_dns_wire_len <= (int)sizeof(g_dns_wire)) {
        mcopy(g_dns_wire, pkt + 12, g_dns_wire_len);
    } else {
        g_dns_wire_len = 0;
    }
    g_dns_empty = 0;
    g_dns_rcode = 0;
    unsigned short id = g_dns_id;
    for (int attempt = 0; attempt < 2; attempt++) {
        g_dns_id = id;
        udp_send(mac, srv, (unsigned short)(40000 + (id & 0x3FF)), 53, pkt, l);
        unsigned long t0 = now_ms();
        while (ms_left(t0, per_ms) > 0) {
            rx_once();
            if (g_dns_done) {
                if (g_dns_trace) {
                    put("[netd] dns: 第 ");
                    put_dec(attempt + 1);
                    put(" 次应答 ");
                    put_dec((int)(now_ms() - t0));
                    put(" ms\n");
                }
                mcopy(ip, g_dns_a, 4);
                return 1;
            }
            if (g_dns_empty) {
                return 2;   /* 服务器答了，但没给 A 记录 */
            }
            sys_net_ring_wait(2);
        }
    }
    return 0;
}

/* 备用解析器：DHCP 给的服务器不答时按顺序试这两家 */
static const unsigned char g_dns_alt[2][4] = { { 8, 8, 8, 8 }, { 223, 5, 5, 5 } };

/* b151：名字本身就是点分四段（如 1.1.1.1），就不必去问 DNS。
 * 有些网络把外部 UDP 53 全掐了（实测这台机器的局域网就是这样：宿主
 * 自己 dig 223.5.5.5 也拿不到回复），这时只有走字面地址还能连出去。 */
static int ip4_literal(const char *s, unsigned char ip[4]) {
    int part = 0;
    int v = 0;
    int digits = 0;
    while (*s) {
        if (*s >= '0' && *s <= '9') {
            v = v * 10 + (*s - '0');
            if (++digits > 3 || v > 255) {
                return 0;
            }
        } else if (*s == '.') {
            if (digits == 0 || part >= 3) {
                return 0;
            }
            ip[part++] = (unsigned char)v;
            v = 0;
            digits = 0;
        } else {
            return 0;
        }
        s++;
    }
    if (part != 3 || digits == 0) {
        return 0;
    }
    ip[3] = (unsigned char)v;
    return 1;
}

static int netd_dns(const char *name, unsigned char ip[4]) {
    unsigned char srv[3][4];
    int n = 0;
    if (ip4_literal(name, ip)) {
        put("[netd] dns: 名字就是地址 ");
        put_ip4(ip);
        put("，不问 DNS\n");
        return 1;
    }
    if (g_dns[0] || g_dns[1] || g_dns[2] || g_dns[3]) {
        mcopy(srv[n], g_dns, 4);
        n++;
    }
    for (int i = 0; i < 2; i++) {
        int same = 0;
        for (int j = 0; j < n; j++) {
            if (srv[j][0] == g_dns_alt[i][0] && srv[j][1] == g_dns_alt[i][1] &&
                srv[j][2] == g_dns_alt[i][2] && srv[j][3] == g_dns_alt[i][3]) {
                same = 1;
            }
        }
        if (!same) {
            mcopy(srv[n], g_dns_alt[i], 4);
            n++;
        }
    }
    /* 预算：每台 2 发 × 1200 ms，最多 3 台 = 7.2 s，压在内核 9 s 的账上 */
    for (int i = 0; i < n; i++) {
        if (g_dns_trace) {
            put("[netd] dns: 问第 ");
            put_dec(i + 1);
            put("/");
            put_dec(n);
            put(" 台 ");
            put_ip4(srv[i]);
            put("\n");
        }
        int rc = dns_ask(srv[i], name, ip, 1200);
        if (rc == 1) {
            if (i > 0) {
                put("[netd] dns: 换成备用服务器 ");
                put_ip4(srv[i]);
                put(" 才答\n");
            }
            return 1;
        }
        if (rc == 2) {
            put("[netd] dns: ");
            put_ip4(srv[i]);
            put(" 回了 rcode=");
            put_dec(g_dns_rcode);
            put("，没有答案\n");
        }
    }
    put("[netd] dns: 三台服务器都没答，放弃\n");
    return 0;
}

/* ---------- 网络环：把该给内核的帧推到共享页 ---------- */
static struct qk_ring_hdr *g_ring;
static unsigned char *g_ring_slots;

static int ring_attach(void) {
    long va = 0;
    __asm__ volatile("int $0x80" : "=a"(va) : "a"(64L));
    if (va <= 0) {
        return 0;
    }
    g_ring = (struct qk_ring_hdr *)va;
    g_ring_slots = (unsigned char *)(va + QK_RING_HDR_PG);
    return 1;
}

/* b65：小工具，打印用 */
static void putnum(int v) {
    char b[4];
    if (v >= 100) {
        b[0] = (char)('0' + v / 100);
        b[1] = (char)('0' + (v / 10) % 10);
        b[2] = (char)('0' + v % 10);
        b[3] = 0;
    } else if (v >= 10) {
        b[0] = (char)('0' + v / 10);
        b[1] = (char)('0' + v % 10);
        b[2] = 0;
    } else {
        b[0] = (char)('0' + v);
        b[1] = 0;
    }
    put(b);
}

/* ---------- b59：TCP 状态机的三样宿主能力 ---------- */
static int net_pump(int n);
static int tcp_ip_send(const unsigned char dip[4], unsigned char proto,
                       const void *payload, int len) {
    unsigned char mac[6];
    const unsigned char *nh = next_hop(dip);
    if (!arp_lookup(nh, mac) && !arp_wait(nh, mac, 300)) {
        /* b65：首连偶发失败先看这里——邻居缓存空、300 ms 内没等到 ARP 应答，
         * 包就原地丢了，状态机那边只看到 SYN 没出去 */
        put("[netd] arp: 300 ms 内没等到应答，包丢了，下一跳 ");
        putnum((int)nh[0]); put(".");
        putnum((int)nh[1]); put(".");
        putnum((int)nh[2]); put(".");
        putnum((int)nh[3]); put("\n");
        return -1;
    }
    return ip_send(mac, dip, proto, payload, len);
}

static void tcp_get_ip(unsigned char ip[4]) { mcopy(ip, g_ip, 4); }
static unsigned long long tcp_now(void) { return now_ms(); }

/* 边收帧边等：TCP 段现在直接进状态机，所以"等"= 把网卡里的帧全收一遍再睡 */
static void tcp_wait(int ms) {
    net_pump(16);
    sys_net_ring_wait(ms);
}

static void tcp_log(const char *s) { put(s); }

static void tcp_start(void) {
    struct qktcp_ops ops;
    ops.ip_send = tcp_ip_send;
    ops.get_ip = tcp_get_ip;
    ops.now_ms = tcp_now;
    ops.wait_ms = tcp_wait;
    ops.log = tcp_log;
    qktcp_init(&ops);
    qktcp_trace = 0;   /* 要排障时改成 1：TCP 每进一段、每次 recv 都打一行 */
}

/* ---------- 收包分发 ---------- */
static void ip_in(const unsigned char *p, int n) {
    if (n < 20) return;
    int ihl = (p[0] & 0xF) * 4;
    if (ihl < 20 || n < ihl) return;
    int tot = rd16(p + 2);
    if (tot < ihl || tot > n) tot = n;
    unsigned char proto = p[9];
    if (rd16(p + 6) & 0x1FFF) return;
    const unsigned char *src = p + 12;
    (void)src;
    if (proto == 1) {
        icmp_in(src, p + ihl, tot - ihl);
    } else if (proto == 17) {
        const unsigned char *u = p + ihl;
        int ul = tot - ihl;
        if (ul < 8) return;
        int sport = rd16(u);
        int dport = rd16(u + 2);
        int len = rd16(u + 4);
        if (len < 8 || len > ul) len = ul;
        if (dport == 68 && sport == 67) {
            dhcp_in(u + 8, len - 8);
        } else if (sport == 53 && dport >= 40000) {
            dns_in(u + 8, len - 8);
        }
    }
}

static void frame_in(const unsigned char *f, int n) {
    if (n < 14) return;
    unsigned short et = rd16(f + 12);
    if (et == 0x0806) {
        arp_in(f + 14, n - 14);
        return;
    }
    if (et != 0x0800 || n < 34) return;
    unsigned char proto = f[14 + 9];
    if (proto == 6) {
        /* b155：真机上 TCP 一律超时。先把进来的 TCP 段打出来，看看是
         * 「对方根本没答」还是「答了、我们没接」。 */
        static int g_tcp_in_log;
        if (g_tcp_in_log < 4) {
            g_tcp_in_log++;
            put("[netd] tcp 进 ");
            put_dec(n);
            put(" 字节 源 ");
            put_dec(f[14 + 12]);
            put(".");
            put_dec(f[14 + 13]);
            put(".");
            put_dec(f[14 + 14]);
            put(".");
            put_dec(f[14 + 15]);
            put(" 口 ");
            put_dec(rd16(f + 14 + 20));
            put("→");
            put_dec(rd16(f + 14 + 22));
            put(" 标志 ");
            put_dec(f[14 + 20 + 13]);
            put("\n");
        }
        /* b59：TCP 状态机就在本进程里，段直接进状态机，不再往环里投 */
        int ihl = (f[14] & 0xF) * 4;
        int tot = rd16(f + 14 + 2);
        if (ihl < 20 || tot < ihl || tot > n - 14) {
            tot = n - 14;
        }
        qktcp_input(f + 14 + 12, f + 14 + ihl, tot - ihl);
        return;
    }
    ip_in(f + 14, n - 14);
}

/* 连收最多 n 帧，返回收到几帧 */
static int net_pump(int n) {
    int c = 0;
    while (c < n) {
        if (!rx_once()) {
            break;
        }
        c++;
    }
    return c;
}

static int rx_once(void) {
    unsigned char buf[QK_NET_MAX];
    int n = rx_frame(buf, QK_NET_MAX);
    if (n <= 0) {
        return 0;
    }


    frame_in(buf, n);
    return 1;
}

static int icmp_ping(const unsigned char ip[4], int seq, int timeout_ms) {
    unsigned char pkt[40];
    unsigned char mac[6];
    if (!arp_wait(next_hop(ip), mac, 1000)) {
        return 0;
    }
    mzero(pkt, sizeof(pkt));
    pkt[0] = 8;
    wr16(pkt + 4, 0x514B);
    wr16(pkt + 6, (unsigned short)seq);
    for (int i = 8; i < 40; i++) pkt[i] = (unsigned char)(0x40 + i);
    wr16(pkt + 2, fold16(sum16(pkt, 40)));
    g_ping_seq = (unsigned short)seq;
    g_ping_got = 0;
    if (ip_send(mac, ip, 1, pkt, 40) < 0) {
        return 0;
    }
    unsigned long t0 = now_ms();
    while (ms_left(t0, timeout_ms) > 0) {
        rx_once();
        if (g_ping_got) return 1;
        sys_net_ring_wait(2);
    }
    return 0;
}

/* 把请求体读满；b58 起带期限：读不到就认输，别让整个 netd 睡死在这条管道上 */
static int read_body_t(unsigned char *dst, int n, int timeout_ms) {
    int got = 0;
    unsigned long t0 = now_ms();
    while (got < n) {
        long r = sys_read(3, dst + got, n - got);
        if (r <= 0) {
            if ((int)(now_ms() - t0) >= timeout_ms) {
                return 0;
            }
            sys_net_ring_wait(2);
            continue;
        }
        got += (int)r;
    }
    return 1;
}

static int read_body(unsigned char *dst, int n) { return read_body_t(dst, n, 500); }

int main(void) {
    put("[netd] 起来了，这次真的接管网卡（开机 ");
    put_dec(now_ms());
    put(" ms）\n");
    if (!nic_up()) {
        /* b60：起不来也必须开口。以前这里直接 return 1，内核要等 3 轮 12 秒
         * 才判"文件/网络服务没答"，rv 机器上就是白等 36 秒才退回内核自带驱动。
         * 现在改成：谁来问都立刻回 status=-3（没链路），内核一眼就知道该换人。 */
        put("[netd] 没有我能驱动的网卡，回话给内核让它自己上\n");
        sys_set_nonblock(3, 1);
        for (;;) {
            struct qk_netreq q;
            long n = sys_read(3, &q, sizeof(q));
            if (n == (long)sizeof(q)) {
                struct qk_netrep rep;
                rep.status = -3;
                rep.len = 0;
                sys_write(4, &rep, sizeof(rep));
            } else {
                sys_net_ring_wait(8);
            }
        }
    }

    /* fd 3 = 读请求、fd 4 = 写答复（内核建管道时定死的） */
    /* fd 3 必须是"没有请求就立刻返回 0"，否则 sys_read 会一直睡在管道上，
     * 空闲时收不到任何帧——b54 第一版就栽在这（只推出 2 帧、TCP 握手全超时）。 */
    sys_set_nonblock(3, 1);

    if (ring_attach()) {
        put("[netd] 网络环挂上了：");
        put_dec(g_ring->cap);
        put(" 个槽（TCP 段不再进环，环只当唤醒通道用）\n");
    } else {
        put("[netd] 没挂上网络环，退回一问一答取帧\n");
    }
    tcp_start();
    put("[netd] TCP 状态机已在 ring3 跑起来（b59）\n");
    put("[netd] 服务已就绪：fd3 收请求 / fd4 回答复\n");

    unsigned char frame[QK_NET_MAX];
    for (;;) {
        struct qk_netreq q;
        int got = 0;
        while (got < (int)sizeof(q)) {
            long n = sys_read(3, (unsigned char *)&q + got, sizeof(q) - got);
            if (n <= 0) {
                /* 空闲把网卡里的帧全收下来投进环 */
                net_pump(16);
                /* b57：不再空转。睡在环的通道上，网卡中断一到内核就把
                 * 本进程叫醒；内核来请求时也会叫；8 ms 只是保险丝。 */
                if (g_ring) {
                    g_ring->from_service++;
                }
                sys_net_ring_wait(8);
                continue;
            }
            got += (int)n;
        }
        struct qk_netrep rep;
        rep.status = 0;
        rep.len = 0;
        if (q.op == QK_NET_SEND) {
            if (q.len > QK_NET_MAX) {
                q.len = QK_NET_MAX;
            }
            if (!read_body_t(frame, (int)q.len, 500)) {
                rep.status = -2; /* 体没跟上，别硬发半截帧 */
            } else {
                rep.status = tx_frame(frame, (int)q.len);
            }

        } else if (q.op == QK_NET_RECV) {
            int n = rx_frame(frame, QK_NET_MAX);
            if (n > 0) {
                rep.status = 0;
                rep.len = (unsigned)n;
            } else {
                rep.status = -4;
            }
        } else if (q.op == QK_NET_INFO) {
            struct qk_netinfo info;
            for (int i = 0; i < 6; i++) {
                info.mac[i] = g_mac[i];
            }
            info.link = (unsigned char)(g_link ? 1 : 0);
            info.pad[0] = 0;
            rep.status = 0;
            rep.len = (unsigned)sizeof(info);
            sys_write(4, &rep, sizeof(rep));
            sys_write(4, &info, sizeof(info));
            continue;
        } else if (q.op == QK_NET_ARP) {
            /* 体入 ip[4] → 体出 mac[6]；ARP 表里没有再发一次请求 */
            unsigned char ip[4];
            unsigned char mac[6];
            if (q.len != 4 || !read_body(ip, 4)) {
                rep.status = -2;
            } else {
                rep.status = arp_wait(ip, mac, 1000) ? 0 : -1;
                if (rep.status == 0) {
                    mcopy(frame, mac, 6);
                    rep.len = 6;
                }
            }
        } else if (q.op == QK_NET_DHCP) {
            struct qk_netipinfo info;
            rep.status = netd_dhcp() ? 0 : -1;
            if (rep.status == 0) {
                rep.len = (unsigned)sizeof(info);
                mcopy(info.ip, g_ip, 4);
                mcopy(info.mask, g_mask, 4);
                mcopy(info.gw, g_gw, 4);
                mcopy(info.dns, g_dns, 4);
                sys_write(4, &rep, sizeof(rep));
                sys_write(4, &info, sizeof(info));
                continue;
            }
        } else if (q.op == QK_NET_DNS) {
            /* 体入域名串（最多 127） → 体出 ip[4] */
            char name[128];
            unsigned char ip[4];
            if (q.len == 0 || q.len > 127) {
                rep.status = -2;
            } else if (!read_body((unsigned char *)name, (int)q.len)) {
                rep.status = -2;
            } else {
                name[q.len] = 0;
                rep.status = netd_dns(name, ip) ? 0 : -1;
                if (rep.status == 0) {
                    mcopy(frame, ip, 4);
                    rep.len = 4;
                }
            }
        } else if (q.op == QK_NET_PING) {
            unsigned char body[6];
            unsigned char ip[4];
            if (q.len != 6 || !read_body(body, 6)) {
                rep.status = -2;
            } else {
                mcopy(ip, body, 4);
                rep.status = icmp_ping(ip, (int)rd16(body + 4), 2000) ? 0 : -1;
            }
        } else if (q.op == QK_NET_TCP_OPEN) {
            /* 体入 {ip[4], port[2]} → 体出 conn[4] */
            unsigned char body[8];
            unsigned char ip[4];
            if (q.len != 8 || !read_body(body, 8)) {
                rep.status = -2;
            } else {
                mcopy(ip, body, 4);
                unsigned short port = rd16(body + 4);
                /* 上限按内核侧报的 4 s 给留量：connect 自己每轮等了 timeout/4 */
                int conn = qktcp_connect(ip, port, 4000);
                if (conn < 0) {
                    put("[netd] tcp open 失败 ");
                    putnum((int)ip[0]); put(".");
                    putnum((int)ip[1]); put(".");
                    putnum((int)ip[2]); put(".");
                    putnum((int)ip[3]); put(":");
                    putnum((int)port); put("\n");
                    rep.status = -1;
                } else {
                    frame[0] = (unsigned char)conn;
                    frame[1] = 0;
                    frame[2] = 0;
                    frame[3] = 0;
                    rep.len = 4;
                }
            }
        } else if (q.op == QK_NET_TCP_SEND) {
            /* 体入 conn[4] + 负载 */
            unsigned char body[4 + 1600];
            if (q.len < 5 || q.len > 4 + QK_TCP_MSS || !read_body(body, (int)q.len)) {
                rep.status = -2;
            } else {
                int conn = (int)body[0];
                int n = qktcp_send(conn, body + 4, (int)q.len - 4);
                rep.status = (n == (int)q.len - 4) ? 0 : -1;
            }
        } else if (q.op == QK_NET_TCP_RECV) {
            /* 体入 {conn[4], timeout_ms[4]} → 体出数据 */
            unsigned char body[8];
            static unsigned char tbuf[QK_TCP_SEG_MAX];
            if (q.len != 8 || !read_body(body, 8)) {
                rep.status = -2;
            } else {
                int conn = (int)body[0];
                unsigned int to = rd32(body + 4);
                int n = qktcp_recv(conn, tbuf, QK_TCP_SEG_MAX, (int)to);
                if (n == QK_TCP_TIMEOUT) {
                    rep.status = -9;
                } else if (n < 0) {
                    rep.status = -1;
                } else {
                    rep.status = 0;
                    rep.len = (unsigned)n;
                    sys_write(4, &rep, sizeof(rep));
                    if (n > 0) {
                        sys_write(4, tbuf, n);
                    }
                    continue;
                }
            }
        } else if (q.op == QK_NET_TCP_STAT) {
            /* b65：把状态机的 recv 计数交出去。tlsd 在自证末尾问一次，
             * 这样 e1000 这条 netd 路径也能看见"转了几轮、多少次空转"。 */
            static unsigned char st[8];
            /* netd 的 wr32 是网络字节序，这里要的是本机小端 */
            for (int i = 0; i < 4; i++) {
                st[i] = (unsigned char)((qktcp_recv_rounds >> (8 * i)) & 0xFF);
                st[4 + i] = (unsigned char)((qktcp_recv_slow >> (8 * i)) & 0xFF);
            }
            rep.status = 0;
            rep.len = 8;
            sys_write(4, &rep, sizeof(rep));
            sys_write(4, st, 8);
            continue;
        } else if (q.op == QK_NET_TCP_CLOSE) {
            unsigned char body[4];
            if (q.len != 4 || !read_body(body, 4)) {
                rep.status = -2;
            } else {
                rep.status = qktcp_close((int)body[0]) == 0 ? 0 : -1;
            }
        } else {
            rep.status = -2;
        }
        sys_write(4, &rep, sizeof(rep));
        if (rep.status == 0 && rep.len) {
            sys_write(4, frame, rep.len);
        }
    }
}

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

/* ---------- 初始化 ---------- */
static int nic_up(void) {
    struct pci_dev_u d;
    if (sys_pci_nic(&d) != 1) {
        put("[netd] 没有网卡\n");
        return 0;
    }
    unsigned long bar0 = d.bar[0];
    if ((bar0 & 0x1) || !bar0) {
        put("[netd] BAR0 不是内存窗\n");
        return 0;
    }
    bar0 &= ~0xFul;

    long va = 0;
    __asm__ volatile("int $0x80" : "=a"(va) : "a"(57L), "D"(bar0), "S"(0x20000L));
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
    reg_wr(R_ICR, 0xFFFFFFFFu);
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

/* ---------- 收发 ---------- */
static int tx_frame(const unsigned char *data, int len) {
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

int main(void) {
    put("[netd] 起来了，这次真的接管网卡\n");
    if (!nic_up()) {
        put("[netd] 初始化失败，停机\n");
        return 1;
    }

    /* fd 3 = 读请求、fd 4 = 写答复（内核建管道时定死的） */
    put("[netd] 服务已就绪：fd3 收请求 / fd4 回答复\n");

    unsigned char frame[QK_NET_MAX];
    for (;;) {
        struct qk_netreq q;
        int got = 0;
        while (got < (int)sizeof(q)) {
            long n = sys_read(3, (unsigned char *)&q + got, sizeof(q) - got);
            if (n <= 0) {
                sys_sleep(1);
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
            int gotf = 0;
            while (gotf < (int)q.len) {
                long n = sys_read(3, frame + gotf, (int)q.len - gotf);
                if (n <= 0) {
                    sys_sleep(1);
                    continue;
                }
                gotf += (int)n;
            }
            rep.status = tx_frame(frame, (int)q.len);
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
        } else {
            rep.status = -2;
        }
        sys_write(4, &rep, sizeof(rep));
        if (rep.status == 0 && rep.len) {
            sys_write(4, frame, rep.len);
        }
    }
}

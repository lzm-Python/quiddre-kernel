#include "k.h"
#include "io.h"
#include "../include/qktcp.h"
#include "../include/qknet.h"

/* 第二十一批：网络栈第一段。
 *
 * 这一段只做到 UDP：e1000 网卡、ARP、IPv4/ICMP、UDP、DHCP 客户端、DNS 解析。
 * 目标是可以被串口日志证明的三件事——拿到地址、ping 通网关、把域名解成 IP。
 * TCP 一个字节都还没写，浏览器要等它。
 *
 * 位置是刻意的：先住在内核里，等 TCP 稳了整段搬去 ring3 的 netd.qe，
 * 跟 fsd.qe 那次搬家一个路子。现在谈隔离太早，先让线通。 */

/* ---------- e1000 寄存器 ---------- */
#define R_CTRL    0x0000
#define R_STATUS  0x0008
#define R_EECD    0x0010
#define R_EERD    0x0014
#define R_ICR     0x00C0
#define R_ITR     0x00C4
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

#define RX_DESC 32
#define TX_DESC 32
#define RX_BUF_SZ 2048
#define FRAME_MAX 2048

struct rx_desc {
    uint64_t addr;
    uint16_t len;
    uint16_t csum;
    uint8_t status;
    uint8_t err;
    uint16_t sp;
} __attribute__((packed));

struct tx_desc {
    uint64_t addr;
    uint16_t len;
    uint8_t cso;
    uint8_t cmd;
    uint8_t status;
    uint8_t css;
    uint16_t sp;
} __attribute__((packed));

_Static_assert(sizeof(struct rx_desc) == 16, "rx desc 必须是 16 字节");
_Static_assert(sizeof(struct tx_desc) == 16, "tx desc 必须是 16 字节");

/* ---------- 状态 ---------- */
static volatile uint8_t *g_mmio;
static struct pci_dev g_pci;
static uint8_t g_mac[6];
static uint8_t g_ip[4], g_mask[4], g_gw[4], g_dns[4];
static int g_state; /* 0 没试过 / 1 就绪 / 2 试过没成 */
static int g_nic;   /* 1 = e1000，2 = rtl8139，0 = 还没认出来 */
static int g_link;
static struct rx_desc *g_rxd;
static struct tx_desc *g_txd;
static uint8_t *g_rx_buf[RX_DESC];
static uint8_t *g_tx_buf[TX_DESC];
static int g_rx_cur, g_tx_cur;
static uint64_t g_rx_frames, g_tx_frames;
static uint16_t g_ip_id;

static uint8_t g_tx_frame[1600];

#define PHYS(p) ((void *)((uint64_t)(p) + hhdm_offset()))

/* ---------- 小工具（内核里没有 libc，自己带） ---------- */
static void mc(void *d, const void *s, int n) {
    uint8_t *a = (uint8_t *)d;
    const uint8_t *b = (const uint8_t *)s;
    for (int i = 0; i < n; i++) {
        a[i] = b[i];
    }
}

static void ms(void *d, int c, int n) {
    uint8_t *a = (uint8_t *)d;
    for (int i = 0; i < n; i++) {
        a[i] = (uint8_t)c;
    }
}

static int meq(const void *a, const void *b, int n) {
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (int i = 0; i < n; i++) {
        if (x[i] != y[i]) {
            return 0;
        }
    }
    return 1;
}

static uint16_t rd16(const uint8_t *p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static void wr16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static void spin_delay(void) {
    for (volatile int i = 0; i < 2000; i++) {
    }
}

static uint32_t sum16(const uint8_t *p, int n) {
    uint32_t s = 0;
    int i = 0;
    for (; i + 1 < n; i += 2) {
        s += (uint32_t)((p[i] << 8) | p[i + 1]);
    }
    if (i < n) {
        s += (uint32_t)(p[i] << 8);
    }
    return s;
}

static uint16_t fold16(uint32_t s) {
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    return (uint16_t)(~s & 0xFFFF);
}

static inline uint32_t reg_rd(uint32_t o) {
    return *(volatile uint32_t *)(g_mmio + o);
}

static inline void reg_wr(uint32_t o, uint32_t v) {
    *(volatile uint32_t *)(g_mmio + o) = v;
}

static uint8_t *alloc_page(uint64_t *phys_out) {
    uint64_t p = pmm_alloc_page();
    if (!p) {
        return 0;
    }
    uint8_t *v = (uint8_t *)PHYS(p);
    ms(v, 0, 4096);
    if (phys_out) {
        *phys_out = p;
    }
    return v;
}

/* ---------- 收发 ---------- */
static int net_send_frame(const void *data, int len) {
    if (g_nic == 3) {
        int rc = net_service_send((const uint8_t *)data, len);
        if (rc == 0) {
            g_tx_frames++;
        }
        return rc;
    }
    if (g_nic == 2) {
        return rtl8139_send_frame(data, len);
    }
    if (!g_mmio || len <= 0 || len > 1514) {
        return -1;
    }
    int i = g_tx_cur;
    struct tx_desc *d = &g_txd[i];
    mc((void *)((uint64_t)d->addr + hhdm_offset()), data, len);
    d->len = (uint16_t)len;
    d->cso = 0;
    d->cmd = 0x0B; /* EOP | IFCS | RS */
    d->status = 0;
    d->css = 0;
    d->sp = 0;
    g_tx_cur = (i + 1) % TX_DESC;
    reg_wr(R_TDT, (uint32_t)g_tx_cur);
    for (int k = 0; k < 1000; k++) {
        if (g_txd[i].status & 1) {
            g_tx_frames++;
            return 0;
        }
        spin_delay();
    }
    kprintf("[net] tx timeout on desc %d\n", i);
    return -1;
}

static int net_recv_frame(uint8_t *out, int max) {
    if (g_nic == 3) {
        int n = net_service_recv(out, max);
        if (n > 0) {
            g_rx_frames++;
        }
        return n;
    }
    if (g_nic == 2) {
        return rtl8139_recv_frame(out, max);
    }
    if (!g_mmio) {
        return 0;
    }
    struct rx_desc *d = &g_rxd[g_rx_cur];
    if (!(d->status & 1)) {
        return 0;
    }
    int len = d->len;
    if (len > max) {
        len = max;
    }
    mc(out, (void *)((uint64_t)d->addr + hhdm_offset()), len);
    d->status = 0;
    reg_wr(R_RDT, (uint32_t)g_rx_cur);
    g_rx_cur = (g_rx_cur + 1) % RX_DESC;
    return len;
}

/* ---------- ARP ---------- */
struct arp_ent {
    uint8_t ip[4];
    uint8_t mac[6];
    int valid;
};

static struct arp_ent g_arp[8];
static int g_arp_next;

static void arp_learn(const uint8_t *ip, const uint8_t *mac) {
    for (int i = 0; i < 8; i++) {
        if (g_arp[i].valid && meq(g_arp[i].ip, ip, 4)) {
            mc(g_arp[i].mac, mac, 6);
            return;
        }
    }
    struct arp_ent *e = &g_arp[g_arp_next];
    g_arp_next = (g_arp_next + 1) % 8;
    mc(e->ip, ip, 4);
    mc(e->mac, mac, 6);
    e->valid = 1;
}

static int arp_lookup(const uint8_t *ip, uint8_t mac[6]) {
    for (int i = 0; i < 8; i++) {
        if (g_arp[i].valid && meq(g_arp[i].ip, ip, 4)) {
            mc(mac, g_arp[i].mac, 6);
            return 1;
        }
    }
    return 0;
}

static void arp_send(uint16_t op, const uint8_t *tha, const uint8_t *tpa) {
    uint8_t f[42];
    static const uint8_t bcast[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    mc(f, op == 1 ? bcast : tha, 6);
    mc(f + 6, g_mac, 6);
    wr16(f + 12, 0x0806);
    wr16(f + 14, 1);      /* 以太网 */
    wr16(f + 16, 0x0800); /* IPv4 */
    f[18] = 6;
    f[19] = 4;
    wr16(f + 20, op);
    mc(f + 22, g_mac, 6);
    mc(f + 28, g_ip, 4);
    mc(f + 32, op == 1 ? bcast : tha, 6);
    mc(f + 38, tpa, 4);
    net_send_frame(f, 42);
}

static void arp_in(const uint8_t *p, int n) {
    if (n < 28) {
        return;
    }
    uint16_t op = rd16(p + 6);
    const uint8_t *sha = p + 8;
    const uint8_t *spa = p + 14;
    if (op == 1) {
        if (meq(spa, g_ip, 4)) {
            arp_send(2, sha, spa);
        }
        return;
    }
    if (op == 2) {
        arp_learn(spa, sha);
    }
}

/* ---------- 帧分发 ---------- */
static void ip_in(const uint8_t *p, int n);
static void arp_in(const uint8_t *p, int n);

static void net_dispatch(const uint8_t *f, int n) {
    if (n < 14) {
        return;
    }
    uint16_t et = rd16(f + 12);
    if (et == 0x0806) {
        arp_in(f + 14, n - 14);
    } else if (et == 0x0800) {
        ip_in(f + 14, n - 14);
    }
}

/* b42：同一时刻只允许一个任务去收环。
 * 以前 netd 自己收，ring3 的取页请求又收一遍，两块代码同时改环尾，
 * 结果是 DHCP 抢不到应答、ARP 抢不到回包——日志里那些偶发的
 * "no arp for server" 和 [tls] 握手失败都是这个来源。 */
static volatile int g_pump_busy;

void net_pump(void) {
    if (g_pump_busy) {
        return; /* 别的任务正在收，让它收完 */
    }
    g_pump_busy = 1;
    uint8_t buf[FRAME_MAX];
    int n;
    while ((n = net_recv_frame(buf, FRAME_MAX)) > 0) {
        net_dispatch(buf, n);   /* 计数在 net_recv_frame 里加，这里不再重复 */
    }
    g_pump_busy = 0;
}

/* b55：等帧。先抽干，环里已经又有东西就立刻回；
 * 环空才睡在环的等待通道上，netd 每投一帧叫一次。
 * netd 不在（老 e1000/rtl8139 直连）时退回定时睡。 */
void net_wait(uint64_t ms) {
    net_pump();
    if (netring_ready() && !netring_have()) {
        netring_note_sleep();
        sched_block_timed(netring_chan(), ms ? ms : 1);
        net_pump();
    } else if (!netring_ready()) {
        sched_sleep(ms ? ms : 1);
    }
}

/* ---------- IPv4 / UDP 发送 ---------- */
static int ip_send_from(const uint8_t sip[4], const uint8_t dm[6], const uint8_t dip[4],
                        uint8_t proto, const void *payload, int n) {
    int total = 20 + n;
    if (total > 1500) {
        return -1;
    }
    uint8_t *f = g_tx_frame;
    mc(f, dm, 6);
    mc(f + 6, g_mac, 6);
    wr16(f + 12, 0x0800);
    uint8_t *ip = f + 14;
    ms(ip, 0, 20);
    ip[0] = 0x45;
    wr16(ip + 2, (uint16_t)total);
    wr16(ip + 4, g_ip_id++);
    wr16(ip + 6, 0x4000); /* 不分片：slirp 与多数家用路由对分片都不友好 */
    ip[8] = 64;
    ip[9] = proto;
    mc(ip + 12, sip, 4);
    mc(ip + 16, dip, 4);
    uint16_t c = fold16(sum16(ip, 20));
    wr16(ip + 10, c);
    mc(ip + 20, payload, n);
    return net_send_frame(f, 14 + total);
}

static int ip_send(const uint8_t dm[6], const uint8_t dip[4], uint8_t proto,
                   const void *payload, int n) {
    return ip_send_from(g_ip, dm, dip, proto, payload, n);
}

/* 给 tcp.c 用：自己查 ARP（没有就先问一次），再发。
 * 上层只关心"把这段字节送到这个 IP"，MAC 与以太网头不该漏到 TCP 里。 */
static const uint8_t *next_hop(const uint8_t dip[4]) {
    for (int i = 0; i < 4; i++) {
        if ((dip[i] & g_mask[i]) != (g_ip[i] & g_mask[i])) {
            return g_gw; /* 不在本网段：以太网帧交给网关，IP 目的地址不变 */
        }
    }
    return dip;
}

int net_ip_send(const uint8_t dip[4], uint8_t proto, const void *pl, int n) {
    uint8_t mac[6];
    const uint8_t *hop = next_hop(dip);
    if (g_state != 1) {
        return -1;
    }
    if (g_nic == 3) {
        /* ARP 表在 netd 那边，这里问一次 MAC 就走；IP 头仍由内核拼，
         * 因为 TCP 的重传、窗口、定时都在内核，包头没必要过一趟管道。 */
        if (net_service_arp(hop, mac) != 0) {
            return -1;
        }
        return ip_send(mac, dip, proto, pl, n);
    }
    if (!arp_lookup(hop, mac)) {
        arp_send(1, hop, hop);
        uint64_t t0 = timer_ticks();
        while (timer_ticks() - t0 < 1000) {
            net_pump();
            if (arp_lookup(hop, mac)) {
                break;
            }
            net_wait(20);
        }
        if (!arp_lookup(hop, mac)) {
            return -1;
        }
    }
    return ip_send(mac, dip, proto, pl, n);
}

static int udp_send_from(const uint8_t sip[4], const uint8_t dm[6], const uint8_t dip[4],
                         uint16_t sport, uint16_t dport, const void *pl, int n) {
    uint8_t pkt[600];
    if (n > 560) {
        return -1;
    }
    int l = 8 + n;
    wr16(pkt, sport);
    wr16(pkt + 2, dport);
    wr16(pkt + 4, (uint16_t)l);
    wr16(pkt + 6, 0); /* 校验和 0：IPv4 允许不带 */
    mc(pkt + 8, pl, n);
    return ip_send_from(sip, dm, dip, 17, pkt, l);
}

/* ---------- ICMP ---------- */
static volatile int g_ping_got;
static uint16_t g_ping_seq;
static uint8_t g_ping_from[4];

static void icmp_in(const uint8_t *src, const uint8_t *p, int n) {
    if (n < 8) {
        return;
    }
    if (p[0] != 0) { /* 只认 echo reply */
        return;
    }
    uint16_t id = rd16(p + 4);
    uint16_t seq = rd16(p + 6);
    if (id != 0x514B || seq != g_ping_seq) {
        return;
    }
    mc(g_ping_from, src, 4);
    g_ping_got = 1;
}

static int icmp_ping(const uint8_t ip[4], int seq, uint32_t timeout_ms) {
    uint8_t pkt[40];
    uint8_t mac[6];
    if (!arp_lookup(ip, mac)) {
        kprintf("[net] ping: no arp for target\n");
        return 0;
    }
    ms(pkt, 0, sizeof(pkt));
    pkt[0] = 8; /* echo request */
    wr16(pkt + 4, 0x514B); /* "QK" */
    wr16(pkt + 6, (uint16_t)seq);
    for (int i = 8; i < 40; i++) {
        pkt[i] = (uint8_t)(0x40 + i);
    }
    wr16(pkt + 2, fold16(sum16(pkt, 40)));
    g_ping_seq = (uint16_t)seq;
    g_ping_got = 0;
    if (ip_send(mac, ip, 1, pkt, 40) < 0) {
        return 0;
    }
    uint64_t t0 = timer_ticks();
    while (timer_ticks() - t0 < timeout_ms) {
        net_pump();
        if (g_ping_got) {
            return 1;
        }
        sched_sleep(2);
    }
    return 0;
}

int net_ping(const uint8_t ip[4], int seq, uint32_t timeout_ms) {
    uint8_t mac[6];
    if (g_state != 1) {
        return 0;
    }
    if (g_nic == 3) {
        (void)timeout_ms;
        return net_service_ping(ip, seq);
    }
    if (!arp_lookup(ip, mac)) {
        arp_send(1, ip, ip);
        uint64_t t0 = timer_ticks();
        while (timer_ticks() - t0 < 1000) {
            net_pump();
            if (arp_lookup(ip, mac)) {
                break;
            }
            net_wait(20);
        }
    }
    return icmp_ping(ip, seq, timeout_ms);
}

/* ---------- DHCP ---------- */
static volatile int g_dhcp_phase; /* 1 = 收到 offer，2 = 收到 ack */
static uint32_t g_dhcp_xid;
static uint8_t g_dhcp_yi[4], g_dhcp_msk[4], g_dhcp_rtr[4], g_dhcp_dns[4], g_dhcp_srv[4];

static int dhcp_build(uint8_t *p, int type, const uint8_t *req_ip) {
    ms(p, 0, 300);
    p[0] = 1;  /* BOOTREQUEST */
    p[1] = 1;  /* 以太网 */
    p[2] = 6;  /* MAC 长度 */
    wr32(p + 4, g_dhcp_xid);
    wr16(p + 10, 0x8000); /* 还没地址，要求广播回 */
    mc(p + 28, g_mac, 6);
    wr32(p + 236, 0x63825363u);
    int i = 240;
    p[i++] = 53;
    p[i++] = 1;
    p[i++] = (uint8_t)type;
    if (type == 3 && req_ip) {
        p[i++] = 50; /* requested ip */
        p[i++] = 4;
        mc(p + i, req_ip, 4);
        i += 4;
        p[i++] = 54; /* server id */
        p[i++] = 4;
        mc(p + i, g_dhcp_srv, 4);
        i += 4;
    }
    p[i++] = 55; /* 想要什么 */
    p[i++] = 3;
    p[i++] = 1;
    p[i++] = 3;
    p[i++] = 6;
    p[i++] = 255;
    return 300;
}

static void dhcp_in(const uint8_t *p, int n) {
    if (n < 240 || p[0] != 2) {
        return;
    }
    if (rd32(p + 4) != g_dhcp_xid) {
        return;
    }
    if (rd32(p + 236) != 0x63825363u) {
        return;
    }
    int type = 0;
    int i = 240;
    while (i < n) {
        uint8_t c = p[i++];
        if (c == 255) {
            break;
        }
        if (c == 0) {
            continue;
        }
        if (i >= n) {
            break;
        }
        uint8_t l = p[i++];
        if (i + l > n) {
            break;
        }
        const uint8_t *o = p + i;
        if (c == 53 && l >= 1) {
            type = o[0];
        } else if (c == 54 && l >= 4) {
            mc(g_dhcp_srv, o, 4);
        } else if (c == 1 && l >= 4) {
            mc(g_dhcp_msk, o, 4);
        } else if (c == 3 && l >= 4) {
            mc(g_dhcp_rtr, o, 4);
        } else if (c == 6 && l >= 4) {
            mc(g_dhcp_dns, o, 4);
        }
        i += l;
    }
    /* 有的服务器（QEMU 的 slirp 就是）不按五步走，DISCOVER 直接回 ACK。
     * 只要 ACK 里地址是实的，就没必要再要一次 OFFER。 */
    if (type == 2) {
        if (p[16] || p[17] || p[18] || p[19]) {
            mc(g_dhcp_yi, p + 16, 4);
            if (g_dhcp_phase < 2) {
                g_dhcp_phase = 2;
            }
        }
    } else if (type == 5) {
        mc(g_dhcp_yi, p + 16, 4);
        if (g_dhcp_phase < 1) {
            g_dhcp_phase = 1;
        }
    }
}

int net_dhcp(uint32_t timeout_ms) {
    static const uint8_t zero[4] = {0, 0, 0, 0};
    /* b52：DHCP 客户端本人搬进 netd 了（地址、掩码、网关、DNS 都归它管），
     * 内核这边只把结果抄回来，g_state 之外不再有自己的租约状态。 */
    if (g_nic == 3) {
        struct qk_netipinfo info;
        if (net_service_dhcp(&info) != 0) {
            kprintf("[net] dhcp (netd) failed\n");
            return 0;
        }
        for (int i = 0; i < 4; i++) {
            g_ip[i] = info.ip[i];
            g_mask[i] = info.mask[i];
            g_gw[i] = info.gw[i];
            g_dns[i] = info.dns[i];
        }
        kprintf("[net] dhcp (netd) %u.%u.%u.%u/%u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u\n",
                g_ip[0], g_ip[1], g_ip[2], g_ip[3], g_mask[0], g_mask[1], g_mask[2], g_mask[3],
                g_gw[0], g_gw[1], g_gw[2], g_gw[3], g_dns[0], g_dns[1], g_dns[2], g_dns[3]);
        return 1;
    }
    static const uint8_t bcast_ip[4] = {255, 255, 255, 255};
    static const uint8_t bcast_mac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t pkt[300];
    uint64_t t0;
    if (g_state != 1) {
        return 0;
    }
    g_dhcp_xid = (uint32_t)(timer_ticks() * 2654435761u) ^ 0x514B5142u;
    ms(g_dhcp_srv, 0, 4);
    ms(g_dhcp_msk, 0, 4);
    ms(g_dhcp_rtr, 0, 4);
    ms(g_dhcp_dns, 0, 4);

    /* DISCOVER 重发到收到 OFFER（或者运气好，直接 ACK） */
    g_dhcp_phase = 0;
    t0 = timer_ticks();
    while (timer_ticks() - t0 < timeout_ms && g_dhcp_phase == 0) {
        int l = dhcp_build(pkt, 1, 0);
        udp_send_from(zero, bcast_mac, bcast_ip, 68, 67, pkt, l);
        for (int k = 0; k < 100; k++) { /* 每次等 1 秒再重发 */
            net_pump();
            if (g_dhcp_phase != 0) {
                break;
            }
            net_wait(10);
        }
        if (g_dhcp_phase == 0) {
            kprintf("[net] dhcp: no offer, resend\n");
        }
    }
    if (g_dhcp_phase == 2) {
        kprintf("[net] dhcp ack (server skipped offer) %u.%u.%u.%u\n",
                g_dhcp_yi[0], g_dhcp_yi[1], g_dhcp_yi[2], g_dhcp_yi[3]);
        goto apply;
    }
    if (g_dhcp_phase != 1) {
        return 0;
    }
    kprintf("[net] dhcp offer %u.%u.%u.%u\n", g_dhcp_yi[0], g_dhcp_yi[1], g_dhcp_yi[2], g_dhcp_yi[3]);

    /* REQUEST 重发到收到 ACK */
    g_dhcp_phase = 0;
    t0 = timer_ticks();
    while (timer_ticks() - t0 < timeout_ms && g_dhcp_phase != 2) {
        int l = dhcp_build(pkt, 3, g_dhcp_yi);
        udp_send_from(zero, bcast_mac, bcast_ip, 68, 67, pkt, l);
        g_dhcp_phase = 0;
        for (int k = 0; k < 100; k++) {
            net_pump();
            if (g_dhcp_phase == 2) {
                break;
            }
            net_wait(10);
        }
    }
    if (g_dhcp_phase != 2) {
        return 0;
    }
apply:
    mc(g_ip, g_dhcp_yi, 4);
    if (!g_dhcp_msk[0] && !g_dhcp_msk[1] && !g_dhcp_msk[2] && !g_dhcp_msk[3]) {
        static const uint8_t m24[4] = {255, 255, 255, 0};
        mc(g_mask, m24, 4);
    } else {
        mc(g_mask, g_dhcp_msk, 4);
    }
    mc(g_gw, g_dhcp_rtr, 4);
    mc(g_dns, g_dhcp_dns, 4);
    if (!g_gw[0] && !g_gw[1] && !g_gw[2] && !g_gw[3]) {
        g_gw[0] = g_ip[0];
        g_gw[1] = g_ip[1];
        g_gw[2] = g_ip[2];
        g_gw[3] = 1;
    }
    if (!g_dns[0] && !g_dns[1] && !g_dns[2] && !g_dns[3]) {
        mc(g_dns, g_gw, 4);
    }
    return 1;
}

int net_set_ip(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4]) {
    if (g_state != 1) {
        return 0;
    }
    mc(g_ip, ip, 4);
    mc(g_mask, mask, 4);
    mc(g_gw, gw, 4);
    mc(g_dns, gw, 4);
    return 1;
}

/* ---------- DNS ---------- */
static volatile int g_dns_done;
static uint16_t g_dns_id;
static uint8_t g_dns_a[4];

static int dns_skip_name(const uint8_t *p, int n, int i) {
    while (i < n) {
        uint8_t c = p[i];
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

static void dns_in(const uint8_t *p, int n) {
    if (n < 12) {
        return;
    }
    if (rd16(p) != g_dns_id) {
        return;
    }
    if (!(p[2] & 0x80)) {
        return;
    }
    int qd = rd16(p + 4);
    int an = rd16(p + 6);
    int i = 12;
    for (int k = 0; k < qd; k++) {
        i = dns_skip_name(p, n, i);
        if (i < 0) {
            return;
        }
        i += 4;
    }
    for (int k = 0; k < an; k++) {
        i = dns_skip_name(p, n, i);
        if (i < 0) {
            return;
        }
        if (i + 10 > n) {
            return;
        }
        uint16_t type = rd16(p + i);
        uint16_t klass = rd16(p + i + 2);
        uint16_t rdlen = rd16(p + i + 8);
        int rdoff = i + 10;
        if (rdoff + rdlen > n) {
            return;
        }
        if (type == 1 && klass == 1 && rdlen == 4) {
            mc(g_dns_a, p + rdoff, 4);
            g_dns_done = 1;
            return;
        }
        i = rdoff + rdlen;
    }
}

static int dns_build(uint8_t *p, int max, const char *name) {
    ms(p, 0, max);
    wr16(p, g_dns_id);
    p[2] = 0x01; /* 要递归 */
    wr16(p + 4, 1);
    int i = 12;
    const char *s = name;
    while (*s) {
        const char *dot = s;
        while (*dot && *dot != '.') {
            dot++;
        }
        int l = (int)(dot - s);
        if (l <= 0 || l > 63 || i + 1 + l >= max - 6) {
            return -1;
        }
        p[i++] = (uint8_t)l;
        mc(p + i, s, l);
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

/* b61：DNS 一次只跑一家人。内核 tcp_selftest 与 ring3 tlsd 的自证可能同时想查域名，
 * 两边的查询 id 与 g_dns_done 是同一份全局，谁后进来就把前一个的答案吃掉——
 * 现象是 "dns failed"，可 ping 网关明明是通的。这里排队，不重入。 */
static volatile int g_dns_busy;

static int net_resolve_locked(const char *name, uint8_t ip[4], uint32_t timeout_ms) {
    uint8_t pkt[512];
    uint8_t mac[6];
    if (g_state != 1) {
        return 0;
    }
    if (g_nic == 3) {
        (void)timeout_ms;
        return net_service_dns(name, ip) == 0;
    }
    if (!arp_lookup(g_dns, mac)) {
        arp_send(1, g_dns, g_dns);
        uint64_t t0 = timer_ticks();
        while (timer_ticks() - t0 < 1000) {
            net_pump();
            if (arp_lookup(g_dns, mac)) {
                break;
            }
            net_wait(20);
        }
        if (!arp_lookup(g_dns, mac)) {
            kprintf("[net] dns: no arp for server\n");
            return 0;
        }
    }
    g_dns_id = (uint16_t)(timer_ticks() * 40503u + 0x1234);
    g_dns_done = 0;
    int l = dns_build(pkt, sizeof(pkt), name);
    if (l < 0) {
        return 0;
    }
    uint16_t id = g_dns_id;
    for (int attempt = 0; attempt < 2; attempt++) {
        g_dns_id = id;
        udp_send_from(g_ip, mac, g_dns, 40000 + (uint16_t)(id & 0x3FF), 53, pkt, l);
        uint64_t t0 = timer_ticks();
        while (timer_ticks() - t0 < timeout_ms) {
            net_pump();
            if (g_dns_done) {
                mc(ip, g_dns_a, 4);
                return 1;
            }
            net_wait(20);
        }
    }
    return 0;
}

int net_resolve(const char *name, uint8_t ip[4], uint32_t timeout_ms) {
    for (int spin = 0; g_dns_busy && spin < 400; spin++) {
        net_wait(10);
    }
    if (g_dns_busy) {
        return 0;
    }
    g_dns_busy = 1;
    int ok = net_resolve_locked(name, ip, timeout_ms);
    g_dns_busy = 0;
    return ok;
}

/* ---------- UDP 入口 / IPv4 入口 ---------- */
static void udp_in(const uint8_t *src, const uint8_t *p, int n) {
    (void)src;
    if (n < 8) {
        return;
    }
    int sport = rd16(p);
    int dport = rd16(p + 2);
    int len = rd16(p + 4);
    if (len < 8 || len > n) {
        len = n;
    }
    const uint8_t *d = p + 8;
    int dl = len - 8;
    if (dport == 68 && sport == 67) {
        dhcp_in(d, dl);
    } else if (sport == 53 && dport >= 40000) {
        dns_in(d, dl);
    }
}

static void ip_in(const uint8_t *p, int n) {
    if (n < 20) {
        return;
    }
    int ihl = (p[0] & 0xF) * 4;
    if (ihl < 20 || n < ihl) {
        return;
    }
    int tot = rd16(p + 2);
    if (tot < ihl || tot > n) {
        tot = n;
    }
    uint8_t proto = p[9];
    uint16_t frag = rd16(p + 6);
    if (frag & 0x1FFF) { /* 分片一律不接，DHCP/DNS/ICMP 都不该分 */
        return;
    }
    const uint8_t *src = p + 12;
    if (proto == 1) {
        icmp_in(src, p + ihl, tot - ihl);
    } else if (proto == 17) {
        udp_in(src, p + ihl, tot - ihl);
    } else if (proto == 6 && net_local_nic()) {
        /* b60：退回自带驱动（e1000 / rtl8139）时，内核这份 TCP 状态机重新上岗，
           否则 rtl8139 机器上只剩 ARP/DHCP/DNS，取页全哑 */
        qktcp_input(src, p + ihl, tot - ihl);
    }
}

/* ---------- 初始化 ---------- */
int net_init(void) {
    if (g_state) {
        return g_state == 1;
    }
    g_state = 2;

    /* b51 起网卡归 netd.qe。这里先把它拉起来，问一次 MAC 与链路；
     * 拿到就算"网络层就绪"，e1000 的寄存器一个都不碰。
     * 起不来（没内嵌镜像 / 没有网卡）才退回自己驱动那条老路。 */
    if (net_service_start() == 0) {
        unsigned char mac[6];
        int link = 0;
        if (net_service_info(mac, &link) == 0) {
            for (int i = 0; i < 6; i++) {
                g_mac[i] = mac[i];
            }
            g_link = link;
            g_nic = 3;          /* 3 = 网卡在 netd 那边 */
            g_state = 1;
            kprintf("[net] up (netd): mac %02x:%02x:%02x:%02x:%02x:%02x link=%d\n",
                    g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5], g_link);
            return 1;
        }
        kprintf("[netc] netd 起来了但没答身份，退回内核自己的驱动\n");
    }

    if (!pci_find_nic(&g_pci)) {
        /* 不是 Intel 家族，试 8139；这条路径不进 e1000 的寄存器代码 */
        if (rtl8139_probe(&g_pci)) {
            const uint8_t *m = rtl8139_mac();
            for (int i = 0; i < 6; i++) {
                g_mac[i] = m[i];
            }
            g_nic = 2;
            g_link = 1;
            g_state = 1;
            tcp_local_init();
            if (netirq_rtl_ready()) {
                rtl8139_irq_on();   /* b64：8139 也报中断，别只靠 20 ms 一觉 */
            }
            kprintf("[net] up (rtl8139): mac %02x:%02x:%02x:%02x:%02x:%02x\n",
                    g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5]);
            return 1;
        }
        kprintf("[net] no ethernet controller on pci\n");
        return 0;
    }
    g_nic = 1;
    tcp_local_init();
    uint32_t bar0 = g_pci.bar[0];
    if (bar0 & 1u) {
        kprintf("[net] BAR0 is IO space, driver only speaks MMIO\n");
        return 0;
    }
    uint32_t cmd = pci_cfg_read(g_pci.bus, g_pci.slot, g_pci.func, 0x04);
    pci_cfg_write(g_pci.bus, g_pci.slot, g_pci.func, 0x04, cmd | 0x6u);
    g_mmio = (volatile uint8_t *)vmm_map_mmio(bar0 & ~0xFu, 0x10000);
    if (!g_mmio) {
        kprintf("[net] cannot map bar0\n");
        return 0;
    }
    kprintf("[net] nic %x:%x at %x:%x.%x bar0=%x\n", g_pci.vendor, g_pci.device,
            g_pci.bus, g_pci.slot, g_pci.func, bar0 & ~0xFu);

    reg_wr(R_CTRL, reg_rd(R_CTRL) | CTRL_RST);
    for (int i = 0; i < 5000; i++) {
        if (!(reg_rd(R_CTRL) & CTRL_RST)) {
            break;
        }
        spin_delay();
    }
    reg_wr(R_CTRL, reg_rd(R_CTRL) | CTRL_SLU | CTRL_ASDE);
    reg_wr(R_IMS, 0); /* 纯轮询，一个中断都不要 */
    reg_wr(R_ICR, 0xFFFFFFFFu);
    for (int i = 0; i < 128; i++) {
        reg_wr(R_MTA + (uint32_t)i * 4, 0);
    }

    uint32_t ral = reg_rd(R_RAL0);
    uint32_t rah = reg_rd(R_RAH0);
    g_mac[0] = (uint8_t)ral;
    g_mac[1] = (uint8_t)(ral >> 8);
    g_mac[2] = (uint8_t)(ral >> 16);
    g_mac[3] = (uint8_t)(ral >> 24);
    g_mac[4] = (uint8_t)rah;
    g_mac[5] = (uint8_t)(rah >> 8);
    int mac_ok = 1;
    for (int i = 0; i < 6; i++) {
        if (g_mac[i] != 0) {
            mac_ok = 0;
            break;
        }
    }
    if (mac_ok) {
        kprintf("[net] burned-in mac is all zero\n");
        return 0;
    }
    reg_wr(R_RAL0, ral);
    reg_wr(R_RAH0, rah | 0x80000000u); /* AV */

    uint64_t rx_phys = 0, tx_phys = 0;
    g_rxd = (struct rx_desc *)alloc_page(&rx_phys);
    g_txd = (struct tx_desc *)alloc_page(&tx_phys);
    if (!g_rxd || !g_txd) {
        kprintf("[net] no memory for rings\n");
        return 0;
    }
    for (int i = 0; i < RX_DESC; i++) {
        uint64_t p = 0;
        g_rx_buf[i] = alloc_page(&p);
        if (!g_rx_buf[i]) {
            return 0;
        }
        g_rxd[i].addr = p;
        g_rxd[i].len = 0;
        g_rxd[i].status = 0;
        g_rxd[i].err = 0;
    }
    for (int i = 0; i < TX_DESC; i++) {
        uint64_t p = 0;
        g_tx_buf[i] = alloc_page(&p);
        if (!g_tx_buf[i]) {
            return 0;
        }
        g_txd[i].addr = p;
        g_txd[i].len = 0;
        g_txd[i].status = 1;
    }
    g_rx_cur = 0;
    g_tx_cur = 0;

    reg_wr(R_RDBAL, (uint32_t)rx_phys);
    reg_wr(R_RDBAH, 0);
    reg_wr(R_RDLEN, RX_DESC * 16);
    reg_wr(R_RDH, 0);
    reg_wr(R_RDT, RX_DESC - 1);
    reg_wr(R_RCTL, RCTL_EN | RCTL_BAM | RCTL_SECRC);

    reg_wr(R_TDBAL, (uint32_t)tx_phys);
    reg_wr(R_TDBAH, 0);
    reg_wr(R_TDLEN, TX_DESC * 16);
    reg_wr(R_TDH, 0);
    reg_wr(R_TDT, 0);
    reg_wr(R_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT | TCTL_COLD);
    reg_wr(R_TIPG, 0x0060200Au);

    g_link = (reg_rd(R_STATUS) & 2u) ? 1 : 0;
    for (int i = 0; i < 200 && !g_link; i++) { /* 复位后链路要一会儿才起来 */
        spin_delay();
        g_link = (reg_rd(R_STATUS) & 2u) ? 1 : 0;
    }
    g_state = 1;
    kprintf("[net] up: mac %02x:%02x:%02x:%02x:%02x:%02x link=%d\n",
            g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5], g_link);
    return 1;
}

int net_local_nic(void) { return g_nic == 1 || g_nic == 2; }

int net_ready(void) { return g_state == 1; }

/* b42：给 ring3 用的等待——DHCP 还没拿到租约时别急着解析域名，
 * 否则 net_resolve 会因为 g_state != 1 直接返回 0，看起来像"域名不存在"。 */
int net_wait_ready(int ms) {
    uint64_t t0 = timer_ticks();
    while (!net_ready()) {
        if ((int)(timer_ticks() - t0) >= ms) {
            return -1;
        }
        sched_sleep(10);
    }
    return 0;
}
int net_link_up(void) { return g_link; }
void net_get_mac(uint8_t mac[6]) { mc(mac, g_mac, 6); }
void net_get_ip(uint8_t ip[4]) { mc(ip, g_ip, 4); }
void net_get_mask(uint8_t mask[4]) { mc(mask, g_mask, 4); }
void net_get_gw(uint8_t gw[4]) { mc(gw, g_gw, 4); }
void net_get_dns(uint8_t dns[4]) { mc(dns, g_dns, 4); }
uint64_t net_rx_frames(void) { return g_rx_frames; }
uint64_t net_tx_frames(void) { return g_tx_frames; }

/* ---------- 开机自检：这条路走通，才配谈浏览器 ---------- */
void net_task(void) {
    if (!net_init()) {
        kprintf("[net] stack not started\n");
        sched_exit();
    }
    for (int i = 0; i < 20 && !net_link_up(); i++) {
        sched_sleep(100);
    }
    if (!net_dhcp(6000)) {
        kprintf("[net] dhcp failed (rx=%u tx=%u)\n", (unsigned)g_rx_frames, (unsigned)g_tx_frames);
        /* 先别退：DHCP 挂了也要知道是收不到还是发不出 */
        static const uint8_t gw[4] = {10, 0, 2, 2};
        if (net_ping(gw, 7, 2000)) {
            kprintf("[net] probe: arp+icmp to 10.0.2.2 ok (rx path alive)\n");
        } else {
            kprintf("[net] probe: arp+icmp to 10.0.2.2 failed (rx=%u tx=%u)\n",
                    (unsigned)g_rx_frames, (unsigned)g_tx_frames);
        }
        sched_exit();
    }
    kprintf("[net] addr %u.%u.%u.%u/%u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u\n",
            g_ip[0], g_ip[1], g_ip[2], g_ip[3],
            g_mask[0], g_mask[1], g_mask[2], g_mask[3],
            g_gw[0], g_gw[1], g_gw[2], g_gw[3],
            g_dns[0], g_dns[1], g_dns[2], g_dns[3]);

    if (net_ping(g_gw, 1, 1500)) {
        kprintf("[net] ping gw ok\n");
    } else {
        kprintf("[net] ping gw failed\n");
    }

    uint8_t ip[4];
    if (net_resolve("example.com", ip, 3000)) {
        kprintf("[net] dns example.com = %u.%u.%u.%u\n", ip[0], ip[1], ip[2], ip[3]);
    } else {
        kprintf("[net] dns example.com failed\n");
    }
    /* b61：tlsd 一定要等地址落地再拉。以前挂在「链路 up」那一刻，
     * 它起身就去查 DNS，g_ip 还是 0.0.0.0，结果是 no arp / connect 0.0.0.0:443 失败。 */
    tls_service_start();
    tcp_selftest();
    /* QK 0.3：TLS 自检搬去 tlsd 的自证态（run tlsd self）。
     * 内核这边不再持有 TLS 代码，也就不该再跑 TLS 自检。 */
    kprintf("[net] rx=%u tx=%u\n", (unsigned)g_rx_frames, (unsigned)g_tx_frames);
    kprintf("[net] 本地 TCP recv：累计 %lu 轮，50 轮空转 %lu 次\n",
            qktcp_recv_rounds, qktcp_recv_slow);
    kprintf("[net] ring: pushed=%u dropped=%u slept=%u woken=%u polls=%u irq=%u(line %d) at %llu ms\n",
            netring_pushed(), netring_dropped(), netring_slept(), netring_woken(),
            netring_polls(), netirq_count(), netirq_line(), (unsigned long long)timer_ticks());
    sched_exit();
}

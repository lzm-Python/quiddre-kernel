/* Realtek 8139 系列网卡：I/O 端口访问 + 纯轮询，一个中断都不开。
 *
 * 这一层的职责只有两件事：把一帧收进来、把一帧发出去。
 * ARP / IPv4 / UDP / DHCP 全部仍旧住在 net.c，网卡换型号不影响协议栈。
 * 8139 是老机器的常客（QEMU、虚拟机、2000 年代的笔记本），
 * 它跟 e1000 完全是两套寄存器，所以单独一个文件，不往 net.c 里塞。 */

#include "k.h"
#include "io.h"

#define RTL_PHYS(p)     ((void *)((uint64_t)(p) + hhdm_offset()))
#define RTL_V2P(v)      ((uint64_t)(v) - hhdm_offset())

static void rmc(void *d, const void *s, int n) {
    uint8_t *dd = (uint8_t *)d;
    const uint8_t *ss = (const uint8_t *)s;
    for (int i = 0; i < n; i++) {
        dd[i] = ss[i];
    }
}

static void rdelay(void) {
    for (volatile int i = 0; i < 10000; i++) {
        ;
    }
}

static void rms(void *d, int c, int n) {
    uint8_t *dd = (uint8_t *)d;
    for (int i = 0; i < n; i++) {
        dd[i] = (uint8_t)c;
    }
}

#define RTL_IDR0     0x00
#define RTL_TSD0     0x10
#define RTL_TSAD0    0x20
#define RTL_TSR      0x30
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

#define CR_RST  0x10
#define CR_RE   0x08
#define CR_TE   0x04

#define RX_SZ   8192            /* RCR 用 8K + 16 字节前缀缓冲的经典布局 */
#define TX_SLOTS 4

static uint16_t g_io;
static int g_on;
static uint8_t *g_rx;
static uint32_t g_off;          /* 我们已解析到的环形偏移 */
static uint8_t *g_tx[TX_SLOTS];
static int g_tx_cur;
static uint8_t g_mac[6];

static uint8_t rin8(uint16_t o)  { return inb((uint16_t)(g_io + o)); }
static void    rout8(uint16_t o, uint8_t v)  { outb((uint16_t)(g_io + o), v); }
static uint16_t rin16(uint16_t o) { return inw((uint16_t)(g_io + o)); }
static void    rout16(uint16_t o, uint16_t v) { outw((uint16_t)(g_io + o), v); }
static uint32_t rin32(uint16_t o) { return inl((uint16_t)(g_io + o)); }
static void    rout32(uint16_t o, uint32_t v) { outl((uint16_t)(g_io + o), v); }

const uint8_t *rtl8139_mac(void) { return g_mac; }

/* b64：8139 也能报中断。RCR/RBSTART 那套收帧还是轮询，但"来帧了"这件事
 * 由中断通知，netd 与内核就不必 20 ms 一觉地猜。 */
void rtl8139_irq_on(void) {
    if (!g_io) {
        return;
    }
    rout16(RTL_ISR, 0xFFFF);   /* 清掉历史状态 */
    rout16(RTL_IMR, 0x0005);   /* ROK(1) + TOK(4)：收/发完成 */
}

void rtl8139_irq_ack(void) {
    if (!g_io) {
        return;
    }
    rin16(RTL_ISR);            /* ISR 读清 */
}

/* 直接把 CAPR 推到"下一包的起点"。8139 的 CAPR 比实际读指针超前 16 字节
 * 是芯片内部预取的老规矩，这里按规范留出这 16 字节。 */
static void rx_advance(uint32_t next) {
    g_off = next & 0x1FFFu;
    /* CAPR(0x38)：芯片内部存的是"值 + 0x10"，所以要减 16 写进去 */
    rout16(RTL_CAPR, (uint16_t)((g_off - 0x10u) & 0x1FFFu));
}

int rtl8139_init(struct pci_dev *d) {
    if (!d) {
        return 0;
    }
    g_io = (uint16_t)(d->bar[0] & ~0x3u);
    if (!g_io) {
        return 0;
    }
    /* I/O 空间 + 总线主控 */
    uint32_t cmd = pci_cfg_read(d->bus, d->slot, d->func, 0x04);
    pci_cfg_write(d->bus, d->slot, d->func, 0x04, cmd | 0x7u);

    /* 解锁配置寄存器，把网卡从省电态叫醒 */
    rout8(RTL_9346, 0xC0);
    rout8(RTL_CONFIG1, 0x00);
    rout8(RTL_9346, 0x00);

    /* 软复位 */
    rout8(RTL_CR, CR_RST);
    for (int i = 0; i < 200000; i++) {
        if (!(rin8(RTL_CR) & CR_RST)) {
            break;
        }
        rdelay();
    }
    if (rin8(RTL_CR) & CR_RST) {
        kprintf("[rtl] reset stuck, give up\n");
        return 0;
    }

    for (int i = 0; i < 6; i++) {
        g_mac[i] = rin8((uint16_t)(RTL_IDR0 + i));
    }

    /* 收：一段连续的 12 KiB 物理页，8 KiB 做环，剩下当 16 字节前缀的余量 */
    uint64_t rx = pmm_alloc_contig(3);
    if (!rx) {
        kprintf("[rtl] no contiguous pages for rx ring\n");
        return 0;
    }
    g_rx = (uint8_t *)RTL_PHYS(rx);
    rms(g_rx, 0, 4096 * 3);
    rout32(RTL_RBSTART, (uint32_t)rx);

    /* 发：四个槽，每槽一页 */
    for (int i = 0; i < TX_SLOTS; i++) {
        uint64_t p = pmm_alloc_page();
        if (!p) {
            return 0;
        }
        g_tx[i] = (uint8_t *)RTL_PHYS(p);
        rms(g_tx[i], 0, 4096);
    }

    rout16(RTL_IMR, 0x0000);          /* 先关；netirq 挂上线之后由 rtl8139_irq_on 打开 */
    rout16(RTL_ISR, 0xFFFF);          /* 清掉复位期间的旧状态 */

    /* RCR：收广播 + 收组播 + 收本机（bit0..3），不做混杂 */
    rout32(RTL_RCR, 0x0000000Fu);
    /* TCR：标准值，IFG 11、DMA burst 8，够用 */
    rout32(RTL_TCR, 0x03000700u);

    g_off = 0;
    /* 初值必须写 -16，芯片 +0x10 之后才是 0；写 0 会让可用空间只剩 16 字节，
       QEMU/真卡都会把每一个进来的包当场丢掉 */
    rout16(RTL_CAPR, 0xFFF0u);
    rout8(RTL_CR, CR_RE | CR_TE);

    g_on = 1;
    kprintf("[rtl] 8139 up at io %x mac %02x:%02x:%02x:%02x:%02x:%02x\n",
            g_io, g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5]);
    return 1;
}

int rtl8139_send_frame(const void *data, int len) {
    if (!g_on || len <= 0 || len > 1514) {
        return -1;
    }
    int i = g_tx_cur;
    g_tx_cur = (i + 1) % TX_SLOTS;
    int n = len < 60 ? 60 : len;        /* 以太网最小帧 */
    rmc(g_tx[i], data, len);
    if (n > len) {
        rms(g_tx[i] + len, 0, n - len);
    }
    rout32((uint16_t)(RTL_TSAD0 + i * 4), (uint32_t)RTL_V2P(g_tx[i]));
    rout32((uint16_t)(RTL_TSD0 + i * 4), (uint32_t)n);
    /* 等这一槽发完；8139 的 TSR 每个槽 4 位，bit15 是"任何槽成功"的老标志，
       直接读对应槽的 TSD 更准。最多等 20ms，不成就记账走人。 */
    for (int k = 0; k < 20000; k++) {
        uint32_t st = rin32((uint16_t)(RTL_TSD0 + i * 4));
        if (st & (1u << 15)) {
            return 0;
        }
        rdelay();
    }
    kprintf("[rtl] tx slot %d timed out, st=%08x\n", i, rin32((uint16_t)(RTL_TSD0 + i * 4)));
    return -1;
}

int rtl8139_recv_frame(uint8_t *out, int max) {
    if (!g_on || !g_rx) {
        return 0;
    }
    /* CBR(0x3A) 是芯片自己的写指针，没有偏移 */
    uint32_t cbr = (uint32_t)rin16(RTL_CBR) & 0x1FFFu;
    if (cbr == g_off) {
        return 0;                       /* 空环 */
    }
    uint32_t cur = g_off;
    if (cur >= RX_SZ) {
        cur -= RX_SZ;
    }
    uint8_t *p = g_rx + cur;
    uint16_t st = (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
    /* 头里的长度字段是"数据长度 + 4"，那 4 字节就是帧尾的 CRC */
    uint16_t hlen = (uint16_t)(p[2] | ((uint16_t)p[3] << 8));
    int dlen = (int)hlen - 4;
    if (!(st & 1u) || dlen < 14 || dlen > 1514) {
        /* 坏包或者我们偏移错了：至少往前走一格，别卡死 */
        uint32_t skip = (dlen > 0 && dlen <= 1514) ? (uint32_t)hlen : 4u;
        rx_advance((cur + ((skip + 4 + 3) & ~3u)) & 0x1FFFu);
        return 0;
    }
    int n = dlen > max ? max : dlen;
    rmc(out, p + 4, n);
    /* 环占用 = 4 字节头 + 数据 + 4 字节 CRC，按 4 字节对齐 */
    uint32_t nxt = (cur + (((uint32_t)hlen + 4 + 3) & ~3u)) & 0x1FFFu;
    rx_advance(nxt);
    return dlen;
}

int rtl8139_probe(struct pci_dev *d) {
    if (!pci_find_rtl(d)) {
        return 0;
    }
    return rtl8139_init(d);
}

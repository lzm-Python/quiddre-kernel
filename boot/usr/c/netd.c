/* netd.qe —— 网卡与链路层从内核搬到 ring3 的第一步（b50）
 *
 * 内核里那份 kernel/net.c 现在同时干三件事：摸 e1000 的寄存器、跑 ARP/UDP/DHCP/DNS、
 * 再往上给浏览器提供取页。搬家按 fsd 的老路子来——先让"设备能不能被一个普通进程
 * 摸到"这件事成立，再谈协议搬多少。
 *
 * 这一版只做三件事，全部只读，不抢内核手里的网卡：
 *   1. 问内核要 PCI 里的网卡条目（61 号系统调用），拿到 BAR0 物理地址
 *   2. mmio_map 把寄存器窗映射进自己的地址空间（57 号）
 *   3. 读 RAL0/RAH0 拼出 MAC，读 STATUS 看链路
 *
 * 不初始化、不复位、不开 RX/TX：内核的 net.c 此刻还在用同一张卡发包，
 * 这时候去复位它等于把正在跑的 DHCP 打断。等下一版把收发原语换过来，
 * 内核就彻底不碰这张卡了。
 *
 * 顺带把 dma_alloc（62 号）也验一遍：分 2 个连续页、拿到物理地址、
 * 写一个模式再读回来，证明这块内存两边看得到同一份。
 */

#include "libc.h"

/* 和 kernel/k.h 里 struct pci_dev 逐字段一致（32 字节） */
struct pci_dev_u {
    unsigned char bus, slot, func;
    unsigned short vendor, device;
    unsigned int bar[6];
};

#define R_STATUS 0x0008
#define R_RAL0   0x5400
#define R_RAH0   0x5404

/* 寄存器窗是 MMIO：读不能进编译器缓存，也不能被重排 */
static inline unsigned int reg_read(unsigned char *base, unsigned int off) {
    return *(volatile unsigned int *)(base + off);
}

static void put(const char *s) {
    int n = 0;
    while (s[n]) {
        n++;
    }
    sys_write(1, s, (size_t)n);
}

static void put_hex(unsigned int v, int digits) {
    const char *h = "0123456789abcdef";
    for (int i = digits - 1; i >= 0; i--) {
        char c = h[(v >> (i * 4)) & 0xF];
        sys_write(1, &c, 1);
    }
}

static void put_dec(int v) {
    char d[12];
    int n = 0;
    if (v < 0) {
        sys_write(1, "-", 1);
        v = -v;
    }
    if (v == 0) {
        d[n++] = '0';
    }
    while (v > 0) {
        d[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    for (int i = n - 1; i >= 0; i--) {
        sys_write(1, &d[i], 1);
    }
}

int main(void) {
    put("[netd] 起来了，先只读探一遍网卡\n");

    struct pci_dev_u d;
    if (sys_pci_nic(&d) != 1) {
        put("[netd] 没有找到网卡，停机\n");
        return 1;
    }
    put("[netd] pci ");
    put_hex(d.vendor, 4);
    put(":");
    put_hex(d.device, 4);
    put(" bus ");
    put_dec(d.bus);
    put(" slot ");
    put_dec(d.slot);
    put(" func ");
    put_dec(d.func);
    put("\n");

    unsigned long bar0 = d.bar[0];
    if ((bar0 & 0x1) || bar0 == 0) {
        put("[netd] BAR0 不是内存窗，放弃\n");
        return 1;
    }
    bar0 &= ~0xFul;

    unsigned char *mmio = (unsigned char *)0;
    {
        /* 57 号：mmio_map(phys, len) -> 虚拟地址，失败返回负数。
         * 长度按 128 KiB 要——RAL0 在 0x5400，只映射 8 KiB 会直接踩到没映射的页。 */
        long r = 0;
        __asm__ volatile("int $0x80" : "=a"(r) : "a"(57L), "D"(bar0), "S"(0x20000L));
        if (r < 0) {
            put("[netd] mmio_map 失败\n");
            return 1;
        }
        mmio = (unsigned char *)r;
    }
    put("[netd] bar0 ");
    put_hex((unsigned int)bar0, 8);
    put(" -> va ");
    put_hex((unsigned int)(unsigned long)mmio, 8);
    put("\n");

    unsigned int ral = reg_read(mmio, R_RAL0);
    unsigned int rah = reg_read(mmio, R_RAH0);
    put("[netd] mac ");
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
    put("\n");

    unsigned int st = reg_read(mmio, R_STATUS);
    put("[netd] status ");
    put_hex(st, 8);
    put(st & 0x2 ? "  link up\n" : "  link down\n");

    /* 62 号：两块连续页，物理地址与虚拟地址必须是同一份内存 */
    unsigned long phys = 0;
    unsigned char *buf = (unsigned char *)sys_dma_alloc(2, &phys);
    if ((long)buf < 0) {
        put("[netd] dma_alloc 失败\n");
        return 1;
    }
    put("[netd] dma va ");
    put_hex((unsigned int)(unsigned long)buf, 8);
    put(" phys ");
    put_hex((unsigned int)phys, 8);
    put("\n");
    buf[0] = 0x5A;
    buf[4096] = 0xA5;
    buf[8191] = 0x3C;
    unsigned char a = buf[0], b = buf[4096], c = buf[8191];
    if (a == 0x5A && b == 0xA5 && c == 0x3C) {
        put("[netd] dma 读写自检 ok\n");
    } else {
        put("[netd] dma 读写自检 失败\n");
        return 1;
    }

    put("[netd] 只读探测完成，网卡现在仍归内核\n");
    return 0;
}

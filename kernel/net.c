/* QK 0.3 第三版内核网络层：只剩门面
 *
 * b145 起内核不再链接 TCP；b146 再把内核自己的 e1000/8139 驱动、ARP、DHCP、
 * DNS、UDP、ICMP 全数删掉。网卡寄存器、协议状态、IP 地址这些统统归 netd.qe，
 * 内核这边只做三件事：把 netd 拉起来、问一次 MAC/链路、把上层要的东西转过去。
 *
 * 这样做的代价是"netd 起不来就没网"，但那是明确的失败，不会再出现两套实现
 * 一明一暗地各跑一半。
 */
#include "k.h"
#include "../include/qknet.h"

static int g_state;                  /* 0 未试 / 2 起不来 / 1 就绪（走 netd） */
static uint8_t g_mac[6];
static uint8_t g_ip[4], g_mask[4], g_gw[4], g_dns[4];
static int g_link;

static void mc(void *d, const void *s, int n) {
    uint8_t *a = (uint8_t *)d;
    const uint8_t *b = (const uint8_t *)s;
    for (int i = 0; i < n; i++) {
        a[i] = b[i];
    }
}

int net_init(void) {
    if (g_state) {
        return g_state == 1;
    }
    g_state = 2;
    if (net_service_start() != 0) {
        kprintf("[net] netd 起不来，内核不再自带协议栈\n");
        return 0;
    }
    unsigned char mac[6];
    int link = 0;
    if (net_service_info(mac, &link) != 0) {
        kprintf("[netc] netd 起来了但没答身份\n");
        return 0;
    }
    mc(g_mac, mac, 6);
    g_link = link;
    g_state = 1;
    kprintf("[net] up (netd): mac %02x:%02x:%02x:%02x:%02x:%02x link=%d\n",
            g_mac[0], g_mac[1], g_mac[2], g_mac[3], g_mac[4], g_mac[5], g_link);
    return 1;
}

int net_ready(void) { return g_state == 1; }
int net_local_nic(void) { return g_state == 1 ? 3 : 0; }
int net_link_up(void) { return g_link; }
void net_get_mac(uint8_t mac[6]) { mc(mac, g_mac, 6); }
void net_get_ip(uint8_t ip[4]) { mc(ip, g_ip, 4); }
void net_get_mask(uint8_t mask[4]) { mc(mask, g_mask, 4); }
void net_get_gw(uint8_t gw[4]) { mc(gw, g_gw, 4); }
void net_get_dns(uint8_t dns[4]) { mc(dns, g_dns, 4); }

/* 收发计数改成读环的账本——内核已经不发不收帧了，数字照样有 */
uint64_t net_rx_frames(void) { return netring_pushed(); }
uint64_t net_tx_frames(void) { return netring_pushed(); }

/* 开机自检：只验证 netd 这条路通不通，协议本身不在这边 */
void net_task(void) {
    if (!net_init()) {
        kprintf("[net] stack not started\n");
        sched_exit();
    }
    for (int i = 0; i < 20 && !net_link_up(); i++) {
        sched_sleep(100);
    }

    struct qk_netipinfo info;
    if (net_service_dhcp(&info) == 0) {
        mc(g_ip, info.ip, 4);
        mc(g_mask, info.mask, 4);
        mc(g_gw, info.gw, 4);
        mc(g_dns, info.dns, 4);
        kprintf("[net] addr %u.%u.%u.%u/%u.%u.%u.%u gw %u.%u.%u.%u dns %u.%u.%u.%u\n",
                g_ip[0], g_ip[1], g_ip[2], g_ip[3],
                g_mask[0], g_mask[1], g_mask[2], g_mask[3],
                g_gw[0], g_gw[1], g_gw[2], g_gw[3],
                g_dns[0], g_dns[1], g_dns[2], g_dns[3]);
    } else {
        kprintf("[net] dhcp (netd) failed\n");
        sched_exit();
    }

    if (net_service_ping(g_gw, 1)) {
        kprintf("[net] ping gw ok\n");
    } else {
        kprintf("[net] ping gw failed\n");
    }

    uint8_t ip[4];
    if (net_service_dns("example.com", ip) == 0) {
        kprintf("[net] dns example.com = %u.%u.%u.%u\n", ip[0], ip[1], ip[2], ip[3]);
    } else {
        kprintf("[net] dns example.com failed\n");
    }
    tls_service_start();
    kprintf("[net] ring: pushed=%u dropped=%u slept=%u woken=%u polls=%u irq=%u(line %d) at %llu ms\n",
            netring_pushed(), netring_dropped(), netring_slept(), netring_woken(),
            netring_polls(), netirq_count(), netirq_line(), (unsigned long long)timer_ticks());
    sched_exit();
}

/* QK 网络服务协议（公共头）
 *
 * 网卡从 ring0 搬到 ring3 之后，内核不再摸 e1000 的寄存器。内核的 ARP/UDP/TCP
 * 这些协议层还在原地，它们需要"发一帧、取一帧"两个原语——这两个原语现在是
 * 向 netd.qe 发的请求。
 *
 * 一份结构，内核侧客户端（kernel/netcli.c）与 netd.qe 共用，
 * 形状照 include/qkfs.h 那套来：定长头 + 变长体，布局编译期卡死。
 */
#ifndef QK_QKNET_H
#define QK_QKNET_H

#include <stdint.h>

struct qk_netreq {
    unsigned int op;
    unsigned int len;     /* SEND 时是帧长；RECV 时填 0 */
};

struct qk_netrep {
    int status;           /* 0 成功；-3 没链路；-4 没有帧（RECV 空转） */
    unsigned int len;     /* 实际帧长 */
};

/* netd 启动完成后主动告诉内核自己的身份，挂在服务名前缀 "netd.info" 上，
 * 内核连上去读一次就拿到 MAC 与链路状态。 */
struct qk_netinfo {
    unsigned char mac[6];
    unsigned char link;
    unsigned char pad[1];
};

/* DHCP 拿到的四元组（b52）：内核自己不再发 DHCP，问 netd 要结果 */
struct qk_netipinfo {
    unsigned char ip[4];
    unsigned char mask[4];
    unsigned char gw[4];
    unsigned char dns[4];
};

#define QK_NET_MAX 1514
#define QK_NET_SVC_REQ "netd.req"
#define QK_NET_SVC_REP "netd.rp"
#define QK_NET_SVC_INFO "netd.info"

enum {
    QK_NET_SEND = 1,   /* 收一帧原始以太网帧去发 */
    QK_NET_RECV = 2,   /* 取一帧进来的原始帧 */
    QK_NET_INFO = 3,   /* 身份：MAC + 链路 */
    QK_NET_ARP  = 4,   /* 体入 ip[4]，体出 mac[6] */
    QK_NET_DHCP = 5,   /* 无体入，体出 qk_netipinfo */
    QK_NET_DNS  = 6,   /* 体入域名串，体出 ip[4] */
    QK_NET_PING = 7,   /* 体入 {ip[4], seq[2]}，status 0 = 有回包 */
    QK_NET_TCP_OPEN = 8,  /* 体入 {ip[4], port[2], 2 保留}，体出 conn[4] */
    QK_NET_TCP_SEND = 9,  /* 体入 conn[4] + 负载，status 0 = 整段发完 */
    QK_NET_TCP_RECV = 10, /* 体入 {conn[4], timeout_ms[4]}，体出数据；-9 = 超时，len 0 = 对端关了 */
    QK_NET_TCP_CLOSE = 11, /* 体入 conn[4] */
    QK_NET_TCP_STAT = 12   /* b65：无体入，体出 {rounds[4], slow[4]}，TCP 状态机的 recv 计数 */
};

_Static_assert(sizeof(struct qk_netreq) == 8, "qk_netreq 必须是 8 字节");
_Static_assert(sizeof(struct qk_netrep) == 8, "qk_netrep 必须是 8 字节");
_Static_assert(sizeof(struct qk_netinfo) == 8, "qk_netinfo 必须是 8 字节");
_Static_assert(sizeof(struct qk_netipinfo) == 16, "qk_netipinfo 必须是 16 字节");


/* QK 0.3：ring3 也能直接用 netd 的套接字。
 * 内核这边只做一次转发（net_call），不再替用户态拼 TCP。
 * 一个结构传进来，省得占五六个参数槽。 */
struct qk_netcall {
    uint64_t op;
    uint64_t in_uva;
    uint64_t len;
    uint64_t out_uva;
    uint64_t omax;
    uint64_t ms;
};

#define QK_NETCALL_IN_MAX  4096   /* 用户侧单次请求体上限 */
#define QK_NETCALL_OUT_MAX 16384  /* 用户侧单次答复体上限 */

#endif /* QK_QKNET_H */

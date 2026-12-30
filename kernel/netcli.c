/* QK 0.2 第三十四批：网络服务的核内侧客户端
 *
 * 网卡搬去 netd.qe 之后，内核只剩协议层（ARP/UDP/DHCP/DNS/TCP/TLS）。
 * 它们需要"发一帧、取一帧"两个原语，这一份就是那两个原语的服务端对接。
 *
 * 管道交付方式照 fsd 的老规矩来：内核建两条管道、把 fd 3（读请求）与 fd 4
 * （写答复）塞给 netd 任务。不走名字服务，是因为内核上下文里没有"连接"这一步，
 * 直接握着 pipe 指针最省事。
 */

#include "k.h"
#include "io.h"
#include "../include/qknet.h"
#include "../include/qknetring.h"

extern char _binary_netd_qe_start[];
extern char _binary_netd_qe_end[];

static struct pipe *g_req;
static struct pipe *g_rep;
static int g_ready;
static uint8_t g_rx[4096];
static uint32_t g_rx_len;

static void rx_reset(void) { g_rx_len = 0; }

/* 头和体可能被一次 pipe_read 一起吞进 g_rx，取体时必须先把 g_rx 剩下的吐出来 */
static int rx_pull(uint8_t *out, uint32_t want) {
    uint32_t got = 0;
    while (got < want && got < g_rx_len) {
        out[got] = g_rx[got];
        got++;
    }
    if (got) {
        for (uint32_t i = got; i < g_rx_len; i++) {
            g_rx[i - got] = g_rx[i];
        }
        g_rx_len -= got;
    }
    return (int)got;
}

static int rx_take(struct qk_netrep *out) {
    if (g_rx_len < sizeof(struct qk_netrep)) {
        return 0;
    }
    for (unsigned i = 0; i < sizeof(struct qk_netrep); i++) {
        ((uint8_t *)out)[i] = g_rx[i];
    }
    for (uint32_t i = sizeof(struct qk_netrep); i < g_rx_len; i++) {
        g_rx[i - sizeof(struct qk_netrep)] = g_rx[i];
    }
    g_rx_len -= sizeof(struct qk_netrep);
    return 1;
}

/* 内核上下文里的等待：开中断 hlt，让 netd 与定时器都能跑 */
static int g_wait_cap = 4000;

static int net_wait(struct qk_netrep *rep) {
    uint64_t start = timer_ticks();
    for (;;) {
        if (rx_take(rep)) {
            return 0;
        }
        int n = pipe_read(g_rep, g_rx + g_rx_len, sizeof(g_rx) - g_rx_len);
        if (n > 0) {
            g_rx_len += (uint32_t)n;
            continue;
        }
        if (timer_ticks() - start > (uint64_t)g_wait_cap) {
            kprintf("[netc] netd timeout\n");
            return -1;
        }
        __asm__ volatile("sti; hlt" : : : "memory");
    }
}

/* b56：netd 只有一条请求管道和一条答复管道，谁都能往里写。
 * 开机时 net_task 在跑 DHCP，浏览器同时在取首页——两条请求交错，
 * 答复就会串台：A 拿到 B 的答复，B 永远等不到，答复管道越堆越满，
 * netd 最后阻塞在写答复上，整个网络服务停摆（表现为 netd 一整天
 * 不进空闲、pushed 只有 2 帧、所有 connect timeout）。
 * 所以这里加一把内核锁，同一时刻只允许一个任务跟 netd 说话。 */
static volatile int g_net_lock;

static void net_lock(void) {
    uint64_t t0 = timer_ticks();
    while (g_net_lock) {
        if (timer_ticks() - t0 > 10000) {
            break; /* 保险丝：万一有人拿了锁再没放，别把整个网络卡死 */
        }
        sched_sleep(1);
    }
    g_net_lock = 1;
}

static void net_unlock(void) { g_net_lock = 0; }

static int net_call_locked(unsigned op, const uint8_t *in, unsigned len, uint8_t *out, int omax) {
    if (!g_ready) {
        return -1;
    }
    struct qk_netreq q;
    q.op = op;
    q.len = len;
    rx_reset();
    int wrote = 0;
    const uint8_t *qbytes = (const uint8_t *)&q;
    uint64_t start = timer_ticks();
    while (wrote < (int)sizeof(q)) {
        int n = pipe_write(g_req, qbytes + wrote, sizeof(q) - wrote);
        if (n > 0) {
            wrote += n;
            continue;
        }
        if (timer_ticks() - start > 4000) {
            return -2;
        }
        __asm__ volatile("sti; hlt" : : : "memory");
    }
    if (in && len) {
        unsigned done = 0;
        while (done < len) {
            int n = pipe_write(g_req, in + done, len - done);
            if (n > 0) {
                done += (unsigned)n;
                continue;
            }
            if (timer_ticks() - start > 4000) {
                return -2;
            }
            __asm__ volatile("sti; hlt" : : : "memory");
        }
    }
    /* b57：请求已经整份躺进管道了，把可能正睡在环通道上的 netd 拍醒。
     * 不叫的话它要等保险丝到点才看见请求，一次取页就白搭几十毫秒。 */
    sched_wake(netring_chan());
    struct qk_netrep rep;
    if (net_wait(&rep) != 0) {
        return -3;
    }
    if (rep.status < 0) {
        return rep.status;
    }
    if (out && rep.len && omax > 0) {
        int want = (int)rep.len < omax ? (int)rep.len : omax;
        int got = rx_pull(out, (uint32_t)want);
        while (got < want) {
            int n = pipe_read(g_rep, out + got, (uint32_t)(want - got));
            if (n > 0) {
                got += n;
                continue;
            }
            if (timer_ticks() - start > 4000) {
                return -3;
            }
            __asm__ volatile("sti; hlt" : : : "memory");
        }
    }
    return (int)rep.len;
}

/* b59：TCP 搬进 netd 之后，一次取页里最长的等待是"等对端回数据"，
 * 4 s 的固定上限会被合法的长响应顶破（慢站点 + 停等发送）。
 * 这条入口让调用方自己报一个上限，其余路径仍是 4 s。 */
int net_call_ms(unsigned op, const uint8_t *in, unsigned len, uint8_t *out, int omax, int ms) {
    net_lock();
    int saved = g_wait_cap;
    if (ms > 0) {
        g_wait_cap = ms;
    }
    int rc = net_call_locked(op, in, len, out, omax);
    g_wait_cap = saved;
    net_unlock();
    return rc;
}

static int net_call(unsigned op, const uint8_t *in, unsigned len, uint8_t *out, int omax) {
    net_lock();
    int rc = net_call_locked(op, in, len, out, omax);
    net_unlock();
    return rc;
}

int net_service_start(void) {
    uint64_t blob_len = (uint64_t)(_binary_netd_qe_end - _binary_netd_qe_start);
    if (blob_len < 64) {
        kprintf("[netc] no embedded netd.qe\n");
        return -1;
    }
    netring_setup();   /* b54：先建环，netd 起来之后自己来挂 */

    g_req = pipe_create();
    pipe_add_writer(g_req);
    pipe_add_reader(g_req);
    g_rep = pipe_create();
    pipe_add_writer(g_rep);
    pipe_add_reader(g_rep);

    uint64_t pml4 = 0;
    int t = elf_load_blob_hold("netd", (const uint8_t *)_binary_netd_qe_start, blob_len, &pml4, 1);
    if (t < 0) {
        kprintf("[netc] cannot load netd.qe\n");
        return -1;
    }
    kfile_give_pipe_at(g_req, 0, t, 3);   /* fd 3 读请求 */
    kfile_set_nonblock_task(t, 3, 1);     /* 交接完就锁死非阻塞，别让 netd 抢在前面设 */
    kfile_give_pipe_at(g_rep, 1, t, 4);   /* fd 4 写答复 */
    sched_go(t);        /* fd 3/4 安置好了，放 netd 去跑 */
    netirq_install();   /* b57：网卡中断挂上，netd 不用空转 */
    kprintf("[netc] netd.qe running as task %d\n", t);

    g_ready = 1;
    return 0;
}

/* 问一次 MAC 与链路。netd 会用 rep.len = sizeof(qk_netinfo) 回一段身份。 */
int net_service_info(unsigned char mac[6], int *link) {
    struct qk_netinfo info;
    int rc = net_call(QK_NET_INFO, 0, 0, (uint8_t *)&info, (int)sizeof(info));
    if (rc <= 0) {
        kprintf("[netc] netd did not answer info (rc %d)\n", rc);
        return -1;
    }
    if (mac) {
        for (int i = 0; i < 6; i++) {
            mac[i] = info.mac[i];
        }
    }
    if (link) {
        *link = info.link ? 1 : 0;
    }
    return 0;
}

int net_service_send(const uint8_t *frame, int len) {
    if (len <= 0 || len > QK_NET_MAX) {
        return -2;
    }
    return net_call(QK_NET_SEND, frame, (unsigned)len, 0, 0);
}

/* b52：ARP / DHCP / DNS / PING 四件事跟着协议层一起进 netd，
 * 内核只留请求与答复，不再维护 ARP 表、DHCP 事务号、DNS 事务号。 */
int net_service_arp(const unsigned char ip[4], unsigned char mac[6]) {
    int rc = net_call(QK_NET_ARP, ip, 4, mac, 6);
    return rc == 6 ? 0 : -1;
}

int net_service_dhcp(struct qk_netipinfo *out) {
    int rc = net_call(QK_NET_DHCP, 0, 0, (uint8_t *)out, (int)sizeof(*out));
    return rc == (int)sizeof(*out) ? 0 : -1;
}

int net_service_dns(const char *name, unsigned char ip[4]) {
    unsigned len = 0;
    while (name[len]) len++;
    if (len == 0 || len > 127) {
        return -2;
    }
    /* b150：netd 那边最多问三台解析器（每台 2 发 × 1200 ms），
     * 4 s 的老上限会让"第二台才答"被误判成超时，这里按 9 s 结账。 */
    int rc = net_call_ms(QK_NET_DNS, (const uint8_t *)name, len, ip, 4, 9000);
    return rc == 4 ? 0 : -1;
}

int net_service_ping(const unsigned char ip[4], int seq) {
    uint8_t body[6];
    for (int i = 0; i < 4; i++) {
        body[i] = ip[i];
    }
    body[4] = (uint8_t)(seq >> 8);
    body[5] = (uint8_t)seq;
    return net_call(QK_NET_PING, body, 6, 0, 0) == 0 ? 1 : 0;
}

/* 返回帧长；0 = 这一轮没帧；负数 = 出错
 * b54：优先从共享环拿（netd 主动推），环空再退回老的"问一次"路径。 */
int net_service_recv(uint8_t *out, int max) {
    if (netring_ready()) {
        int n = netring_pop(out, max);
        if (n > 0) {
            return n;
        }
        return 0;
    }
    return net_call(QK_NET_RECV, 0, 0, out, max);
}

int net_service_ready(void) { return g_ready; }

/* QK 0.2 第四十二批：TCP 在 ring3 跑，内核这边只剩一层皮
 *
 * 状态机整体搬去 netd.qe（kernel/qktcp.c，内核与 netd 共用同一份源码）。
 * 内核不再持有 TCP 连接表，也不再处理 TCP 段；这里只留：
 *   - 给 tls.c / proc.c 用的同名 API（tcp_connect / tcp_send / tcp_recv / tcp_close），
 *     一律翻译成 QK_NET_TCP_* 请求发给 netd；
 *   - 内核自检用的 http_get（走同一套 API，验证"ring3 里的 TCP 真能取回网页"）。
 *
 * 请求体的形状（都走 qk_netreq 的 len 字段定长，不另设头）：
 *   OPEN   体入 8 字节 {ip[4], port(小端 2), 2 字节保留}，体出 4 字节 conn
 *   SEND   体入 4 字节 conn + 负载
 *   RECV   体入 8 字节 {conn, timeout_ms}，体出数据；status -9 = 超时，len 0 = 对端关了
 *   CLOSE  体入 4 字节 conn
 */

#include "k.h"

extern void net_wait(uint64_t ms); /* net.c：抽干环再等一觉（netcli 里同名的是静态函数，不共用声明） */
#include "io.h"
#include "../include/qknet.h"
#include "../include/qktcp.h"

extern int qktcp_trace;

int net_call_ms(unsigned op, const uint8_t *in, unsigned len, uint8_t *out, int omax, int ms);

/* ---------- b60：two paths 一份 API ----------
 * 网卡在 netd（g_nic=3）时，TCP 走 QK_NET_TCP_* 请求；
 * 退回内核自带驱动（g_nic=1/2）时，本进程里这份 qktcp 状态机自己收自己发。
 * 两条路共用 include/qktcp.h 的实现，上层（tls.c、取页）一个字都不用改。 */
static int g_tcp_local;

static int k_ip_send(const uint8_t dip[4], uint8_t proto, const void *pl, int n) {
    return net_ip_send(dip, proto, pl, n);
}

static void k_get_ip(uint8_t ip[4]) { net_get_ip(ip); }

static uint64_t k_now_ms(void) { return timer_ticks(); }

static void k_wait_ms(int ms) { net_wait((uint64_t)(ms > 0 ? ms : 1)); }

static void k_log(const char *s) { kprintf("%s", s); }

void tcp_local_init(void) {
    struct qktcp_ops ops;
    ops.ip_send = k_ip_send;
    ops.get_ip = k_get_ip;
    ops.now_ms = k_now_ms;
    ops.wait_ms = k_wait_ms;
    ops.log = k_log;
    qktcp_init(&ops);
    extern int qktcp_trace;
    qktcp_trace = 0;  /* 要看每次 recv 转几轮就改 1（会拖慢串口，别长开） */
    g_tcp_local = 1;
    kprintf("[tcp] 内核自带 TCP 状态机已打开（网卡在自带驱动那边）\n");
}

int tcp_connect(const uint8_t ip[4], uint16_t port, uint32_t timeout_ms) {
    if (!net_ready()) {
        return -1;
    }
    if (g_tcp_local) {
        int c = qktcp_connect(ip, port, (int)timeout_ms);
        if (c >= 0) {
            kprintf("[tcp] connected %u.%u.%u.%u:%u conn=%d (local)\n", ip[0], ip[1], ip[2],
                    ip[3], (unsigned)port, c);
        }
        return c;
    }
    uint8_t in[8];
    uint8_t out[4];
    for (int i = 0; i < 4; i++) {
        in[i] = ip[i];
    }
    in[4] = (uint8_t)(port >> 8);      /* 网络字节序，跟 netd 里的 rd16 对齐 */
    in[5] = (uint8_t)(port & 0xFF);
    in[6] = 0;
    in[7] = 0;
    int rc = net_call_ms(QK_NET_TCP_OPEN, in, 8, out, 4, (int)timeout_ms + 800);
    if (rc < 0) {
        kprintf("[tcp] connect failed (rc %d)\n", rc);
        return -1;
    }
    int conn = (int)out[0];
    kprintf("[tcp] connected %u.%u.%u.%u:%u conn=%d\n", ip[0], ip[1], ip[2], ip[3],
            (unsigned)port, conn);
    return conn;
}

int tcp_send(int idx, const void *buf, int len) {
    if (idx < 0 || len <= 0) {
        return -1;
    }
    if (g_tcp_local) {
        return qktcp_send(idx, buf, len);
    }
    static uint8_t body[4 + QK_TCP_MSS];
    if (len > QK_TCP_MSS) {
        return -1;
    }
    body[0] = (uint8_t)idx;
    body[1] = 0;
    body[2] = 0;
    body[3] = 0;
    const uint8_t *p = (const uint8_t *)buf;
    for (int i = 0; i < len; i++) {
        body[4 + i] = p[i];
    }
    uint8_t out[4];
    int rc = net_call_ms(QK_NET_TCP_SEND, body, (unsigned)(4 + len), out, 4, 6000);
    if (rc < 0) {
        return -1;
    }
    return len;
}

int tcp_recv(int idx, void *buf, int cap, uint32_t timeout_ms) {
    if (idx < 0 || cap <= 0) {
        return -1;
    }
    if (g_tcp_local) {
        return qktcp_recv(idx, buf, cap, (int)timeout_ms);
    }
    if (cap > QK_TCP_SEG_MAX) {
        cap = QK_TCP_SEG_MAX;
    }
    uint8_t in[8];
    in[0] = (uint8_t)idx;
    in[1] = 0;
    in[2] = 0;
    in[3] = 0;
    /* 超时按大端摆，跟 netd 里的 rd32 对齐 */
    in[4] = (uint8_t)((timeout_ms >> 24) & 0xFF);
    in[5] = (uint8_t)((timeout_ms >> 16) & 0xFF);
    in[6] = (uint8_t)((timeout_ms >> 8) & 0xFF);
    in[7] = (uint8_t)(timeout_ms & 0xFF);
    int rc = net_call_ms(QK_NET_TCP_RECV, in, 8, (uint8_t *)buf, cap, (int)timeout_ms + 500);
    if (rc == -9) {
        return QK_TCP_TIMEOUT;
    }
    if (rc < 0) {
        return -1;
    }
    return rc; /* 0 = 对端关了 */
}

int tcp_close(int idx) {
    if (idx < 0) {
        return -1;
    }
    if (g_tcp_local) {
        return qktcp_close(idx);
    }
    uint8_t in[4];
    uint8_t out[4];
    in[0] = (uint8_t)idx;
    in[1] = 0;
    in[2] = 0;
    in[3] = 0;
    net_call_ms(QK_NET_TCP_CLOSE, in, 4, out, 4, 4000);
    return 0;
}

/* b59：连接表在 netd 里，内核没有本地状态可报。
 * 这两个查询只给 tls.c 判断"对端是不是已经关了"，保守口径就够：
 * 对端关没关以 recv 返回 0 为准，这里一律报"没关 / 状态未知"。 */
/* b60：74 号（ring3 net_call）在内核自带驱动模式下的落点。
 * tlsd.qe 只认 QK_NET_TCP_* 那一套请求体，这里原样翻译成本地 qktcp，
 * 于是"网卡在 netd"和"网卡在内核"两种机器上，ring3 的取页代码一个字都不用改。 */
int tcp_user_bridge(unsigned op, const unsigned char *in, unsigned len,
                    unsigned char *out, int omax, int timeout_ms) {
    switch (op) {
    case QK_NET_TCP_OPEN: {
        if (len < 8) {
            return -22;
        }
        uint16_t port = (uint16_t)((in[4] << 8) | in[5]);
        int c = qktcp_connect(in, port, timeout_ms > 0 ? (uint32_t)timeout_ms : 4000u);
        if (c < 0) {
            return -1;
        }
        if (omax < 4) {
            return -22;
        }
        out[0] = (unsigned char)c;
        out[1] = 0;
        out[2] = 0;
        out[3] = 0;
        return 4;
    }
    case QK_NET_TCP_SEND: {
        if (len < 1) {
            return -22;
        }
        int c = (int)in[0];
        int n = qktcp_send(c, in + 4, (int)len - 4);
        return n == (int)len - 4 ? 0 : -1;
    }
    case QK_NET_TCP_RECV: {
        if (len < 8) {
            return -22;
        }
        int c = (int)in[0];
        unsigned to = ((unsigned)in[4] << 24) | ((unsigned)in[5] << 16) |
                      ((unsigned)in[6] << 8) | (unsigned)in[7];
        int n = qktcp_recv(c, out, omax, (int)to);
        if (n == QK_TCP_TIMEOUT) {
            return -9;
        }
        if (n < 0) {
            return -1;
        }
        return n;
    }
    case QK_NET_TCP_CLOSE: {
        if (len < 1) {
            return -22;
        }
        qktcp_close((int)in[0]);
        return 0;
    }
    /* b61：netd 不在的时候，DNS 也得有人接。tlsd 取页第一步就是查域名，
     * 以前这一段一律 -95，退化机器上 TLS 连门都进不去。 */
    case QK_NET_DNS: {
        if (len < 1 || len > 255) {
            return -22;
        }
        char name[256];
        for (unsigned i = 0; i < len; i++) {
            name[i] = (char)in[i];
        }
        name[len] = 0;
        unsigned char ip[4] = {0, 0, 0, 0};
        uint32_t to = timeout_ms > 0 ? (uint32_t)timeout_ms : 4000u;
        if (net_resolve(name, ip, to) == 0) {  /* net_resolve 约定：1 成功、0 失败 */
            return -1;
        }
        if (omax < 4) {
            return -22;
        }
        for (int i = 0; i < 4; i++) {
            out[i] = ip[i];
        }
        return 4;
    }
    case QK_NET_PING: {
        if (len < 4) {
            return -22;
        }
        int seq = len >= 6 ? (int)in[4] : 1;
        uint32_t to = timeout_ms > 0 ? (uint32_t)timeout_ms : 2000u;
        return net_ping(in, seq, to) == 0 ? 0 : -1;
    }
    case QK_NET_TCP_STAT: {
        /* 本地这份状态机的 recv 计数 */
        extern unsigned long qktcp_recv_rounds;
        extern unsigned long qktcp_recv_slow;
        if (omax < 8) {
            return -22;
        }
        uint32_t r = (uint32_t)qktcp_recv_rounds;
        uint32_t s = (uint32_t)qktcp_recv_slow;
        for (int i = 0; i < 4; i++) {
            out[i] = (unsigned char)((r >> (8 * i)) & 0xFF);
            out[4 + i] = (unsigned char)((s >> (8 * i)) & 0xFF);
        }
        return 8;
    }
    default:
        return -95;
    }
}

int tcp_state(int idx) { return g_tcp_local ? qktcp_state(idx) : -1; }

int tcp_peer_closed(int idx) { return g_tcp_local ? qktcp_peer_closed(idx) : 0; }

/* ---------- HTTP 自检：证明这条路真的能取回网页 ---------- */
/* b43：明文取页也交给 ring3 用，不再只给自检 */
int http_get(const char *host, const char *path, char *out, int cap) {
    uint8_t ip[4];
    if (!net_resolve(host, ip, 3000)) {
        kprintf("[http] dns failed for %s\n", host);
        return -1;
    }
    int c = tcp_connect(ip, 80, 4000);
    if (c < 0) {
        kprintf("[http] connect failed\n");
        return -1;
    }
    char req[256];
    int n = 0;
    const char *a = "GET ";
    const char *b = " HTTP/1.0\r\nHost: ";
    const char *d = "\r\nUser-Agent: qk/0.2\r\nAccept-Encoding: gzip\r\nConnection: close\r\n\r\n";
    for (int i = 0; a[i] && n < 250; i++) {
        req[n++] = a[i];
    }
    for (int i = 0; path[i] && n < 250; i++) {
        req[n++] = path[i];
    }
    for (int i = 0; b[i] && n < 250; i++) {
        req[n++] = b[i];
    }
    for (int i = 0; host[i] && n < 250; i++) {
        req[n++] = host[i];
    }
    for (int i = 0; d[i] && n < 250; i++) {
        req[n++] = d[i];
    }
    if (tcp_send(c, req, n) != n) {
        kprintf("[http] request send failed\n");
        tcp_close(c);
        return -1;
    }
    int total = 0;
    for (;;) {
        if (total >= cap - 1) {
            break;
        }
        int got = tcp_recv(c, out + total, cap - 1 - total, 3000);
        if (got <= 0) {
            break;
        }
        total += got;
    }
    out[total] = 0;
    tcp_close(c);
    return total;
}

static int line_starts(const char *s, int n, const char *prefix) {
    for (int i = 0; prefix[i]; i++) {
        if (i >= n || s[i] != prefix[i]) {
            return 0;
        }
    }
    return 1;
}

void tcp_selftest(void) {
    static char page[8192];
    if (!net_ready()) {
        return;
    }
    int n = http_get("example.com", "/", page, sizeof(page));
    if (n <= 0) {
        kprintf("[http] example.com failed\n");
        return;
    }
    int eol = 0;
    while (eol < n && page[eol] != '\r' && page[eol] != '\n') {
        eol++;
    }
    kprintf("[http] example.com %d bytes, status: ", n);
    for (int i = 0; i < eol && i < 40; i++) {
        kputc(page[i]);
    }
    kprintf("\n");
    int body = 0;
    for (int i = 0; i + 3 < n; i++) {
        if (page[i] == '\r' && page[i + 1] == '\n' && page[i + 2] == '\r' && page[i + 3] == '\n') {
            body = i + 4;
            break;
        }
    }
    if (body && line_starts(page, n, "HTTP/1.")) {
        kprintf("[http] body starts: ");
        for (int i = body; i < n && i < body + 60; i++) {
            char ch = page[i];
            kputc(ch == '\r' || ch == '\n' ? ' ' : ch);
        }
        kprintf("\n");
    }
}

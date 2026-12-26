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
#include "io.h"
#include "../include/qknet.h"
#include "../include/qktcp.h"

int net_call_ms(unsigned op, const uint8_t *in, unsigned len, uint8_t *out, int omax, int ms);

int tcp_connect(const uint8_t ip[4], uint16_t port, uint32_t timeout_ms) {
    if (!net_ready()) {
        return -1;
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
int tcp_state(int idx) { (void)idx; return -1; }

int tcp_peer_closed(int idx) { (void)idx; return 0; }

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

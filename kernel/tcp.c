#include "k.h"
#include "io.h"

/* 第二十二批：TCP。
 *
 * 只写浏览器用得上的那一半：主动连接、按序发送、收序到达、立刻 ACK、超时重传、四次挥手的前半。
 * 不做拥塞控制、不做窗口缩放、不做 SACK、不做乱序重组——乱序段直接丢，让对端重传，
 * 在局域网和 QEMU slirp 上这是够用的；真上了丢包链路再补。
 *
 * 发送是"一段一确认"（停等）：简单、好验证，代价是吞吐被 RTT 掐住。
 * 等 qbrowser.qe 真跑起来，先看这一版的实测吞吐再决定要不要上窗口。 */

#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10

#define TCP_SLOTS 4
#define TCP_RX_BUF 16384
#define TCP_MSS 1460
#define TCP_RTO_MS 800

enum { TS_CLOSED = 0, TS_SYN_SENT, TS_ESTABLISHED, TS_FIN_WAIT, TS_CLOSE_WAIT, TS_LAST_ACK };

struct tcp_conn {
    int used;
    int state;
    uint8_t rip[4];
    uint16_t rport, lport;
    uint32_t iss, snd_una, snd_nxt, snd_wnd, rcv_nxt;
    uint8_t rx[TCP_RX_BUF];
    int rx_len;
    int peer_fin;
};

static struct tcp_conn g_tcp[TCP_SLOTS];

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

static uint32_t rd32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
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

/* 序号比较：TCP 的序号会绕回，不能直接用 < > */
static int gt32(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }

static uint16_t tcp_csum(const uint8_t sip[4], const uint8_t dip[4], const uint8_t *seg, int len) {
    uint32_t s = 0;
    for (int i = 0; i < 4; i += 2) {
        s += (uint32_t)((sip[i] << 8) | sip[i + 1]);
        s += (uint32_t)((dip[i] << 8) | dip[i + 1]);
    }
    s += 6;                 /* protocol */
    s += (uint32_t)len;
    int i = 0;
    for (; i + 1 < len; i += 2) {
        s += (uint32_t)((seg[i] << 8) | seg[i + 1]);
    }
    if (i < len) {
        s += (uint32_t)(seg[i] << 8);
    }
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    return (uint16_t)(~s & 0xFFFF);
}

static struct tcp_conn *find_conn(const uint8_t *ip, uint16_t sport, uint16_t dport) {
    for (int i = 0; i < TCP_SLOTS; i++) {
        struct tcp_conn *c = &g_tcp[i];
        if (c->used && c->lport == dport && c->rport == sport && meq(c->rip, ip, 4)) {
            return c;
        }
    }
    return 0;
}

static int seg_send(struct tcp_conn *c, uint8_t flags, uint32_t seq, uint32_t ack,
                    const void *data, int len) {
    uint8_t seg[1600];
    uint8_t sip[4];
    if (len > TCP_MSS) {
        return -1;
    }
    net_get_ip(sip);
    wr16(seg, c->lport);
    wr16(seg + 2, c->rport);
    wr32(seg + 4, seq);
    wr32(seg + 8, ack);
    seg[12] = 5 << 4; /* 没有选项，20 字节头 */
    seg[13] = flags;
    int win = TCP_RX_BUF - c->rx_len;
    wr16(seg + 14, (uint16_t)(win > 65535 ? 65535 : win));
    wr16(seg + 16, 0);
    wr16(seg + 18, 0);
    if (len > 0) {
        mc(seg + 20, data, len);
    }
    wr16(seg + 16, tcp_csum(sip, c->rip, seg, 20 + len));
    return net_ip_send(c->rip, 6, seg, 20 + len);
}

/* ---------- 收到一段 ---------- */
void tcp_input(const uint8_t *src, const uint8_t *p, int n) {
    if (n < 20) {
        return;
    }
    uint16_t sport = rd16(p);
    uint16_t dport = rd16(p + 2);
    uint32_t seq = rd32(p + 4);
    uint32_t ack = rd32(p + 8);
    int off = (p[12] >> 4) * 4;
    uint8_t flags = p[13];
    if (off < 20 || off > n) {
        return;
    }
    struct tcp_conn *c = find_conn(src, sport, dport);
    if (!c) {
        kprintf("[tcpdbg] no conn %u.%u.%u.%u:%u -> :%u fl=%02x seq=%08x ack=%08x\n",
                src[0], src[1], src[2], src[3], (unsigned)sport, (unsigned)dport,
                flags, (unsigned)seq, (unsigned)ack);
        return;
    }
    if (flags & TCP_RST) {
        kprintf("[tcp] rst from peer, conn %u closed\n", (unsigned)c->lport);
        c->used = 0;
        c->state = TS_CLOSED;
        return;
    }
    c->snd_wnd = rd16(p + 14);
    int dlen = n - off;

    if (flags & TCP_SYN) {
        kprintf("[tcpdbg] syn-ack port=%u st=%d fl=%02x ack=%08x snd_nxt=%08x\n",
                (unsigned)c->lport, c->state, flags, (unsigned)ack, (unsigned)c->snd_nxt);
        if (c->state == TS_SYN_SENT && (flags & TCP_ACK) && ack == c->snd_nxt) {
            c->rcv_nxt = seq + 1;
            c->snd_una = ack;
            c->snd_nxt = ack;
            c->state = TS_ESTABLISHED;
            seg_send(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, 0, 0);
        }
        return;
    }
    if (c->state == TS_CLOSED) {
        return;
    }

    if (flags & TCP_ACK) {
        if (gt32(ack, c->snd_una)) {
            c->snd_una = ack;
        }
        if ((c->state == TS_FIN_WAIT || c->state == TS_LAST_ACK) && ack == c->snd_nxt) {
            c->state = TS_CLOSED;
            c->used = 0;
            return;
        }
    }

    if (dlen > 0) {
        if (seq == c->rcv_nxt) {
            int space = TCP_RX_BUF - c->rx_len;
            int take = dlen < space ? dlen : space;
            mc(c->rx + c->rx_len, p + off, take);
            c->rx_len += take;
            c->rcv_nxt += (uint32_t)take;
            seg_send(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, 0, 0);
        } else {
            /* 重复段或乱序段：重发当前确认号，让对端把缺口补上 */
            seg_send(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, 0, 0);
        }
    }

    if (flags & TCP_FIN) {
        if (seq + (uint32_t)dlen == c->rcv_nxt) {
            c->rcv_nxt += 1;
            c->peer_fin = 1;
            seg_send(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, 0, 0);
            if (c->state == TS_ESTABLISHED) {
                c->state = TS_CLOSE_WAIT;
            }
        }
    }
}

/* ---------- 对外 ---------- */
int tcp_connect(const uint8_t ip[4], uint16_t port, uint32_t timeout_ms) {
    if (!net_ready()) {
        return -1;
    }
    struct tcp_conn *c = 0;
    for (int i = 0; i < TCP_SLOTS; i++) {
        if (!g_tcp[i].used) {
            c = &g_tcp[i];
            break;
        }
    }
    if (!c) {
        kprintf("[tcp] no free slot\n");
        return -1;
    }
    ms(c, 0, sizeof(*c));
    c->used = 1;
    c->state = TS_SYN_SENT;
    c->rport = port;
    mc(c->rip, ip, 4);
    c->lport = (uint16_t)(40000 + ((timer_ticks() * 37u) % 20000u));
    c->iss = (uint32_t)(timer_ticks() * 1103515245u) ^ 0x514B0000u;
    c->snd_una = c->iss;
    c->snd_nxt = c->iss + 1;

    int slot = (int)(c - g_tcp);
    for (int attempt = 0; attempt < 4; attempt++) {
        kprintf("[tcpdbg] syn#%d lport=%u iss=%08x\n", attempt, (unsigned)c->lport, (unsigned)c->iss);
        seg_send(c, TCP_SYN, c->iss, 0, 0, 0);
        uint64_t t0 = timer_ticks();
        while (timer_ticks() - t0 < timeout_ms / 4) {
            net_pump();
            if (c->state == TS_ESTABLISHED) {
                kprintf("[tcp] connected %u.%u.%u.%u:%u lport=%u\n", ip[0], ip[1], ip[2], ip[3],
                        (unsigned)port, (unsigned)c->lport);
                return slot;
            }
            if (!c->used) {
                return -1;
            }
            net_wait(20);
        }
    }
    kprintf("[tcp] connect timeout\n");
    c->used = 0;
    c->state = TS_CLOSED;
    return -1;
}

int tcp_send(int idx, const void *buf, int len) {
    if (idx < 0 || idx >= TCP_SLOTS || !g_tcp[idx].used) {
        return -1;
    }
    struct tcp_conn *c = &g_tcp[idx];
    const uint8_t *p = (const uint8_t *)buf;
    int sent = 0;
    while (sent < len) {
        int chunk = len - sent;
        if (chunk > TCP_MSS) {
            chunk = TCP_MSS;
        }
        int ok = 0;
        for (int attempt = 0; attempt < 5 && !ok; attempt++) {
            uint32_t seq = c->snd_nxt;
            if (seg_send(c, TCP_ACK | TCP_PSH, seq, c->rcv_nxt, p + sent, chunk) < 0) {
                return sent > 0 ? sent : -1;
            }
            c->snd_nxt = seq + (uint32_t)chunk;
            uint64_t t0 = timer_ticks();
            while (timer_ticks() - t0 < TCP_RTO_MS) {
                net_pump();
                if (!gt32(c->snd_nxt, c->snd_una)) {
                    ok = 1;
                    break;
                }
                net_wait(20);
            }
            if (!ok) {
                c->snd_nxt = seq; /* 退回重发同一段 */
            }
        }
        if (!ok) {
            kprintf("[tcp] send stuck at %d/%d\n", sent, len);
            return sent > 0 ? sent : -1;
        }
        sent += chunk;
    }
    return sent;
}

int tcp_recv(int idx, void *buf, int cap, uint32_t timeout_ms) {
    if (idx < 0 || idx >= TCP_SLOTS || !g_tcp[idx].used) {
        return -1;
    }
    struct tcp_conn *c = &g_tcp[idx];
    uint64_t t0 = timer_ticks();
    while (c->rx_len == 0) {
        if (c->peer_fin || c->state == TS_CLOSED) {
            return 0; /* EOF */
        }
        if (timer_ticks() - t0 >= timeout_ms) {
            return -1;
        }
        net_pump();
        net_wait(20);
    }
    int n = c->rx_len < cap ? c->rx_len : cap;
    mc(buf, c->rx, n);
    for (int i = n; i < c->rx_len; i++) {
        c->rx[i - n] = c->rx[i];
    }
    c->rx_len -= n;
    return n;
}

int tcp_close(int idx) {
    if (idx < 0 || idx >= TCP_SLOTS || !g_tcp[idx].used) {
        return -1;
    }
    struct tcp_conn *c = &g_tcp[idx];
    if (c->peer_fin) { /* 对端先关了，走 LAST_ACK 那一半 */
        c->state = TS_LAST_ACK;
    } else {
        c->state = TS_FIN_WAIT;
    }
    uint32_t seq = c->snd_nxt;
    for (int attempt = 0; attempt < 3; attempt++) {
        seg_send(c, TCP_FIN | TCP_ACK, seq, c->rcv_nxt, 0, 0);
        c->snd_nxt = seq + 1;
        uint64_t t0 = timer_ticks();
        while (timer_ticks() - t0 < 1000) {
            net_pump();
            if (!c->used) {
                return 0;
            }
            net_wait(20);
        }
        c->snd_nxt = seq;
    }
    c->used = 0;
    c->state = TS_CLOSED;
    return 0;
}

int tcp_state(int idx) {
    if (idx < 0 || idx >= TCP_SLOTS) {
        return -1;
    }
    return g_tcp[idx].state;
}

int tcp_peer_closed(int idx) {
    if (idx < 0 || idx >= TCP_SLOTS) {
        return 1;
    }
    return g_tcp[idx].peer_fin;
}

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
        int got = tcp_recv(c, out + total, cap - 1 - total, 3000);
        if (got <= 0) {
            break;
        }
        total += got;
        if (total >= cap - 1) {
            break;
        }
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

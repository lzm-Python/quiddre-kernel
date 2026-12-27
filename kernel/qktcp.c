/* QK 0.2 第四十二批：TCP 状态机（ring3 版）
 *
 * 从 kernel/tcp.c 原样搬家，只把三处宿主依赖抽成钩子（内核定时器、收帧、睡眠）。
 * 只写浏览器用得上的那一半：主动连接、按序发送、收序到达、立刻 ACK、超时重传、
 * 四次挥手的前半。不做拥塞控制、不做窗口缩放、不做 SACK、不做乱序重组——乱序段
 * 直接丢，让对端重传，在局域网和 QEMU slirp 上这是够用的。
 *
 * 发送是"一段一确认"（停等）：简单、好验证，代价是吞吐被 RTT 掐住。
 */

#include "qktcp.h"

#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10

#define TCP_RTO_MS 800

enum { TS_CLOSED = 0, TS_SYN_SENT, TS_ESTABLISHED, TS_FIN_WAIT, TS_CLOSE_WAIT, TS_LAST_ACK };

struct tcp_conn {
    int used;
    int state;
    unsigned char rip[4];
    unsigned short rport, lport;
    unsigned int iss, snd_una, snd_nxt, snd_wnd, rcv_nxt;
    unsigned char rx[QK_TCP_RX_BUF];
    int rx_len;
    int peer_fin;
};

static struct tcp_conn g_tcp[QK_TCP_SLOTS];
static struct qktcp_ops g_ops;
static int g_seed;

static void mc(void *d, const void *s, int n) {
    unsigned char *a = (unsigned char *)d;
    const unsigned char *b = (const unsigned char *)s;
    for (int i = 0; i < n; i++) {
        a[i] = b[i];
    }
}

static void ms(void *d, int c, int n) {
    unsigned char *a = (unsigned char *)d;
    for (int i = 0; i < n; i++) {
        a[i] = (unsigned char)c;
    }
}

static int meq(const void *a, const void *b, int n) {
    const unsigned char *x = (const unsigned char *)a;
    const unsigned char *y = (const unsigned char *)b;
    for (int i = 0; i < n; i++) {
        if (x[i] != y[i]) {
            return 0;
        }
    }
    return 1;
}

static unsigned short rd16(const unsigned char *p) {
    return (unsigned short)((p[0] << 8) | p[1]);
}

static unsigned int rd32(const unsigned char *p) {
    return ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) | ((unsigned int)p[2] << 8) | p[3];
}

static void wr16(unsigned char *p, unsigned short v) {
    p[0] = (unsigned char)(v >> 8);
    p[1] = (unsigned char)v;
}

static void wr32(unsigned char *p, unsigned int v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)v;
}

/* 序号比较：TCP 的序号会绕回，不能直接用 < > */
static int gt32(unsigned int a, unsigned int b) { return (int)(a - b) > 0; }

static unsigned short tcp_csum(const unsigned char sip[4], const unsigned char dip[4],
                               const unsigned char *seg, int len) {
    unsigned int s = 0;
    for (int i = 0; i < 4; i += 2) {
        s += (unsigned int)((sip[i] << 8) | sip[i + 1]);
        s += (unsigned int)((dip[i] << 8) | dip[i + 1]);
    }
    s += 6;
    s += (unsigned int)len;
    int i = 0;
    for (; i + 1 < len; i += 2) {
        s += (unsigned int)((seg[i] << 8) | seg[i + 1]);
    }
    if (i < len) {
        s += (unsigned int)(seg[i] << 8);
    }
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    return (unsigned short)(~s & 0xFFFF);
}

static struct tcp_conn *find_conn(const unsigned char *ip, unsigned short sport, unsigned short dport) {
    for (int i = 0; i < QK_TCP_SLOTS; i++) {
        struct tcp_conn *c = &g_tcp[i];
        if (c->used && c->lport == dport && c->rport == sport && meq(c->rip, ip, 4)) {
            return c;
        }
    }
    return 0;
}

int qktcp_trace;

/* b64：多轮 recv 常年没人看。这里留两个常驻计数：一次 recv 转了几轮、
 * 有多少次转够 50 轮（=1 秒数据还没到）。取页慢的时候先看这两个数。 */
unsigned long qktcp_recv_rounds;
unsigned long qktcp_recv_slow;   /* 转满 50 轮还没数据的次数（不是"1 秒"，轮数≠墙钟） */

/* 临时排障日志：只在 qktcp_trace 打开时说一行 "tag a b" */
static void trace_msg(const char *tag, unsigned a, unsigned b) {
    if (!qktcp_trace || !g_ops.log) {
        return;
    }
    char buf[96];
    int n = 0;
    for (int i = 0; tag[i] && n < 60; i++) {
        buf[n++] = tag[i];
    }
    for (int pass = 0; pass < 2; pass++) {
        unsigned v = pass ? b : a;
        char tmp[12];
        int t = 0;
        if (!v) {
            tmp[t++] = '0';
        }
        while (v && t < 11) {
            tmp[t++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
        while (t) {
            buf[n++] = tmp[--t];
        }
        if (!pass) {
            buf[n++] = ' ';
        }
    }
    buf[n++] = '\n';
    buf[n] = 0;
    g_ops.log(buf);
}

static void say(const char *s) {
    if (g_ops.log) {
        g_ops.log(s);
    }
}

static void wait_ms(int ms_) {
    if (g_ops.wait_ms) {
        g_ops.wait_ms(ms_);
    }
}

static int seg_send(struct tcp_conn *c, unsigned char flags, unsigned int seq, unsigned int ack,
                    const void *data, int len) {
    unsigned char seg[QK_TCP_MSS + 40];
    unsigned char sip[4];
    if (len > QK_TCP_MSS) {
        return -1;
    }
    if (g_ops.get_ip) {
        g_ops.get_ip(sip);
    } else {
        ms(sip, 0, 4);
    }
    wr16(seg, c->lport);
    wr16(seg + 2, c->rport);
    wr32(seg + 4, seq);
    wr32(seg + 8, ack);
    seg[12] = 5 << 4;
    seg[13] = flags;
    int win = QK_TCP_RX_BUF - c->rx_len;
    wr16(seg + 14, (unsigned short)(win > 65535 ? 65535 : win));
    wr16(seg + 16, 0);
    wr16(seg + 18, 0);
    if (len > 0) {
        mc(seg + 20, data, len);
    }
    wr16(seg + 16, tcp_csum(sip, c->rip, seg, 20 + len));
    return g_ops.ip_send(c->rip, 6, seg, 20 + len);
}

/* ---------- 收到一段 ---------- */
void qktcp_input(const unsigned char *src, const unsigned char *p, int n) {
    if (n < 20) {
        return;
    }
    unsigned short sport = rd16(p);
    unsigned short dport = rd16(p + 2);
    unsigned int seq = rd32(p + 4);
    unsigned int ack = rd32(p + 8);
    int off = (p[12] >> 4) * 4;
    unsigned char flags = p[13];
    if (off < 20 || off > n) {
        return;
    }
    struct tcp_conn *c = find_conn(src, sport, dport);
    if (!c) {
        return;
    }
    if (flags & TCP_RST) {
        trace_msg("rst dport", (unsigned)dport, 0);
        say("[tcp] rst from peer\n");
        c->used = 0;
        c->state = TS_CLOSED;
        return;
    }
    c->snd_wnd = rd16(p + 14);
    int dlen = n - off;

    if (flags & TCP_SYN) {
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
            int space = QK_TCP_RX_BUF - c->rx_len;
            int take = dlen < space ? dlen : space;
            mc(c->rx + c->rx_len, p + off, take);
            c->rx_len += take;
            c->rcv_nxt += (unsigned int)take;
            seg_send(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, 0, 0);
        } else {
            /* 重复段或乱序段：重发当前确认号，让对端把缺口补上 */
            trace_msg("ooo seq rcv", seq, c->rcv_nxt);
            seg_send(c, TCP_ACK, c->snd_nxt, c->rcv_nxt, 0, 0);
        }
    }

    if (flags & TCP_FIN) {
        if (seq + (unsigned int)dlen == c->rcv_nxt) {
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
void qktcp_init(const struct qktcp_ops *ops) {
    g_ops = *ops;
    for (int i = 0; i < QK_TCP_SLOTS; i++) {
        g_tcp[i].used = 0;
        g_tcp[i].state = TS_CLOSED;
    }
}

int qktcp_connect(const unsigned char ip[4], unsigned short port, int timeout_ms) {
    struct tcp_conn *c = 0;
    for (int i = 0; i < QK_TCP_SLOTS; i++) {
        if (!g_tcp[i].used) {
            c = &g_tcp[i];
            break;
        }
    }
    if (!c) {
        say("[tcp] no free slot\n");
        return -1;
    }
    ms(c, 0, sizeof(*c));
    c->used = 1;
    c->state = TS_SYN_SENT;
    c->rport = port;
    mc(c->rip, ip, 4);
    unsigned int now = (unsigned int)g_ops.now_ms();
    g_seed += 7919;
    c->lport = (unsigned short)(40000 + ((now + (unsigned int)g_seed) % 20000u));
    c->iss = (now * 1103515245u) ^ 0x514B0000u ^ (unsigned int)g_seed;
    c->snd_una = c->iss;
    c->snd_nxt = c->iss + 1;

    int slot = (int)(c - g_tcp);
    for (int attempt = 0; attempt < 4; attempt++) {
        seg_send(c, TCP_SYN, c->iss, 0, 0, 0);
        unsigned long long t0 = g_ops.now_ms();
        while ((int)(g_ops.now_ms() - t0) < timeout_ms / 4) {
            if (c->state == TS_ESTABLISHED) {
                say("[tcp] connected\n");
                return slot;
            }
            if (!c->used) {
                return -1;
            }
            wait_ms(20);
        }
    }
    say("[tcp] connect timeout\n");
    c->used = 0;
    c->state = TS_CLOSED;
    return -1;
}

int qktcp_send(int idx, const void *buf, int len) {
    if (idx < 0 || idx >= QK_TCP_SLOTS || !g_tcp[idx].used) {
        return -1;
    }
    struct tcp_conn *c = &g_tcp[idx];
    const unsigned char *p = (const unsigned char *)buf;
    int sent = 0;
    while (sent < len) {
        int chunk = len - sent;
        if (chunk > QK_TCP_MSS) {
            chunk = QK_TCP_MSS;
        }
        int ok = 0;
        for (int attempt = 0; attempt < 5 && !ok; attempt++) {
            unsigned int seq = c->snd_nxt;
            if (seg_send(c, TCP_ACK | TCP_PSH, seq, c->rcv_nxt, p + sent, chunk) < 0) {
                return sent > 0 ? sent : -1;
            }
            c->snd_nxt = seq + (unsigned int)chunk;
            unsigned long long t0 = g_ops.now_ms();
            while ((int)(g_ops.now_ms() - t0) < TCP_RTO_MS) {
                if (!gt32(c->snd_nxt, c->snd_una)) {
                    ok = 1;
                    break;
                }
                wait_ms(20);
            }
            if (!ok) {
                c->snd_nxt = seq; /* 退回重发同一段 */
            }
        }
        if (!ok) {
            say("[tcp] send stuck\n");
            return sent > 0 ? sent : -1;
        }
        sent += chunk;
    }
    return sent;
}

int qktcp_recv(int idx, void *buf, int cap, int timeout_ms) {
    if (idx < 0 || idx >= QK_TCP_SLOTS || !g_tcp[idx].used) {
        return -1;
    }
    struct tcp_conn *c = &g_tcp[idx];
    if (cap > QK_TCP_SEG_MAX) {
        cap = QK_TCP_SEG_MAX;
    }
    unsigned long long t0 = g_ops.now_ms();
    unsigned rounds = 0;
    while (c->rx_len == 0) {
        if (c->peer_fin || c->state == TS_CLOSED) {
            trace_msg("[tcp] recv eof rounds ", rounds, 0);
            return 0; /* EOF */
        }
        if ((int)(g_ops.now_ms() - t0) >= timeout_ms) {
            trace_msg("[tcp] recv timeout rounds ", rounds, 0);
            return QK_TCP_TIMEOUT;
        }
        wait_ms(20);
        rounds++;
        if (rounds == 50) {
            qktcp_recv_slow++;
            trace_msg("[tcp] recv 50 rounds no data ", rounds, 0);
        }
    }
    qktcp_recv_rounds += rounds;
    trace_msg("[tcp] recv got rounds ", rounds, (unsigned)c->rx_len);
    int n = c->rx_len < cap ? c->rx_len : cap;
    mc(buf, c->rx, n);
    for (int i = n; i < c->rx_len; i++) {
        c->rx[i - n] = c->rx[i];
    }
    c->rx_len -= n;
    return n;
}

int qktcp_close(int idx) {
    if (idx < 0 || idx >= QK_TCP_SLOTS || !g_tcp[idx].used) {
        return -1;
    }
    struct tcp_conn *c = &g_tcp[idx];
    if (c->peer_fin) { /* 对端先关了，走 LAST_ACK 那一半 */
        c->state = TS_LAST_ACK;
    } else {
        c->state = TS_FIN_WAIT;
    }
    unsigned int seq = c->snd_nxt;
    /* b63：老版本发完 FIN 不管有没有被 ACK 都要睡满 1000 ms，一次取页光收尾就 1~3 秒。
     * 现在盯着 snd_una：FIN 被确认就立刻收工。 */
    for (int attempt = 0; attempt < 3; attempt++) {
        seg_send(c, TCP_FIN | TCP_ACK, seq, c->rcv_nxt, 0, 0);
        c->snd_nxt = seq + 1;
        unsigned long long t0 = g_ops.now_ms();
        while ((int)(g_ops.now_ms() - t0) < 1000) {
            if (!c->used) {
                return 0;
            }
            if ((int)(c->snd_una - seq) > 0) { /* FIN 吃到 ACK 了 */
                c->used = 0;
                c->state = TS_CLOSED;
                return 0;
            }
            wait_ms(20);
        }
        c->snd_nxt = seq;
    }
    c->used = 0;
    c->state = TS_CLOSED;
    return 0;
}

int qktcp_state(int idx) {
    if (idx < 0 || idx >= QK_TCP_SLOTS) {
        return -1;
    }
    return g_tcp[idx].state;
}

int qktcp_peer_closed(int idx) {
    if (idx < 0 || idx >= QK_TCP_SLOTS) {
        return 1;
    }
    return g_tcp[idx].peer_fin;
}

int qktcp_used(int idx) {
    if (idx < 0 || idx >= QK_TCP_SLOTS) {
        return 0;
    }
    return g_tcp[idx].used;
}

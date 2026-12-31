/* ktlshim.c —— 端口里那几处"宿主差异"的用户态实现
 *
 * ktls.c 编的是一份货真价实的 TLS 客户端（源码来自 kernel/tls.c），它假设
 * 身边有位宿主：能打日志、能拿时钟、能 DNS、能 TCP。内核那份宿主是 kprintf
 * 和 netcli；这里给它换一套：
 *   - kprintf      -> 格式化成一行，走 fd 1（控制台/串口）
 *   - timer_ticks  -> sys_uptime（毫秒）
 *   - net_resolve  -> 74 号系统调用，QK_NET_DNS
 *   - tcp_*        -> 74 号系统调用，QK_NET_TCP_OPEN/SEND/RECV/CLOSE
 *
 * 也就是说：TCP 状态机在 netd.qe，TLS 在调用方进程，内核只剩一次转发。
 */

#include <stdint.h>
#include "libc.h"
#include "../../../include/qknet.h"
#include "../../../include/qktcp.h"

/* ---------- 日志 ---------- */

static int out_len(const char *s) {
    int n = 0;
    while (s && s[n]) {
        n++;
    }
    return n;
}

static char *fmt_u(char *p, unsigned long v, int base, int pad) {
    char t[32];
    int k = 0;
    static const char *d = "0123456789abcdef";
    if (v == 0) {
        t[k++] = '0';
    }
    while (v) {
        t[k++] = d[v % (unsigned long)base];
        v /= (unsigned long)base;
    }
    for (int i = k; i < pad; i++) {
        *p++ = '0';
    }
    while (k > 0) {
        *p++ = t[--k];
    }
    return p;
}

static void klog_flush(char *b, int n) {
    if (n > 0) {
        sys_write(1, b, (size_t)n);
    }
}

void kprintf(const char *fmt, ...) {
    static char b[1230];
    char *p = b;
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    for (; fmt && *fmt; fmt++) {
        if (p - b > (int)sizeof(b) - 64) {
            klog_flush(b, (int)(p - b));
            p = b;
        }
        if (*fmt != '%') {
            *p++ = *fmt;
            continue;
        }
        fmt++;
        int pad = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            pad = pad * 10 + (*fmt - '0');
            fmt++;
        }
        int lng = 0;
        while (*fmt == 'l') {
            lng++;
            fmt++;
        }
        (void)lng;
        switch (*fmt) {
        case 'd':
        case 'i': {
            long v = __builtin_va_arg(ap, long);
            if (v < 0) {
                *p++ = '-';
                p = fmt_u(p, (unsigned long)(-v), 10, pad);
            } else {
                p = fmt_u(p, (unsigned long)v, 10, pad);
            }
            break;
        }
        case 'u':
            p = fmt_u(p, __builtin_va_arg(ap, unsigned long), 10, pad);
            break;
        case 'x':
        case 'X':
            p = fmt_u(p, __builtin_va_arg(ap, unsigned long), 16, pad);
            break;
        case 'p':
            *p++ = '0';
            *p++ = 'x';
            p = fmt_u(p, __builtin_va_arg(ap, unsigned long), 16, 0);
            break;
        case 'c':
            *p++ = (char)__builtin_va_arg(ap, int);
            break;
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s) {
                s = "(null)";
            }
            int n = out_len(s);
            for (int i = 0; i < n; i++) {
                *p++ = s[i];
            }
            break;
        }
        case '%':
            *p++ = '%';
            break;
        default:
            *p++ = '%';
            if (*fmt) {
                *p++ = *fmt;
            }
            break;
        }
    }
    __builtin_va_end(ap);
    klog_flush(b, (int)(p - b));
}

uint64_t timer_ticks(void) { return (uint64_t)sys_uptime(); }

void kputc(char c) { sys_write(1, &c, 1); }

void net_wait(int ms) { sys_sleep(ms > 0 ? ms : 1); }

/* netd 是内核在开机时拉起来的常驻服务，用户态这边按"有网"处理，
 * 真没网的时候 connect 会直接失败，不需要这里再判一遍 */
int net_ready(void) { return 1; }

/* 用户态读不到 CMOS，证书有效期这一段交给 x509 的"没有时钟"分支：
 * 它会明说不校验时间，别把这句话当"验过了"。 */
int rtc_read(struct rtc_time *t) {
    (void)t;
    return 0;
}

/* ---------- 网络：全部转给 netd ---------- */

long sys_net_call(void *req);

static struct qk_netcall g_nc;

int g_rpc_count;
unsigned long g_rpc_ms;
int g_rpc_n[12];          /* 按 op 分开记：8 open / 9 send / 10 recv / 11 close / 6 dns */
unsigned long g_rpc_t[12];

void rpc_stats_reset(void) {
    g_rpc_count = 0;
    g_rpc_ms = 0;
    for (int i = 0; i < 12; i++) {
        g_rpc_n[i] = 0;
        g_rpc_t[i] = 0;
    }
}

static int nc_do(unsigned op, const void *in, unsigned len, void *out, int omax, int ms) {
    unsigned long t0 = sys_uptime();
    g_nc.op = op;
    g_nc.in_uva = (uint64_t)(uintptr_t)in;
    g_nc.len = len;
    g_nc.out_uva = (uint64_t)(uintptr_t)out;
    g_nc.omax = (uint64_t)(omax > 0 ? omax : 0);
    g_nc.ms = (uint64_t)(ms > 0 ? ms : 0);
    int rc = (int)sys_net_call(&g_nc);
    unsigned long dt = sys_uptime() - t0;
    g_rpc_count++;
    g_rpc_ms += dt;
    if (op < 12) {
        g_rpc_n[op]++;
        g_rpc_t[op] += dt;
    }
    return rc;
}

int net_resolve(const char *name, uint8_t ip[4], uint32_t timeout_ms) {
    unsigned char out[4];
    int len = out_len(name);
    if (len <= 0 || len > 127) {
        return 0;
    }
    int rc = nc_do(QK_NET_DNS, name, (unsigned)len, out, 4, (int)timeout_ms);
    if (rc != 4) {
        kprintf("[tlsd] DNS %s 失败 (rc %d)\n", name, rc);
        return 0;
    }
    for (int i = 0; i < 4; i++) {
        ip[i] = out[i];
    }
    return 1;
}

/* b65：问一次 TCP 状态机的 recv 计数（netd 那条路是问 netd，本地桥是问内核） */
int net_tcp_stat(unsigned *rounds, unsigned *slow) {
    unsigned char out[8];
    int rc = nc_do(QK_NET_TCP_STAT, 0, 0, out, 8, 0);
    if (rc != 8) {
        return 0;
    }
    unsigned r = 0, sl = 0;
    for (int i = 0; i < 4; i++) {
        r |= (unsigned)out[i] << (8 * i);
        sl |= (unsigned)out[4 + i] << (8 * i);
    }
    if (rounds) {
        *rounds = r;
    }
    if (slow) {
        *slow = sl;
    }
    return 1;
}

#define UTCP_MAX 4
static struct {
    int used;
    int conn;
    int closed;
} g_conn[UTCP_MAX];

static int cslot(int conn) {
    for (int i = 0; i < UTCP_MAX; i++) {
        if (g_conn[i].used && g_conn[i].conn == conn) {
            return i;
        }
    }
    return -1;
}

/* b154：把网关问出来（DHCP 结果里带着），本地 TCP 对照实验要用。 */
int net_gateway(unsigned char gw[4]) {
    struct qk_netipinfo ii;
    int rc = nc_do(QK_NET_DHCP, 0, 0, &ii, (int)sizeof(ii), 2000);
    if (rc != (int)sizeof(ii)) {
        return 0;
    }
    for (int i = 0; i < 4; i++) {
        gw[i] = ii.gw[i];
    }
    return 1;
}

/* b154：只做一件事——能不能把 TCP 连到某个地址的某个端口。
 * 这不是为了连上之后收发，是为了把「网络策略不让连」和「我们的 SYN 有问题」
 * 分开：连网关是纯二层、不经过任何出口策略；连外网地址才要过那道门。 */
int net_tcp_probe(const unsigned char ip[4], unsigned short port, int *rc_out) {
    unsigned char in[8];
    unsigned char out[4];
    for (int i = 0; i < 4; i++) {
        in[i] = ip[i];
    }
    in[4] = (unsigned char)(port >> 8);
    in[5] = (unsigned char)(port & 0xFF);
    in[6] = 0;
    in[7] = 0;
    int rc = nc_do(QK_NET_TCP_OPEN, in, 8, out, 4, 4000);
    if (rc_out) {
        *rc_out = rc;
    }
    if (rc < 0) {
        kprintf("[probe] %u.%u.%u.%u:%u 连不上 (rc %d)\n", ip[0], ip[1], ip[2], ip[3],
                (unsigned)port, rc);
        return 0;
    }
    int conn = (int)out[0];
    unsigned char c[4];
    c[0] = (unsigned char)conn;
    c[1] = 0;
    c[2] = 0;
    c[3] = 0;
    nc_do(QK_NET_TCP_CLOSE, c, 4, 0, 0, 2000);
    kprintf("[probe] %u.%u.%u.%u:%u 连得上\n", ip[0], ip[1], ip[2], ip[3], (unsigned)port);
    return 1;
}

int tcp_connect(const uint8_t ip[4], uint16_t port, uint32_t timeout_ms) {
    unsigned char in[8];
    unsigned char out[4];
    for (int i = 0; i < 4; i++) {
        in[i] = ip[i];
    }
    in[4] = (uint8_t)(port >> 8); /* 网络字节序 */
    in[5] = (uint8_t)(port & 0xFF);
    in[6] = 0;
    in[7] = 0;
    int rc = nc_do(QK_NET_TCP_OPEN, in, 8, out, 4, (int)timeout_ms + 800);
    if (rc < 0) {
        kprintf("[tlsd] connect %u.%u.%u.%u:%u 失败 (rc %d)\n", ip[0], ip[1], ip[2], ip[3],
                (unsigned)port, rc);
        return -1;
    }
    int conn = (int)out[0];
    for (int i = 0; i < UTCP_MAX; i++) {
        if (!g_conn[i].used) {
            g_conn[i].used = 1;
            g_conn[i].conn = conn;
            g_conn[i].closed = 0;
            break;
        }
    }
    kprintf("[tlsd] 连上 %u.%u.%u.%u:%u conn=%d（这条 TCP 在 netd 里）\n", ip[0], ip[1], ip[2],
            ip[3], (unsigned)port, conn);
    return conn;
}

int tcp_send(int idx, const void *buf, int len) {
    if (idx < 0 || len <= 0 || len > QK_TCP_MSS) {
        return -1;
    }
    static unsigned char body[4 + QK_TCP_MSS];
    body[0] = (uint8_t)idx;
    body[1] = 0;
    body[2] = 0;
    body[3] = 0;
    const uint8_t *p = (const uint8_t *)buf;
    for (int i = 0; i < len; i++) {
        body[4 + i] = p[i];
    }
    unsigned char out[4];
    int rc = nc_do(QK_NET_TCP_SEND, body, (unsigned)(4 + len), out, 4, 6000);
    return rc < 0 ? -1 : len;
}

int tcp_recv(int idx, void *buf, int cap, uint32_t timeout_ms) {
    if (idx < 0 || cap <= 0) {
        return -1;
    }
    if (cap > QK_TCP_SEG_MAX) {
        cap = QK_TCP_SEG_MAX;
    }
    unsigned char in[8];
    in[0] = (uint8_t)idx;
    in[1] = 0;
    in[2] = 0;
    in[3] = 0;
    unsigned t = timeout_ms;
    in[4] = (uint8_t)t;
    in[5] = (uint8_t)(t >> 8);
    in[6] = (uint8_t)(t >> 16);
    in[7] = (uint8_t)(t >> 24);
    int rc = nc_do(QK_NET_TCP_RECV, in, 8, buf, cap, (int)timeout_ms + 500);
    if (rc < 0) {
        return -1; /* -9 超时在 syscall 里已经是负值，tls 按"没数据"处理 */
    }
    if (rc == 0) {
        int s = cslot(idx);
        if (s >= 0) {
            g_conn[s].closed = 1;
        }
    }
    return rc;
}

int tcp_close(int idx) {
    if (idx < 0) {
        return -1;
    }
    unsigned char in[4];
    unsigned char out[4];
    in[0] = (uint8_t)idx;
    in[1] = 0;
    in[2] = 0;
    in[3] = 0;
    nc_do(QK_NET_TCP_CLOSE, in, 4, out, 4, 4000);
    int s = cslot(idx);
    if (s >= 0) {
        g_conn[s].used = 0;
        g_conn[s].conn = -1;
        g_conn[s].closed = 0;
    }
    return 0;
}

int tcp_state(int idx) {
    int s = cslot(idx);
    return s < 0 ? -1 : (g_conn[s].closed ? 2 : 1);
}

int tcp_peer_closed(int idx) {
    int s = cslot(idx);
    return s < 0 ? 0 : g_conn[s].closed;
}

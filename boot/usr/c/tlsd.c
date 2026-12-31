/* tlsd.qe —— QK 0.3 第二刀：TLS 在 ring3，做成常驻服务
 *
 * 两种形态：
 *   run tlsd          服务态：注册 tls.req / tls.rep 两条管道，谁来请求就给谁取页。
 *                     开机由内核直接拉起来（kernel/tlssvc.c），浏览器默认走它。
 *   run tlsd self     自证态：同一条 URL，ring3 的 TLS 取一次、内核 46 号取一次，
 *                     比正文。搬家的每一版都要跑这一遍。
 *
 * 内核那边还留着 tls.c / x509.c / crypto.c 和 46 号系统调用做对照轨，
 * 等浏览器在真机上连着跑几轮都稳，才轮到删它们。
 */

#include <stdint.h>
#include "libc.h"
#include "port/k.h" /* 只为拿到 sha256 / tls_https_get 的原型 */

static char g_page[24576];  /* ring3 TLS 取回来的正文 */
static char g_page2[16384]; /* 内核 46 号取回来的正文（上限 64 KiB，这里够看） */

static int slen(const char *s) {
    int n = 0;
    while (s && s[n]) {
        n++;
    }
    return n;
}

static void p(const char *s) {
    int n = slen(s);
    if (n) {
        sys_write(1, s, (size_t)n);
    }
}

static void pdec(long v) {
    char t[24];
    int k = 0;
    if (v < 0) {
        p("-");
        v = -v;
    }
    if (v == 0) {
        p("0");
        return;
    }
    while (v) {
        t[k++] = (char)('0' + (int)(v % 10));
        v /= 10;
    }
    char b[24];
    int n = 0;
    while (k > 0) {
        b[n++] = t[--k];
    }
    sys_write(1, b, (size_t)n);
}

static void phex32(const uint8_t *b, int n) {
    static const char *h = "0123456789abcdef";
    char o[96];
    int k = 0;
    for (int i = 0; i < n && k < 90; i++) {
        o[k++] = h[b[i] >> 4];
        o[k++] = h[b[i] & 0xF];
    }
    sys_write(1, o, (size_t)k);
}

static void digest(const char *tag, const char *data, int n) {
    uint8_t d[32];
    sha256(data, n, d);
    p(tag);
    phex32(d, 8);
    p("\n");
}

/* 找到 HTTP 头的结尾（空行之后就是正文），找不到就当整页都是正文 */
static int body_start(const char *s, int n) {
    for (int i = 0; i + 3 < n; i++) {
        if (s[i] == '\r' && s[i + 1] == '\n' && s[i + 2] == '\r' && s[i + 3] == '\n') {
            return i + 4;
        }
        if (s[i] == '\n' && s[i + 1] == '\n') {
            return i + 2;
        }
    }
    return 0;
}

/* 打印正文里第一条像样的行，方便肉眼确认取到的确实是那个站点 */
static void first_lines(const char *tag, const char *s, int n) {
    p(tag);
    int shown = 0;
    int lines = 0;
    for (int i = 0; i < n && lines < 2; i++) {
        char c = s[i];
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            lines++;
            if (lines >= 2) {
                break;
            }
            p(" | ");
            continue;
        }
        if (c >= 32 && c < 127 && shown < 120) {
            sys_write(1, &c, 1);
            shown++;
        }
    }
    p("\n");
}

/* ---------- 服务态 ---------- */

#define TLS_REQ_OUT 24576

static char g_rbuf[TLS_REQ_OUT];

static unsigned g32(const unsigned char *b) {
    return (unsigned)b[0] | ((unsigned)b[1] << 8) | ((unsigned)b[2] << 16) | ((unsigned)b[3] << 24);
}

static void w32(unsigned char *b, unsigned v) {
    b[0] = (unsigned char)(v & 0xFF);
    b[1] = (unsigned char)((v >> 8) & 0xFF);
    b[2] = (unsigned char)((v >> 16) & 0xFF);
    b[3] = (unsigned char)((v >> 24) & 0xFF);
}

/* 管道一次给的可能不满，凑够为止；凑不齐返回 -1 */
static int rd_full(int fd, unsigned char *p, int n) {
    int got = 0;
    for (int t = 0; t < 2000 && got < n; t++) {
        long r = sys_read(fd, p + got, (size_t)(n - got));
        if (r > 0) {
            got += (int)r;
            t = 0;
            continue;
        }
        sys_sleep(2);
    }
    return got == n ? 0 : -1;
}

static void wr_all(int fd, const unsigned char *p, int n) {
    int done = 0;
    while (done < n) {
        long w = sys_write(fd, p + done, (size_t)(n - done > 1000 ? 1000 : n - done));
        if (w <= 0) {
            sys_sleep(2);
            continue;
        }
        done += (int)w;
    }
}

static int svc_serve(void) {
    int rq[2], rp[2];
    if (sys_pipe(rq) != 0 || sys_pipe(rp) != 0) {
        p("[tlsd] 建管道失败，服务起不来\n");
        return 1;
    }
    if (sys_register("tls.req", rq[1]) != 0 || sys_register("tls.rep", rp[0]) != 0) {
        p("[tlsd] 注册服务名失败\n");
        return 1;
    }
    p("[tlsd] 服务态就绪：tls.req / tls.rep\n");

    /* b61：开机自证。服务被动等着被问，问题是没人问就永远不知道这条路通不通——
     * 网卡交回内核自带驱动时更是如此（b60 之前那几条 https 日志其实是内核自检打的，
     * 自检撤掉之后退化路径就彻底哑了）。所以服务一起来，自己先取一次页。 */
    {
        static char zh[96];
        static int g_self_ip_only = 0;   /* 解析不通时，改用字面地址验握手 */
        int zn = -1;
        unsigned long t0 = 0, dt = 0;
        extern void rpc_stats_reset(void);
        /* b62：先单独把域名解析量一次，再量取页。混在一起看的话，
         * 分不清是 DNS 慢还是握手慢。 */
        {
            unsigned char dip[4] = {0, 0, 0, 0};
            unsigned long d0 = sys_uptime();
            int dok = net_resolve("example.com", dip, 9000);   /* b151：netd 那边最长问三台 7.2 s，4 s 会先判死 */
            unsigned long dd = sys_uptime() - d0;
            if (dok) {
                kprintf("[tlsd] 自证解析：example.com = %u.%u.%u.%u，%lu ms\n",
                        dip[0], dip[1], dip[2], dip[3], dd);
            } else {
                kprintf("[tlsd] 自证解析失败，%lu ms\n", dd);
                /* b154：解析不通不等于路不通。这里跑一次对照实验：
                 *   连网关（纯二层，不过出口策略） vs 连外网地址（要过那道门）。
                 * 两个结果一对照，就知道该修我们的栈还是该去找网络。 */
                unsigned char gw[4] = {0, 0, 0, 0};
                if (net_gateway(gw)) {
                    kprintf("[tlsd] 网关 %u.%u.%u.%u，做个 TCP 对照\n", gw[0], gw[1], gw[2], gw[3]);
                    net_tcp_probe(gw, 53, 0);   /* 路由器的 TCP DNS，多数 dnsmasq 都开着 */
                    net_tcp_probe(gw, 80, 0);
                    net_tcp_probe(gw, 443, 0);
                } else {
                    kprintf("[tlsd] 网关地址也没拿到，对照实验跳过\n");
                }
                unsigned char dns2[4] = {223, 5, 5, 5};
                net_tcp_probe(dns2, 53, 0);   /* 公共解析器基本都开 TCP 53 */
                unsigned char ext[4] = {104, 20, 23, 154};
                net_tcp_probe(ext, 443, 0);
                /* b151：这台机器的局域网把外部 UDP 53 掐了，域名解析必然失败。
                 * 自证要分得清「TCP/TLS 不通」和「域名解析不通」，所以解析失败时
                 * 退到 example.com 的一个字面地址，只验握手与取页这一截。 */
                g_self_ip_only = 1;
            }
        }
        /* b62：一次不成就退避再试。开机那几秒 DNS/ARP 都可能还没热，
         * 一次就判死会把「暂时没准备好」写成「这条路不通」。 */
        rpc_stats_reset();
        for (int attempt = 1; attempt <= 3; attempt++) {
            t0 = sys_uptime();
            zn = tls_https_get(g_self_ip_only ? "104.20.23.154" : "example.com", "/",
                               zh, (int)sizeof(zh) - 1);
            dt = sys_uptime() - t0;
            if (zn > 0) {
                zh[zn] = 0;
                char line[24];
                int ln = 0;
                while (ln < 20 && zh[ln] && zh[ln] != '\n' && zh[ln] != '\r') {
                    line[ln] = zh[ln];
                    ln++;
                }
                line[ln] = 0;
                kprintf("[tlsd] 开机自证（第 %d 次）：example.com 取回 %d 字节，%lu ms，首行「%s」\n",
                        attempt, zn, dt, line);
                break;
            }
            kprintf("[tlsd] 开机自证第 %d 次失败 rc=%d，%lu ms，退避 1 s 再试\n", attempt, zn, dt);
            sys_sleep(1000);
        }
        if (zn <= 0) {
            kprintf("[tlsd] 开机自证三次都没成（服务照常开着，等客户端来问）\n");
        }
        {
            unsigned rd = 0, sl = 0;
            extern int net_tcp_stat(unsigned *rounds, unsigned *slow);
            if (net_tcp_stat(&rd, &sl)) {
                kprintf("[tlsd] TCP 状态机 recv：累计 %u 轮，50 轮空转 %u 次\n", rd, sl);
            }
        }
        {
            extern int g_rpc_count;
            extern unsigned long g_rpc_ms;
            extern int g_rpc_n[12];
            extern unsigned long g_rpc_t[12];
            kprintf("[tlsd] 自证里走 74 号 %d 次 / %lu ms；open %d 次 %lu ms，send %d 次 %lu ms，"
                "recv %d 次 %lu ms，close %d 次 %lu ms\n",
                g_rpc_count, g_rpc_ms,
                g_rpc_n[8], g_rpc_t[8], g_rpc_n[9], g_rpc_t[9],
                g_rpc_n[10], g_rpc_t[10], g_rpc_n[11], g_rpc_t[11]);
        }
    }

    int served = 0;
    for (;;) {
        unsigned char hdr[4];
        if (rd_full(rq[0], hdr, 4) != 0) {
            /* 没有请求就睡一会儿，别空转烧 CPU */
            sys_sleep(8);
            continue;
        }
        unsigned n = g32(hdr);
        if (n == 0 || n > 200) {
            continue;
        }
        if (rd_full(rq[0], (unsigned char *)g_rbuf, (int)n) != 0) {
            continue;
        }
        g_rbuf[n] = 0;

        /* 拆 URL：https://host/path */
        const char *u = g_rbuf;
        if (u[0] == 'h' && u[1] == 't' && u[2] == 't' && u[3] == 'p' && u[4] == 's' && u[5] == ':' &&
            u[6] == '/' && u[7] == '/') {
            u += 8;
        } else {
            unsigned char rh[8];
            w32(rh, (unsigned)0xFFFFFFFFu); /* -1 */
            w32(rh + 4, 0);
            wr_all(rp[1], rh, 8);
            continue;
        }
        char host[160];
        char path[256];
        int hn = 0, pn = 0;
        while (u[hn] && u[hn] != '/' && hn < (int)sizeof(host) - 1) {
            host[hn] = u[hn];
            hn++;
        }
        host[hn] = 0;
        if (u[hn] == '/') {
            while (u[hn + pn] && pn < (int)sizeof(path) - 1) {
                path[pn] = u[hn + pn];
                pn++;
            }
        } else {
            path[pn++] = '/';
        }
        path[pn] = 0;
        if (!hn) {
            unsigned char rh[8];
            w32(rh, (unsigned)0xFFFFFFFFu);
            w32(rh + 4, 0);
            wr_all(rp[1], rh, 8);
            continue;
        }

        int got = tls_https_get(host, path, g_rbuf, TLS_REQ_OUT - 1);
        unsigned char rh[8];
        if (got > 0) {
            w32(rh, 0);
            w32(rh + 4, (unsigned)got);
            wr_all(rp[1], rh, 8);
            wr_all(rp[1], (unsigned char *)g_rbuf, got);
            served++;
            kprintf("[tlsd] 服务第 %d 次：%s 取回 %d 字节\n", served, host, got);
        } else {
            w32(rh, (unsigned)(0xFFFFFFFEu)); /* -2 握手/取页失败 */
            w32(rh + 4, 0);
            wr_all(rp[1], rh, 8);
            kprintf("[tlsd] 取页失败 host=%s rc=%d\n", host, got);
        }
    }
}

/* ---------- 自证态 ---------- */

int main(void) {
    char args[128];
    args[0] = 0;
    sys_args(args, (int)sizeof(args));
    int self = 0;
    for (int i = 0; args[i]; i++) {
        if (args[i] == 's' && args[i + 1] == 'e' && args[i + 2] == 'l' && args[i + 3] == 'f') {
            self = 1;
            break;
        }
    }
    if (!self) {
        return svc_serve();
    }
    const char *host = "example.com";
    const char *path = "/";
    const char *url = "https://example.com/";

    p("[tlsd] QK 0.3 第二刀：TLS 在 ring3 里跑\n");
    p("[tlsd] 先自检搬过来的密码学：");
    int ct = crypto_selftest();
    p(ct == 0 ? "通过\n" : "失败\n");
    p("[tlsd] 目标 ");
    p(url);
    p("\n");

    /* 一、ring3 这一路：DNS/TCP 都问 netd，握手与加解密在本地 */
    int n1 = tls_https_get(host, path, g_page, (int)sizeof(g_page) - 1);
    if (n1 > 0) {
        g_page[n1] = 0;
        p("[tlsd] ring3 TLS 取回 ");
        pdec(n1);
        p(" 字节\n");
        digest("[tlsd] ring3 正文 sha256 头 8 字节 ", g_page, n1);
        first_lines("[tlsd] ring3 首行 ", g_page, n1);
    } else {
        p("[tlsd] ring3 TLS 失败 rc=");
        pdec(n1);
        p("\n");
    }

    /* 二、内核那一路：46 号系统调用，还是老的 kernel/tls.c */
    int n2 = (int)sys_https(url, g_page2, (int)sizeof(g_page2) - 1);
    if (n2 > 0) {
        g_page2[n2] = 0;
        p("[tlsd] 内核 TLS 取回 ");
        pdec(n2);
        p(" 字节\n");
        digest("[tlsd] 内核 正文 sha256 头 8 字节 ", g_page2, n2);
        first_lines("[tlsd] 内核 首行 ", g_page2, n2);
    } else if (n2 == -38) {
        p("[tlsd] 内核那一路已退役（46 号回 -38），对照轨收工\n");
    } else {
        p("[tlsd] 内核 TLS 失败 rc=");
        pdec(n2);
        p("\n");
    }

    /* 三、比对：同一份正文才算搬家成功（内核轨退役后这一段自动跳过） */
    if (n1 > 0 && n2 > 0) {
        if (n1 != n2) {
            p("[tlsd] 两份长度不一样（");
            pdec(n1);
            p(" vs ");
            pdec(n2);
            p("），先按短的那份比\n");
        }
        /* 两次请求隔了几百毫秒，HTTP 头里的 Date 一定不一样，
         * 所以比的是空行之后的正文；头本身只报"能不能对齐到同一位置"。 */
        int b1 = body_start(g_page, n1);
        int b2 = body_start(g_page2, n2);
        int l1 = n1 - b1;
        int l2 = n2 - b2;
        p("[tlsd] 正文长度 ");
        pdec(l1);
        p(" vs ");
        pdec(l2);
        p("\n");
        int cmp = l1 < l2 ? l1 : l2;
        int diff = -1;
        for (int i = 0; i < cmp; i++) {
            if (g_page[b1 + i] != g_page2[b2 + i]) {
                diff = i;
                break;
            }
        }
        if (diff < 0 && l1 == l2) {
            p("[tlsd] 结论：两份正文逐字节一致，ring3 的 TLS 已经能接班\n");
        } else if (diff < 0) {
            p("[tlsd] 结论：正文前缀一致（长度不同，站点那边内容在变）\n");
        } else {
            p("[tlsd] 结论：正文第 ");
            pdec(diff);
            p(" 字节起开始不同\n");
        }
    }

    p("[tlsd] 完\n");
    return 0;
}

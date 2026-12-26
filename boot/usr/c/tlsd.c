/* tlsd.qe —— QK 0.3 第二刀：TLS 搬出内核，在 ring3 里跑一轮
 *
 * 这一版不做服务端、也不劫持浏览器，就干一件事：拿同一条 URL，
 * 先用"ring3 的 TLS"取一次，再用"内核的 46 号系统调用"取一次，
 * 然后比对字节、打印摘要。
 *
 * 两条路跑出来的页面必须一模一样，才允许下一步把浏览器切过来、
 * 把内核里的 tls.c / x509.c / crypto.c / https 系统调用删掉。
 * 现在两边都还在，双轨并存就是这个意思。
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

int main(void) {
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
    } else {
        p("[tlsd] 内核 TLS 失败 rc=");
        pdec(n2);
        p("\n");
    }

    /* 三、比对：同一份正文才算搬家成功 */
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

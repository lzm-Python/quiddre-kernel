/* Quiddre Kernel 0.2 b42 —— qbrowser.qe，第一个第一方浏览器
 *
 * 取页面只有一条路：sys_https(url, buf, cap)，也就是 46 号系统调用。
 * 它后面是 b38 的 e1000/ARP/UDP/DHCP/DNS、b39 的 TCP、b40 的 TLS 1.3、
 * b41 的证书链验签。所以这一页能到手，本身就意味着握手成了、签名验过了。
 *
 * 这一版只做纯文本：解 HTTP 响应头、剥 HTML 标签、按显示宽度折行，
 * 然后写进外壳给的这个应用窗口。图形排版（CSS 盒模型）留到后面。
 */
#include "libc.h"

/* b43：解压与 URL 拼接放在 qinflat.c，直接编进同一个编译单元——
 * QK 的 .qe 是 crt0+libc+一个 .o 链出来的，多一个 .o 就得改 Makefile 规则，
 * 而这两块本来就只服务浏览器。 */
#include "qinflat.c"

#define PAGE_MAX 65536
#define COLS 72

static int T = -1;          /* 应用窗口的控制台服务 */
static char g_svc[10] = "tty";
static char page[PAGE_MAX];   /* 原始响应，头 + 正文 */
static char body[PAGE_MAX];   /* 正文（已解块、已解压） */
static char plain[PAGE_MAX];  /* gzip/deflate 解开之后的明文 */

/* ---------------- 输出：按列宽折行 ---------------- */

static char lb[COLS * 4 + 8];
static int ll, lw;

static void out_raw(const char *s, int n) {
    if (T >= 0 && n > 0) {
        sys_write(T, s, (size_t)n);
    }
}

/* b43：应用窗口只有 200 行，长页要能分页看。
 * g_skip 之前的行只数不显示，g_show 是本页已显示行数，g_more 是还没显示的。 */
static int g_skip;
static int g_seen;
static int g_show;
static int g_more;

#define PAGE_LINES 150

static void flush_line(void) {
    lb[ll] = 0;
    g_seen++;
    if (g_seen > g_skip) {
        if (g_show < PAGE_LINES) {
            out_raw(lb, ll);
            out_raw("\n", 1);
            g_show++;
        } else {
            g_more++;
        }
    }
    ll = 0;
    lw = 0;
}

static void put_bytes(const char *b, int n, int w) {
    if (lw + w > COLS && lw > 0) {
        flush_line();
    }
    for (int i = 0; i < n && ll < (int)sizeof(lb) - 2; i++) {
        lb[ll++] = b[i];
    }
    lw += w;
}

/* UTF-8 一个码点：返回消耗的字节数，*w 是它占几列 */
static int dec_utf8(const char *s, int n, unsigned *cp, int *w) {
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) {
        *cp = c;
        *w = 1;
        return 1;
    }
    int k = 0;
    unsigned v = 0;
    if ((c & 0xE0) == 0xC0) {
        k = 1;
        v = c & 0x1F;
    } else if ((c & 0xF0) == 0xE0) {
        k = 2;
        v = c & 0x0F;
    } else if ((c & 0xF8) == 0xF0) {
        k = 3;
        v = c & 0x07;
    } else {
        *cp = '?';
        *w = 1;
        return 1;
    }
    if (1 + k > n) {
        *cp = '?';
        *w = 1;
        return 1;
    }
    for (int i = 1; i <= k; i++) {
        unsigned char cc = (unsigned char)s[i];
        if ((cc & 0xC0) != 0x80) {
            *cp = '?';
            *w = 1;
            return 1;
        }
        v = (v << 6) | (unsigned)(cc & 0x3F);
    }
    *cp = v;
    *w = (v < 0x80) ? 1 : ((v >= 0x1100 && v <= 0xFFFF) ? 2 : 1);
    return 1 + k;
}

static void put_cp(unsigned cp) {
    char b[4];
    int n, w;
    if (cp < 0x80) {
        b[0] = (char)cp;
        n = 1;
        w = 1;
    } else if (cp < 0x800) {
        b[0] = (char)(0xC0 | (cp >> 6));
        b[1] = (char)(0x80 | (cp & 0x3F));
        n = 2;
        w = 2;
    } else {
        b[0] = (char)(0xE0 | (cp >> 12));
        b[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        b[2] = (char)(0x80 | (cp & 0x3F));
        n = 3;
        w = (cp >= 0x1100) ? 2 : 1;
    }
    put_bytes(b, n, w);
}

static void out_str(const char *s) {
    int n = 0;
    while (s[n]) {
        n++;
    }
    out_raw(s, n);
}

static void out_num(unsigned v) {
    char b[16];
    int i = 0;
    if (!v) {
        out_raw("0", 1);
        return;
    }
    while (v) {
        b[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    for (int k = i - 1; k >= 0; k--) {
        out_raw(&b[k], 1);
    }
}

/* ---------------- HTML：实体、标签、正文 ---------------- */

static int low(int c) {
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

static int eqi(const char *a, const char *b) {
    while (*a && *b) {
        if (low(*a) != low(*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* &amp; / &#39; / &#x2F; */
static int entity(const char *s, int n, unsigned *cp) {
    static const struct {
        const char *k;
        unsigned v;
    } tab[] = {
        {"amp", '&'}, {"lt", '<'}, {"gt", '>'}, {"quot", '"'}, {"apos", '\''},
        {"nbsp", ' '}, {"mdash", 0x2014}, {"ndash", 0x2013}, {"hellip", 0x2026},
        {"lsquo", 0x2018}, {"rsquo", 0x2019}, {"ldquo", 0x201C}, {"rdquo", 0x201D},
        {"middot", 0x00B7}, {"times", 0x00D7}, {"copy", 0x00A9}, {"reg", 0x00AE},
        {"trade", 0x2122}, {"deg", 0x00B0}, {"laquo", 0x00AB}, {"raquo", 0x00BB},
        {"bull", 0x2022}, {"larr", 0x2190}, {"rarr", 0x2192}, {"uarr", 0x2191},
        {"darr", 0x2193}, {"ge", 0x2265}, {"le", 0x2264}, {"ne", 0x2260},
    };
    if (n < 2 || s[0] != '&') {
        return 0;
    }
    if (s[1] == '#') {
        int i = 2, hex = 0;
        unsigned v = 0;
        if (i < n && (s[i] == 'x' || s[i] == 'X')) {
            hex = 1;
            i++;
        }
        int st = i;
        while (i < n && s[i] != ';') {
            int c = s[i];
            unsigned d;
            if (c >= '0' && c <= '9') {
                d = (unsigned)(c - '0');
            } else if (hex && low(c) >= 'a' && low(c) <= 'f') {
                d = (unsigned)(low(c) - 'a' + 10);
            } else {
                return 0;
            }
            v = v * (hex ? 16u : 10u) + d;
            i++;
            if (v > 0x10FFFF) {
                return 0;
            }
        }
        if (i >= n || i == st || s[i] != ';' || v == 0) {
            return 0;
        }
        *cp = v;
        return i + 1;
    }
    int i = 1;
    while (i < n && s[i] != ';' && i < 12) {
        i++;
    }
    if (i >= n || s[i] != ';') {
        return 0;
    }
    for (unsigned k = 0; k < sizeof(tab) / sizeof(tab[0]); k++) {
        int m = 0;
        while (tab[k].k[m]) {
            if (1 + m >= i || low(s[1 + m]) != tab[k].k[m]) {
                break;
            }
            m++;
        }
        if (!tab[k].k[m] && 1 + m == i) {
            *cp = tab[k].v;
            return i + 1;
        }
    }
    return 0;
}

/* 读一个标签名：<p> / </div> / <h1 class=...> */
static int tag_name(const char *s, int i, int n, char *out, int omax, int *closing) {
    int k = 0;
    *closing = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\n' || s[i] == '\r' || s[i] == '\t')) {
        i++;
    }
    if (i < n && s[i] == '/') {
        *closing = 1;
        i++;
    }
    while (i < n && k < omax - 1) {
        int c = s[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
            break;
        }
        out[k++] = (char)low(c);
        i++;
    }
    out[k] = 0;
    return i;
}

static int block_tag(const char *t) {
    static const char *bt[] = {"p",  "div", "br", "tr", "li", "h1", "h2", "h3", "h4", "h5",
                               "h6", "blockquote", "table", "ul", "ol", "dl", "hr", "section",
                               "article", "header", "footer", "nav", "main", "figure", "pre"};
    for (unsigned k = 0; k < sizeof(bt) / sizeof(bt[0]); k++) {
        int m = 0;
        while (bt[k][m] && t[m] == bt[k][m]) {
            m++;
        }
        if (!bt[k][m] && !t[m]) {
            return 1;
        }
    }
    return 0;
}

static char g_title[80];

/* 前缀比较：eqi 要求两串一起到头，用来认标签会永远不成立（后面还有 '>'） */
static int eqpre(const char *a, const char *b) {
    while (*b) {
        if (low(*a) != low(*b)) {
            return 0;
        }
        a++;
        b++;
    }
    return 1;
}

static void grab_title(const char *s, int n) {
    int at = -1;
    for (int i = 0; i + 6 < n; i++) {
        if (s[i] == '<' && eqpre(s + i + 1, "title")) {
            at = i + 6;
            break;
        }
    }
    if (at < 0) {
        return;
    }
    while (at < n && s[at] != '>') {
        at++;
    }
    at++;
    int k = 0;
    while (at < n && k < (int)sizeof(g_title) - 1 && s[at] != '<') {
        unsigned cp;
        int w;
        int adv = entity(s + at, n - at, &cp);
        if (adv) {
            at += adv;
        } else {
            adv = dec_utf8(s + at, n - at, &cp, &w);
            at += adv;
        }
        if (cp == '\n' || cp == '\r' || cp == '\t') {
            cp = ' ';
        }
        if (cp < 0x20) {
            continue;
        }
        if (cp < 0x80) {
            g_title[k++] = (char)cp;
        } else {
            char b[4];
            int bn;
            if (cp < 0x800) {
                b[0] = (char)(0xC0 | (cp >> 6));
                b[1] = (char)(0x80 | (cp & 0x3F));
                bn = 2;
            } else {
                b[0] = (char)(0xE0 | (cp >> 12));
                b[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                b[2] = (char)(0x80 | (cp & 0x3F));
                bn = 3;
            }
            for (int q = 0; q < bn && k < (int)sizeof(g_title) - 1; q++) {
                g_title[k++] = b[q];
            }
        }
    }
    g_title[k] = 0;
}

static int g_lines;

/* 把 HTML 正文掏成可读文本，逐行写出去 */
static void html_render(const char *s, int n) {
    int skip = 0;       /* 在 <script>/<style> 里 */
    char skip_tag[8] = "";
    int pending_nl = 0;

    for (int i = 0; i < n;) {
        if (pending_nl && !skip) {
            if (lw > 0) {
                flush_line();
            }
            pending_nl = 0;
        }
        /* 在 head/script/style 里：正文一个字都不要，只认标签（为了找到结束标签） */
        if (skip && s[i] != '<') {
            i++;
            continue;
        }
        if (s[i] == '<') {
            if (i + 3 < n && s[i + 1] == '!' && s[i + 2] == '-' && s[i + 3] == '-') {
                int e = i + 4;
                while (e + 2 < n && !(s[e] == '-' && s[e + 1] == '-' && s[e + 2] == '>')) {
                    e++;
                }
                i = (e + 2 < n) ? e + 3 : n;
                continue;
            }
            char tn[16];
            int closing;
            int j = tag_name(s, i + 1, n, tn, (int)sizeof(tn), &closing);
            int e = j;
            while (e < n && s[e] != '>') {
                e++;
            }
            i = (e < n) ? e + 1 : n;
            if (skip) {
                if (closing && eqi(tn, skip_tag)) {
                    skip = 0;
                }
                continue;
            }
            /* <head> 里的 title 已经单独抽过一遍，剩下的 meta/link/style 都不要混进正文 */
            if (!closing && eqi(tn, "head")) {
                skip = 1;
                skip_tag[0] = 'h';
                skip_tag[1] = 'e';
                skip_tag[2] = 'a';
                skip_tag[3] = 'd';
                skip_tag[4] = 0;
                continue;
            }
            if (!closing && (eqi(tn, "script") || eqi(tn, "style"))) {
                skip = 1;
                int k = 0;
                for (; tn[k] && k < 7; k++) {
                    skip_tag[k] = tn[k];
                }
                skip_tag[k] = 0;
                continue;
            }
            if (eqi(tn, "br")) {
                pending_nl = 1;
                continue;
            }
            if (block_tag(tn)) {
                pending_nl = 1;
                continue;
            }
            if (eqi(tn, "td") || eqi(tn, "th")) {
                if (lw > 0) {
                    put_bytes("  ", 2, 2);
                }
                continue;
            }
            continue;   /* 其余标签一律当不存在 */
        }
        if (s[i] == '&') {
            unsigned cp;
            int adv = entity(s + i, n - i, &cp);
            if (adv) {
                i += adv;
                if (cp == ' ') {
                    if (lw > 0) {
                        put_bytes(" ", 1, 1);
                    }
                } else {
                    put_cp(cp);
                }
                continue;
            }
        }
        /* 必须当无符号读：s[i] 是 char，中文的首字节 0xE4 按有符号看是 -28，
         * 会被下面 "c < 0x20 当控制字符丢掉" 那一条整段吞掉，表现为中文一个字不剩 */
        unsigned char c = (unsigned char)s[i];
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (lw > 0 && lw < COLS) {
                put_bytes(" ", 1, 1);
            }
            i++;
            continue;
        }
        if (c < 0x20) {
            i++;
            continue;
        }
        unsigned cp;
        int w;
        i += dec_utf8(s + i, n - i, &cp, &w);
        put_cp(cp);
    }
    if (lw > 0) {
        flush_line();
        g_lines++;
    }
}

/* ---------------- HTTP 响应 ---------------- */

static struct {
    int status;
    int chunked;
    int body_off;
} g_resp;

/* 在头部区里找 name: value，值里是否含 token */
static int hdr_tok(const char *h, int n, const char *name, const char *tok) {
    int nl = 0, tl = 0;
    while (name[nl]) {
        nl++;
    }
    while (tok[tl]) {
        tl++;
    }
    int i = 0;
    while (i < n) {
        int ls = i;
        while (i < n && h[i] != '\n') {
            i++;
        }
        int le = i;
        int p = ls;
        while (p < le && (h[p] == ' ' || h[p] == '\t')) {
            p++;
        }
        int m = 0;
        while (p + m < le && m < nl && low(h[p + m]) == low(name[m])) {
            m++;
        }
        if (m == nl && p + m < le && h[p + m] == ':') {
            p += m + 1;
            while (p < le && (h[p] == ' ' || h[p] == '\t')) {
                p++;
            }
            int ve = le;
            while (ve > p && (h[ve - 1] == '\r' || h[ve - 1] == '\n')) {
                ve--;
            }
            for (int q = p; q + tl <= ve; q++) {
                int k = 0;
                while (k < tl && low(h[q + k]) == low(tok[k])) {
                    k++;
                }
                if (k == tl) {
                    return 1;
                }
            }
            return 0;
        }
        i = le + 1;
    }
    return 0;
}

/* 取某个头的值（去掉首尾空白），成功返回 1 */
static int hdr_get(const char *h, int n, const char *name, char *out, int omax) {
    int nl = 0;
    while (name[nl]) {
        nl++;
    }
    int i = 0;
    while (i < n) {
        int ls = i;
        while (i < n && h[i] != '\n') {
            i++;
        }
        int le = i;
        int p = ls;
        while (p < le && (h[p] == ' ' || h[p] == '\t')) {
            p++;
        }
        int m = 0;
        while (p + m < le && m < nl && low(h[p + m]) == low(name[m])) {
            m++;
        }
        if (m == nl && p + m < le && h[p + m] == ':') {
            p += m + 1;
            while (p < le && (h[p] == ' ' || h[p] == '\t')) {
                p++;
            }
            int ve = le;
            while (ve > p && (h[ve - 1] == '\r' || h[ve - 1] == ' ' || h[ve - 1] == '\t')) {
                ve--;
            }
            int k = 0;
            while (p < ve && k < omax - 1) {
                out[k++] = h[p++];
            }
            out[k] = 0;
            return 1;
        }
        i = le + 1;
    }
    return 0;
}

static int split_response(int n) {
    int i = 0;
    g_resp.status = 0;
    g_resp.chunked = 0;
    if (n > 5 && page[0] == 'H' && page[1] == 'T' && page[2] == 'T' && page[3] == 'P') {
        int p = 5;
        while (p < n && page[p] != ' ') {
            p++;
        }
        p++;
        int v = 0;
        while (p < n && page[p] >= '0' && page[p] <= '9') {
            v = v * 10 + (page[p] - '0');
            p++;
        }
        g_resp.status = v;
    }
    /* 头部结束标记是 \r\n\r\n——是四个字节，别按三个字节去凑 */
    int hend = -1;
    for (i = 0; i + 1 < n; i++) {
        if (page[i] == '\n' && page[i + 1] == '\n') {
            hend = i + 2;
            break;
        }
        if (i + 3 < n && page[i] == '\r' && page[i + 1] == '\n' && page[i + 2] == '\r' &&
            page[i + 3] == '\n') {
            hend = i + 4;
            break;
        }
    }
    if (hend < 0) {
        return -1;
    }
    g_resp.body_off = hend;
    if (hdr_tok(page, hend, "transfer-encoding", "chunked")) {
        g_resp.chunked = 1;
    }
    return 0;
}

/* chunked 解码，就地压到 body[] */
static int dechunk(const char *src, int n) {
    int i = 0, o = 0;
    while (i < n) {
        unsigned sz = 0;
        int digits = 0;
        while (i < n) {
            int c = low(src[i]);
            int d;
            if (c >= '0' && c <= '9') {
                d = c - '0';
            } else if (c >= 'a' && c <= 'f') {
                d = c - 'a' + 10;
            } else {
                break;
            }
            sz = sz * 16u + (unsigned)d;
            i++;
            digits++;
            if (sz > (unsigned)PAGE_MAX) {
                return o;
            }
        }
        if (!digits) {
            break;
        }
        while (i < n && src[i] != '\n') {
            i++;   /* 分块扩展名 / CR */
        }
        i++;
        if (sz == 0) {
            break;
        }
        for (unsigned k = 0; k < sz && i < n; k++, i++, o++) {
            if (o < PAGE_MAX - 1) {
                body[o] = src[i];
            }
        }
    }
    return o;
}

/* ---------------- 主流程 ---------------- */

static int app_open(void) {
    for (int i = 0; i < 200; i++) {
        int fd = (int)sys_connect(g_svc);
        if (fd >= 0) {
            return fd;
        }
        sys_sleep(20);
    }
    return -1;
}

static void rule(char c, int n, const char *l, const char *r) {
    out_raw(l, 1);
    for (int i = 0; i < n; i++) {
        out_raw(&c, 1);
    }
    out_raw(r, 1);
    out_raw("\n", 1);
}

#ifdef QB_HOST_TEST
/* 主机端单测（tools/test_qbrowser.c）只借壳：把解析函数原样拉出来跑真响应，
 * 不碰 syscall。这几个钩子只在测试编译时存在。 */
void qb_set_out(int fd) { T = fd; }
void qb_load(const char *src, int n) {
    int i;
    for (i = 0; i < n && i < PAGE_MAX - 1; i++) {
        page[i] = src[i];
    }
    page[i] = 0;
}
int qb_split(int n) { return split_response(n); }
int qb_status(void) { return g_resp.status; }
int qb_body_len(int n) {
    if (g_resp.chunked) {
        return dechunk(page + g_resp.body_off, n - g_resp.body_off);
    }
    int bn = n - g_resp.body_off;
    for (int i = 0; i < bn; i++) {
        body[i] = page[g_resp.body_off + i];
    }
    body[bn] = 0;
    return bn;
}
const char *qb_body(void) { return body; }
#endif

#ifndef QB_HOST_TEST
int main(void) {
    char args[160];
    char url[256];
    char cur[256];
    args[0] = 0;
    url[0] = 0;
    sys_args(args, (int)sizeof(args));
    for (int i = 0; args[i];) {
        char tok[256];
        int k = 0;
        while (args[i] && args[i] != ' ' && k < 255) {
            tok[k++] = args[i++];
        }
        tok[k] = 0;
        while (args[i] == ' ') {
            i++;
        }
        if (!k) {
            continue;
        }
        if (k > 8 && tok[0] == 'h' && tok[1] == 't' && tok[2] == 't' && tok[3] == 'p' && tok[4] == 's' &&
            tok[5] == ':') {
            for (int j = 0; j <= k && j < (int)sizeof(url) - 1; j++) {
                url[j] = tok[j];
            }
        } else if (k > 7 && tok[0] == 'h' && tok[1] == 't' && tok[2] == 't' && tok[3] == 'p' && tok[4] == ':') {
            for (int j = 0; j <= k && j < (int)sizeof(url) - 1; j++) {
                url[j] = tok[j];
            }
        } else if (k > 5 && tok[0] == 'f' && tok[1] == 'r' && tok[2] == 'o' && tok[3] == 'm' && tok[4] == '=') {
            int v = 0;
            for (int j = 5; tok[j] >= '0' && tok[j] <= '9'; j++) {
                v = v * 10 + (tok[j] - '0');
            }
            g_skip = v;
        } else if (k < 9) {
            for (int j = 0; j <= k; j++) {
                g_svc[j] = tok[j];
            }
        }
    }
    if (!url[0]) {
        /* 没有网址时的默认页：能连上就证明整条链是通的 */
        str_copy(url, (int)sizeof(url), "https://example.com/");
    }
    int is_tls = (url[0] == 'h' && url[1] == 't' && url[2] == 't' && url[3] == 'p' && url[4] == 's');

    if (g_svc[0] == 'l' && g_svc[1] == 'o' && g_svc[2] == 'g' && g_svc[3] == 0) {
        T = 1;   /* 无界面自检：直接写串口控制台 */
    } else {
        T = app_open();
    }
    if (T < 0) {
        return 1;
    }

    out_str("\n");
    out_str("  Quiddre Browser   0.2.0   qbrowser.qe\n");
    if (is_tls) {
        out_str("  TLS 1.3 / AES-128-GCM / X25519   证书链由内核验签\n");
    } else {
        out_str("  明文 HTTP · 这条连接没有加密，也没有证书可验\n");
    }
    rule('-', COLS, "  ", "");
    out_str("  地址  ");
    out_str(url);
    if (g_skip > 0) {
        out_str("    （从第 ");
        out_num((unsigned)g_skip);
        out_str(" 行起）");
    }
    out_str("\n\n");
    flush_line();

    out_str("  正在取页 ...\n");
    flush_line();

    /* 取页 + 跟随跳转。响应只取到一半、或者网关偶发半截，都重试一次再说。 */
    str_copy(cur, (int)sizeof(cur), url);
    long got = 0;
    int n = 0;
    int hops = 0;
    for (;;) {
        got = 0;
        n = 0;
        for (int attempt = 0; attempt < 3; attempt++) {
            got = sys_https(cur, page, PAGE_MAX);
            if (got > 0) {
                n = (int)got;
                if (split_response(n) == 0) {
                    break;
                }
            }
            if (attempt < 2) {
                out_str("  响应不完整（收到 ");
                out_num((unsigned)n);
                out_str(" 字节，状态 ");
                out_num((unsigned)g_resp.status);
                out_str("），重试 ...\n");
                flush_line();
                sys_sleep(400);
            }
        }
        if (got <= 0) {
            out_str("\n  取页失败（");
            out_num((unsigned)(-got));
            out_str("）\n\n");
            out_str("  可能原因：\n");
            out_str("    · 这台机器没有网卡，或者链路没起来\n");
            out_str("    · 目标站点的证书链锚不到内置的 16 张公共根\n");
            out_str("    · 出口被中间人重签过（云机房常见），签验不过就不放行\n");
            out_str("\n  https 页面验签不过就不显示 —— 这是 b41 定的规矩。\n");
            flush_line();
            return 0;
        }
        if (split_response(n) < 0) {
            out_str("\n  响应里没有找到头部结束的空行，放弃解析\n");
            flush_line();
            return 0;
        }
        if (g_resp.status >= 300 && g_resp.status < 400 && hops < 5) {
            char loc[256];
            if (hdr_get(page, g_resp.body_off, "location", loc, (int)sizeof(loc)) && loc[0]) {
                char next[256];
                if (qb_url_join(cur, loc, next, (int)sizeof(next)) == 0) {
                    out_str("  跳转 ");
                    out_num((unsigned)g_resp.status);
                    out_str(" → ");
                    out_str(next);
                    out_str("\n");
                    flush_line();
                    str_copy(cur, (int)sizeof(cur), next);
                    hops++;
                    continue;
                }
            }
        }
        break;
    }
    if (hops > 0) {
        is_tls = (cur[0] == 'h' && cur[1] == 't' && cur[2] == 't' && cur[3] == 'p' && cur[4] == 's');
    }

    /* 正文：解分块 → 解压缩 */
    int bn;
    if (g_resp.chunked) {
        bn = dechunk(page + g_resp.body_off, n - g_resp.body_off);
    } else {
        bn = n - g_resp.body_off;
        if (bn > PAGE_MAX - 1) {
            bn = PAGE_MAX - 1;
        }
        for (int i = 0; i < bn; i++) {
            body[i] = page[g_resp.body_off + i];
        }
    }
    if (bn < 0) {
        bn = 0;
    }
    body[bn] = 0;

    int enc = 0;
    if (hdr_tok(page, g_resp.body_off, "content-encoding", "gzip")) {
        enc = 1;
    } else if (hdr_tok(page, g_resp.body_off, "content-encoding", "deflate")) {
        enc = 2;
    }
    const char *src = body;
    int slen = bn;
    int plain_len = -1;
    if (enc) {
        plain_len = qb_gunzip((const unsigned char *)body, bn, (unsigned char *)plain, PAGE_MAX - 1);
        if (plain_len >= 0) {
            plain[plain_len] = 0;
            src = plain;
            slen = plain_len;
        }
    }

    /* 状态行 */
    out_str("\n  HTTP ");
    out_num((unsigned)g_resp.status);
    out_str("    ");
    out_num((unsigned)n);
    out_str(" 字节   正文 ");
    out_num((unsigned)bn);
    out_str(" 字节");
    if (g_resp.chunked) {
        out_str("·分块");
    }
    if (enc == 1) {
        out_str(plain_len >= 0 ? "·gzip 已解开 " : "·gzip 解不开 ");
        out_num((unsigned)(plain_len >= 0 ? plain_len : 0));
        out_str(" 字节");
    } else if (enc == 2) {
        out_str(plain_len >= 0 ? "·deflate 已解开 " : "·deflate 解不开 ");
        out_num((unsigned)(plain_len >= 0 ? plain_len : 0));
        out_str(" 字节");
    }
    if (plain_len > 0 && g_inflate_full) {
        out_str("（页面超过 64 KiB，只装了前面这一段）");
    }
    out_str("\n");
    grab_title(src, slen);
    if (g_title[0]) {
        out_str("  标题  ");
        out_str(g_title);
        out_str("\n");
    }
    rule('-', COLS, "  ", "");
    out_str("\n");

    ll = 0;
    lw = 0;
    html_render(src, slen);

    rule('-', COLS, "  ", "");
    out_str("  纯文本渲染 · 标签与脚本已剥离 · 折行 ");
    out_num(COLS);
    out_str(" 列\n");
    if (g_more > 0) {
        out_str("  共 ");
        out_num((unsigned)g_seen);
        out_str(" 行，本页显示第 ");
        out_num((unsigned)(g_skip + 1));
        out_str("~");
        out_num((unsigned)(g_skip + g_show));
        out_str(" 行；用 from=");
        out_num((unsigned)(g_skip + g_show));
        out_str(" 看下一页（还有 ");
        out_num((unsigned)g_more);
        out_str(" 行）\n");
    } else {
        out_str("  共 ");
        out_num((unsigned)g_seen);
        out_str(" 行，一页显示完\n");
    }
    if (is_tls) {
        out_str("  ");
        out_str(cur);
        out_str("\n  证书链已通过验签，页面内容未被篡改\n");
    } else {
        out_str("  ");
        out_str(cur);
        out_str("\n  明文连接：内容在链路上没有任何保护，可能被人改过\n");
    }
    flush_line();
    return 0;
}
#endif /* QB_HOST_TEST */

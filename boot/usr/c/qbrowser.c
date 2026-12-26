/* Quiddre Kernel 0.2 b42 —— qbrowser.qe，第一个第一方浏览器
 *
 * 取页面只有一条路：sys_https(url, buf, cap)，也就是 46 号系统调用。
 * 它后面是 b38 的 e1000/ARP/UDP/DHCP/DNS、b39 的 TCP、b40 的 TLS 1.3、
 * b41 的证书链验签。所以这一页能到手，本身就意味着握手成了、签名验过了。
 *
 * 这一版只做纯文本：解 HTTP 响应头、剥 HTML 标签、按显示宽度折行，
 * 然后写进外壳给的这个应用窗口。图形排版（CSS 盒模型）留到后面。
 */
#include "qkfs.h"
#include "libc.h"
int tls_fetch(const char *url, char *out, int cap);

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

/* b44：整帧重画的思路——正文先"抓"进 g_frame（不进窗口），
 * 之后每次按键只要从头切一段出来发，不用把 HTML 再解析一遍。 */
static char g_frame[PAGE_MAX];
static int g_flen;
static int g_capture;

#define HIST_MAX 32
#define TAB_MAX 4
static char g_hist[HIST_MAX][256];
static int g_hlen;
static int g_hpos = -1;
static char g_tab[TAB_MAX][256];
static int g_tabn = 1;
static int g_act;

#define BMK_MAX 24
static char g_bmk[BMK_MAX][256];
static char g_bmk_t[BMK_MAX][64];
static int g_bmn;
static int g_bmkview;   /* 当前这一屏是书签列表，不是网页 */

static char g_addr[160];
static int g_addrlen;
static int g_fresh = 1; /* 地址栏里是"当前页"而不是"刚敲的字"：第一个字符进来先清掉 */
static int g_inter;
static int g_input = -1;

static void addr_set(const char *u);



static void out_raw(const char *s, int n) {
    if (g_capture) {
        for (int i = 0; i < n && g_flen < PAGE_MAX - 2; i++) {
            g_frame[g_flen++] = s[i];
        }
        g_frame[g_flen] = 0;
        return;
    }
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
static int g_pagecap = PAGE_LINES; /* 抓帧时临时放大，好把整页都装进去 */

/* b45：行内格式开关（外壳 draw_rich 解释），零宽字节 */
static int g_center;   /* 标题居中 */
static int g_ind;      /* 缩进级数，一级 2 列 */
static int g_bullet;   /* 待落的前缀：0 无 1 圆点 2 有序号 */
static int g_olmode;   /* 1 = 有序表 */
static int g_oln[4];
static int g_pre;
static int g_b;    /* 粗体 */
static int g_lk;   /* 链接色 */
static int g_hd;   /* 标题色（外壳那边顺带加粗） */
static int g_qt;   /* 引用块 */
#define MAXLINK 24
static char g_lhref[MAXLINK][256];
static char g_ltxt[MAXLINK][64];
static int g_ltxtn[MAXLINK];
static int g_ln;
static int g_in_a = -1;
static int g_sel = -1;

static void put_bytes(const char *b, int n, int w);

static void fmt_toggle(unsigned char on_b, unsigned char off_b, int on) {
    char c = (char)(on ? on_b : off_b);
    put_bytes(&c, 1, 0);
}

static void vis_width(const char *s, int n, int *w) {
    int v = 0;
    for (int i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c >= 0x01 && c <= 0x06) {
            continue;
        }
        if (c < 0x80) {
            v += 1;
        } else if ((c & 0xC0) != 0x80) {
            v += 2;
        }
    }
    *w = v;
}

static void flush_line(void) {
    /* 行尾的空格和格式标记一律剪掉：空链接、图片锚点这类东西不该留下裸标记 */
    int e = ll;
    while (e > 0) {
        unsigned char c = (unsigned char)lb[e - 1];
        if (c == ' ' || c == '\t' || (c >= 0x01 && c <= 0x06)) {
            e--;
        } else {
            break;
        }
    }
    ll = e;
    lb[ll] = 0;
    if (g_center && ll > 0) {
        int vw = 0;
        vis_width(lb, ll, &vw);
        int pad = (COLS - vw) / 2;
        if (pad > 0 && pad + ll < (int)sizeof(lb) - 1) {
            for (int i = ll - 1; i >= 0; i--) {
                lb[i + pad] = lb[i];
            }
            for (int i = 0; i < pad; i++) {
                lb[i] = ' ';
            }
            ll += pad;
            lb[ll] = 0;
        }
    }
    g_seen++;
    if (g_seen > g_skip) {
        if (g_show < g_pagecap) {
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
    if (lw == 0 && w > 0 && n > 0) {
        for (int k = 0; k < g_ind; k++) {
            if (ll + 2 < (int)sizeof(lb) - 2) {
                lb[ll++] = ' ';
                lb[ll++] = ' ';
            }
        }
        lw += g_ind * 2;
        if (g_qt) {
            lb[ll++] = '|';
            lb[ll++] = ' ';
            lw += 2;
        }
        if (g_hd) {
            lb[ll++] = 0x05;
        }
        if (g_b) {
            lb[ll++] = 0x01;
        }
        if (g_lk) {
            lb[ll++] = 0x03;
        }
        if (g_bullet == 1) {
            lb[ll++] = '-';
            lb[ll++] = ' ';
            lw += 2;
            g_bullet = 0;
        } else if (g_bullet == 2) {
            int v = ++g_oln[g_ind < 4 ? g_ind : 3];
            char d[6];
            int dn = 0;
            if (v == 0) d[dn++] = '0';
            while (v > 0) { d[dn++] = (char)('0' + v % 10); v /= 10; }
            for (int q = dn - 1; q >= 0 && ll < (int)sizeof(lb) - 3; q--) lb[ll++] = d[q];
            lb[ll++] = '.';
            lb[ll++] = ' ';
            lw += dn + 2;
            g_bullet = 0;
        }
    }
    for (int i = 0; i < n && ll < (int)sizeof(lb) - 2; i++) {
        lb[ll++] = b[i];
    }
    lw += w;
    if (g_in_a >= 0 && g_in_a < MAXLINK) {
        for (int i = 0; i < n; i++) {
            unsigned char bc = (unsigned char)b[i];
            if (bc < 0x20 && bc != 0) {
                continue;
            }
            if (g_ltxtn[g_in_a] < (int)sizeof(g_ltxt[g_in_a]) - 1) {
                g_ltxt[g_in_a][g_ltxtn[g_in_a]++] = b[i];
                g_ltxt[g_in_a][g_ltxtn[g_in_a]] = 0;
            }
        }
    }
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
static char g_cur[256];   /* 当前页地址，链接相对地址要靠它拼接 */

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

/* b45：行内格式靠三个状态位。切换时当场吐一个标记，行首再重吐一遍，
 * 粗体/链接跨行都不会断（draw_rich 每行复位状态）。 */

/* 整行横线：走 lb/flush_line 这条路，才会计进总行数、分页不会错 */
static void frame_rule(char c, const char *pre) {
    int saved = g_center;
    g_center = 0;
    ll = 0;
    lw = 0;
    int k = 0;
    while (pre[k] && ll < (int)sizeof(lb) - 2) {
        lb[ll++] = pre[k];
        lw++;
        k++;
    }
    for (int i = k; i < COLS; i++) {
        lb[ll++] = c;
        lw++;
    }
    flush_line();
    g_center = saved;
}


/* 从 <a href="..."> 里把地址抠出来 */
static int attr_href(const char *s, int from, int to, char *out, int cap) {
    for (int i = from; i + 4 < to; i++) {
        if (low(s[i]) != 'h' || low(s[i + 1]) != 'r' || low(s[i + 2]) != 'e' || low(s[i + 3]) != 'f') {
            continue;
        }
        int p = i + 4;
        while (p < to && (s[p] == ' ' || s[p] == '\t')) {
            p++;
        }
        if (p >= to || s[p] != '=') {
            continue;
        }
        p++;
        while (p < to && (s[p] == ' ' || s[p] == '\t')) {
            p++;
        }
        char q = 0;
        if (p < to && (s[p] == '"' || s[p] == '\'')) {
            q = s[p++];
        }
        int k = 0;
        while (p < to && k < cap - 1) {
            char c = s[p];
            if (q && c == q) {
                break;
            }
            if (!q && (c == ' ' || c == '>' || c == '\t')) {
                break;
            }
            out[k++] = c;
            p++;
        }
        out[k] = 0;
        return k > 0;
    }
    return 0;
}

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
            /* b45：标题层级。h1 上下双线、h2 下单线、h3 起只留空行；全部加粗+标题色 */
            if (tn[0] == 'h' && tn[1] >= '1' && tn[1] <= '6' && tn[2] == 0) {
                int lv = tn[1] - '0';
                if (lw > 0) {
                    flush_line();
                }
                g_b = 0;
                g_lk = 0;
                g_hd = 0;
                g_center = 0;
                if (!closing) {
                    flush_line();                 /* 前空行 */
                    g_hd = 1;
                    g_b = 1;
                    if (lv == 1) {
                        frame_rule('=', "  ");
                    } else if (lv == 2) {
                        g_center = 1;
                    }
                } else {
                    if (lw > 0) {
                        flush_line();
                    }
                    g_hd = 0;
                    g_b = 0;
                    g_center = 0;
                    if (lv == 1) {
                        frame_rule('=', "  ");
                    } else if (lv == 2) {
                        frame_rule('-', "  ");
                    } else {
                        flush_line();
                    }
                }
                continue;
            }

            /* b45：列表。一级缩进 2 列，圆点/序号由 put_bytes 在行首落 */
            if (eqi(tn, "ul") || eqi(tn, "ol")) {
                if (lw > 0) {
                    flush_line();
                }
                if (closing) {
                    if (g_ind > 0) {
                        g_ind--;
                    }
                    flush_line();
                } else {
                    if (g_ind < 3) {
                        g_ind++;
                    }
                    for (int q = 0; q < 4; q++) {
                        g_oln[q] = 0;
                    }
                    g_bullet = 0;
                    g_olmode = (tn[0] == 'o');
                }
                continue;
            }
            if (eqi(tn, "li")) {
                if (lw > 0) {
                    flush_line();
                }
                if (!closing) {
                    g_bullet = g_olmode ? 2 : 1;
                }
                continue;
            }

            if (eqi(tn, "blockquote")) {
                if (lw > 0) {
                    flush_line();
                }
                if (closing) {
                    g_qt = 0;
                    if (g_ind > 0) {
                        g_ind--;
                    }
                } else {
                    g_qt = 1;
                    if (g_ind < 3) {
                        g_ind++;
                    }
                }
                continue;
            }
            if (eqi(tn, "pre")) {
                if (lw > 0) {
                    flush_line();
                }
                if (closing) {
                    g_pre = 0;
                    if (g_ind > 0) {
                        g_ind--;
                    }
                    flush_line();
                } else {
                    g_pre = 1;
                    if (g_ind < 3) {
                        g_ind++;
                    }
                }
                continue;
            }

            /* b45：粗体 / 链接 */
            if (eqi(tn, "b") || eqi(tn, "strong")) {
                g_b = closing ? 0 : 1;
                fmt_toggle(0x01, 0x02, g_b);
                continue;
            }
            if (eqi(tn, "a")) {
                if (!closing) {
                    char h[256];
                    if (g_ln < MAXLINK && attr_href(s, j, e, h, (int)sizeof(h))) {
                        char full[256];
                        if (qb_url_join(g_cur, h, full, (int)sizeof(full)) == 0) {
                            str_copy(g_lhref[g_ln], (int)sizeof(g_lhref[g_ln]), full);
                        } else {
                            str_copy(g_lhref[g_ln], (int)sizeof(g_lhref[g_ln]), h);
                        }
                        g_ltxt[g_ln][0] = 0;
                        g_ltxtn[g_ln] = 0;
                        g_in_a = g_ln;
                        g_ln++;
                        g_lk = 1;
                        fmt_toggle(0x03, 0x04, 1);
                    }
                } else {
                    g_in_a = -1;
                    g_lk = 0;
                    fmt_toggle(0x03, 0x04, 0);
                    /* 空链接（图片锚点之类）别留个空标记和空格，整条撤掉 */
                    if (g_ltxtn[g_ln > 0 ? g_ln - 1 : 0] == 0 && g_ln > 0) {
                        g_ln--;
                    } else {
                        put_bytes(" ", 1, 1);
                    }
                }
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
            if (g_pre && c == '\n') {
                flush_line();
                i++;
                continue;
            }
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


/* ---------------- b47：落盘（走外壳的文件代理） ---------------- */

/* qk_proxreq/qk_proxrep 在 include/qkfs.h 里，和外壳 dsk 共用一份 */

static int g_rq = -1, g_rp = -1;

/* 开机时 fsd 先把 ISO 里的内存盘挂上、过几秒才切到真正的硬盘。这段时间
 * 读写一律是 -30（EROFS）；文件在内存盘里没有时是 -4（ENOENT）。
 * 落盘/读盘都套一层重试，等块设备就位；-4 只在前几次重试，避免真没有文件
 * 的时候白等。 */
#define PX_TRIES 30
static int px_call(unsigned op, const char *name, const char *data, unsigned len,
                   char *out, int omax);
static int px_call_wait(unsigned op, const char *name, const char *data, unsigned len,
                        char *out, int omax) {
    for (int i = 0; i < PX_TRIES; i++) {
        int rc = px_call(op, name, data, len, out, omax);
        if (rc >= 0) {
            return rc;
        }
        if (rc != -30 && rc != -4) {
            return rc;   /* 真的是别的问题，别等了 */
        }
        sys_sleep(80);
    }
    return -30;
}

static int px_open(void) {
    if (g_rq >= 0) {
        return 0;
    }
    int a = (int)sys_connect(QK_PROX_SVC_REQ);
    int b = (int)sys_connect(QK_PROX_SVC_REP);
    if (a < 0 || b < 0) {
        return -1;
    }
    g_rq = a;
    g_rp = b;
    sys_set_nonblock(g_rp, 1);
    return 0;
}

static int px_call(unsigned op, const char *name, const char *data, unsigned len,
                   char *out, int omax) {
    if (px_open() != 0) {
        return -9;
    }
    struct qk_proxreq q;
    unsigned char *qp = (unsigned char *)&q;
    for (unsigned i = 0; i < sizeof(q); i++) {
        qp[i] = 0;
    }
    q.op = op;
    q.len = len;
    for (int k = 0; name[k] && k < 39; k++) {
        q.name[k] = name[k];
    }
    if (sys_write(g_rq, &q, sizeof(q)) != (long)sizeof(q)) {
        return -8;
    }
    unsigned sent = 0;
    while (data && sent < len) {
        unsigned chunk = len - sent;
        if (chunk > 1024) {
            chunk = 1024;
        }
        long w = sys_write(g_rq, data + sent, chunk);
        if (w <= 0) {
            return -8;
        }
        sent += (unsigned)w;
        sys_sleep(1);
    }
    struct qk_proxrep r;
    unsigned char *rp = (unsigned char *)&r;
    int got = 0;
    for (int t = 0; t < 600 && got < (int)sizeof(r); t++) {
        long n = sys_read(g_rp, rp + got, sizeof(r) - got);
        if (n > 0) {
            got += (int)n;
            t = 0;
        } else {
            sys_sleep(3);
        }
    }
    if (got != (int)sizeof(r) || r.status != 0) {
        return (got == (int)sizeof(r)) ? r.status : -7;
    }
    if (r.len && out && omax > 0) {
        unsigned want = r.len;
        if (want > (unsigned)omax) {
            want = (unsigned)omax;
        }
        int g2 = 0;
        for (int t = 0; t < 600 && (unsigned)g2 < want; t++) {
            long n = sys_read(g_rp, out + g2, want - (unsigned)g2);
            if (n > 0) {
                g2 += (int)n;
                t = 0;
            } else {
                sys_sleep(3);
            }
        }
        if ((unsigned)g2 != want) {
            return -6;
        }
        return (int)want;
    }
    return 0;
}

static void hist_save(void) {
    static char b[8192];
    int n = 0;
    for (int i = 0; i < g_hlen; i++) {
        for (int k = 0; g_hist[i][k] && n < (int)sizeof(b) - 2; k++) {
            b[n++] = g_hist[i][k];
        }
        b[n++] = '\n';
    }
    if (n == 0) {
        b[n++] = '\n';   /* 空历史也留一个空行：0 字节的文件 fsd 写不成 */
    }
    int rc = px_call_wait(QK_PROX_WRITE, "browser.hist", b, (unsigned)n, 0, 0);
    if (rc < 0) {
        const char *m = "[web] 历史没存上（";
        int k = 0;
        while (m[k]) k++;
        sys_write(1, m, (size_t)k);
        char d[8];
        int dn = 0, v = rc < 0 ? -rc : rc;
        if (v == 0) d[dn++] = '0';
        while (v > 0) {
            d[dn++] = (char)('0' + v % 10);
            v /= 10;
        }
        for (int q = dn - 1; q >= 0; q--) sys_write(1, &d[q], 1);
        sys_write(1, ")\n", 2);
    }
}

static void hist_load(void) {
    char b[8192];
    int n = px_call_wait(QK_PROX_READ, "browser.hist", 0, 0, b, (int)sizeof(b) - 1);
    if (n <= 0) {
        return;
    }
    b[n] = 0;
    int i = 0;
    while (i < n && g_hlen < HIST_MAX) {
        int st = i;
        while (i < n && b[i] != '\n') {
            i++;
        }
        if (i > st) {
            int k = 0;
            for (int q = st; q < i && k < 255; q++) {
                g_hist[g_hlen][k++] = b[q];
            }
            g_hist[g_hlen][k] = 0;
            g_hlen++;
        }
        i++;
    }
    g_hpos = g_hlen - 1;
}

static void bmk_save(void) {
    static char b[4096];
    int n = 0;
    for (int i = 0; i < g_bmn; i++) {
        for (int k = 0; g_bmk[i][k] && n < (int)sizeof(b) - 70; k++) {
            b[n++] = g_bmk[i][k];
        }
        b[n++] = '\t';
        for (int k = 0; g_bmk_t[i][k] && n < (int)sizeof(b) - 2; k++) {
            b[n++] = g_bmk_t[i][k];
        }
        b[n++] = '\n';
    }
    if (n == 0) {
        b[n++] = '\n';   /* 一条不剩也要留个空行，0 字节文件 fsd 写不成 */
    }
    px_call_wait(QK_PROX_WRITE, "browser.bmk", b, (unsigned)n, 0, 0);
}

static void bmk_load(void) {
    char b[4096];
    int n = px_call_wait(QK_PROX_READ, "browser.bmk", 0, 0, b, (int)sizeof(b) - 1);
    if (n <= 0) {
        return;
    }
    b[n] = 0;
    int i = 0;
    while (i < n && g_bmn < BMK_MAX) {
        int k = 0;
        while (i < n && b[i] != '\t' && b[i] != '\n' && k < 255) {
            g_bmk[g_bmn][k++] = b[i++];
        }
        g_bmk[g_bmn][k] = 0;
        g_bmk_t[g_bmn][0] = 0;
        if (i < n && b[i] == '\t') {
            int t = 0;
            i++;
            while (i < n && b[i] != '\n' && t < 63) {
                g_bmk_t[g_bmn][t++] = b[i++];
            }
            g_bmk_t[g_bmn][t] = 0;
        }
        while (i < n && b[i] != '\n') {
            i++;
        }
        if (g_bmk[g_bmn][0]) {
            g_bmn++;
        }
        i++;
    }
}

static int bmk_add(const char *u, const char *t) {
    if (!u || !u[0]) {
        return 0;
    }
    for (int i = 0; i < g_bmn; i++) {
        if (g_bmk[i][0] && g_bmk[i][0] == u[0]) {
            int same = 1;
            for (int k = 0; u[k] || g_bmk[i][k]; k++) {
                if (u[k] != g_bmk[i][k]) {
                    same = 0;
                    break;
                }
            }
            if (same) {
                return 0;   /* 已经收过 */
            }
        }
    }
    if (g_bmn >= BMK_MAX) {
        return -1;
    }
    str_copy(g_bmk[g_bmn], (int)sizeof(g_bmk[0]), u);
    str_copy(g_bmk_t[g_bmn], (int)sizeof(g_bmk_t[0]), t && t[0] ? t : u);
    g_bmn++;
    bmk_save();
    return 1;
}

/* b49：删书签。按地址删（普通页用）和按序号删（书签列表页用），
 * 删完立刻落盘，不留"改了没存"的窗口。 */
static int bmk_drop(int i);

static int bmk_remove(const char *u) {
    if (!u || !u[0]) {
        return 0;
    }
    for (int i = 0; i < g_bmn; i++) {
        int same = 1;
        for (int k = 0; u[k] || g_bmk[i][k]; k++) {
            if (u[k] != g_bmk[i][k]) {
                same = 0;
                break;
            }
        }
        if (same) {
            return bmk_drop(i);
        }
    }
    return 0;
}

static int bmk_drop(int i) {
    if (i < 0 || i >= g_bmn) {
        return 0;
    }
    for (int k = i; k + 1 < g_bmn; k++) {
        str_copy(g_bmk[k], (int)sizeof(g_bmk[0]), g_bmk[k + 1]);
        str_copy(g_bmk_t[k], (int)sizeof(g_bmk_t[0]), g_bmk_t[k + 1]);
    }
    g_bmn--;
    if (g_bmn >= 0) {
        g_bmk[g_bmn][0] = 0;
        g_bmk_t[g_bmn][0] = 0;
    }
    bmk_save();
    return 1;
}

/* ---------------- 取页 ---------------- */

static int g_status, g_total, g_bn, g_enc, g_plain_len, g_is_tls, g_chunked;
static const char *g_src;
static int g_slen;

/* 抓到 g_frame 之后就不用 g_src 了，这里只留一份给抓帧用 */
static int fetch_page(const char *url) {
    char cur[256];
    str_copy(cur, (int)sizeof(cur), url);
    int hops = 0;
    g_status = 0;
    g_total = 0;
    g_bn = 0;
    g_enc = 0;
    g_plain_len = -1;
    g_chunked = 0;
    int n = 0;
    for (;;) {
        long got = 0;
        for (int attempt = 0; attempt < 3; attempt++) {
            /* QK 0.3 第二刀：先问 tlsd 服务（TLS 在 ring3 跑）。
             * 服务没起来 / 取失败了再退回内核 46 号，两条轨都留着。 */
            got = tls_fetch(cur, page, PAGE_MAX);
            if (got <= 0) {
                got = sys_https(cur, page, PAGE_MAX);
            }
            if (got > 0) {
                n = (int)got;
                if (split_response(n) == 0) {
                    break;
                }
            }
            if (attempt < 2) {
                sys_sleep(400);
            }
        }
        if (got <= 0) {
            return (int)got;
        }
        if (split_response(n) < 0) {
            return -2;
        }
        if (g_resp.status >= 300 && g_resp.status < 400 && hops < 5) {
            char loc[256];
            if (hdr_get(page, g_resp.body_off, "location", loc, (int)sizeof(loc)) && loc[0]) {
                char next[256];
                if (qb_url_join(cur, loc, next, (int)sizeof(next)) == 0) {
                    str_copy(cur, (int)sizeof(cur), next);
                    hops++;
                    continue;
                }
            }
        }
        break;
    }

    g_status = g_resp.status;
    g_total = n;
    g_chunked = g_resp.chunked;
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
    g_bn = bn;

    g_enc = 0;
    if (hdr_tok(page, g_resp.body_off, "content-encoding", "gzip")) {
        g_enc = 1;
    } else if (hdr_tok(page, g_resp.body_off, "content-encoding", "deflate")) {
        g_enc = 2;
    }
    g_src = body;
    g_slen = bn;
    if (g_enc) {
        g_plain_len = qb_gunzip((const unsigned char *)body, bn, (unsigned char *)plain, PAGE_MAX - 1);
        if (g_plain_len >= 0) {
            plain[g_plain_len] = 0;
            g_src = plain;
            g_slen = g_plain_len;
        }
    }
    g_is_tls = (cur[0] == 'h' && cur[1] == 't' && cur[2] == 't' && cur[3] == 'p' && cur[4] == 's');
    str_copy(g_cur, (int)sizeof(g_cur), cur);
    return 0;
}

/* 把这一页的全部文字解析进 g_frame */
static int build_frame(int page_lines) {
    g_capture = 1;
    g_flen = 0;
    g_frame[0] = 0;
    g_skip = 0;
    g_seen = 0;
    g_show = 0;
    g_more = 0;
    g_pagecap = 100000; /* 整页都收，切段留给 pump_frame */
    g_ind = 0;
    g_bullet = 0;
    g_olmode = 0;
    g_center = 0;
    g_b = 0;
    g_lk = 0;
    g_hd = 0;
    g_pre = 0;
    g_qt = 0;
    g_in_a = -1;
    g_ln = 0;
    g_sel = -1;
    ll = 0;
    lw = 0;

    out_str("\n");
    out_str("  HTTP ");
    out_num((unsigned)g_status);
    out_str("    ");
    out_num((unsigned)g_total);
    out_str(" 字节   正文 ");
    out_num((unsigned)g_bn);
    out_str(" 字节");
    if (g_chunked) {
        out_str("·分块");
    }
    if (g_enc == 1) {
        out_str(g_plain_len >= 0 ? "·gzip 已解开 " : "·gzip 解不开 ");
        out_num((unsigned)(g_plain_len >= 0 ? g_plain_len : 0));
        out_str(" 字节");
    } else if (g_enc == 2) {
        out_str(g_plain_len >= 0 ? "·deflate 已解开 " : "·deflate 解不开 ");
        out_num((unsigned)(g_plain_len >= 0 ? g_plain_len : 0));
        out_str(" 字节");
    }
    if (g_plain_len > 0 && g_inflate_full) {
        out_str("（页面超过 64 KiB，只装了前面这一段）");
    }
    out_str("\n");
    grab_title(g_src, g_slen);
    if (g_title[0]) {
        out_str("  标题  ");
        out_str(g_title);
        out_str("\n");
    }
    rule('-', COLS, "  ", "");
    out_str("\n");

    ll = 0;
    lw = 0;
    html_render(g_src, g_slen);

    rule('-', COLS, "  ", "");
    g_capture = 0;
    g_pagecap = page_lines ? page_lines : PAGE_LINES;
    return g_flen;
}

/* b47：书签列表。不走 HTML，直接把条目铺成 frame，顺手登记成可跳转链接 */
/* b47：书签列表。不走 HTML，直接把条目铺成 frame，顺手登记成可跳转链接 */
static void build_bmk_frame(void) {
    g_capture = 1;
    g_flen = 0;
    g_frame[0] = 0;
    g_seen = 0;
    g_show = 0;
    g_more = 0;
    g_skip = 0;
    g_pagecap = 100000;
    g_ln = 0;
    g_sel = -1;
    g_bmkview = 1;

    out_str("\n  \u4e66\u7b7e \u00b7 \u5171 ");
    out_num((unsigned)g_bmn);
    out_str(" \u6761\n");
    out_str("  Tab \u9009\u4e2d\uff0c\u56de\u8f66\u6253\u5f00\uff1bAlt+B \u5b58\u5f53\u524d\u9875\uff1bAlt+D \u5220\u9009\u4e2d\u6761\n");
    rule('-', COLS, "  ", "");
    for (int i = 0; i < g_bmn; i++) {
        const char *t = g_bmk_t[i][0] ? g_bmk_t[i] : g_bmk[i];
        out_str("  ");
        out_num((unsigned)(i + 1));
        out_str(". ");
        out_str(t);
        out_str("\n     ");
        char on = 0x03;
        out_raw(&on, 1);
        out_str(g_bmk[i]);
        char off = 0x04;
        out_raw(&off, 1);
        out_str("\n");
        if (g_ln < MAXLINK) {
            str_copy(g_lhref[g_ln], (int)sizeof(g_lhref[0]), g_bmk[i]);
            str_copy(g_ltxt[g_ln], (int)sizeof(g_ltxt[0]), t);
            g_ltxtn[g_ln] = 0;
            g_ln++;
        }
    }
    out_str("\n");
    rule('-', COLS, "  ", "");
    g_capture = 0;
    /* 这一页是直接拼出来的，行数自己数 */
    int lines = 1;
    for (int i = 0; i < g_flen; i++) {
        if (g_frame[i] == '\n') {
            lines++;
        }
    }
    g_seen = lines;
    str_copy(g_cur, (int)sizeof(g_cur), "about:bookmarks");
    addr_set(g_cur);
    g_fresh = 1;
}

/* 把 g_frame 的第 from 行起、共 lines 行发到窗口 */
static void pump_frame(int from, int lines) {
    int line = 0;
    int shown = 0;
    int i = 0;
    while (g_frame[i] && line < from) {
        if (g_frame[i] == '\n') {
            line++;
        }
        i++;
    }
    int start = i;
    while (g_frame[i] && shown < lines) {
        int a = i;
        while (g_frame[i] && g_frame[i] != '\n') {
            i++;
        }
        if (i > a) {
            sys_write(T, g_frame + a, (size_t)(i - a));
        }
        out_raw("\n", 1);
        shown++;
        if (g_frame[i] == '\n') {
            i++;
        }
    }
    (void)start;
}


static void addr_set(const char *u) {
    g_addrlen = 0;
    while (u[g_addrlen] && g_addrlen < 150) {
        g_addr[g_addrlen] = u[g_addrlen];
        g_addrlen++;
    }
    g_addr[g_addrlen] = 0;
}

/* 只重画整个窗口：地址栏 + 页的当前切段 */
static void draw(int from, const char *note) {
    int total = g_seen ? g_seen : 0;
    int pg = g_inter ? 17 : PAGE_LINES;   /* 留一行给底部的地址行，打字时才看得见 */
    if (from > total - 1) {
        from = total > pg ? total - pg : 0;
    }
    if (from < 0) {
        from = 0;
    }
    if (g_inter) {
        char clr = 0x0C;
        sys_write(T, &clr, 1); /* b44：让外壳清掉这个窗口的行缓冲 */
    }
    out_str("  Quiddre Browser   0.2.0   qbrowser.qe\n");
    if (g_bmkview) {
        out_str("  本机书签 · browser.bmk\n");
    } else if (g_is_tls) {
        out_str("  TLS 1.3 · 证书链已通过验签\n");
    } else {
        out_str("  明文 HTTP · 这条连接没有加密，也没有证书可验\n");
    }
    out_str("  地址  ");
    if (g_inter) {
        out_str(g_addr);
        out_str("_");
    } else {
        out_str(g_cur);
    }
    out_str("\n");
    rule('-', COLS, "  ", "");
    pump_frame(from, pg);
    rule('-', COLS, "  ", "");
    out_str("  ");
    out_str(g_cur);
    out_str("\n");
    if (g_inter) {
        out_str("  ");
        out_num((unsigned)(from + 1));
        out_str("~");
        out_num((unsigned)(from + pg > total ? total : from + pg));
        out_str(" / 共 ");
        out_num((unsigned)total);
        out_str(" 行");
        if (note && note[0]) {
            out_str("   ");
            out_str(note);
        }
        if (g_ln > 0) {
            out_str("\n  Tab 切链接 ");
            out_num((unsigned)(g_sel < 0 ? 1 : g_sel + 1));
            out_str("/");
            out_num((unsigned)g_ln);
            out_str("  ");
            if (g_sel >= 0 && g_ltxt[g_sel][0]) {
                out_str(g_ltxt[g_sel]);
            } else if (g_ln > 0 && g_ltxt[0][0]) {
                out_str(g_ltxt[0]);
            }
            out_str("   回车即打开");
        }
        out_str("\n  标签 ");
        out_num((unsigned)(g_act + 1));
        out_str("/");
        out_num((unsigned)g_tabn);
        out_str("   历史 ");
        out_num((unsigned)(g_hpos + 1));
        out_str("/");
        out_num((unsigned)g_hlen);
        out_str("\n  PgUp/PgDn 翻页 · 方向键滚动 · 打字改地址 · 回车打开 · Esc 清空\n");
        out_str("  Alt+←/→ 后退前进 · F5 刷新 · Alt+T 新标签 · F3 切标签\n");
        out_str("  Alt+B 存书签 · Alt+L 看书签 · Alt+D 删 · Alt+H 清历史\n");
        out_str("  地址 ");
        out_str(g_addr);
        out_str(g_fresh ? "\n" : "_\n");
    } else {
        out_str("  共 ");
        out_num((unsigned)total);
        out_str(" 行\n");
    }
}

/* b46：浏览会话。历史栈用来后退/前进，标签只存地址（切回来重取页，
 * 不缓存每页的 frame —— 一页 64 KiB，四个标签就是 256 KiB，不划算） */

static void hist_push(const char *u) {
    if (g_hpos + 1 < g_hlen) {
        g_hlen = g_hpos + 1;   /* 后退过再导航，前面的分支砍掉 */
    }
    if (g_hlen == HIST_MAX) {
        for (int i = 1; i < HIST_MAX; i++) {
            str_copy(g_hist[i - 1], (int)sizeof(g_hist[0]), g_hist[i]);
        }
        g_hlen--;
        if (g_hpos > 0) {
            g_hpos--;
        }
    }
    str_copy(g_hist[g_hlen], (int)sizeof(g_hist[0]), u);
    g_hlen++;
    g_hpos = g_hlen - 1;
    hist_save();
}

/* 取页 + 排版 + 重画，一处收口 */
static int open_page(const char *u, int *from, char *note, int push) {
    int rc = fetch_page(u);
    if (rc < 0) {
        str_copy(note, 48, "取页失败，地址改一改");
        draw(*from, note);
        return rc;
    }
    g_fresh = 1;
    g_bmkview = 0;
    addr_set(g_cur);
    build_frame(0);
    *from = 0;
    if (push) {
        hist_push(g_cur);
    }
    draw(0, 0);
    return 0;
}

/* 空白标签页：没有页面，只有地址栏 */
static void blank_page(int *from, const char *hint) {
    g_seen = 0;
    g_flen = 0;
    g_frame[0] = 0;
    g_ln = 0;
    g_sel = -1;
    g_bmkview = 0;
    str_copy(g_cur, (int)sizeof(g_cur), "");
    addr_set("");
    g_fresh = 0;
    *from = 0;
    draw(0, hint);
}

static void note_fetch_error(int rc) {
    out_str("  取页失败（");
    out_num((unsigned)(rc < 0 ? -rc : rc));
    out_str("）\n");
    out_str("  验签不过就不显示页面 —— 这是 b41 定的规矩。\n");
}

static int run_interactive(const char *start) {
    int from = 0;
    addr_set(start);
    bmk_load();
    hist_load();
    int rc = fetch_page(g_addr);
    char note[48];
    note[0] = 0;
    if (rc < 0) {
        g_seen = 0;
        g_flen = 0;
        g_frame[0] = 0;
        str_copy(note, (int)sizeof(note), "取页失败，按回车再试");
        draw(0, note);
        out_str("\n");
        note_fetch_error(rc);
    } else {
        build_frame(0);
        draw(0, 0);
        hist_push(g_cur);
        str_copy(g_tab[0], (int)sizeof(g_tab[0]), g_cur);
    }

    char in[64];
    int run = 1;
    while (run) {
        int n = (int)sys_read(g_input, in, sizeof(in));
        if (n <= 0) {
            sys_sleep(12);
            continue;
        }
        for (int i = 0; i < n; i++) {
            char c = in[i];
            if (c == 0x02) { /* 鼠标左/右键：x,y 各两字节 + 键号，先只吃掉 */
                i += 5;
                continue;
            }
            if (c == 0x03) { /* 滚轮：两字节增量 */
                if (i + 2 < n) {
                    int d = (int)(unsigned char)in[i + 1] | ((int)(unsigned char)in[i + 2] << 8);
                    i += 2;
                    if (d >= 32768) d -= 65536;
                    if (d) {
                        from += d * 3;
                        if (from < 0) from = 0;
                        if (g_seen && from > g_seen - 1) from = g_seen > 1 ? g_seen - 1 : 0;
                        draw(from, 0);
                    }
                }
                continue;
            }
            if (c == '\n' || c == '\r') {
                char u[256];
                if (g_fresh && g_ln > 0) {
                    if (g_sel < 0) {
                        g_sel = 0;
                    }
                    open_page(g_lhref[g_sel], &from, note, 1);
                    str_copy(g_tab[g_act], (int)sizeof(g_tab[0]), g_cur);
                    continue;
                }
                addr_set(g_addr);
                int k = 0;
                int has = 0;
                for (int q = 0; g_addr[q] && q + 10 < (int)sizeof(u); q++) {
                    if (g_addr[q] == ':' && g_addr[q + 1] == '/' && g_addr[q + 2] == '/') {
                        has = 1;
                    }
                    u[k++] = g_addr[q];
                }
                u[k] = 0;
                if (!has) {
                    char v[160];
                    int q = 0;
                    const char *p = "https://";
                    while (p[q]) { v[q] = p[q]; q++; }
                    for (int t = 0; u[t] && q < (int)sizeof(v) - 1; t++) v[q++] = u[t];
                    v[q] = 0;
                    str_copy(u, (int)sizeof(u), v);
                }
                open_page(u, &from, note, 1);
                str_copy(g_tab[g_act], (int)sizeof(g_tab[0]), g_cur);
                continue;
            }
            if (c == 0x08 || c == 0x7F) {
                g_fresh = 0;
                if (g_addrlen > 0) {
                    g_addrlen--;
                    while (g_addrlen > 0 && ((unsigned char)g_addr[g_addrlen] & 0xC0) == 0x80) {
                        g_addrlen--;
                    }
                    g_addr[g_addrlen] = 0;
                    draw(from, 0);
                }
                continue;
            }
            if (c == 0x1B) {
                g_addrlen = 0;
                g_addr[0] = 0;
                draw(from, 0);
                continue;
            }
            if (c == 0x10) { /* Alt+B 存书签 */
                int r = bmk_add(g_cur, g_title);
                str_copy(note, (int)sizeof(note), r > 0 ? "已存入书签" : (r == 0 ? "这一页已经收过" : "书签满了"));
                draw(from, note);
                continue;
            }
            if (c == 0x0E) { /* Alt+L 看书签 */
                g_title[0] = 0;
                build_bmk_frame();
                from = 0;
                draw(0, 0);
                continue;
            }
            if (c == 0x04) { /* Alt+D 删书签 */
                if (g_bmkview) {
                    if (g_sel < 0) {
                        str_copy(note, (int)sizeof(note), "先 Tab 选中一条再删");
                        draw(from, note);
                    } else {
                        int r = bmk_drop(g_sel);
                        g_sel = -1;
                        build_bmk_frame();
                        from = 0;
                        str_copy(note, (int)sizeof(note), r > 0 ? "已删掉这一条" : "没删成");
                        draw(0, note);
                    }
                } else {
                    int r = bmk_remove(g_cur);
                    str_copy(note, (int)sizeof(note), r > 0 ? "已从书签里删掉当前页" : "当前页不在书签里");
                    draw(from, note);
                }
                continue;
            }
            if (c == 0x05) { /* Alt+H 清空历史 */
                g_hlen = 0;
                g_hpos = 0;
                hist_save();
                str_copy(note, (int)sizeof(note), "历史已清空（browser.hist 已重写）");
                draw(from, note);
                continue;
            }
            if (c == 0x1C) { /* Alt+← 后退 */
                if (g_hpos > 0) {
                    int t = g_hpos - 1;
                    int rc4 = fetch_page(g_hist[t]);
                    if (rc4 >= 0) {
                        g_hpos = t;
                        g_fresh = 1;
                        addr_set(g_cur);
                        build_frame(0);
                        from = 0;
                        draw(0, 0);
                    } else {
                        str_copy(note, (int)sizeof(note), "后退取页失败");
                        draw(from, note);
                    }
                }
                continue;
            }
            if (c == 0x1D) { /* Alt+→ 前进 */
                if (g_hpos + 1 < g_hlen) {
                    int t = g_hpos + 1;
                    int rc4 = fetch_page(g_hist[t]);
                    if (rc4 >= 0) {
                        g_hpos = t;
                        g_fresh = 1;
                        addr_set(g_cur);
                        build_frame(0);
                        from = 0;
                        draw(0, 0);
                    } else {
                        str_copy(note, (int)sizeof(note), "前进取页失败");
                        draw(from, note);
                    }
                }
                continue;
            }
            if (c == 0x1E) { /* F5 刷新：重取当前页，不进历史 */
                if (g_cur[0]) {
                    open_page(g_cur, &from, note, 0);
                }
                continue;
            }
            if (c == 0x07) { /* F3 切下一个标签 */
                if (g_tabn > 1) {
                    str_copy(g_tab[g_act], (int)sizeof(g_tab[0]), g_cur);
                    g_act = (g_act + 1) % g_tabn;
                    if (g_tab[g_act][0]) {
                        open_page(g_tab[g_act], &from, note, 0);
                    } else {
                        blank_page(&from, "新标签：输入地址后回车");
                    }
                }
                continue;
            }
            if (c == 0x0B) { /* Alt+T 开新标签 */
                if (g_tabn < TAB_MAX) {
                    str_copy(g_tab[g_act], (int)sizeof(g_tab[0]), g_cur);
                    g_act = g_tabn;
                    g_tabn++;
                    g_tab[g_act][0] = 0;
                    blank_page(&from, "新标签：输入地址后回车");
                } else {
                    str_copy(note, (int)sizeof(note), "标签开满了（最多 4 个）");
                    draw(from, note);
                }
                continue;
            }
            if (c == 0x0F) { /* Alt+W 关掉当前标签 */
                if (g_tabn > 1) {
                    for (int t = g_act; t + 1 < g_tabn; t++) {
                        str_copy(g_tab[t], (int)sizeof(g_tab[0]), g_tab[t + 1]);
                    }
                    g_tabn--;
                    if (g_act >= g_tabn) {
                        g_act = g_tabn - 1;
                    }
                    if (g_tab[g_act][0]) {
                        open_page(g_tab[g_act], &from, note, 0);
                    } else {
                        blank_page(&from, "新标签：输入地址后回车");
                    }
                } else {
                    str_copy(note, (int)sizeof(note), "最后一个标签不能关");
                    draw(from, note);
                }
                continue;
            }
            if (c == 0x09) { /* Tab：在链接之间跳 */
                if (g_ln > 0) {
                    g_sel = (g_sel + 1) % g_ln;
                    draw(from, 0);
                }
                continue;
            }
            if (c == 0x19) { /* PgUp */
                from -= 16;
                if (from < 0) from = 0;
                draw(from, 0);
                continue;
            }
            if (c == 0x1A) { /* PgDn */
                from += 16;
                draw(from, 0);
                continue;
            }
            if (c == 0x11) { /* ↑ */
                from -= 3;
                if (from < 0) from = 0;
                draw(from, 0);
                continue;
            }
            if (c == 0x12) { /* ↓ */
                from += 3;
                draw(from, 0);
                continue;
            }
            if (c == 0x01) { /* 外壳通知：开始编辑地址栏，清掉当前页那串 */
                if (g_fresh) {
                    g_addrlen = 0;
                    g_addr[0] = 0;
                    g_fresh = 0;
                }
                draw(from, 0);
                continue;
            }
            if ((c >= 32 && c < 127) || (unsigned char)c >= 0x80) {
                /* 高位字节是外壳输入法送来的 UTF-8，按字节收下，显示交给外壳排字 */
                if (g_fresh) {
                    g_addrlen = 0;
                    g_addr[0] = 0;
                    g_fresh = 0;
                }
                if (g_addrlen < 150) {
                    g_addr[g_addrlen++] = c;
                    g_addr[g_addrlen] = 0;
                    draw(from, 0);
                }
                continue;
            }
        }
    }
    return 0;
}

int main(void) {
    char args[160];
    char url[256];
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

    if (g_svc[0] == 'l' && g_svc[1] == 'o' && g_svc[2] == 'g' && g_svc[3] == 0) {
        T = 1;   /* 无界面自检：直接写串口控制台 */
    } else {
        /* b44：先把自己的输入管道挂成 "<svc>.in"，外壳起来后会连过来 */
        int ip[2];
        if (sys_pipe(ip) == 0) {
            char inn[24];
            int q = 0;
            for (; g_svc[q]; q++) inn[q] = g_svc[q];
            inn[q++] = '.';
            inn[q++] = 'i';
            inn[q++] = 'n';
            inn[q] = 0;
            if (sys_register(inn, ip[1]) == 0) {
                g_input = ip[0];
                sys_set_nonblock(g_input, 1);
            } else {
                sys_close(ip[0]);
                sys_close(ip[1]);
            }
        }
        g_inter = 1;
        T = app_open();
    }
    if (T < 0) {
        return 1;
    }
    if (g_inter) {
        const char *m = "[web] 窗口已连上，等键\n";
        int k = 0;
        while (m[k]) k++;
        sys_write(1, m, (size_t)k);
    }

    if (!url[0]) {
        str_copy(url, (int)sizeof(url), "https://example.com/");
    }
    g_fresh = 1;

    if (g_inter) {
        return run_interactive(url);
    }

    /* 无界面：取一页，打印整页，退出（给 QEMU 冒烟测试用） */
    int rc = fetch_page(url);
    if (rc < 0) {
        out_str("\n  地址  ");
        out_str(url);
        out_str("\n");
        flush_line();
        note_fetch_error(rc);
        flush_line();
        return 0;
    }
    build_frame(0);
    draw(g_skip, 0);
    flush_line();
    return 0;
}
#endif /* QB_HOST_TEST */

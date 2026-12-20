/* Quiddre Kernel 0.2 b22 —— ring3 桌面壳（第三代外观 + 中文）
 *
 * 只干一件事：把内核交出来的那块帧缓冲画成一个像样的桌面。
 * 屏幕、输入都来自内核；文件走 fsd.qe 的 fs.req/fs.rep；内核里没有一行 UI 代码。
 *
 * 这一版换掉的东西：
 *   - 字体：8x16 ASCII（DejaVu 点阵）+ 16x16 GB2312 汉字（GNU Unifont），同一行混排
 *   - 文本：UTF-8 解码，中文按双列宽走
 *   - 视觉：竖向渐变背景、圆角窗口、投影、渐变标题栏、圆形按钮、圆角图标卡
 */
#include "libc.h"
#include "font8x16.h"
#include "cjk16.h"

struct screen_info {
    int w, h, pitch_px, off_px, pages;
};

#define SCR_VA 0x8000000

/* ---------------- 主题 ---------------- */

#define C_TEXT     0xE4ECF8u
#define C_TEXT_DIM 0x8FA6C4u
#define C_ACCENT   0x5AA9FFu
#define C_GREEN    0x5BD99Au
#define C_YELLOW   0xF0C879u
#define C_RED      0xE2685Fu
#define C_BG_TOP   0x1B2C4Eu
#define C_BG_BOT   0x080D18u
#define C_PANEL    0x0E1728u
#define C_PANEL_2  0x13203A
#define C_LINE     0x27405Fu
#define C_TITLE_A  0x20375Eu
#define C_TITLE_B  0x172848u
#define C_BAR      0x0C1424u

static int W, H, PT, OF;
static unsigned *base;
static unsigned *cv;
static int cx, cy;
static int cbtn, prev_btn;
static unsigned long g_admin;

/* ---------------- 基础绘制 ---------------- */

static void fill_rect(int x, int y, int w, int h, unsigned c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) { w = W - x; }
    if (y + h > H) { h = H - y; }
    if (w <= 0 || h <= 0) {
        return;
    }
    for (int j = 0; j < h; j++) {
        unsigned *row = cv + (unsigned long)(y + j) * W;
        for (int i = 0; i < w; i++) {
            row[x + i] = c;
        }
    }
}

static void blend_rect(int x, int y, int w, int h, unsigned c, int a) {
    if (a <= 0) {
        return;
    }
    if (a > 255) {
        a = 255;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > W) { w = W - x; }
    if (y + h > H) { h = H - y; }
    if (w <= 0 || h <= 0) {
        return;
    }
    unsigned sr = (c >> 16) & 0xFF, sg = (c >> 8) & 0xFF, sb = c & 0xFF;
    for (int j = 0; j < h; j++) {
        unsigned *row = cv + (unsigned long)(y + j) * W;
        for (int i = 0; i < w; i++) {
            unsigned d = row[x + i];
            unsigned dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF, db = d & 0xFF;
            dr = (dr * (255 - a) + sr * a) / 255;
            dg = (dg * (255 - a) + sg * a) / 255;
            db = (db * (255 - a) + sb * a) / 255;
            row[x + i] = (dr << 16) | (dg << 8) | db;
        }
    }
}

/* 一像素的圆角判断：离最近角圆心超过 r 就不画 */
static int corner_in(int i, int j, int w, int h, int r) {
    int dx = 0, dy = 0;
    if (i < r) {
        dx = r - i;
    } else if (i >= w - r) {
        dx = i - (w - r - 1);
    }
    if (j < r) {
        dy = r - j;
    } else if (j >= h - r) {
        dy = j - (h - r - 1);
    }
    if (dx == 0 || dy == 0) {
        return 1;
    }
    return dx * dx + dy * dy <= r * r;
}

static void round_fill(int x, int y, int w, int h, int r, unsigned c) {
    if (r > w / 2) { r = w / 2; }
    if (r > h / 2) { r = h / 2; }
    if (r <= 0) {
        fill_rect(x, y, w, h, c);
        return;
    }
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= H) {
            continue;
        }
        int inset = 0;
        if (j < r) {
            inset = r - j;
        } else if (j >= h - r) {
            inset = j - (h - r) + 1;
        }
        int left, right;
        if (inset <= 0) {
            left = x;
            right = x + w - 1;
        } else {
            int dx = 0;
            while ((dx + 1) * (dx + 1) + inset * inset <= r * r) {
                dx++;
            }
            left = x + r - dx;
            right = x + w - r + dx - 1;
        }
        unsigned *row = cv + (unsigned long)yy * W;
        int a = left < 0 ? 0 : left;
        int b = right >= W ? W - 1 : right;
        for (int k = a; k <= b; k++) {
            row[k] = c;
        }
    }
}

static unsigned mix(unsigned a, unsigned b, int t) { /* t 0..255，0 = a */
    int r = (int)((a >> 16) & 0xFF) + (((int)((b >> 16) & 0xFF) - (int)((a >> 16) & 0xFF)) * t) / 255;
    int g = (int)((a >> 8) & 0xFF) + (((int)((b >> 8) & 0xFF) - (int)((a >> 8) & 0xFF)) * t) / 255;
    int bl = (int)(a & 0xFF) + (((int)(b & 0xFF) - (int)(a & 0xFF)) * t) / 255;
    return ((unsigned)r << 16) | ((unsigned)g << 8) | (unsigned)bl;
}

/* 圆角内做竖直渐变：标题栏靠它才不会把角画成直角 */
static void round_vgrad(int x, int y, int w, int h, int r, unsigned top, unsigned bot) {
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= H) {
            continue;
        }
        int inset = 0;
        if (j < r) {
            inset = r - j;
        } else if (j >= h - r) {
            inset = j - (h - r) + 1;
        }
        int left, right;
        if (inset <= 0) {
            left = x;
            right = x + w - 1;
        } else {
            int dx = 0;
            while ((dx + 1) * (dx + 1) + inset * inset <= r * r) {
                dx++;
            }
            left = x + r - dx;
            right = x + w - r + dx - 1;
        }
        unsigned c = mix(top, bot, h > 1 ? (j * 255) / (h - 1) : 0);
        unsigned *row = cv + (unsigned long)yy * W;
        for (int k = left; k <= right; k++) {
            if (k < 0 || k >= W) {
                continue;
            }
            row[k] = c;
        }
    }
}

/* 竖向渐变 */
static void vgrad(int x, int y, int w, int h, unsigned top, unsigned bot) {
    if (h <= 0) {
        return;
    }
    for (int j = 0; j < h; j++) {
        unsigned c = mix(top, bot, h > 1 ? (j * 255) / (h - 1) : 0);
        fill_rect(x, y + j, w, 1, c);
    }
}

/* 圆角描边：画外圈 */
static void round_stroke(int x, int y, int w, int h, int r, unsigned c, int th) {
    for (int k = 0; k < th; k++) {
        int xx = x + k, yy = y + k, ww = w - 2 * k, hh = h - 2 * k;
        int rr = r - k;
        if (ww <= 0 || hh <= 0) {
            return;
        }
        if (rr < 1) {
            rr = 1;
        }
        for (int j = 0; j < hh; j++) {
            int py = yy + j;
            if (py < 0 || py >= H) {
                continue;
            }
            unsigned *row = cv + (unsigned long)py * W;
            for (int i = 0; i < ww; i++) {
                int px = xx + i;
                if (px < 0 || px >= W) {
                    continue;
                }
                int in = corner_in(i, j, ww, hh, rr);
                int in_inner = 0;
                if (i > 0 && i < ww - 1 && j > 0 && j < hh - 1) {
                    in_inner = corner_in(i - 1, j - 1, ww - 2, hh - 2, rr > 1 ? rr - 1 : 1);
                }
                if (in && !in_inner) {
                    row[px] = c;
                }
            }
        }
    }
}

/* 投影：三层向外扩的暗色矩形，够用且便宜 */
static void shadow(int x, int y, int w, int h, int r) {
    (void)r;
    for (int k = 6; k >= 2; k -= 2) {
        blend_rect(x - k, y - k + 7, w + 2 * k, h + 2 * k, 0x000000u, 18);
    }
}

/* ---------------- 文本（UTF-8，中文双宽） ---------------- */

static int utf8_next(const char *s, unsigned int *cp) {
    unsigned char c = (unsigned char)s[0];
    if (c < 0x80) {
        *cp = c;
        return 1;
    }
    if ((c & 0xE0) == 0xC0 && s[1]) {
        *cp = ((unsigned)(c & 0x1F) << 6) | ((unsigned char)s[1] & 0x3F);
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && s[1] && s[2]) {
        *cp = ((unsigned)(c & 0x0F) << 12) | (((unsigned char)s[1] & 0x3F) << 6) |
              ((unsigned char)s[2] & 0x3F);
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && s[1] && s[2] && s[3]) {
        *cp = ((unsigned)(c & 0x07) << 18) | (((unsigned char)s[1] & 0x3F) << 12) |
              (((unsigned char)s[2] & 0x3F) << 6) | ((unsigned char)s[3] & 0x3F);
        return 4;
    }
    *cp = '?';
    return 1;
}

static void glyph_ascii(int x, int y, unsigned cp, unsigned fg) {
    const unsigned char *g = font8x16[cp - FONT_FIRST];
    for (int j = 0; j < FONT_H; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= H) {
            continue;
        }
        unsigned *row = cv + (unsigned long)yy * W;
        unsigned char bits = g[j];
        for (int i = 0; i < FONT_W; i++) {
            int xx = x + i;
            if (xx < 0 || xx >= W) {
                continue;
            }
            if (bits & (0x80u >> i)) {
                row[xx] = fg;
            }
        }
    }
}

static void glyph_cjk(int x, int y, const unsigned char *g, unsigned fg) {
    for (int j = 0; j < CJK_H; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= H) {
            continue;
        }
        unsigned *row = cv + (unsigned long)yy * W;
        unsigned char hi = g[j * 2], lo = g[j * 2 + 1];
        for (int i = 0; i < 8; i++) {
            int xx = x + i;
            if (xx >= 0 && xx < W && (hi & (0x80u >> i))) {
                row[xx] = fg;
            }
            int x2 = x + 8 + i;
            if (x2 >= 0 && x2 < W && (lo & (0x80u >> i))) {
                row[x2] = fg;
            }
        }
    }
}

/* 返回画完后的 x */
static int draw_text(int x, int y, const char *s, unsigned fg) {
    while (*s) {
        unsigned int cp = 0;
        int n = utf8_next(s, &cp);
        s += n;
        if (cp == '\n') {
            continue;
        }
        if (cp < 0x80) {
            if (cp == ' ') {
                x += FONT_W;
                continue;
            }
            if (cp >= FONT_FIRST && cp < FONT_LAST) {
                glyph_ascii(x, y, cp, fg);
            }
            x += FONT_W;
        } else {
            const unsigned char *g = cjk_find(cp);
            if (g) {
                glyph_cjk(x, y, g, fg);
            } else {
                /* 没有这个字：画一个空心框，别让界面留白成谜 */
                round_stroke(x + 2, y + 2, 12, 12, 2, fg, 1);
            }
            x += CJK_W;
        }
    }
    return x;
}

static int text_width(const char *s) {
    int w = 0;
    while (*s) {
        unsigned int cp = 0;
        int n = utf8_next(s, &cp);
        s += n;
        w += (cp < 0x80) ? FONT_W : CJK_W;
    }
    return w;
}

/* 按像素宽折行显示，返回下一行的 y */
static int draw_wrapped(int x, int y, int maxw, const char *s, unsigned fg, int lineh) {
    int px = 0;
    while (*s) {
        unsigned int cp = 0;
        int n = utf8_next(s, &cp);
        int cw = (cp < 0x80) ? FONT_W : CJK_W;
        if (px + cw > maxw) {
            y += lineh;
            px = 0;
            if (cp == ' ') {
                s += n;
                continue;
            }
        }
        char one[8];
        for (int i = 0; i < n; i++) {
            one[i] = s[i];
        }
        one[n] = 0;
        draw_text(x + px, y, one, fg);
        px += cw;
        s += n;
    }
    return y + lineh;
}

/* ---------------- fs 服务客户端 ---------------- */

struct fsreq {
    unsigned int op, off, len, flags;
    char name[40];
    unsigned int pad;
};
struct fsrep {
    int status;
    unsigned int len, files, total, used;
    char model[41];
    unsigned char pad[3];
};
enum { FS_OP_INFO = 1, FS_OP_LIST = 2, FS_OP_READ = 3, FS_OP_WRITE = 4, FS_OP_DEL = 5 };

static int g_frq = -1, g_frp = -1;
static struct fsrep g_last;
static char lbuf[2048];
static char fbuf[4096];
static char g_img[65536];

static int fs_svc(void) {
    if (g_frq >= 0) {
        return 0;
    }
    int a = (int)sys_connect("fs.req");
    int b = (int)sys_connect("fs.rep");
    if (a < 0 || b < 0) {
        return -1;
    }
    g_frq = a;
    g_frp = b;
    sys_set_nonblock(g_frp, 1);
    return 0;
}

static int fs_wait(void *dst, int len) {
    unsigned char *p = (unsigned char *)dst;
    int got = 0;
    for (int t = 0; t < 500 && got < len; t++) {
        long n = sys_read(g_frp, p + got, len - got);
        if (n > 0) {
            got += (int)n;
            t = 0;
        } else {
            sys_sleep(2);
        }
    }
    return got == len ? 0 : -1;
}

static int fs_call2(int op, const char *name, unsigned int off, unsigned int len,
                    unsigned int flags, const char *body, char *o, int omax) {
    if (fs_svc() != 0) {
        return -9;
    }
    struct fsreq q;
    unsigned char *qp = (unsigned char *)&q;
    for (unsigned i = 0; i < sizeof(q); i++) {
        qp[i] = 0;
    }
    q.op = (unsigned int)op;
    q.off = off;
    q.len = len;
    q.flags = flags;
    if (name) {
        int k = 0;
        for (; name[k] && k < 39; k++) {
            q.name[k] = name[k];
        }
        q.name[k] = 0;
    }
    if (sys_write(g_frq, &q, sizeof(q)) != (long)sizeof(q)) {
        return -8;
    }
    if (body && len) {
        unsigned int o2 = 0;
        while (o2 < len) {
            unsigned int chunk = len - o2;
            if (chunk > 1024) {
                chunk = 1024;
            }
            long w = sys_write(g_frq, body + o2, chunk);
            if (w <= 0) {
                return -8;
            }
            o2 += (unsigned int)w;
            sys_sleep(1);
        }
    }
    struct fsrep r;
    if (fs_wait(&r, sizeof(r)) != 0) {
        return -7;
    }
    g_last = r;
    if (r.status != 0) {
        return r.status;
    }
    if (r.len && o) {
        unsigned int want = r.len;
        if (want > (unsigned int)omax) {
            want = (unsigned int)omax;
        }
        if (fs_wait(o, (int)want) != 0) {
            return -6;
        }
        return (int)want;
    }
    return 0;
}

static int fs_call(int op, const char *name, unsigned int off, unsigned int len,
                   char *o, int omax) {
    return fs_call2(op, name, off, len, 0, 0, o, omax);
}

/* ---------------- 终端缓冲 ---------------- */

#define TERM_LINES 200
#define TERM_LINE_BYTES 160
#define NBUF 4

/* b24：每块屏幕缓冲一份——终端一块，每个应用窗口各一块。
 * 下面的 tline / tcount 是宏，指向"当前正在操作的那块"（CB）。 */
static char b_lines[NBUF][TERM_LINES][TERM_LINE_BYTES];
static int b_count[NBUF];
static int CB;

#define tline (b_lines[CB])
#define tcount (b_count[CB])
static char tinput[96];
static int tlen;

static void term_push(const char *s) {
    if (tcount == TERM_LINES) {
        for (int i = 1; i < TERM_LINES; i++) {
            for (int k = 0; k < TERM_LINE_BYTES; k++) {
                tline[i - 1][k] = tline[i][k];
            }
        }
        tcount = TERM_LINES - 1;
    }
    int i = 0;
    for (; s[i] && i < TERM_LINE_BYTES - 1; i++) {
        tline[tcount][i] = s[i];
    }
    tline[tcount][i] = 0;
    tcount++;
}

/* 按像素宽折行后入缓冲 */
static void term_out(const char *s, int maxw) {
    if (!s[0]) {
        term_push("");
        return;
    }
    char one[TERM_LINE_BYTES];
    int px = 0, j = 0;
    while (*s) {
        unsigned int cp = 0;
        int n = utf8_next(s, &cp);
        int cw = (cp < 0x80) ? FONT_W : CJK_W;
        if (px + cw > maxw && j > 0) {
            one[j] = 0;
            term_push(one);
            j = 0;
            px = 0;
        }
        if (j + n < TERM_LINE_BYTES - 1) {
            for (int i = 0; i < n; i++) {
                one[j++] = s[i];
            }
        }
        px += cw;
        s += n;
    }
    one[j] = 0;
    term_push(one);
}

static int term_cols(void);
static int term_cols_pre(void) { return term_cols(); }

/* b23：应用程序写进来的字节流。
 * 攒到换行才提交；没等到换行的半行先显示、下一帧原地改写，看起来就是一行在长。 */
static char tfeed[TERM_LINE_BYTES];
static int tfeedn;
static int tfeed_mark = -1;

/* 一行结束：正式排版 */
static void term_feed_commit(void) {
    if (tfeed_mark >= 0) {
        tcount = tfeed_mark;
    }
    tfeed[tfeedn] = 0;
    term_out(tfeed, term_cols_pre() * FONT_W);
    tfeedn = 0;
    tfeed_mark = -1;
}

/* 半行预览：把"到目前为止这一行的全部内容"重新铺一遍。
 * 关键是不能清 tfeedn——老版本每帧读完就清，下一片数据到来时只剩后半截，
 * 屏幕上就成了"前半截 + 后半截"两行。 */
static void term_feed_preview(void) {
    if (tfeedn <= 0) {
        return;
    }
    if (tfeed_mark < 0) {
        tfeed_mark = tcount;
    } else {
        tcount = tfeed_mark;
    }
    tfeed[tfeedn] = 0;
    term_push(tfeed);
}

static void term_feed(const char *b, int n) {
    for (int i = 0; i < n; i++) {
        char c = b[i];
        if (c == '\n') {
            term_feed_commit();
        } else if (c == '\r') {
            /* 忽略 */
        } else if (c == '\t') {
            for (int k = 0; k < 4 && tfeedn < TERM_LINE_BYTES - 1; k++) {
                tfeed[tfeedn++] = ' ';
            }
        } else {
            if (tfeedn >= TERM_LINE_BYTES - 1) {
                term_feed_commit();
            }
            tfeed[tfeedn++] = c;
        }
    }
    term_feed_preview();
}

static void term_clear(void) {
    tcount = 0;
    for (int i = 0; i < TERM_LINES; i++) {
        tline[i][0] = 0;
    }
}

/* ---------------- 桌面状态 ---------------- */

struct win {
    int x, y, w, h;
    char title[48];
    unsigned accent;
    int shown;
    int min;   /* b26：最小化（任务栏还能点回来） */
    int maxed; /* b26：最大化 */
    int rx, ry, rw, rh; /* b26：最大化前的几何，还原用 */
    int buf;   /* 用哪块行缓冲 */
    int tid;   /* 绑定进程，-1 表示没有 */
    int tty;   /* 这个窗口的管道读端，-1 表示没有 */
    int kind;  /* 0 终端 1 系统信息 2 应用 */
};

#define WIN_TERM 0
#define WIN_SYS  1
#define WIN_APP1 2
#define WIN_APP2 3
#define NWIN 4

static struct win wins[NWIN];
static int order[NWIN] = { 3, 2, 1, 0 };
static int g_menu;
static int g_drag;
static int drag_dx, drag_dy;
static int g_rsz;                  /* b26：正在拖右下角改大小的窗口 +1 */
static int rsz_dx, rsz_dy;
static int g_ldt_win = -1;         /* 上一次点标题栏的窗口，双击最大化用 */
static int g_ldt_x, g_ldt_y;
static int g_ctx;                  /* 桌面右键菜单 */
static int g_ctx_x, g_ctx_y;
static int g_start_hover = -1;
static int g_hover_icon = -1;
static int g_last_icon = -1;          /* 上一次点到的图标 */
static unsigned long g_last_icon_ms;  /* 上一次点击的时刻，用来判双击 */
static int g_quit;
static unsigned g_clock;

static const int TB = 44;          /* 顶栏 */
static const int TASKBAR = 48;     /* 任务栏 */

#define ICON_N 4
static const char *icon_label[ICON_N] = { "终端", "文件", "演示", "系统" };
static const char *icon_mark[ICON_N] = { ">_", "F", "D", "i" };
static unsigned icon_color[ICON_N] = { 0x3E7BD6u, 0x2F8F6Du, 0x8A6AD6u, 0xC28A3Eu };
static int ICON_X = 28, ICON_Y0 = TB + 28, ICON_DY = 108, ICON_S = 76;

#define MENU_N 6
static const char *menu_label[MENU_N] = { "打开终端", "文件列表", "系统信息", "演示程序", "重新启动", "关机" };
static int MENU_W = 232, MENU_ITEM = 38;

/* 桌面右键菜单 */
#define CTX_N 4
static const char *ctx_label[CTX_N] = { "打开终端", "文件列表", "系统信息", "刷新桌面" };
static int CTX_W = 168;
static int CTX_H = 14 + CTX_N * 34;
static int g_ctx_hover = -1;

static void raise_win(int i) {
    int k = 0;
    for (; k < NWIN; k++) {
        if (order[k] == i) {
            break;
        }
    }
    if (k >= NWIN || k == NWIN - 1) {
        return;
    }
    for (int j = k; j < NWIN - 1; j++) {
        order[j] = order[j + 1];
    }
    order[NWIN - 1] = i;
}

static int hit_title(struct win *w, int x, int y) {
    return w->shown && !w->min && x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + 38;
}

static int hit_body(struct win *w, int x, int y) {
    return w->shown && !w->min && x >= w->x && x < w->x + w->w && y >= w->y && y < w->y + w->h;
}

/* 当前获得焦点的窗口：栈顶那个没被最小化的 */
static int focused_win(void) {
    for (int k = NWIN - 1; k >= 0; k--) {
        int i = order[k];
        if (wins[i].shown && !wins[i].min) {
            return i;
        }
    }
    return -1;
}

static void date_str(char *out) {
    int v[7];
    out[0] = 0;
    if (sys_time(v) < 0) {
        return;
    }
    int mo = v[1], da = v[2];
    if (mo < 1 || mo > 12 || da < 1 || da > 31) {
        return;
    }
    int k = 0;
    if (mo >= 10) {
        out[k++] = (char)('0' + mo / 10);
    }
    out[k++] = (char)('0' + mo % 10);
    {
        /* 中文只能用字符串常量逐字节抄：'月' 这种单字符字面量 clang 会报太大 */
        const char *s = "月";
        for (int i = 0; s[i]; i++) {
            out[k++] = s[i];
        }
    }
    if (da >= 10) {
        out[k++] = (char)('0' + da / 10);
    }
    out[k++] = (char)('0' + da % 10);
    {
        const char *s = "日";
        for (int i = 0; s[i]; i++) {
            out[k++] = s[i];
        }
    }
    out[k] = 0;
}

static void clock_str(char *out) {
    int v[7];
    unsigned hh = 0, mm = 0;
    if (sys_time(v) >= 0) {
        hh = (unsigned)v[3];
        mm = (unsigned)v[4];
        g_clock = (unsigned)(v[3] * 60 + v[4]);
    } else {
        g_clock = (unsigned)(sys_clock() / 60000000000ull);
        hh = (g_clock / 60) % 24;
        mm = g_clock % 60;
    }
    int k = 0;
    out[k++] = (char)('0' + (hh / 10) % 10);
    out[k++] = (char)('0' + hh % 10);
    out[k++] = ':';
    out[k++] = (char)('0' + (mm / 10) % 10);
    out[k++] = (char)('0' + mm % 10);
    out[k] = 0;
}

/* ---------------- 命令 ---------------- */

static int same(const char *a, const char *b) {
    int i = 0;
    for (; a[i] && b[i]; i++) {
        if (a[i] != b[i]) {
            return 0;
        }
    }
    return a[i] == b[i];
}

static int starts(const char *s, const char *p) {
    while (*p) {
        if (*s++ != *p++) {
            return 0;
        }
    }
    return 1;
}

static void utoa10(unsigned v, char *d) {
    char t[16];
    int n = 0;
    if (v == 0) {
        t[n++] = '0';
    }
    while (v) {
        t[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    int i = 0;
    while (n) {
        d[i++] = t[--n];
    }
    d[i] = 0;
}

static int term_cols(void) {
    return (wins[WIN_TERM].w - 40) / FONT_W;
}

static void cmd_ls(void) {
    int n = fs_call(FS_OP_LIST, 0, 0, 0, lbuf, (int)sizeof(lbuf));
    if (n <= 0) {
        term_out(n == -4 || n == -9 ? "文件服务未就绪" : "没有文件系统", term_cols() * FONT_W);
        return;
    }
    int i = 0;
    char one[96];
    int j = 0;
    while (i < n) {
        char ch = lbuf[i++];
        if (ch == '\n' || j >= 88) {
            one[j] = 0;
            term_push(one);
            j = 0;
            continue;
        }
        one[j++] = ch;
    }
    if (j) {
        one[j] = 0;
        term_push(one);
    }
    if (fs_call(FS_OP_INFO, 0, 0, 0, 0, 0) >= 0) {
        char b[64];
        int k = 0;
        const char *p = "共 ";
        while (*p) { b[k++] = *p++; }
        char num[12];
        utoa10(g_last.files, num);
        for (int q = 0; num[q]; q++) { b[k++] = num[q]; }
        const char *p2 = " 个文件";
        while (*p2) { b[k++] = *p2++; }
        b[k] = 0;
        term_out(b, term_cols() * FONT_W);
    }
}

static void cmd_cat(const char *nm) {
    if (!nm[0]) {
        term_out("用法：cat 文件名", term_cols() * FONT_W);
        return;
    }
    int total = 0, j = 0;
    char one[TERM_LINE_BYTES];
    int px = 0, maxw = term_cols() * FONT_W;
    for (unsigned int off = 0; off < 65536; off += 1000) {
        int n = fs_call(FS_OP_READ, nm, off, 1000, fbuf, (int)sizeof(fbuf));
        if (n == -4) {
            term_out("没有这个文件", maxw);
            return;
        }
        if (n < 0) {
            term_out("文件服务未就绪", maxw);
            return;
        }
        total += n;
        for (int i = 0; i < n; i++) {
            char ch = fbuf[i];
            if (ch == '\r') {
                continue;
            }
            if (ch == '\n') {
                one[j] = 0;
                term_push(j ? one : "");
                j = 0;
                px = 0;
                continue;
            }
            if (ch < 32) {
                ch = ' ';
            }
            /* 中文按两字节算宽度：粗略判断高位 */
            int cw = ((unsigned char)ch >= 0xE0) ? CJK_W : FONT_W;
            if (px + cw > maxw && j > 0) {
                one[j] = 0;
                term_push(one);
                j = 0;
                px = 0;
            }
            if (j < TERM_LINE_BYTES - 2) {
                one[j++] = ch;
            }
            px += cw;
        }
        if (n < 1000) {
            break;
        }
    }
    if (j) {
        one[j] = 0;
        term_push(one);
    }
    if (total == 0) {
        term_out("空文件", maxw);
    }
}

static void cmd_write(const char *rest) {
    char nm[41];
    int k = 0;
    while (rest[k] && rest[k] != ' ' && k < 39) {
        nm[k] = rest[k];
        k++;
    }
    nm[k] = 0;
    const char *txt = rest[k] ? rest + k + 1 : "";
    if (!nm[0]) {
        term_out("用法：write 文件名 文本", term_cols() * FONT_W);
        return;
    }
    unsigned int len = (unsigned int)strlen(txt);
    int rc = fs_call2(FS_OP_WRITE, nm, 0, len, (unsigned int)g_admin, txt, 0, 0);
    if (rc == 0) {
        term_out("已写入", term_cols() * FONT_W);
    } else if (rc == -13) {
        term_out("没有写盘权限", term_cols() * FONT_W);
    } else if (rc == -30) {
        term_out("这张盘是只读的（VMware 下用的是 ISO 内存盘）", term_cols() * FONT_W);
    } else {
        term_out("写入失败", term_cols() * FONT_W);
    }
}

static void cmd_rm(const char *nm) {
    if (!nm[0]) {
        term_out("用法：rm 文件名", term_cols() * FONT_W);
        return;
    }
    int rc = fs_call2(FS_OP_DEL, nm, 0, 0, (unsigned int)g_admin, 0, 0, 0);
    term_out(rc == 0 ? "已删除" : (rc == -13 ? "没有删除权限" : "删除失败"), term_cols() * FONT_W);
}

static void cmd_run(const char *rest) {
    char nm[41];
    int k = 0;
    while (rest[k] && rest[k] != ' ' && k < 39) {
        nm[k] = rest[k];
        k++;
    }
    nm[k] = 0;
    const char *args = (rest[k] == ' ') ? rest + k + 1 : "";
    if (!nm[0]) {
        term_out("用法：run 文件名 [参数]", term_cols() * FONT_W);
        return;
    }
    int total = 0;
    for (int off = 0; off + 2000 <= (int)sizeof(g_img); off += 2000) {
        int n = fs_call(FS_OP_READ, nm, (unsigned int)off, 2000, g_img + off, 2000);
        if (n <= 0) {
            break;
        }
        total += n;
        if (n < 2000) {
            break;
        }
    }
    if (total <= 0) {
        long n = sys_blob(nm, g_img, (unsigned)sizeof(g_img));
        if (n > 0) {
            total = (int)n;
        }
    }
    if (total <= 0) {
        term_out("读不到这个镜像", term_cols() * FONT_W);
        return;
    }
    long t = sys_spawn_image(g_img, (unsigned)total, args);
    if (t < 0) {
        term_out("内核拒绝加载", term_cols() * FONT_W);
        return;
    }
    char b[64];
    int j = 0;
    const char *p = "已在后台启动，任务号 ";
    while (*p) { b[j++] = *p++; }
    char num[12];
    utoa10((unsigned)t, num);
    for (int q = 0; num[q]; q++) { b[j++] = num[q]; }
    b[j] = 0;
    term_out(b, term_cols() * FONT_W);
}

static void cmd_tasks(void) {
    int n = (int)sys_tasks(lbuf, (int)sizeof(lbuf));
    if (n <= 0) {
        term_out("没有任务", term_cols() * FONT_W);
        return;
    }
    int i = 0;
    char one[96];
    int j = 0;
    while (i < n) {
        char ch = lbuf[i++];
        if (ch == '\n') {
            one[j] = 0;
            term_push(one);
            j = 0;
            continue;
        }
        if (j < 88) {
            one[j++] = ch;
        }
    }
    if (j) {
        one[j] = 0;
        term_push(one);
    }
}

static void cmd_time(void) {
    int v[7];
    if (sys_time(v) < 0) {
        term_out("读不到实时时钟", term_cols() * FONT_W);
        return;
    }
    char b[96];
    int k = 0;
    const char *p = "现在是 ";
    while (*p) { b[k++] = *p++; }
    char n1[8];
    utoa10((unsigned)v[0], n1);
    for (int i = 0; n1[i]; i++) { b[k++] = n1[i]; }
    const char *p2 = " 年 ";
    while (*p2) { b[k++] = *p2++; }
    if (v[1] < 10) { b[k++] = '0'; }
    utoa10((unsigned)v[1], n1);
    for (int i = 0; n1[i]; i++) { b[k++] = n1[i]; }
    const char *p3 = " 月 ";
    while (*p3) { b[k++] = *p3++; }
    if (v[2] < 10) { b[k++] = '0'; }
    utoa10((unsigned)v[2], n1);
    for (int i = 0; n1[i]; i++) { b[k++] = n1[i]; }
    const char *p4 = " 日  ";
    while (*p4) { b[k++] = *p4++; }
    if (v[3] < 10) { b[k++] = '0'; }
    utoa10((unsigned)v[3], n1);
    for (int i = 0; n1[i]; i++) { b[k++] = n1[i]; }
    b[k++] = ':';
    if (v[4] < 10) { b[k++] = '0'; }
    utoa10((unsigned)v[4], n1);
    for (int i = 0; n1[i]; i++) { b[k++] = n1[i]; }
    b[k++] = ':';
    if (v[5] < 10) { b[k++] = '0'; }
    utoa10((unsigned)v[5], n1);
    for (int i = 0; n1[i]; i++) { b[k++] = n1[i]; }
    b[k] = 0;
    term_out(b, term_cols() * FONT_W);
}

static void cmd_disk(void) {
    if (fs_call(FS_OP_INFO, 0, 0, 0, 0, 0) < 0) {
        term_out("文件服务未就绪", term_cols() * FONT_W);
        return;
    }
    char b[96];
    int k = 0;
    const char *p = "磁盘：";
    while (*p) { b[k++] = *p++; }
    for (int i = 0; i < 40 && g_last.model[i]; i++) {
        b[k++] = g_last.model[i];
    }
    b[k] = 0;
    term_out(b, term_cols() * FONT_W);

    char c[96];
    k = 0;
    const char *p2 = "文件：";
    while (*p2) { c[k++] = *p2++; }
    char n1[12];
    utoa10(g_last.files, n1);
    for (int i = 0; n1[i]; i++) { c[k++] = n1[i]; }
    const char *p3 = " 个，占用 ";
    while (*p3) { c[k++] = *p3++; }
    utoa10(g_last.used, n1);
    for (int i = 0; n1[i]; i++) { c[k++] = n1[i]; }
    c[k++] = '/';
    utoa10(g_last.total, n1);
    for (int i = 0; n1[i]; i++) { c[k++] = n1[i]; }
    const char *p4 = " 扇区";
    while (*p4) { c[k++] = *p4++; }
    c[k] = 0;
    term_out(c, term_cols() * FONT_W);
}

/* b24：双击图标启动一个程序，输出进它自己的窗口。
 * 每个应用窗口有自己的管道和服务名（app2 / app3），程序往那儿写，
 * 窗口就滚它自己的字，互不干扰。 */
static long app_launch(int slot, const char *imgname, const char *title) {
    struct win *w = &wins[slot];
    if (w->tid >= 0) {
        sys_kill(w->tid, 9);
        w->tid = -1;
    }
    if (w->tty >= 0) {
        sys_close(w->tty);
        w->tty = -1;
    }
    b_count[w->buf] = 0;

    char svc[8];
    svc[0] = 'a';
    svc[1] = 'p';
    svc[2] = 'p';
    svc[3] = (char)('0' + slot);
    svc[4] = 0;

    int tp[2];
    if (sys_pipe(tp) != 0) {
        return -1;
    }
    sys_set_nonblock(tp[0], 1);
    if (sys_register(svc, tp[1]) != 0) {
        sys_close(tp[0]);
        sys_close(tp[1]);
        return -1;
    }
    w->tty = tp[0];
    w->buf = slot;
    w->kind = 2;
    w->accent = C_ACCENT;
    /* 窗口几何：第一个应用窗口压在终端右下方，第二个再错开一点 */
    int k = slot - WIN_APP1;
    w->x = 340 + k * 46;
    w->y = TB + 66 + k * 46;
    w->w = 620;
    w->h = 380;
    if (w->x + w->w > W - 16) {
        w->x = W - 16 - w->w;
    }
    if (w->y + w->h > H - TASKBAR - 16) {
        w->y = H - TASKBAR - 16 - w->h;
    }

    int total = 0;
    for (int off = 0; off + 2000 <= (int)sizeof(g_img); off += 2000) {
        int n = fs_call(FS_OP_READ, imgname, (unsigned int)off, 2000, g_img + off, 2000);
        if (n <= 0) {
            break;
        }
        total += n;
        if (n < 2000) {
            break;
        }
    }
    if (total <= 0) {
        /* 盘读不到（比如这台机器只有 SATA/AHCI，没有 legacy ATA）：
           直接问内核要内嵌的那份映像，双击照样能开 */
        long n = sys_blob(imgname, g_img, (unsigned)sizeof(g_img));
        if (n > 0) {
            total = (int)n;
        }
    }
    if (total <= 0) {
        int save = CB;
        CB = w->buf;
        term_out("读不到这个程序", wins[slot].w - 40);
        CB = save;
        w->shown = 1;
        raise_win(slot);
        return -1;
    }
    long t = sys_spawn_image(g_img, (unsigned)total, svc);
    w->tid = (int)t;
    int i = 0;
    for (; title[i] && i < 46; i++) {
        w->title[i] = title[i];
    }
    w->title[i] = 0;
    w->shown = 1;
    raise_win(slot);
    return t;
}

static void cmd_help(void) {
    int mw = term_cols() * FONT_W;
    term_out("可用命令：", mw);
    term_out("  help          这份帮助", mw);
    term_out("  ls            列出磁盘上的文件", mw);
    term_out("  cat 文件名    查看文件内容（支持中文）", mw);
    term_out("  write 文件 文本  写入文件", mw);
    term_out("  rm 文件名     删除文件", mw);
    term_out("  run 文件名    开发者用：在终端里直接装一个程序", mw);
    term_out("  tasks         任务表", mw);
    term_out("  disk          磁盘与文件系统信息", mw);
    term_out("  time          读取实时时钟", mw);
    term_out("  pci           设备列表", mw);
    term_out("  dmesg         内核日志", mw);
    term_out("  clear         清屏", mw);
    term_out("  ver           版本", mw);
    term_out("  power off / reboot  关机 / 重启", mw);
}

static void run_line(void) {
    int mw = term_cols() * FONT_W;
    if (tlen == 0) {
        return;
    }
    tinput[tlen] = 0;
    /* 回显：提示符 + 命令 */
    char echo[128];
    int k = 0;
    const char *p = "qk> ";
    while (*p) { echo[k++] = *p++; }
    for (int i = 0; i < tlen && k < 120; i++) { echo[k++] = tinput[i]; }
    echo[k] = 0;
    term_push(echo);

    if (same(tinput, "help") || same(tinput, "？") || same(tinput, "?")) {
        cmd_help();
    } else if (same(tinput, "ver")) {
        term_out("Quiddre VEK OS 0.2  桌面版", mw);
        term_out("内核 QK 0.2 (Basis)，界面跑在 ring 3", mw);
        term_out("字体：8x16 西文 + 16x16 GB2312 中文", mw);
    } else if (same(tinput, "ls")) {
        cmd_ls();
    } else if (starts(tinput, "cat ")) {
        cmd_cat(tinput + 4);
    } else if (starts(tinput, "write ")) {
        cmd_write(tinput + 6);
    } else if (starts(tinput, "rm ")) {
        cmd_rm(tinput + 3);
    } else if (starts(tinput, "run ")) {
        cmd_run(tinput + 4);
    } else if (same(tinput, "tasks") || same(tinput, "ps")) {
        cmd_tasks();
    } else if (same(tinput, "disk")) {
        cmd_disk();
    } else if (same(tinput, "time")) {
        cmd_time();
    } else if (same(tinput, "pci")) {
        int n = (int)sys_pci(lbuf, (int)sizeof(lbuf));
        if (n <= 0) {
            term_out("没有枚举到设备", mw);
        } else {
            int i = 0, j = 0;
            char one[96];
            while (i < n) {
                char ch = lbuf[i++];
                if (ch == '\n') {
                    one[j] = 0;
                    term_push(one);
                    j = 0;
                    continue;
                }
                if (j < 88) {
                    one[j++] = ch;
                }
            }
            if (j) {
                one[j] = 0;
                term_push(one);
            }
        }
    } else if (same(tinput, "dmesg")) {
        int n = (int)sys_klog(lbuf, 1600);
        if (n <= 0) {
            term_out("日志是空的", mw);
        } else {
            int i = 0, j = 0;
            char one[96];
            while (i < n) {
                char ch = lbuf[i++];
                if (ch == '\n') {
                    one[j] = 0;
                    term_push(one);
                    j = 0;
                    continue;
                }
                if (j < 88) {
                    one[j++] = ch;
                }
            }
            if (j) {
                one[j] = 0;
                term_push(one);
            }
        }
    } else if (same(tinput, "clear") || same(tinput, "cls")) {
        term_clear();
    } else if (same(tinput, "power off") || same(tinput, "halt")) {
        term_out("正在关机", mw);
        sys_power(0);
    } else if (same(tinput, "power reboot") || same(tinput, "reboot")) {
        term_out("正在重启", mw);
        sys_power(1);
    } else {
        char b[128];
        int j = 0;
        const char *q = "未知命令：";
        while (*q) { b[j++] = *q++; }
        for (int i = 0; i < tlen && j < 110; i++) { b[j++] = tinput[i]; }
        const char *r = "，输入 help 看看";
        while (*r) { b[j++] = *r++; }
        b[j] = 0;
        term_out(b, mw);
    }
    tlen = 0;
    tinput[0] = 0;
}

/* ---------------- 绘制：桌面 ---------------- */

static void draw_wallpaper(void) {
    vgrad(0, 0, W, H, C_BG_TOP, C_BG_BOT);
    /* 一条从左上到右下的柔光带：每行按位置混一点蓝，成本只有 W*H 一次 */
    for (int y = 0; y < H; y++) {
        unsigned *row = cv + (unsigned long)y * W;
        int bandx = (y * W) / (H ? H : 1);          /* 斜带中心随行右移 */
        int fade = 120 - (y * 120) / (H ? H : 1);    /* 越往下越淡 */
        if (fade <= 0) {
            continue;
        }
        for (int d = -260; d <= 260; d += 4) {
            int x = bandx + d;
            if (x < 0 || x >= W) {
                continue;
            }
            int t = 255 - (d < 0 ? -d : d);
            if (t <= 0) {
                continue;
            }
            int a = (t * fade) / (255 * 14);
            if (a <= 0) {
                continue;
            }
            unsigned p = row[x];
            unsigned pr = (p >> 16) & 0xFF, pg = (p >> 8) & 0xFF, pb = p & 0xFF;
            pr = (pr * (255 - a) + 0x5A * a) / 255;
            pg = (pg * (255 - a) + 0x9E * a) / 255;
            pb = (pb * (255 - a) + 0xE0 * a) / 255;
            row[x] = (pr << 16) | (pg << 8) | pb;
        }
    }
}

static void draw_topbar(void) {
    vgrad(0, 0, W, TB, 0x16243Cu, 0x101A2E);
    fill_rect(0, TB - 1, W, 1, C_LINE);

    /* 徽标 */
    round_fill(16, 9, 26, 26, 8, C_ACCENT);
    draw_text(16 + 8, 13, "Q", 0x08121Fu);

    draw_text(52, 8, "Quiddre", 0xE8F1FF);
    int x = draw_text(52 + text_width("Quiddre") + 6, 8, "VEK OS", C_ACCENT);
    draw_text(x + 8, 8, "0.2", C_TEXT_DIM);
    int xe = draw_text(x + 44, 8, "桌面版", C_TEXT_DIM);
    draw_text(xe + 12, 8, "QK 0.2", 0x5F7A9Cu);

    char t[8];
    clock_str(t);
    int tw = text_width(t);
    draw_text(W - tw - 20, 8, t, 0xE8F1FF);
    /* 时钟左边：日期 */
    char d[16];
    date_str(d);
    if (d[0]) {
        draw_text(W - tw - 20 - text_width(d) - 16, 8, d, 0x8FA6C4u);
    }
}

/* ---------------- 绘制：图标 ---------------- */

static void draw_icon(int i) {
    int x = ICON_X, y = ICON_Y0 + i * ICON_DY;
    int hot = (g_hover_icon == i);
    if (hot) {
        round_fill(x - 8, y - 8, ICON_S + 16, ICON_S + 16, 16, 0x1B2C4A);
    }
    unsigned c0 = icon_color[i];
    unsigned c1 = mix(c0, 0x000000u, 110);
    int s = ICON_S;
    /* 整块竖直渐变：上亮下暗，圆角按行收边 */
    for (int j = 0; j < s; j++) {
        int yy = y + j;
        if (yy < 0 || yy >= H) {
            continue;
        }
        unsigned cc = mix(c0, c1, (j * 255) / (s - 1));
        unsigned *row = cv + (unsigned long)yy * W;
        int r = 18;
        int inset = 0;
        if (j < r) {
            inset = r - j;
        } else if (j >= s - r) {
            inset = j - (s - r) + 1;
        }
        int left, right;
        if (inset <= 0) {
            left = x;
            right = x + s - 1;
        } else {
            int dx = 0;
            while ((dx + 1) * (dx + 1) + inset * inset <= r * r) {
                dx++;
            }
            left = x + r - dx;
            right = x + s - r + dx - 1;
        }
        for (int k = left; k <= right; k++) {
            if (k < 0 || k >= W) {
                continue;
            }
            row[k] = cc;
        }
    }
    for (int k = 12; k < s - 12; k++) {
        int px = x + k;
        if (px >= 0 && px < W) {
            cv[(unsigned long)(y + 1) * W + px] = mix(c0, 0xFFFFFFu, 90);
        }
    }
    /* 标记：字符串居中 */
    const char *m = icon_mark[i];
    int mw = text_width(m);
    int mx = x + (s - mw) / 2;
    int my = y + (s - 16) / 2;
    draw_text(mx, my, m, 0xF4F9FF);
    /* 标签 */
    int lw = text_width(icon_label[i]);
    draw_text(x + (s - lw) / 2, y + s + 8, icon_label[i], hot ? 0xFFFFFFu : 0xC7D6EC);
}

/* ---------------- 绘制：窗口 ---------------- */

static void draw_window_frame(struct win *w, int focused) {
    shadow(w->x, w->y, w->w, w->h, 10);
    round_fill(w->x, w->y, w->w, w->h, 10, C_PANEL);
    /* 标题栏：圆角渐变，角上不收边的老问题在这版解决 */
    round_vgrad(w->x, w->y, w->w, 38, 10, C_TITLE_A, C_TITLE_B);
    round_fill(w->x, w->y + w->h - 10, w->w, 10, 10, C_PANEL);
    fill_rect(w->x + 1, w->y + 38, w->w - 2, 1, C_LINE);
    fill_rect(w->x + 12, w->y, w->w - 24, 1, focused ? 0x3F6FB0u : 0x24374Fu);
    fill_rect(w->x + 12, w->y + w->h - 1, w->w - 24, 1, focused ? 0x3F6FB0u : 0x24374Fu);
    fill_rect(w->x, w->y + 12, 1, w->h - 24, focused ? 0x3F6FB0u : 0x24374Fu);
    fill_rect(w->x + w->w - 1, w->y + 12, 1, w->h - 24, focused ? 0x3F6FB0u : 0x24374Fu);

    /* 标题左侧一颗状态点 */
    round_fill(w->x + 14, w->y + 15, 8, 8, 4, w->accent);
    draw_text(w->x + 30, w->y + 11, w->title, focused ? 0xEAF3FFu : 0xA9BCD6u);

    /* 右上三个圆钮：绿=最小化 黄=最大化 红=关闭，都带符号 */
    int bx = w->x + w->w - 26;
    int by = w->y + 15;
    round_fill(bx - 36, by, 10, 10, 5, 0x5BD99Au);
    fill_rect(bx - 32, by + 4, 5, 2, 0x0C2A1Fu);            /* 最小化：一条横杠 */
    round_fill(bx - 18, by, 10, 10, 5, 0xF0C879u);
    if (w->maxed) {                                          /* 还原：两个错开的小方框 */
        fill_rect(bx - 14, by + 2, 5, 5, 0x3A2A08u);
        fill_rect(bx - 13, by + 3, 3, 3, 0xF0C879u);
        fill_rect(bx - 15, by + 4, 5, 4, 0x3A2A08u);
        fill_rect(bx - 14, by + 5, 3, 2, 0xF0C879u);
    } else {
        fill_rect(bx - 15, by + 3, 6, 5, 0x3A2A08u);
        fill_rect(bx - 14, by + 4, 4, 3, 0xF0C879u);
    }
    round_fill(bx, by, 10, 10, 5, 0xE2685Fu);
    for (int d = 0; d < 4; d++) {                            /* 关闭：两条对角线 */
        fill_rect(bx + 3 + d, by + 3 + d, 1, 1, 0x3B0F0Bu);
        fill_rect(bx + 4 - d, by + 3 + d, 1, 1, 0x3B0F0Bu);
    }
}

static void draw_terminal(struct win *w) {
    int pad = 16;
    int x = w->x + pad;
    int y0 = w->y + 50;
    int lineh = 20;
    int inx = w->x + pad;
    int iny = w->y + w->h - 34;

    fill_rect(w->x + 1, w->y + 39, w->w - 2, w->h - 49, 0x0A101Cu);
    fill_rect(w->x + 1, w->y + 39, w->w - 2, 1, C_LINE);
    round_fill(w->x, w->y + w->h - 10, w->w, 10, 10, 0x0A101Cu);

    int rows = (iny - y0 - 8) / lineh;
    if (rows < 1) {
        rows = 1;
    }
    int start = tcount > rows ? tcount - rows : 0;
    for (int i = 0; i < rows && start + i < tcount; i++) {
        const char *l = tline[start + i];
        unsigned c = C_TEXT;
        if (starts(l, "qk> ")) {
            c = C_ACCENT;
        }
        draw_wrapped(x, y0 + i * lineh, w->w - 2 * pad, l, c, lineh);
    }

    /* 输入行 */
    fill_rect(w->x + 1, iny - 8, w->w - 2, 1, C_LINE);
    int px = draw_text(inx, iny, "qk> ", C_GREEN);
    char tmp[100];
    for (int i = 0; i < tlen; i++) {
        tmp[i] = tinput[i];
    }
    tmp[tlen] = 0;
    px = draw_text(px, iny, tmp, C_TEXT);
    /* 光标：细竖条 */
    fill_rect(px + 1, iny, 2, 16, C_ACCENT);
}

/* 应用窗口：标题栏下面这一块全归进程所有，它写什么就滚什么 */
static void draw_app(struct win *w) {
    int pad = 16;
    int x = w->x + pad;
    int y0 = w->y + 50;
    int lineh = 20;

    fill_rect(w->x + 1, w->y + 39, w->w - 2, w->h - 49, 0x0A101Cu);
    fill_rect(w->x + 1, w->y + 39, w->w - 2, 1, C_LINE);
    round_fill(w->x, w->y + w->h - 10, w->w, 10, 10, 0x0A101Cu);

    int rows = (w->y + w->h - 14 - y0) / lineh;
    if (rows < 1) {
        rows = 1;
    }
    int save = CB;
    CB = w->buf;
    int start = tcount > rows ? tcount - rows : 0;
    for (int i = 0; i < rows && start + i < tcount; i++) {
        draw_wrapped(x, y0 + i * lineh, w->w - 2 * pad, tline[start + i], C_TEXT, lineh);
    }
    CB = save;

    /* 底部一行状态：进程还在不在 */
    int sy = w->y + w->h - 26;
    fill_rect(w->x + 1, sy - 6, w->w - 2, 1, C_LINE);
    if (w->tid >= 0) {
        fill_rect(w->x + 14, sy + 5, 7, 7, C_GREEN);
        draw_text(w->x + 28, sy, "运行中", C_TEXT_DIM);
    } else {
        fill_rect(w->x + 14, sy + 5, 7, 7, 0x6B7A90u);
        draw_text(w->x + 28, sy, "已结束", C_TEXT_DIM);
    }
}

static int sput(char *d, int k, const char *s) {
    while (*s && k < 60) {
        d[k++] = *s++;
    }
    return k;
}

static void draw_syswin(struct win *w) {
    int x = w->x + 20;
    int y = w->y + 54;
    int lh = 26;
    char b[96];

    struct { const char *k; char v[44]; unsigned c; } rows[8];
    int n = 0;
    int k;
    const char *s1 = "Quiddre VEK OS 0.2";
    const char *s2 = "QK 0.2 (Basis)";
    const char *s3 = "ring 3 普通进程";
    const char *s4 = "GB2312 / 6878 字";
    rows[n].k = "系统";
    k = sput(rows[n].v, 0, s1);
    rows[n].v[k] = 0;
    rows[n].c = C_TEXT;
    n++;
    rows[n].k = "内核";
    k = sput(rows[n].v, 0, s2);
    rows[n].v[k] = 0;
    rows[n].c = C_ACCENT;
    n++;
    rows[n].k = "界面";
    k = sput(rows[n].v, 0, s3);
    rows[n].v[k] = 0;
    rows[n].c = C_GREEN;
    n++;
    rows[n].k = "中文";
    k = sput(rows[n].v, 0, s4);
    rows[n].v[k] = 0;
    rows[n].c = C_YELLOW;
    n++;

    /* b26：分辨率、开机时长、任务数，像现代系统那样把话说全 */
    rows[n].k = "屏幕";
    k = 0;
    char num[12];
    utoa10((unsigned)W, num);
    k = sput(rows[n].v, k, num);
    k = sput(rows[n].v, k, " x ");
    utoa10((unsigned)H, num);
    k = sput(rows[n].v, k, num);
    rows[n].v[k] = 0;
    rows[n].c = 0xC7D6ECu;
    n++;

    rows[n].k = "运行";
    k = 0;
    unsigned up = (unsigned)(sys_clock() / 1000000000ull);
    utoa10(up / 60, num);
    k = sput(rows[n].v, k, num);
    k = sput(rows[n].v, k, " 分 ");
    utoa10(up % 60, num);
    k = sput(rows[n].v, k, num);
    k = sput(rows[n].v, k, " 秒");
    rows[n].v[k] = 0;
    rows[n].c = 0xC7D6ECu;
    n++;

    rows[n].k = "任务";
    {
        int got = (int)sys_tasks(lbuf, (int)sizeof(lbuf));
        int cnt = 0;
        if (got > 0) {
            cnt = 1;
            for (int i = 0; i < got; i++) {
                if (lbuf[i] == '\n') {
                    cnt++;
                }
            }
        }
        k = 0;
        utoa10((unsigned)cnt, num);
        k = sput(rows[n].v, k, num);
        k = sput(rows[n].v, k, " 个进程");
        rows[n].v[k] = 0;
    }
    rows[n].c = 0xC7D6ECu;
    n++;

    for (int i = 0; i < n; i++) {
        draw_text(x, y + i * lh, rows[i].k, C_TEXT_DIM);
        draw_text(x + 62, y + i * lh, rows[i].v, rows[i].c);
    }

    /* 分隔 + 磁盘 */
    int dy = y + n * lh + 4;
    fill_rect(w->x + 20, dy, w->w - 40, 1, C_LINE);
    if (fs_call(FS_OP_INFO, 0, 0, 0, 0, 0) >= 0) {
        int j = 0;
        j = sput(b, j, "磁盘 ");
        for (int i = 0; i < 20 && g_last.model[i]; i++) {
            b[j++] = g_last.model[i];
        }
        b[j] = 0;
        draw_text(x, dy + 12, b, C_TEXT);

        char c2[96];
        j = 0;
        j = sput(c2, j, "文件 ");
        utoa10(g_last.files, num);
        j = sput(c2, j, num);
        j = sput(c2, j, " 个   已用 ");
        utoa10(g_last.used, num);
        j = sput(c2, j, num);
        j = sput(c2, j, " / ");
        utoa10(g_last.total, num);
        j = sput(c2, j, num);
        j = sput(c2, j, " 扇区");
        c2[j] = 0;
        draw_text(x, dy + 42, c2, C_TEXT_DIM);
    } else {
        draw_text(x, dy + 12, "文件服务未就绪", C_RED);
    }
}

/* ---------------- 绘制：任务栏与开始菜单 ---------------- */

static void draw_taskbar(void) {
    int y = H - TASKBAR;
    vgrad(0, y, W, TASKBAR, 0x101A2E, 0x0A111Cu);
    fill_rect(0, y, W, 1, C_LINE);

    /* 开始按钮 */
    int hx = 12;
    if (g_menu) {
        round_fill(hx, y + 8, 96, 32, 8, 0x1E3A63);
    } else if (g_start_hover == 0) {
        round_fill(hx, y + 8, 96, 32, 8, 0x18294A);
    }
    round_fill(hx + 10, y + 15, 18, 18, 5, C_ACCENT);
    draw_text(hx + 14, y + 16, "Q", 0x08121Fu);
    draw_text(hx + 36, y + 15, "开始", 0xE8F1FF);

    /* 打开的窗口 */
    int bx = hx + 108;
    for (int i = 0; i < NWIN; i++) {
        if (!wins[i].shown) {
            continue;
        }
        int active = (focused_win() == i);
        int ww = 118;
        if (active) {
            round_fill(bx, y + 8, ww, 32, 8, 0x1B3157);
            fill_rect(bx + 28, y + 40, ww - 56, 3, C_ACCENT);
        } else if (g_start_hover == 10 + i) {
            round_fill(bx, y + 8, ww, 32, 8, 0x152441);
        } else if (wins[i].min) {
            round_fill(bx, y + 8, ww, 32, 8, 0x101B2E);
        }
        char shortt[16];
        int nch = 0, ncp = 0;
        for (const char *q = wins[i].title; *q && ncp < 5;) {
            unsigned int cp = 0;
            int nb = utf8_next(q, &cp);
            if (nch + nb > 14) {
                break;
            }
            for (int k = 0; k < nb; k++) {
                shortt[nch++] = q[k];
            }
            q += nb;
            ncp++;
        }
        shortt[nch] = 0;
        if (nch == 0) {
            const char *d = (i == WIN_TERM) ? "终端" : "窗口";
            nch = 0;
            for (const char *q = d; *q && nch < 10; q++) {
                shortt[nch++] = *q;
            }
            shortt[nch] = 0;
        }
        draw_text(bx + 14, y + 15, shortt, active ? 0xEAF3FFu : 0x9FB2CBu);
        bx += ww + 8;
    }

    /* 右侧时钟 */
    char t[8];
    clock_str(t);
    int tw = text_width(t);
    draw_text(W - tw - 18, y + 15, t, 0xDCE7F7);
    round_fill(W - tw - 42, y + 20, 12, 12, 6, 0x2F8F6Du);
}

static void draw_startmenu(void) {
    if (!g_menu) {
        return;
    }
    int mh = 44 + MENU_N * MENU_ITEM + 10;
    int x = 12, y = H - TASKBAR - mh - 6;
    shadow(x, y, MENU_W, mh, 10);
    round_fill(x, y, MENU_W, mh, 10, C_PANEL_2);
    fill_rect(x + 12, y, MENU_W - 24, 1, 0x2E4A72);
    fill_rect(x + 12, y + mh - 1, MENU_W - 24, 1, 0x2E4A72);

    draw_text(x + 16, y + 12, "QUIDDRE VEK OS", 0xE8F1FF);
    fill_rect(x + 14, y + 36, MENU_W - 28, 1, C_LINE);

    for (int i = 0; i < MENU_N; i++) {
        int iy = y + 44 + i * MENU_ITEM;
        if (g_start_hover == 1 + i) {
            round_fill(x + 6, iy, MENU_W - 12, MENU_ITEM - 2, 7, 0x1B3157);
        }
        unsigned dot = (i == 4) ? C_YELLOW : (i == 5 ? C_RED : C_ACCENT);
        round_fill(x + 18, iy + 13, 8, 8, 4, dot);
        draw_text(x + 38, iy + 9, menu_label[i], (i >= 4) ? 0xE7C9C5u : 0xDCE7F7);
    }
}

/* 桌面右键菜单：现代系统右键空白处都会有的那一套 */
static void draw_ctxmenu(void) {
    if (!g_ctx) {
        return;
    }
    int x = g_ctx_x, y = g_ctx_y;
    shadow(x, y, CTX_W, CTX_H, 10);
    round_fill(x, y, CTX_W, CTX_H, 10, C_PANEL_2);
    fill_rect(x + 10, y, CTX_W - 20, 1, 0x2E4A72);
    fill_rect(x + 10, y + CTX_H - 1, CTX_W - 20, 1, 0x2E4A72);
    for (int i = 0; i < CTX_N; i++) {
        int iy = y + 7 + i * 34;
        if (g_ctx_hover == i) {
            round_fill(x + 5, iy, CTX_W - 10, 32, 7, 0x1B3157);
        }
        if (i == 3) {
            fill_rect(x + 10, iy + 6, CTX_W - 20, 1, C_LINE);
        }
        unsigned dot = (i == 3) ? C_TEXT_DIM : C_ACCENT;
        round_fill(x + 18, iy + 12, 7, 7, 4, dot);
        draw_text(x + 36, iy + 8, ctx_label[i], 0xDCE7F7);
    }
}

/* ---------------- 鼠标指针 ---------------- */

static void draw_cursor(void) {
    /* 白色箭头带描边，简单几笔 */
    for (int j = 0; j < 18; j++) {
        int span = (j < 12) ? (j / 2 + 1) : (18 - j);
        for (int i = 0; i < span; i++) {
            int xx = cx + i, yy = cy + j;
            if (xx < 0 || xx >= W || yy < 0 || yy >= H) {
                continue;
            }
            unsigned *row = cv + (unsigned long)yy * W;
            if (i == span - 1) {
                row[xx] = 0x0A1220;
            } else {
                row[xx] = 0xF2F7FF;
            }
        }
    }
    fill_rect(cx + 2, cy + 12, 2, 6, 0x0A1220);
}

/* ---------------- 整屏 ---------------- */

static void blit(void) {
    for (int y = 0; y < H; y++) {
        unsigned char *d = (unsigned char *)base + (unsigned long)y * PT * 4;
        unsigned char *s = (unsigned char *)(cv + (unsigned long)y * W);
        memcpy(d, s, (size_t)W * 4);
    }
}

static void render(void) {
    draw_wallpaper();
    for (int i = 0; i < ICON_N; i++) {
        draw_icon(i);
    }
    for (int k = 0; k < NWIN; k++) {
        int i = order[k];
        if (!wins[i].shown || wins[i].min) {
            continue;
        }
        draw_window_frame(&wins[i], focused_win() == i);
        if (i == WIN_TERM) {
            draw_terminal(&wins[i]);
        } else if (wins[i].kind == 2) {
            draw_app(&wins[i]);
        } else {
            draw_syswin(&wins[i]);
        }
    }
    draw_topbar();
    draw_taskbar();
    draw_startmenu();
    draw_ctxmenu();
    draw_cursor();
    blit();
}

/* ---------------- 交互 ---------------- */

static void open_term(void) {
    wins[WIN_TERM].shown = 1;
    wins[WIN_TERM].min = 0;
    raise_win(WIN_TERM);
    g_menu = 0;
}

static void open_sys(void) {
    wins[WIN_SYS].shown = 1;
    wins[WIN_SYS].min = 0;
    raise_win(WIN_SYS);
    g_menu = 0;
}

/* b26：最大化 / 还原 */
static void toggle_max(int i) {
    struct win *w = &wins[i];
    if (!w->maxed) {
        w->rx = w->x;
        w->ry = w->y;
        w->rw = w->w;
        w->rh = w->h;
        w->x = 6;
        w->y = TB + 6;
        w->w = W - 12;
        w->h = H - TASKBAR - TB - 12;
        w->maxed = 1;
    } else {
        w->x = w->rx;
        w->y = w->ry;
        w->w = w->rw;
        w->h = w->rh;
        w->maxed = 0;
    }
}

static void menu_pick(int i) {
    g_menu = 0;
    switch (i) {
    case 0:
        open_term();
        break;
    case 1:
        open_term();
        term_clear();
        cmd_ls();
        break;
    case 2:
        open_sys();
        break;
    case 3:
        app_launch(WIN_APP1, "demo.qe", "演示程序");
        break;
    case 4:
        sys_power(1);
        break;
    case 5:
        sys_power(0);
        break;
    default:
        break;
    }
}

static void ctx_pick(int i) {
    g_ctx = 0;
    switch (i) {
    case 0:
        open_term();
        break;
    case 1:
        open_term();
        term_clear();
        cmd_ls();
        break;
    case 2:
        open_sys();
        break;
    default:
        break; /* 刷新桌面：本来每帧都在重画 */
    }
}

static void handle_click(int x, int y) {
    int my = H - TASKBAR;
    int mh = 44 + MENU_N * MENU_ITEM + 10;
    int mx = 12, mty = my - mh - 6;

    /* 桌面右键菜单优先：点在菜单里就选，点在外面就关掉 */
    if (g_ctx) {
        if (x >= g_ctx_x && x < g_ctx_x + CTX_W && y >= g_ctx_y && y < g_ctx_y + CTX_H) {
            int iy = y - g_ctx_y - 7;
            int idx = iy / 34;
            if (iy >= 0 && idx >= 0 && idx < CTX_N) {
                ctx_pick(idx);
            }
            return;
        }
        g_ctx = 0;
    }


    /* 开始菜单优先 */
    if (g_menu) {
        if (x >= mx && x < mx + MENU_W && y >= mty && y < mty + mh) {
            int idx = (y - mty - 44) / MENU_ITEM;
            if (y >= mty + 44 && idx >= 0 && idx < MENU_N) {
                menu_pick(idx);
            }
            return;
        }
        g_menu = 0;
    }

    /* 任务栏 */
    if (y >= my) {
        if (x >= 12 && x < 108) {
            g_menu = !g_menu;
            return;
        }
        int bx = 120;
        for (int i = 0; i < NWIN; i++) {
            if (!wins[i].shown) {
                continue;
            }
            if (x >= bx && x < bx + 118) {
                /* 已在前台 → 最小化；否则还原并抬到最上面 */
                if (focused_win() == i && !wins[i].min) {
                    wins[i].min = 1;
                } else {
                    wins[i].min = 0;
                    raise_win(i);
                }
                return;
            }
            bx += 126;
        }
        return;
    }

    /* 桌面图标：双击打开 */
    for (int i = 0; i < ICON_N; i++) {
        int ix = ICON_X, iy = ICON_Y0 + i * ICON_DY;
        if (x >= ix - 8 && x < ix + ICON_S + 8 && y >= iy - 8 && y < iy + ICON_S + 24) {
            /* 不拿时钟判双击：QEMU 和各机器的时钟源差别太大，判不准。
             * 同一图标连点两下就打开，中间点到别处就重置。 */
            if (g_last_icon != i) {
                g_last_icon = i;
                return;
            }
            g_last_icon = -1;
            if (i == 0) {
                open_term();
            } else if (i == 1) {
                open_term();
                term_clear();
                cmd_ls();
            } else if (i == 2) {
                app_launch(WIN_APP1, "demo.qe", "演示程序");
            } else {
                open_sys();
            }
            return;
        }
    }

    /* 没点到图标：双击计数作废 */
    g_last_icon = -1;

    /* 窗口：标题栏拖动 / 关闭按钮 */
    for (int k = NWIN - 1; k >= 0; k--) {
        int i = order[k];
        struct win *w = &wins[i];
        if (!w->shown) {
            continue;
        }
        if (hit_title(w, x, y)) {
            raise_win(i);
            int bx = w->x + w->w - 26;
            /* 三个圆钮：绿(最小化) 黄(最大化/还原) 红(关闭) */
            if (x >= bx - 40 && x <= bx + 14 && y >= w->y + 8 && y <= w->y + 30) {
                if (x >= bx - 4) {
                    if (w->kind == 2 && w->tid >= 0) {
                        sys_kill(w->tid, 9);
                        w->tid = -1;
                    }
                    if (w->kind == 2 && w->tty >= 0) {
                        sys_close(w->tty);
                        w->tty = -1;
                    }
                    w->shown = 0;
                    w->maxed = 0;
                } else if (x >= bx - 22) {
                    toggle_max(i);
                } else {
                    w->min = 1; /* 最小化：形状留着，任务栏点回来还是原样 */
                }
                return;
            }
            g_drag = i + 1;
            drag_dx = x - w->x;
            drag_dy = y - w->y;
            /* 同一个窗口、同一个位置连点两下标题栏 = 最大化 / 还原 */
            if (g_ldt_win == i && (x - g_ldt_x) < 4 && (g_ldt_x - x) < 4 &&
                (y - g_ldt_y) < 4 && (g_ldt_y - y) < 4) {
                g_ldt_win = -1;
                g_drag = 0;
                toggle_max(i);
                return;
            }
            g_ldt_win = i;
            g_ldt_x = x;
            g_ldt_y = y;
            return;
        }
        if (hit_body(w, x, y)) {
            /* 右下角 18x18 是缩放手柄 */
            if (x >= w->x + w->w - 18 && y >= w->y + w->h - 18) {
                raise_win(i);
                g_rsz = i + 1;
                rsz_dx = w->w - (x - w->x);
                rsz_dy = w->h - (y - w->y);
                return;
            }
            raise_win(i);
            return;
        }
    }
}

/* 右键：桌面空白弹菜单，窗口上就是"抬到最前" */
static void handle_right(int x, int y) {
    g_menu = 0;
    if (y >= H - TASKBAR) {
        g_ctx = 0;
        return;
    }
    for (int k = NWIN - 1; k >= 0; k--) {
        int i = order[k];
        if (hit_body(&wins[i], x, y)) {
            raise_win(i);
            g_ctx = 0;
            return;
        }
    }
    int ox = x, oy = y;
    if (ox + CTX_W > W - 4) {
        ox = W - 4 - CTX_W;
    }
    if (oy + CTX_H > H - TASKBAR - 4) {
        oy = H - TASKBAR - 4 - CTX_H;
    }
    if (ox < 4) {
        ox = 4;
    }
    if (oy < TB + 4) {
        oy = TB + 4;
    }
    g_ctx_x = ox;
    g_ctx_y = oy;
    g_ctx = 1;
}

static void update_hover(void) {
    int my = H - TASKBAR;
    g_hover_icon = -1;
    g_start_hover = -1;
    g_ctx_hover = -1;
    if (g_ctx && cx >= g_ctx_x && cx < g_ctx_x + CTX_W && cy >= g_ctx_y &&
        cy < g_ctx_y + CTX_H) {
        int iy = cy - g_ctx_y - 7;
        int idx = iy / 34;
        if (iy >= 0 && idx >= 0 && idx < CTX_N) {
            g_ctx_hover = idx;
        }
    }
    for (int i = 0; i < ICON_N; i++) {
        int ix = ICON_X, iy = ICON_Y0 + i * ICON_DY;
        if (cx >= ix - 8 && cx < ix + ICON_S && cy >= iy - 8 && cy < iy + ICON_S + 24) {
            g_hover_icon = i;
        }
    }
    int mh = 44 + MENU_N * MENU_ITEM + 10;
    int mty = my - mh - 6;
    if (g_menu && cx >= 12 && cx < 12 + MENU_W && cy >= mty + 44 && cy < mty + mh) {
        int idx = (cy - mty - 44) / MENU_ITEM;
        if (idx >= 0 && idx < MENU_N) {
            g_start_hover = 1 + idx;
        }
    }
    if (cy >= my) {
        if (cx >= 12 && cx < 108) {
            g_start_hover = 0;
        }
        int bx = 120;
        for (int i = 0; i < NWIN; i++) {
            if (!wins[i].shown) {
                continue;
            }
            if (cx >= bx && cx < bx + 118) {
                g_start_hover = 10 + i;
            }
            bx += 126;
        }
    }
}

/* ---------------- main ---------------- */

int main(void) {
    struct screen_info si;
    if (sys_screen_map(&si) < 0) {
        puts("[dsk] no screen\n");
        return 1;
    }
    W = si.w;
    H = si.h;
    PT = si.pitch_px;
    OF = si.off_px;
    base = (unsigned *)(SCR_VA + (unsigned long)OF * 4);
    cv = (unsigned *)sys_mmap((unsigned long)(W * H * 4 + 4096), 3);
    if (!cv) {
        puts("[dsk] no canvas\n");
        return 1;
    }

    g_admin = (unsigned long)sys_fs_key();

    for (int i = 0; i < NWIN; i++) {
        wins[i].shown = 0;
        wins[i].tid = -1;
        wins[i].tty = -1;
        wins[i].kind = 0;
        wins[i].buf = i;
    }
    wins[WIN_SYS].kind = 1;
    wins[WIN_APP1].kind = 2;
    wins[WIN_APP2].kind = 2;

    wins[WIN_TERM].x = 300;
    wins[WIN_TERM].y = TB + 40;
    wins[WIN_TERM].w = 596;
    wins[WIN_TERM].h = H - TASKBAR - TB - 90;
    {
        const char *t = "终端 - 用户空间";
        int i = 0;
        while (t[i]) {
            wins[WIN_TERM].title[i] = t[i];
            i++;
        }
        wins[WIN_TERM].title[i] = 0;
    }
    wins[WIN_TERM].accent = C_ACCENT;
    wins[WIN_TERM].shown = 1;

    wins[WIN_SYS].x = W - 372;
    wins[WIN_SYS].y = TB + 40;
    wins[WIN_SYS].w = 356;
    wins[WIN_SYS].h = 340; /* b26：多加了屏幕/运行/任务三行 */
    {
        const char *t = "系统信息";
        int i = 0;
        while (t[i]) {
            wins[WIN_SYS].title[i] = t[i];
            i++;
        }
        wins[WIN_SYS].title[i] = 0;
    }
    wins[WIN_SYS].accent = C_GREEN;
    wins[WIN_SYS].shown = 1;

    cx = W / 2;
    cy = H / 2;

    /* b23：把这块终端挂成 "tty" 服务。应用程序 sys_connect("tty") 之后往管道里写，
     * 字就从上面这个窗口滚出来——它自己不需要知道像素怎么画。 */
    int ttyfd = -1;
    {
        int tp[2];
        if (sys_pipe(tp) == 0) {
            /* 注册的是写端：内核注册会把调用者的 fd 槽位收走，写端交出去、
             * 读端留在自己手里，客户端 connect 之后拿到的是写端副本。
             * （第一版注册了读端，结果槽位被 connect("kbd") 复用，
             *   终端读到了键盘流，键盘输入全跑到窗口里去了。） */
            sys_set_nonblock(tp[0], 1);
            if (sys_register("tty", tp[1]) == 0) {
                ttyfd = tp[0];
            } else {
                sys_close(tp[0]);
                sys_close(tp[1]);
            }
        }
    }

    int kfd = -1, mfd = -1;
    for (int i = 0; i < 300 && kfd < 0; i++) {
        kfd = (int)sys_connect("kbd");
        if (kfd < 0) {
            sys_sleep(10);
        }
    }
    for (int i = 0; i < 300 && mfd < 0; i++) {
        mfd = (int)sys_connect("mouse");
        if (mfd < 0) {
            sys_sleep(10);
        }
    }
    if (kfd >= 0) {
        sys_set_nonblock(kfd, 1);
    }
    if (mfd >= 0) {
        sys_set_nonblock(mfd, 1);
    }
    sys_console_off();

    term_push("Quiddre VEK OS 0.2  桌面版");
    term_push("内核 QK 0.2 (Basis)，这一层只是 ring 3 的一个普通进程");
    term_push("双击桌面图标打开程序，点开始菜单看其它项");

    render();
    int dirty = 1;
    int rec[4];
    unsigned long last_clock = 0;

    while (!g_quit) {
        int changed = 0;

        /* 子进程收尸 */
        for (int r = 0; r < 4; r++) {
            int ec = 0;
            long reaped = sys_wait_nb(-1, &ec);
            if (reaped <= 0) {
                break;
            }
            char b[64];
            int j = 0;
            const char *p = "后台任务 ";
            while (*p) { b[j++] = *p++; }
            char n[12];
            utoa10((unsigned)((reaped >> 8) & 0xFF), n);
            for (int q = 0; n[q]; q++) { b[j++] = n[q]; }
            const char *p2 = " 已退出，返回码 ";
            while (*p2) { b[j++] = *p2++; }
            int code = ec < 0 ? -ec : ec;
            utoa10((unsigned)code, n);
            for (int q = 0; n[q]; q++) { b[j++] = n[q]; }
            b[j] = 0;
            term_push(b);
            changed = 1;
            int dead_tid = (int)((reaped >> 8) & 0xFF);
            for (int wi = 0; wi < NWIN; wi++) {
                if (wins[wi].kind == 2 && wins[wi].tid == dead_tid) {
                    wins[wi].tid = -1;
                    int save = CB;
                    CB = wins[wi].buf;
                    term_push("");
                    term_push("进程已退出，返回码 0，窗口可以留着看结果。");
                    CB = save;
                }
            }
        }

        /* 应用窗口的输出 */
        for (int wi = WIN_APP1; wi <= WIN_APP2; wi++) {
            if (!wins[wi].shown || wins[wi].tty < 0) {
                continue;
            }
            char ab[256];
            for (;;) {
                int n = (int)sys_read(wins[wi].tty, ab, (int)sizeof(ab));
                if (n <= 0) {
                    break;
                }
                int save = CB;
                CB = wins[wi].buf;
                term_feed(ab, n);
                CB = save;
                changed = 1;
            }
        }

        /* 终端的输出（终端里 run 起来的程序） */
        if (ttyfd >= 0) {
            char b[256];
            for (;;) {
                int n = (int)sys_read(ttyfd, b, (int)sizeof(b));
                if (n <= 0) {
                    break;
                }
                term_feed(b, n);
                changed = 1;
            }
        }

        /* 键盘 */
        if (kfd >= 0) {
            for (;;) {
                char ch = 0;
                int n = (int)sys_read(kfd, &ch, 1);
                if (n < 1) {
                    break;
                }
                if (ch == '\n' || ch == '\r') {
                    run_line();
                } else if (ch == 8 || ch == 127) {
                    if (tlen > 0) {
                        tlen--;
                        tinput[tlen] = 0;
                    }
                } else if (ch >= 32 && ch < 127 && tlen < 86) {
                    tinput[tlen++] = ch;
                    tinput[tlen] = 0;
                }
                changed = 1;
            }
        }

        /* 鼠标 */
        if (mfd >= 0) {
            for (;;) {
                int n = (int)sys_read(mfd, rec, sizeof(rec));
                if (n < 16) {
                    break;
                }
                if (rec[0] == 2) {
                    cx = rec[1];
                    cy = rec[2];
                    cbtn = rec[3] & 7;
                    changed = 1;
                }
            }
        }

        if ((cbtn & 1) && !(prev_btn & 1)) {
            handle_click(cx, cy);
            changed = 1;
        }
        if ((cbtn & 6) && !(prev_btn & 6)) {
            handle_right(cx, cy);
            changed = 1;
        }
        if (g_drag && (cbtn & 1)) {
            struct win *w = &wins[g_drag - 1];
            w->x = cx - drag_dx;
            w->y = cy - drag_dy;
            if (w->y < TB) {
                w->y = TB;
            }
            if (w->x < -w->w + 80) {
                w->x = -w->w + 80;
            }
            if (w->x > W - 80) {
                w->x = W - 80;
            }
            if (w->y > H - TASKBAR - 40) {
                w->y = H - TASKBAR - 40;
            }
            changed = 1;
        }
        if (g_rsz && (cbtn & 1)) {
            struct win *w = &wins[g_rsz - 1];
            int nw = (cx - w->x) + rsz_dx;
            int nh = (cy - w->y) + rsz_dy;
            if (nw < 260) {
                nw = 260;
            }
            if (nh < 160) {
                nh = 160;
            }
            if (w->x + nw > W - 4) {
                nw = W - 4 - w->x;
            }
            if (w->y + nh > H - TASKBAR - 4) {
                nh = H - TASKBAR - 4 - w->y;
            }
            w->w = nw;
            w->h = nh;
            w->maxed = 0;
            changed = 1;
        }
        if (!(cbtn & 1)) {
            g_drag = 0;
            g_rsz = 0;
        }
        prev_btn = cbtn;

        int hov_icon = g_hover_icon, hov_start = g_start_hover, hov_ctx = g_ctx_hover;
        update_hover();
        if (hov_icon != g_hover_icon || hov_start != g_start_hover || hov_ctx != g_ctx_hover) {
            changed = 1;
        }

        /* 时间走字 */
        unsigned long now = sys_clock() / 1000000000ull;
        if (now != last_clock) {
            last_clock = now;
            g_clock = (unsigned)now;
            changed = 1; /* 时钟走一格就得重画，不然顶栏时间停在开机那一刻 */
        }

        if (changed || dirty) {
            render();
            dirty = 0;
        }
        sys_sleep(12);
    }
    return 0;
}

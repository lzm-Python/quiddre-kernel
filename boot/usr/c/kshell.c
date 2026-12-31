/* Quiddre Kernel 0.2 b21 —— ring3 全屏字符 shell
 *
 * 命令行版的第一层：屏幕由 sys_screen_map 整块拿走，内核一帧不画；
 * 字符用 8x16 点阵自己点，光标自己画，滚动自己搬。
 * 命令全部走 ring3 服务：文件连 fsd.qe 的 fs.req / fs.rep，键盘连 kbd，
 * 任务表 / 时间 / PCI / 日志 / 电源用系统调用。
 */
#include "libc.h"
#include "font8x16.h"

struct screen_info {
    int w, h, pitch_px, off_px, pages;
};

#define SCR_VA 0x8000000

#define MAXC 160
#define MAXR 64

#define C_BG   0x0B1220u
#define C_FG   0xC8D6ECu
#define C_DIM  0x5C7089u
#define C_OK   0x58D68Du
#define C_ACC  0x4FA8FFu
#define C_WARN 0xE8C46Au

static int W, H, PT, OF;
static unsigned *base;
static unsigned *cv;
static int COLS, ROWS;
static int top_px;
static int cx, cy;
static int dirty;
static int g_kfd = -1;      /* 键盘管道，看图时靠它等按键 */
static unsigned *g_cvpx;     /* 抓画布像素的缓冲（2 MiB，用 sys_mmap 现要） */

struct cell {
    char ch;
    unsigned fg;
};

static struct cell grid[MAXR][MAXC];

static char line[128];
static int llen;

/* ---------------- 画 ---------------- */

static void fillrect(int x, int y, int w, int h, unsigned c) {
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

static void draw_glyph(int x, int y, char ch, unsigned fg) {
    unsigned char idx = (unsigned char)ch;
    if (idx < FONT_FIRST || idx >= FONT_LAST) {
        idx = '?';
    }
    const unsigned char *g = font8x16[idx - FONT_FIRST];
    for (int j = 0; j < FONT_H; j++) {
        unsigned char bits = g[j];
        unsigned *row = cv + (unsigned long)(y + j) * W;
        for (int i = 0; i < FONT_W; i++) {
            row[x + i] = (bits & (0x80u >> i)) ? fg : C_BG;
        }
    }
}

static void blit(void) {
    for (int y = 0; y < H; y++) {
        unsigned char *d = (unsigned char *)base + (unsigned long)y * PT * 4;
        unsigned char *s = (unsigned char *)(cv + (unsigned long)y * W);
        memcpy(d, s, (size_t)W * 4);
    }
}

/* ---------------- 文本网格 ---------------- */

static void clear_region(void) {
    for (int y = top_px; y < H; y++) {
        fillrect(0, y, W, 1, C_BG);
    }
    for (int j = 0; j < MAXR; j++) {
        for (int i = 0; i < MAXC; i++) {
            grid[j][i].ch = 0;
            grid[j][i].fg = C_FG;
        }
    }
    cx = 0;
    cy = 0;
    dirty = 1;
}

static void put_cell(int gx, int gy, char ch, unsigned fg) {
    if (gx < 0 || gx >= COLS || gy < 0 || gy >= ROWS) {
        return;
    }
    grid[gy][gx].ch = ch;
    grid[gy][gx].fg = fg;
    draw_glyph(gx * FONT_W, top_px + gy * FONT_H, ch, fg);
    dirty = 1;
}

static void scroll_one(void) {
    for (int y = top_px; y < H - FONT_H; y++) {
        memcpy(cv + (unsigned long)y * W, cv + (unsigned long)(y + FONT_H) * W, (size_t)W * 4);
    }
    fillrect(0, H - FONT_H, W, FONT_H, C_BG);
    for (int j = 1; j < ROWS; j++) {
        for (int i = 0; i < COLS; i++) {
            grid[j - 1][i] = grid[j][i];
        }
    }
    for (int i = 0; i < COLS; i++) {
        grid[ROWS - 1][i].ch = 0;
        grid[ROWS - 1][i].fg = C_FG;
    }
    cy = ROWS - 1;
    dirty = 1;
}

static unsigned g_fg = C_FG;

static void putc1(char ch) {
    if (ch == '\n') {
        cx = 0;
        cy++;
        if (cy >= ROWS) {
            scroll_one();
        }
        return;
    }
    if (ch == '\r') {
        cx = 0;
        return;
    }
    if (cx >= COLS) {
        cx = 0;
        cy++;
        if (cy >= ROWS) {
            scroll_one();
        }
    }
    put_cell(cx, cy, ch, g_fg);
    cx++;
}

static void out(const char *s) {
    while (*s) {
        putc1(*s++);
    }
}

static void outln(const char *s) {
    out(s);
    putc1('\n');
}

static void out_num(unsigned v, char *dst) { /* 十进制定长，够用就行 */
    char t[12];
    int n = 0;
    if (v == 0) {
        t[n++] = '0';
    }
    while (v > 0) {
        t[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    int k = 0;
    while (n > 0) {
        dst[k++] = t[--n];
    }
    dst[k] = 0;
}

/* ---------------- 光标 ---------------- */

static void cursor_erase(void) {
    if (cy >= ROWS || cx >= COLS) {
        return;
    }
    draw_glyph(cx * FONT_W, top_px + cy * FONT_H, grid[cy][cx].ch ? grid[cy][cx].ch : ' ',
               grid[cy][cx].fg);
    dirty = 1;
}

static void cursor_paint(void) {
    if (cy >= ROWS || cx >= COLS) {
        return;
    }
    draw_glyph(cx * FONT_W, top_px + cy * FONT_H, grid[cy][cx].ch ? grid[cy][cx].ch : ' ',
               grid[cy][cx].fg);
    fillrect(cx * FONT_W, top_px + cy * FONT_H + FONT_H - 2, FONT_W, 2, C_ACC);
    dirty = 1;
}

/* ---------------- 顶栏 ---------------- */

static void draw_title(void) {
    fillrect(0, 0, W, FONT_H + 4, 0x14233Cu);
    fillrect(0, FONT_H + 4, W, 1, 0x24406Fu);
    int x = 8, y = 2;
    const char *s = "QUIDDRE VEK OS 0.2";
    while (*s) {
        draw_glyph(x, y, *s++, 0xDCE8FF);
        x += FONT_W;
    }
    x += 12;
    s = "| QK 0.2 (BASIS)";
    while (*s) {
        draw_glyph(x, y, *s++, C_DIM);
        x += FONT_W;
    }
    x += 12;
    s = "| RING3 SHELL";
    while (*s) {
        draw_glyph(x, y, *s++, C_ACC);
        x += FONT_W;
    }
    dirty = 1;
}

/* ---------------- ring3 文件服务客户端 ---------------- */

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

static unsigned int g_admin;
static int g_frq = -1;
static int g_frp = -1;
static struct fsrep g_last;

static char lbuf[2048];
static char fbuf[2048];
/* b122：512 KB。原来 64 KB，超了是静默截断——B.L. 的 .qe 一过 64000 字节
 * 就跑到一半崩，还查不出原因。内核那边 spawn_image 允许到 4 MB，卡的是这里。 */
static char g_img[512 * 1024];

static int fs_svc(void) {
    if (g_frq >= 0) {
        return 0;
    }
    int a = (int)sys_connect("fs.req");
    int b = (int)sys_connect("fs.rep");
    if (a < 0 || b < 0) {
        g_frq = -1;
        g_frp = -1;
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
    q.len = (unsigned int)len;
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

static void prompt(void) {
    g_fg = C_OK;
    out("qk");
    g_fg = C_DIM;
    out(":");
    g_fg = C_ACC;
    out("~");
    g_fg = C_FG;
    out("$ ");
}

static void cmd_ls(void) {
    int n = fs_call(FS_OP_LIST, 0, 0, 0, lbuf, (int)sizeof(lbuf));
    if (n <= 0) {
        outln(n == -4 || n == -9 ? "ls: file service down" : "ls: no filesystem");
        return;
    }
    int i = 0, shown = 0;
    while (i < n) {
        char one[70];
        int j = 0;
        while (i < n && lbuf[i] != '\n' && j < 60) {
            one[j++] = lbuf[i++];
        }
        while (i < n && lbuf[i] != '\n') {
            i++;
        }
        if (i < n && lbuf[i] == '\n') {
            i++;
        }
        one[j] = 0;
        outln(one);
        if (++shown > 400) {
            outln("... more");
            break;
        }
    }
    /* 尾巴一行：卷上有多少个文件、挂在什么盘上 */
    if (fs_call(FS_OP_INFO, 0, 0, 0, 0, 0) >= 0) {
        char t[48];
        out_num(g_last.files, t);
        out("total ");
        out(t);
        out(" files on ");
        outln(g_last.model[0] ? g_last.model : "qfs volume");
    }
}

static void cmd_cat(const char *nm) {
    if (!nm[0]) {
        outln("usage: cat FILE");
        return;
    }
    int total = 0;
    int j = 0;
    char one[80];
    for (unsigned int off = 0; off < 65536; off += 1000) {
        int n = fs_call(FS_OP_READ, nm, off, 1000, fbuf, (int)sizeof(fbuf));
        if (n == -4) {
            outln("cat: not found");
            return;
        }
        if (n < 0) {
            outln("cat: file service down");
            return;
        }
        total += n;
        for (int i = 0; i < n; i++) {
            char ch = fbuf[i];
            if (ch == '\n') {
                one[j] = 0;
                outln(j ? one : "");
                j = 0;
                continue;
            }
            if (ch == '\r' || ch == '\t') {
                continue;
            }
            if (ch < 32 || ch > 126) {
                ch = '.';
            }
            one[j++] = ch;
            if (j >= 60) {
                one[j] = 0;
                outln(one);
                j = 0;
            }
        }
        if (n < 1000) {
            break;
        }
    }
    if (j > 0) {
        one[j] = 0;
        outln(one);
    }
    if (total == 0) {
        outln("cat: empty file");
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
        outln("usage: write FILE TEXT");
        return;
    }
    unsigned int len = (unsigned int)strlen(txt);
    int rc = fs_call2(FS_OP_WRITE, nm, 0, len, g_admin, txt, 0, 0);
    if (rc == 0) {
        out("wrote ");
        out(nm);
        out(", ");
        char b[12];
        out_num(len, b);
        outln(" bytes");
    } else if (rc == -13) {
        outln("write: not allowed");
    } else {
        outln("write: failed");
    }
}

static void cmd_rm(const char *nm) {
    if (!nm[0]) {
        outln("usage: rm FILE");
        return;
    }
    int rc = fs_call2(FS_OP_DEL, nm, 0, 0, g_admin, 0, 0, 0);
    outln(rc == 0 ? "removed" : (rc == -13 ? "rm: not allowed" : "rm: failed"));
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
        outln("usage: run FILE [ARGS]");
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
    if (total == (int)sizeof(g_img)) {
        outln("run: 程序顶到 512 KB 上限，超出部分被截断");
    }
    if (total <= 0) {
        outln("run: cannot read image");
        return;
    }
    long t = sys_spawn_image(g_img, (unsigned)total, args);
    char b[12];
    if (t < 0) {
        outln("run: kernel refused");
        return;
    }
    out("task ");
    out_num((unsigned)t, b);
    out(b);
    outln(" started");
}

static void cmd_tasks(void) {
    int n = (int)sys_tasks(lbuf, (int)sizeof(lbuf));
    if (n <= 0) {
        outln("no tasks");
        return;
    }
    int i = 0;
    while (i < n) {
        char one[70];
        int j = 0;
        while (i < n && lbuf[i] != '\n' && j < 64) {
            one[j++] = lbuf[i++];
        }
        if (i < n && lbuf[i] == '\n') {
            i++;
        }
        one[j] = 0;
        outln(one);
    }
}

static void cmd_time(void) {
    int v[7];
    if (sys_time(v) < 0) {
        outln("rtc not readable");
        return;
    }
    char b[12];
    out("rtc ");
    out_num((unsigned)v[0], b);
    out("-");
    if (v[1] < 10) out("0");
    out_num((unsigned)v[1], b);
    out("-");
    if (v[2] < 10) out("0");
    out_num((unsigned)v[2], b);
    out("  ");
    if (v[3] < 10) out("0");
    out_num((unsigned)v[3], b);
    out(":");
    if (v[4] < 10) out("0");
    out_num((unsigned)v[4], b);
    out(":");
    if (v[5] < 10) out("0");
    out_num((unsigned)v[5], b);
    outln("");
}

static void cmd_pci(void) {
    int n = (int)sys_pci(lbuf, (int)sizeof(lbuf));
    if (n <= 0) {
        outln("pci: no devices");
        return;
    }
    int i = 0;
    while (i < n) {
        char one[70];
        int j = 0;
        while (i < n && lbuf[i] != '\n' && j < 64) {
            one[j++] = lbuf[i++];
        }
        if (i < n && lbuf[i] == '\n') {
            i++;
        }
        one[j] = 0;
        outln(one);
    }
}

static void cmd_dmesg(void) {
    int n = (int)sys_klog(lbuf, 1600);
    if (n <= 0) {
        outln("dmesg: empty");
        return;
    }
    int i = 0;
    while (i < n) {
        char one[90];
        int j = 0;
        while (i < n && lbuf[i] != '\n' && j < 80) {
            one[j++] = lbuf[i++];
        }
        if (i < n && lbuf[i] == '\n') {
            i++;
        }
        one[j] = 0;
        g_fg = C_DIM;
        outln(one);
        g_fg = C_FG;
    }
}

/* 把一块 ring3 画布贴到字符屏上：按比例缩放；多块可以 n/p 翻 */
#define CANVAS_MAX 8

static int sv_tid[CANVAS_MAX];
static int sv_w[CANVAS_MAX];
static int sv_h[CANVAS_MAX];

static void out_uint(unsigned v) {
    char t[12];
    int n = 0;
    if (v == 0) {
        t[n++] = '0';
    }
    while (v > 0) {
        t[n++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (n > 0) {
        putc1(t[--n]);
    }
}

static void draw_window(int x0, int y0, int dw, int dh, int sw, int sh, int rows) {
    for (int j = 0; j < dh; j++) {
        int sy = (int)((long)j * sh / dh);
        if (sy >= rows) {
            break;
        }
        const unsigned *src = g_cvpx + (unsigned long)sy * sw;
        unsigned *dst = cv + (unsigned long)(y0 + j) * W + x0;
        for (int i = 0; i < dw; i++) {
            dst[i] = src[(int)((long)i * sw / dw)];
        }
    }
}

/* 一块画布铺满字符区，标题两行写状态 */
static void canvas_page(int idx, int cnt) {
    int tid = sv_tid[idx], sw = sv_w[idx], sh = sv_h[idx];
    long r = sys_surface_grab(tid, g_cvpx, 2 * 1024 * 1024);
    int rows = 0, gw = 0, gh = 0;
    if (r < 0) {
        rows = -1;
    } else {
        rows = (int)(r & 0xFFFF);
        gw = (int)((r >> 16) & 0xFFFF);
        gh = (int)((r >> 32) & 0xFFFF);
    }
    if (gw > 0) {
        sw = gw;
    }
    if (gh > 0) {
        sh = gh;
    }

    clear_region();
    g_fg = C_ACC;
    out("canvas  task ");
    out_uint((unsigned)tid);
    out("   ");
    out_uint((unsigned)sw);
    out("x");
    out_uint((unsigned)sh);
    out("   ");
    if (rows < 0) {
        out("grab failed");
    } else {
        out("rows ");
        out_uint((unsigned)rows);
        out("/");
        out_uint((unsigned)sh);
    }
    out("   [");
    out_uint((unsigned)(idx + 1));
    out("/");
    out_uint((unsigned)cnt);
    out("]");
    putc1('\n');
    g_fg = C_DIM;
    if (cnt > 1) {
        outln("n next   p prev   other key back");
    } else {
        outln("press any key to go back");
    }

    if (rows <= 0) {
        blit();
        return;
    }

    /* 字符区第 0、1 行留给标题，画布从这里往下 */
    int ty0 = top_px + 2 * FONT_H + 6;
    int avail_h = H - ty0 - 8;
    int avail_w = W - 16;
    int dw, dh;
    if (avail_w >= sw && avail_h >= sh) {
        int s1 = avail_w / sw;
        int s2 = avail_h / sh;
        int sc = s1 < s2 ? s1 : s2;
        if (sc < 1) {
            sc = 1;
        }
        dw = sw * sc;
        dh = sh * sc;
    } else {
        dw = avail_w < sw ? avail_w : sw;
        dh = (int)((long)sh * dw / sw);
        if (dh > avail_h) {
            dh = avail_h;
            dw = (int)((long)sw * dh / sh);
        }
    }
    int x0 = (W - dw) / 2;
    int y0 = ty0 + (avail_h - dh) / 2;
    draw_window(x0, y0, dw, dh, sw, sh, rows);
    blit();
}

/* 等一个按键：最多 20 秒，返回字符（0 = 超时） */
static char canvas_wait_key(void) {
    char kb[32];
    for (int i = 0; i < 2000; i++) {
        long got = g_kfd >= 0 ? (long)sys_read(g_kfd, kb, sizeof(kb)) : 0;
        if (got > 0) {
            return kb[0];
        }
        sys_sleep(10);
    }
    return 0;
}

static void cmd_canvas(void) {
    char sb[512];
    int n = (int)sys_surface_list(sb, 512);
    if (n <= 0) {
        outln("canvas: no surface yet - run a .qe program first");
        return;
    }
    int cnt = 0;
    int i = 0;
    while (i < n && cnt < CANVAS_MAX) {
        int v[3] = {0, 0, 0};
        int m = 0;
        for (; i < n; i++) {
            char c = sb[i];
            if (c == '\n') {
                i++;
                break;
            }
            if (c >= '0' && c <= '9') {
                if (m < 3) {
                    v[m] = v[m] * 10 + (c - '0');
                }
            } else if (m < 2) {
                m++;
            }
        }
        if (v[1] > 0 && v[2] > 0) {
            sv_tid[cnt] = v[0];
            sv_w[cnt] = v[1];
            sv_h[cnt] = v[2];
            cnt++;
        }
    }
    if (cnt <= 0) {
        outln("canvas: no usable surface");
        return;
    }
    if (!g_cvpx) {
        g_cvpx = (unsigned *)sys_mmap((unsigned long)(2 * 1024 * 1024 + 4096), 3);
        if (!g_cvpx) {
            outln("canvas: no buffer");
            return;
        }
    }

    int cur = 0;
    for (;;) {
        canvas_page(cur, cnt);
        char k = canvas_wait_key();
        if (cnt > 1 && (k == 'n' || k == ' ')) {
            cur = (cur + 1) % cnt;
            continue;
        }
        if (cnt > 1 && k == 'p') {
            cur = (cur + cnt - 1) % cnt;
            continue;
        }
        break;
    }
    clear_region();
    blit();
    g_fg = C_FG;
}

static void cmd_help(void) {
    outln("ls              list files on the qfs volume");
    outln("cat FILE        print a file");
    outln("write FILE TXT  create or overwrite a file");
    outln("rm FILE         delete a file");
    outln("run FILE [ARG]  spawn a .qe image from disk");
    outln("tasks           scheduler table");
    outln("time            read the rtc");
    outln("pci             pci device list");
    outln("dmesg           kernel log tail");
    outln("canvas          show a ring3 surface on screen");
    outln("ver             version");
    outln("clear           clear the screen");
    outln("power off|reboot");
    outln("quit            not allowed, the kernel needs a shell");
}

static int g_power; /* 1 = 关机，2 = 重启 */

static void run_line(void) {
    if (llen == 0) {
        return;
    }
    line[llen] = 0;

    if (same(line, "help") || same(line, "?")) {
        cmd_help();
    } else if (same(line, "ver")) {
        g_fg = C_ACC;
        outln("Quiddre VEK OS 0.2 (Vertex)");
        g_fg = C_FG;
        outln("kernel  QK 0.2 (Basis), self-hosted microkernel");
        outln("shell   kshell.qe, ring 3, 8x16 fb console");
        out("screen  ");
        char b[12];
        out_num((unsigned)W, b);
        out("x");
        out_num((unsigned)H, b);
        out("  ");
        out_num((unsigned)COLS, b);
        out("x");
        out_num((unsigned)ROWS, b);
        outln(" chars");
    } else if (same(line, "ls")) {
        cmd_ls();
    } else if (starts(line, "cat ")) {
        cmd_cat(line + 4);
    } else if (starts(line, "write ")) {
        cmd_write(line + 6);
    } else if (starts(line, "rm ")) {
        cmd_rm(line + 3);
    } else if (starts(line, "run ")) {
        cmd_run(line + 4);
    } else if (same(line, "canvas") || same(line, "surf")) {
        cmd_canvas();
    } else if (same(line, "tasks") || same(line, "ps")) {
        cmd_tasks();
    } else if (same(line, "time")) {
        cmd_time();
    } else if (same(line, "pci")) {
        cmd_pci();
    } else if (same(line, "dmesg")) {
        cmd_dmesg();
    } else if (same(line, "clear") || same(line, "cls")) {
        clear_region();
    } else if (same(line, "power off") || same(line, "halt")) {
        g_power = 1;
        outln("powering off");
    } else if (same(line, "power reboot") || same(line, "reboot")) {
        g_power = 2;
        outln("rebooting");
    } else if (same(line, "quit") || same(line, "exit")) {
        outln("quit: this is the only shell, the kernel keeps me alive");
    } else {
        out("unknown command: ");
        out(line);
        outln("  (try help)");
    }
}

/* ---------------- 键盘 ---------------- */

static void key_char(char ch) {
    if (ch == '\r' || ch == '\n') {
        cursor_erase();
        putc1('\n');
        run_line();
        llen = 0;
        if (g_power == 1) {
            blit();
            sys_power(0);
        } else if (g_power == 2) {
            blit();
            sys_power(1);
        }
        prompt();
        return;
    }
    if (ch == 8 || ch == 127) {
        if (llen > 0) {
            cursor_erase();
            llen--;
            cx--;
            if (cx < 0) {
                cx = 0;
            }
            put_cell(cx, cy, ' ', C_FG);
        }
        return;
    }
    if (ch >= 32 && ch < 127 && llen < 120) {
        line[llen++] = ch;
        putc1(ch);
    }
}

/* ---------------- main ---------------- */

int main(void) {
    struct screen_info si;
    if (sys_screen_map(&si) < 0) {
        puts("[kshell] no screen\n");
        return 1;
    }
    W = si.w;
    H = si.h;
    PT = si.pitch_px;
    OF = si.off_px;
    base = (unsigned *)(SCR_VA + (unsigned long)OF * 4);
    cv = (unsigned *)sys_mmap((unsigned long)(W * H * 4 + 4096), 3);
    if (!cv) {
        puts("[kshell] no canvas\n");
        return 1;
    }
    top_px = FONT_H + 8;
    COLS = W / FONT_W;
    if (COLS > MAXC) {
        COLS = MAXC;
    }
    ROWS = (H - top_px) / FONT_H;
    if (ROWS > MAXR) {
        ROWS = MAXR;
    }

    fillrect(0, 0, W, H, C_BG);
    draw_title();
    clear_region();
    sys_console_off(); /* 自己的日志只走串口，别回灌到这块屏 */

    g_admin = (unsigned int)sys_fs_key();

    /* 驱动是 ring3 服务，按名字连；连不上就等着 */
    
    for (int i = 0; i < 300 && g_kfd < 0; i++) {
        g_kfd = (int)sys_connect("kbd");
        if (g_kfd < 0) {
            sys_sleep(10);
        }
    }
    if (g_kfd >= 0) {
        sys_set_nonblock(g_kfd, 1);
    }

    /* b23：命令行版也挂一个 tty 服务。桌面壳那边是把字排进窗口，
     * 这里是直接往字符网格里打；非 ASCII 字节整段跳过，避免中文把网格撑乱。 */
    int ttyfd = -1;
    {
        int tp[2];
        if (sys_pipe(tp) == 0) {
            sys_set_nonblock(tp[0], 1);
            if (sys_register("tty", tp[1]) == 0) {
                ttyfd = tp[0];
            } else {
                sys_close(tp[0]);
                sys_close(tp[1]);
            }
        }
    }

    g_fg = C_FG;
    g_fg = C_ACC;
    outln("Quiddre VEK OS 0.2 (Vertex)");
    g_fg = C_FG;
    outln("QK 0.2 (Basis) - microkernel up, fsd.qe / kbdsvc.qe / moused.qe in ring 3");
    outln("type help for the command list");
    out("");
    prompt();
    blit();

    for (;;) {
        int did = 0;
        if (ttyfd >= 0) {
            char tb[128];
            long n = (long)sys_read(ttyfd, tb, sizeof(tb));
            if (n > 0) {
                cursor_erase();
                int skip = 0;
                for (long i = 0; i < n; i++) {
                    unsigned char c = (unsigned char)tb[i];
                    if (skip) {
                        if ((c & 0xC0) != 0x80) {
                            skip = 0;
                        } else {
                            continue;
                        }
                    }
                    if (c >= 0x80) {
                        skip = 1;
                        continue;
                    }
                    if (c == '\n') {
                        putc1('\n');
                    } else if (c == '\r') {
                        continue;
                    } else if (c == '\t') {
                        putc1(' ');
                        putc1(' ');
                        putc1(' ');
                        putc1(' ');
                    } else if (c >= 32) {
                        putc1((char)c);
                    }
                }
                cursor_paint();
                did = 1;
            }
        }
        if (g_kfd >= 0) {
            char buf[32];
            long n = sys_read(g_kfd, buf, sizeof(buf));
            if (n > 0) {
                cursor_erase();
                for (long i = 0; i < n; i++) {
                    key_char(buf[i]);
                }
                cursor_paint();
                did = 1;
            }
        }
        if (did) {
            /* 光标画好之后再上屏，一次搬一整屏 */
            size_t bytes = (size_t)W * 4;
            for (int y = top_px; y < H; y++) {
                unsigned char *d = (unsigned char *)base + (unsigned long)y * PT * 4;
                memcpy(d, (unsigned char *)(cv + (unsigned long)y * W), bytes);
            }
            dirty = 0;
        }
        sys_sleep(8);
    }
    return 0;
}

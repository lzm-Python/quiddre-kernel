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
#include "qkfs.h"
#include "libc.h"
#include "font8x16.h"
#include "cjk16.h"
#include "cirank.h"
#include "pinyin.h"
#include "ci.h"

static int g_fps;          /* b121：最近一次统计出来的帧率 */
static int g_render_us;    /* b121：平均每帧花在 render 上的微秒 */

static void open_edit(const char *nm);
static void term_clear(void);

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

static int W, H, PT, OF;   /* W/H = 逻辑尺寸：整块桌面都按它排 */
static int PW, PH;         /* 物理屏尺寸：只给 blit 最后那一次放大用 */
static int PSC = 100;      /* 界面缩放百分比：100 / 125 / 150 */
static int g_cfg_ok;       /* 配置读到了没有：盘探测慢，没读到就在主循环里补读 */

static void apply_scale(void);
static void layout_term(void);
static void set_scale(int s);
static unsigned *base;
static unsigned *cv;
/* 本帧重画范围（逻辑坐标）。平时是全屏；只有光标单独移动时才收缩成两小块，
   这样鼠标在桌面上滑过去不用把整屏重画一遍。 */
static int gcx0, gcy0, gcx1, gcy1;
static unsigned *g_wall;   /* 壁纸缓存：主题不变就只算一次 */
static int g_wall_key = -1;
static int g_fresh_i = -1;            /* 刚被点开的 Dock 图标 */
static unsigned long long g_fresh_t;  /* 打开时刻（ns） */
static int cx, cy;
static int cbtn, prev_btn;
static unsigned long g_admin;

/* ---------------- 基础绘制 ---------------- */

/* 浅色模式：所有 UI 颜色在写像素那一刻统一换算。
   暗的表面提亮成冷白，亮的文字压成墨黑，彩色保住色相只翻亮度。
   壁纸不走这里（它自己按主题表算色），所以浅色壁纸=浅色壁纸，不会被翻两次。 */
static int g_light = 1;   /* 与默认主题一致 */

static unsigned lc(unsigned c) {
    if (!g_light) {
        return c;
    }
    int r = (int)((c >> 16) & 255), g = (int)((c >> 8) & 255), b = (int)(c & 255);
    int mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
    int mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
    int sat = mx - mn;
    int lum = (r * 77 + g * 151 + b * 28) >> 8;
    if (sat > 44) {
        int nl = 255 - lum;
        if (nl < 68) {
            nl = 68;
        }
        if (nl > 208) {
            nl = 208;
        }
        int base = lum ? lum : 1;
        int rr = r * nl / base, gg = g * nl / base, bb = b * nl / base;
        if (rr > 255) rr = 255;
        if (gg > 255) gg = 255;
        if (bb > 255) bb = 255;
        return ((unsigned)rr << 16) | ((unsigned)gg << 8) | (unsigned)bb;
    }
    int nl = 255 - lum;
    if (nl > 250) {
        nl = 250;
    }
    if (nl < 16) {
        nl = 16;
    }
    int bb = nl + 3;
    if (bb > 255) bb = 255;
    return ((unsigned)nl << 16) | ((unsigned)nl << 8) | (unsigned)bb;
}

static int g_hw;   /* 内核那边 SVGA 接手了显存吗 */

static void fill_rect(int x, int y, int w, int h, unsigned c) {
    if (x < gcx0) { w += x - gcx0; x = gcx0; }
    if (y < gcy0) { h += y - gcy0; y = gcy0; }
    if (x + w > gcx1) { w = gcx1 - x; }
    if (y + h > gcy1) { h = gcy1 - y; }
    if (w <= 0 || h <= 0) {
        return;
    }
    unsigned cc = lc(c);
    /* b116：不能再用硬件矩形填充。那条路直写物理显存，而这里画的是逻辑坐标，
     * 缩放一开大块颜色就会落到错位置。全部写 cv，blit 时统一放大。 */
    for (int j = 0; j < h; j++) {
        unsigned *row = cv + (unsigned long)(y + j) * W;
        for (int i = 0; i < w; i++) {
            row[x + i] = cc;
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
    if (x < gcx0) { w += x - gcx0; x = gcx0; }
    if (y < gcy0) { h += y - gcy0; y = gcy0; }
    if (x + w > gcx1) { w = gcx1 - x; }
    if (y + h > gcy1) { h = gcy1 - y; }
    if (w <= 0 || h <= 0) {
        return;
    }
    c = lc(c);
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
        if (yy < gcy0 || yy >= gcy1) {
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
        int a = left < gcx0 ? gcx0 : left;
        int b = right >= gcx1 ? gcx1 - 1 : right;
        unsigned cc = lc(c);
        for (int k = a; k <= b; k++) {
            row[k] = cc;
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
        if (yy < gcy0 || yy >= gcy1) {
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
        c = lc(c);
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
            if (py < gcy0 || py >= gcy1) {
                continue;
            }
            unsigned *row = cv + (unsigned long)py * W;
            for (int i = 0; i < ww; i++) {
                int px = xx + i;
                if (px < gcx0 || px >= gcx1) {
                    continue;
                }
                int in = corner_in(i, j, ww, hh, rr);
                int in_inner = 0;
                if (i > 0 && i < ww - 1 && j > 0 && j < hh - 1) {
                    in_inner = corner_in(i - 1, j - 1, ww - 2, hh - 2, rr > 1 ? rr - 1 : 1);
                }
                if (in && !in_inner) {
                    row[px] = lc(c);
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

static char tinput[96];
static int tlen;
/* ---------------- 中文输入法（拼音） ----------------
 * b31：GB2312 6763 字，8579 条读音索引，音节 409 个。
 * 只在桌面壳里跑：ASCII 进拼音缓冲，候选选中的码位再编成 UTF-8 落进 tinput，
 * 所以上层进程拿到的仍是普通字节流，不需要知道自己被中文输入法服务过。 */
static int g_ime;              /* 中文模式 */
static int g_ime_on;           /* 用户是否开着（Ctrl+Space 切） */
static char pbuf[24];
static int plen;
static unsigned short pcd[64][8];   /* 每个候选最多 8 个汉字（短语可到 6） */
static unsigned char pcdn[64];      /* 该候选实际字数 */
static int pcn;
static int ppage;              /* 候选页，9 个一页 */

static int utf8_enc(unsigned int cp, char *o) {
    if (cp < 0x80) { o[0] = (char)cp; return 1; }
    if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    o[0] = (char)(0xE0 | (cp >> 12));
    o[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
    o[2] = (char)(0x80 | (cp & 0x3F));
    return 3;
}

/* 单字常用度：二分查 cjk_cp，拿到 cirank 里的排名；查不到就给个很大的值 */
static unsigned short rank_of(unsigned short cp) {
    int lo = 0, hi = CJK_N - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        unsigned int v = cjk_cp[m];
        if (v == cp) {
            return m < CIRANK_N ? cirank[m] : 0xFFFFu;
        }
        if (v < cp) {
            lo = m + 1;
        } else {
            hi = m - 1;
        }
    }
    return 0xFFFFu;
}

/* 模糊音折叠：zh/ch/sh 去 h，后鼻音 ng 收成 n，l 并入 n。
   只在精确一个结果都没有时才启用，所以打准的人完全不受影响。 */
static void fold_syl(const char *s, char *o) {
    int n = 0;
    if (s[0] == 'z' && s[1] == 'h') {
        o[n++] = 'z';
        s += 2;
    } else if (s[0] == 'c' && s[1] == 'h') {
        o[n++] = 'c';
        s += 2;
    } else if (s[0] == 's' && s[1] == 'h') {
        o[n++] = 's';
        s += 2;
    } else {
        o[n++] = *s ? *s++ : 0;
    }
    while (*s) {
        if (s[0] == 'n' && s[1] == 'g' && s[2] == 0) {
            o[n++] = 'n';
            break;
        }
        o[n++] = (s[0] == 'l') ? 'n' : s[0];
        s++;
    }
    o[n] = 0;
}

static void pcd_push(const unsigned short *cps, int n) {
    if (pcn >= 64 || n <= 0) {
        return;
    }
    for (int g = 0; g < n && g < 8; g++) {
        pcd[pcn][g] = cps[g];
    }
    for (int g = n; g < 8; g++) {
        pcd[pcn][g] = 0;
    }
    pcdn[pcn] = (unsigned char)n;
    pcn++;
}

static int syl_len(const char *s) {
    int n = 0;
    while (s[n]) n++;
    return n;
}

/* 把输入串按音节贪心切开（最长匹配），失败返回 -1 */
static int split_syl(unsigned short *out, int maxn) {
    int i = 0, n = 0;
    while (i < plen && n < maxn) {
        int best = -1, bl = 0;
        for (int s = 0; s < PY_SYL; s++) {
            const char *sy = py_pool[s];
            int l = syl_len(sy);
            if (l <= bl || i + l > plen) continue;
            int ok = 1;
            for (int k = 0; k < l; k++) {
                if (sy[k] != pbuf[i + k]) { ok = 0; break; }
            }
            if (ok) { best = s; bl = l; }
        }
        if (best < 0) return -1;
        out[n++] = (unsigned short)best;
        i += bl;
    }
    return (i == plen) ? n : -1;
}

/* 词优先、再单字。
 * 词的音节数可以 2/3/4，判据是"各音节串首尾相接 == 输入串"，不切分不猜。 */
static void py_lookup(void) {
    pcn = 0;
    if (plen <= 0) {
        return;
    }
    /* 1) 词：2~4 字，长度先比 pyl 能挡掉绝大多数 */
    for (int i = 0; i < CI_N && pcn < 64; i++) {
        if (ci_ent[i].pyl != plen) continue;
        int off = 0, ok = 1, n = ci_ent[i].n;
        for (int g = 0; g < n && ok; g++) {
            const char *sy = ci_pool[ci_ent[i].s[g]];
            int l = syl_len(sy);
            if (off + l > plen) { ok = 0; break; }
            for (int k = 0; k < l; k++) {
                if (sy[k] != pbuf[off + k]) { ok = 0; break; }
            }
            off += l;
        }
        if (!ok || off != plen) continue;
        for (int g = 0; g < n; g++) pcd[pcn][g] = ci_ent[i].cp[g];
        for (int g = n; g < 8; g++) pcd[pcn][g] = 0;
        pcdn[pcn] = (unsigned char)n;
        pcn++;
    }
    /* 1.5) 启发式整句：按音节切开，每段取最高频字。
     * 没有语言模型，但 wo|ai|ni -> 我爱你 这种常见短语能一把出来，
     * 排在真词之后、单字之前。 */
    {
        unsigned short ss[8];
        int n = split_syl(ss, 8);
        if (n >= 2 && pcn < 64) {
            int dup = 0;
            for (int i = 0; i < pcn; i++) {
                if (pcdn[i] == (unsigned char)n) {
                    int same = 1;
                    for (int g = 0; g < n; g++) {
                        if (pcd[i][g] != py_ent[py_first[ss[g]]].cp) { same = 0; break; }
                    }
                    if (same) { dup = 1; break; }
                }
            }
            if (!dup) {
                for (int g = 0; g < n; g++) {
                    pcd[pcn][g] = py_ent[py_first[ss[g]]].cp;
                }
                for (int g = n; g < 8; g++) pcd[pcn][g] = 0;
                pcdn[pcn] = (unsigned char)n;
                pcn++;
            }
        }
    }
    /* 1.7) 模糊音兜底：精确一个都没命中时，折叠后再找一遍。
       输入 zong 想出"中"、输入 shi 想出"是"（si 口音）、输入 nin 想出"您" 都走这条。 */
    if (pcn < 9) {
        unsigned short ss[8];
        int ns = split_syl(ss, 8);
        if (ns >= 1 && ns <= 4) {
            char fb[8][10];
            int tot = 0;
            for (int g = 0; g < ns; g++) {
                fold_syl(py_pool[ss[g]], fb[g]);
                tot += syl_len(py_pool[ss[g]]);
            }
            if (tot == plen) {
                for (int i = 0; i < CI_N && pcn < 64; i++) {
                    if ((int)ci_ent[i].n != ns) {
                        continue;
                    }
                    int ok = 1;
                    for (int g = 0; g < ns; g++) {
                        char wb[10];
                        fold_syl(ci_pool[ci_ent[i].s[g]], wb);
                        int k = 0;
                        while (fb[g][k] && fb[g][k] == wb[k]) {
                            k++;
                        }
                        if (fb[g][k] || wb[k]) {
                            ok = 0;
                            break;
                        }
                    }
                    if (ok) {
                        pcd_push(&ci_ent[i].cp[0], ns);
                    }
                }
                if (ns == 1) {
                    for (int s = 0; s < PY_SYL && pcn < 64; s++) {
                        char wb[10];
                        fold_syl(py_pool[s], wb);
                        int k = 0;
                        while (fb[0][k] && fb[0][k] == wb[k]) {
                            k++;
                        }
                        if (fb[0][k] || wb[k]) {
                            continue;
                        }
                        for (int i = py_first[s]; i < py_first[s + 1] && pcn < 64; i++) {
                            pcd[pcn][0] = py_ent[i].cp;
                            for (int g = 1; g < 8; g++) {
                                pcd[pcn][g] = 0;
                            }
                            pcdn[pcn] = 1;
                            pcn++;
                        }
                    }
                }
            }
        }
    }

    /* 2) 单字：精确匹配整块在前，再做前缀 */
    int exact = -1;
    for (int s = 0; s < PY_SYL; s++) {
        const char *sy = py_pool[s];
        int k = 0;
        while (k < plen && sy[k] && sy[k] == pbuf[k]) k++;
        if (k == plen && sy[plen] == 0) { exact = s; break; }
    }
    if (exact >= 0) {
        for (int i = py_first[exact]; i < py_first[exact + 1] && pcn < 64; i++) {
            pcd[pcn][0] = py_ent[i].cp;
            for (int g = 1; g < 8; g++) pcd[pcn][g] = 0;
            pcdn[pcn] = 1;
            pcn++;
        }
    }
    /* 单字段按常用度排：码位顺序会让人打 shi 第一条看到"尸"，
       实际要的是"是"。词条已经在前面，这里只动 pcdn==1 的那一段。 */
    {
        int s0 = 0;
        while (s0 < pcn && pcdn[s0] != 1) {
            s0++;
        }
        for (int i = s0 + 1; i < pcn; i++) {
            unsigned short cp = pcd[i][0];
            unsigned short r = rank_of(cp);
            int j = i - 1;
            while (j >= s0 && rank_of(pcd[j][0]) > r) {
                for (int g = 0; g < 8; g++) {
                    pcd[j + 1][g] = pcd[j][g];
                }
                pcdn[j + 1] = pcdn[j];
                j--;
            }
            for (int g = 0; g < 8; g++) {
                pcd[j + 1][g] = 0;
            }
            pcd[j + 1][0] = cp;
            pcdn[j + 1] = 1;
        }
    }

    for (int s = 0; s < PY_SYL && pcn < 64; s++) {
        if (s == exact) continue;
        const char *sy = py_pool[s];
        int k = 0;
        while (k < plen && sy[k] && sy[k] == pbuf[k]) k++;
        if (k != plen) continue;
        for (int i = py_first[s]; i < py_first[s + 1] && pcn < 64; i++) {
            pcd[pcn][0] = py_ent[i].cp;
            for (int g = 1; g < 8; g++) pcd[pcn][g] = 0;
            pcdn[pcn] = 1;
            pcn++;
        }
    }
    /* 3) 简拼：全拼一个都没命中时才补。zg -> 中国，wmy -> 我们俩 */
    /* 1.6) 简拼：nh、zgw 这种纯首字母。只有输入串切不出音节时才走这里，
       所以打全拼的人完全不受影响。 */
    if (pcn == 0 && plen >= 1 && plen <= 8) {
        for (int i = 0; i < CI_N && pcn < 64; i++) {
            if ((int)ci_ent[i].n != plen) {
                continue;
            }
            int ok = 1;
            for (int g = 0; g < ci_ent[i].n; g++) {
                const char *sy = ci_pool[ci_ent[i].s[g]];
                if (sy[0] != pbuf[g]) {
                    ok = 0;
                    break;
                }
            }
            if (!ok) {
                continue;
            }
            for (int g = 0; g < ci_ent[i].n; g++) {
                pcd[pcn][g] = ci_ent[i].cp[g];
            }
            for (int g = ci_ent[i].n; g < 8; g++) {
                pcd[pcn][g] = 0;
            }
            pcdn[pcn] = ci_ent[i].n;
            pcn++;
        }
    }

    if (pcn == 0 && plen >= 2 && plen <= 4) {
        for (int i = 0; i < CI_N && pcn < 64; i++) {
            int n = ci_ent[i].n;
            if (n != plen) continue;
            int ok = 1;
            for (int g = 0; g < n; g++) {
                if (ci_pool[ci_ent[i].s[g]][0] != pbuf[g]) { ok = 0; break; }
            }
            if (!ok) continue;
            for (int g = 0; g < n; g++) pcd[pcn][g] = ci_ent[i].cp[g];
            for (int g = n; g < 8; g++) pcd[pcn][g] = 0;
            pcdn[pcn] = (unsigned char)n;
            pcn++;
        }
    }
}

static void ime_commit(int idx) {
    char u[4];
    int cnt = pcdn[idx];
    for (int g = 0; g < cnt; g++) {
        unsigned short cp = pcd[idx][g];
        if (!cp) break;
        int n = utf8_enc(cp, u);
        if (tlen + n >= 86) break;
        for (int i = 0; i < n; i++) tinput[tlen++] = u[i];
        tinput[tlen] = 0;
    }
    plen = 0;
    pbuf[0] = 0;
    pcn = 0;
    ppage = 0;
}

static void ime_commit_buf(char *dst, int *dl, int max, int idx);

static void ime_commit_buf(char *dst, int *dl, int max, int idx) {
    char u[4];
    int cnt = pcdn[idx];
    for (int g = 0; g < cnt; g++) {
        unsigned short cp = pcd[idx][g];
        if (!cp) break;
        int n = utf8_enc(cp, u);
        if (*dl + n >= max) break;
        for (int i = 0; i < n; i++) {
            dst[(*dl)++] = u[i];
        }
        dst[*dl] = 0;
    }
    plen = 0;
    pbuf[0] = 0;
    pcn = 0;
    ppage = 0;
}

/* b119：应用窗口里的输入法前端。
 * 应用只认字节流，不知道中文输入法存在：这里拦住拼音键，把选中的字编成
 * UTF-8 再写进应用的输入 fd。控制键（Ctrl/Alt/方向/回车）原样放过去，
 * 免得抢掉应用自己的快捷键。 */
static int app_ime_out(int afd, int idx) {
    char u[32];
    int n = 0;
    if (idx < 0 || idx >= pcn) {
        return 0;
    }
    for (int g = 0; g < pcdn[idx] && g < 8; g++) {
        unsigned short cp = pcd[idx][g];
        if (!cp) {
            break;
        }
        n += utf8_enc(cp, u + n);
    }
    if (n <= 0) {
        return 0;
    }
    sys_write(afd, u, (size_t)n);
    plen = 0;
    pbuf[0] = 0;
    pcn = 0;
    ppage = 0;
    return 1;
}

static int app_ime_feed(int afd, char ch) {
    if (!g_ime) {
        return 0;
    }
    if (ch >= 'a' && ch <= 'z') {
        if (plen == 0) {
            /* 新一轮拼音开始：先告诉应用"有人在打字"，让它把输入框切到编辑态。
               b119 的应用只认字节流，没有这个信号就不知道字是由输入法送来的。 */
            char sig = 1;
            sys_write(afd, &sig, 1);
        }
        if (plen < 20) {
            pbuf[plen++] = ch;
            pbuf[plen] = 0;
            ppage = 0;
            py_lookup();
        }
        return 1;
    }
    if (ch == 8 || ch == 127) {
        if (plen > 0) {
            plen--;
            pbuf[plen] = 0;
            ppage = 0;
            py_lookup();
            return 1;
        }
        return 0;
    }
    if (ch == ' ') {
        if (plen > 0 && pcn > 0) {
            return app_ime_out(afd, 0);
        }
        if (plen > 0) {
            /* 拼不出候选就把拼音原样落上去，别把键吞掉 */
            for (int i = 0; i < plen; i++) {
                sys_write(afd, &pbuf[i], 1);
            }
            plen = 0;
            pbuf[0] = 0;
            pcn = 0;
            return 1;
        }
        return 0;
    }
    if (ch >= '1' && ch <= '9' && plen > 0 && pcn > 0) {
        int k = ppage * 9 + (ch - '1');
        if (k < pcn) {
            return app_ime_out(afd, k);
        }
        return 0;
    }
    if ((ch == 0x11 || ch == 0x12) && plen > 0 && pcn > 0) {
        int pages = (pcn + 8) / 9;
        if (pages > 1) {
            ppage = (ppage + (ch == 0x11 ? 1 : pages - 1)) % pages;
        }
        return 1;
    }
    if (ch == 27 && plen > 0) {
        plen = 0;
        pbuf[0] = 0;
        pcn = 0;
        return 1;
    }
    return 0;
}

/* 退格：按 UTF-8 边界退，别把汉字劈成半个 */
static void tinput_back(void) {
    if (tlen <= 0) {
        return;
    }
    tlen--;
    while (tlen > 0 && ((unsigned char)tinput[tlen] & 0xC0) == 0x80) {
        tlen--;
    }
    tinput[tlen] = 0;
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
    if (x >= gcx1 || x + FONT_W <= gcx0 || y >= gcy1 || y + FONT_H <= gcy0) {
        return;
    }
    const unsigned char *g = font8x16[cp - FONT_FIRST];
    for (int j = 0; j < FONT_H; j++) {
        int yy = y + j;
        if (yy < gcy0 || yy >= gcy1) {
            continue;
        }
        unsigned *row = cv + (unsigned long)yy * W;
        unsigned char bits = g[j];
        for (int i = 0; i < FONT_W; i++) {
            int xx = x + i;
            if (xx < gcx0 || xx >= gcx1) {
                continue;
            }
            if (bits & (0x80u >> i)) {
                row[xx] = lc(fg);
            }
        }
    }
}

static void glyph_cjk(int x, int y, const unsigned char *g, unsigned fg) {
    /* b121：整个字都在裁剪区外面就别画了，省 16 行循环 */
    if (x >= gcx1 || x + CJK_W <= gcx0 || y >= gcy1 || y + CJK_H <= gcy0) {
        return;
    }
    fg = lc(fg);
    for (int j = 0; j < CJK_H; j++) {
        int yy = y + j;
        if (yy < gcy0 || yy >= gcy1) {
            continue;
        }
        unsigned *row = cv + (unsigned long)yy * W;
        unsigned char hi = g[j * 2], lo = g[j * 2 + 1];
        for (int i = 0; i < 8; i++) {
            int xx = x + i;
            if (xx >= gcx0 && xx < gcx1 && (hi & (0x80u >> i))) {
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

/* b45：行内格式。0x01 粗体开 / 0x02 粗体关 / 0x03 链接色开 / 0x04 关 /
 * 0x05 标题色开 / 0x06 关。粗体用同字再打一遍、右移 1px 模拟，不另建字体。 */
static int draw_rich(int x, int y, int maxw, const char *s, unsigned fg, int lineh) {
    int px = 0;
    int bold = 0, link = 0, head = 0;
    while (*s) {
        unsigned char cb = (unsigned char)*s;
        if (cb >= 0x01 && cb <= 0x06) {
            if (cb == 0x01) bold = 1;
            else if (cb == 0x02) bold = 0;
            else if (cb == 0x03) link = 1;
            else if (cb == 0x04) link = 0;
            else if (cb == 0x05) head = 1;
            else head = 0;
            s++;
            continue;
        }
        unsigned int cp = 0;
        int n = utf8_next(s, &cp);
        int cw = (cp < 0x80) ? FONT_W : CJK_W;
        if (px + cw > maxw) {
            y += lineh;
            px = 0;
        }
        char one[8];
        for (int i = 0; i < n && i < 7; i++) {
            one[i] = s[i];
        }
        one[n] = 0;
        unsigned col = fg;
        if (link) {
            col = 0x5AA9FFu;
        } else if (head) {
            col = 0xEDF4FFu;
        }
        draw_text(x + px, y, one, col);
        if (bold || head) {
            draw_text(x + px + 1, y, one, col);
        }
        px += cw;
        s += n;
    }
    return x + px;
}

/* ---------------- fs 服务客户端 ---------------- */

/* fsreq/fsrep 的定义在 include/qkfs.h 里，四处共用一份 */


/* b31：拼音候选栏。悬在输入行下面，不抢终端的正文位置。 */
static void draw_ime(int x, int y, int rx, int maxw) {
    if (!g_ime_on) {
        return;
    }
    if (plen <= 0) {
        /* 中文态但没在拼字：贴在输入框右端放个"中"角标 */
        int bx = rx - 42;
        if (bx < x) bx = x;
        round_fill(bx, y, 40, 22, 7, 0x0E1A2Cu);
        round_stroke(bx, y, 40, 22, 7, 0x3E6FA8u, 1);
        draw_text(bx + 11, y + 3, "中", C_ACCENT);
        return;
    }
    char tmp[32];
    int n = 0;
    for (; n < plen && n < 20; n++) tmp[n] = pbuf[n];
    tmp[n] = 0;
    int pw = text_width(tmp);
    int box = pw + 26;
    int room = maxw - box - 16;
    int show = (pcn - ppage * 9) < 9 ? (pcn - ppage * 9) : 9;
    if (show < 0) show = 0;
    /* 词的项比单字宽，先按实际宽度砍到能放下的个数 */
    for (;;) {
        int need = 0;
        for (int i = 0; i < show; i++) {
            need += 11 + CJK_W * pcdn[ppage * 9 + i] + 12;
        }
        if (show <= 0 || need <= room) break;
        show--;
    }
    int need = 0;
    for (int i = 0; i < show; i++) {
        need += 11 + CJK_W * pcdn[ppage * 9 + i] + 12;
    }
    int w = box + need + 12;
    if (w > maxw) w = maxw;
    shadow(x, y, w, 28, 8);
    round_fill(x, y, w, 28, 8, 0x0E1A2Cu);
    round_stroke(x, y, w, 28, 8, 0x3E6FA8u, 1);
    draw_text(x + 10, y + 5, tmp, C_ACCENT);
    fill_rect(x + box - 8, y + 6, 1, 16, C_LINE);
    int px = x + box;
    for (int i = 0; i < show; i++) {
        int hi = (i == 0);
        char num[2];
        num[0] = (char)('1' + i);
        num[1] = 0;
        draw_text(px + 2, y + 5, num, hi ? C_GREEN : C_TEXT_DIM);
        char u[16];
        int un = 0;
        for (int g = 0; g < pcdn[ppage * 9 + i]; g++) {
            unsigned short cp = pcd[ppage * 9 + i][g];
            if (!cp) break;
            un += utf8_enc(cp, u + un);
        }
        u[un] = 0;
        draw_text(px + 11, y + 5, u, hi ? C_TEXT : 0xB8C6DAu);
        px += 11 + CJK_W * pcdn[ppage * 9 + i] + 12;
    }
}

static int g_frq = -1, g_frp = -1;
static struct qk_fsrep g_last;
static char lbuf[2048];
static char fbuf[4096];
static char g_img[180 * 1024]; /* QK 0.3：tlsd.qe 带根证书库，130 KiB 级，原来的 64 KiB 装不下 */

static int fs_svc(void) {
    if (g_frq >= 0) {
        return 0;
    }
    int a = (int)sys_connect(QK_FS_SVC_REQ);
    int b = (int)sys_connect(QK_FS_SVC_REP);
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
    struct qk_fsreq q;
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
    struct qk_fsrep r;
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


/* ---------------- 文件写代理（b47） ----------------
 * 浏览器的历史和书签要落盘，但写盘得带管理员键（g_admin 只有外壳手里有），
 * 所以外壳开两个管道当服务：应用发请求，外壳替它调 fs。
 * 请求 = 头 {op, len, name[40]} + len 字节内容；op 1 读 2 写。 */
struct proxreq {
    unsigned int op, len;
    char name[40];
};
struct proxrep {
    int status;
    unsigned int len;
};

static int g_pqr = -1, g_pqw = -1;
static struct proxreq g_pq;
static int g_pqn, g_pq_ok;
static char g_pqbuf[QK_PROX_MAX];

static void prox_init(void) {
    int a[2], b[2];
    if (sys_pipe(a) != 0 || sys_pipe(b) != 0) {
        return;
    }
    if (sys_register("dsk.rq", a[1]) != 0) {
        return;
    }
    /* 管道两端的读写方向是固定的：名字挂出去的那端，连过来的客户端拿到的
       是同一种端点。所以 b 对里要把「读端」挂成 dsk.rp 留给客户端读答复，
       外壳自己留写端往答复管道里写。挂反了客户端读不到任何字节（got=0）。 */
    if (sys_register("dsk.rp", b[0]) != 0) {
        return;
    }
    g_pqr = a[0];
    g_pqw = b[1];
    sys_set_nonblock(g_pqr, 1);
}

static void prox_reply(int status, const char *data, unsigned len) {
    if (g_pqw < 0) {
        return;
    }
    struct proxrep r;
    r.status = status;
    r.len = (status == 0) ? len : 0;
    sys_write(g_pqw, &r, sizeof(r));
    if (status == 0 && len && data) {
        unsigned sent = 0;
        while (sent < len) {
            unsigned chunk = len - sent;
            if (chunk > 1024) {
                chunk = 1024;
            }
            long w = sys_write(g_pqw, data + sent, chunk);
            if (w <= 0) {
                return;
            }
            sent += (unsigned)w;
        }
    }
}

static void prox_do(void) {
    if (g_pq.op == QK_PROX_WRITE) {
        int rc = fs_call2(QK_FS_WRITE, g_pq.name, 0, g_pq.len, (unsigned int)g_admin,
                          g_pqbuf, 0, 0);
        prox_reply(rc, 0, 0);
    } else if (g_pq.op == QK_PROX_READ) {
        int rc = fs_call(QK_FS_READ, g_pq.name, 0, QK_PROX_MAX - 1, g_pqbuf, QK_PROX_MAX - 1);
        if (rc > 0) {
            prox_reply(0, g_pqbuf, (unsigned)rc);
        } else {
            prox_reply(rc, 0, 0);
        }
    } else {
        prox_reply(-2, 0, 0);
    }
}

static void prox_poll(void) {
    if (g_pqr < 0) {
        return;
    }
    char tmp[256];
    for (int round = 0; round < 8; round++) {
        long n = sys_read(g_pqr, tmp, sizeof(tmp));
        if (n <= 0) {
            break;
        }
        for (int i = 0; i < n; i++) {
            unsigned char c = (unsigned char)tmp[i];
            if (!g_pq_ok) {
                ((unsigned char *)&g_pq)[g_pqn++] = c;
                if (g_pqn == (int)sizeof(g_pq)) {
                    g_pq_ok = 1;
                    g_pqn = 0;
                    if (g_pq.len == 0 || g_pq.len > QK_PROX_MAX) {
                        prox_do();
                        g_pq_ok = 0;
                    }
                }
            } else {
                if (g_pqn < QK_PROX_MAX) {
                    g_pqbuf[g_pqn++] = c;
                }
                if ((unsigned)g_pqn >= g_pq.len) {
                    prox_do();
                    g_pq_ok = 0;
                    g_pqn = 0;
                }
            }
        }
    }
}

/* ---------------- 终端缓冲 ---------------- */

#define TERM_LINES 200
#define TERM_LINE_BYTES 160
#define NBUF 6

/* b24：每块屏幕缓冲一份——终端一块，每个应用窗口各一块。
 * 下面的 tline / tcount 是宏，指向"当前正在操作的那块"（CB）。 */
static char b_lines[NBUF][TERM_LINES][TERM_LINE_BYTES];
static int b_count[NBUF];
static int CB;

#define tline (b_lines[CB])
#define tcount (b_count[CB])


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
        /* b45：0x01~0x06 是行内的格式开关（粗体/链接色/标题色），零宽、原样带过去，
         * 由绘制端 draw_rich 解释；折行宽度不能被它们算进去。 */
        if ((unsigned char)*s >= 0x01 && (unsigned char)*s <= 0x06) {
            if (j + 1 < TERM_LINE_BYTES - 1) {
                one[j++] = *s;
            }
            s++;
            continue;
        }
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
        } else if (c == 0x0C) {
            /* b44：0x0C 当"清这一屏"用。浏览器要重画整帧（地址栏 + 正文 + 页脚），
               没有这个字符就只能一路往下滚。 */
            tfeedn = 0;
            tfeed_mark = -1;
            term_clear();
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
    int in;    /* 往这个应用窗口里送键盘/鼠标的写端，-1 表示没有 */
    int kind;  /* 0 终端 1 系统信息 2 应用 */
};

#define WIN_TERM 0
#define WIN_SYS  1
#define WIN_APP1 2
#define WIN_APP2 3
#define WIN_FILES 4
#define WIN_SET 5
#define WIN_EDIT 6
#define WIN_TASK 7
#define WIN_APPS 8
#define NWIN 9

static struct win wins[NWIN];
static int order[NWIN] = { 8, 7, 6, 5, 4, 3, 2, 1, 0 };
static int g_menu;
static int g_drag;
static int drag_dx, drag_dy;
static int g_rsz;                  /* 正在拖边缘改大小的窗口 +1 */
static int rsz_dx, rsz_dy;
static int g_rsz_dir;              /* 1 右 2 下 4 左 8 上，可组合 */
static int rsz_px, rsz_py, rsz_x0, rsz_y0, rsz_w0, rsz_h0;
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

static const int TB = 38;          /* 顶栏：细轨道，不占视觉重量 */
static const int TASKBAR = 116;    /* 底部 Dock 区高度：窗口不压到 Dock 上 */

/* b27：Quiddre Shell 外观层状态 */
static int g_core_open;            /* 环状启动器展开 */
static int g_core_hot;             /* 鼠标在核心球上 */
static int g_core_hover = -1;      /* 环上第几个节点 */
static int g_dock_hover = -1;      /* Dock 第几个钮 */
static int g_dock_press = -1;      /* Dock 被按下的钮，做回弹 */
static int g_power;                /* 电源菜单 */
static int g_power_hover = -1;
static int g_cal;                 /* 顶栏日历面板 */
static int g_cal_y, g_cal_m;
static int g_cal_hot = -1;        /* 悬停的格位 */

#define ICON_N 4
static const char *icon_label[ICON_N] = { "终端", "文件", "演示", "系统" };
static const char *icon_mark[ICON_N] = { ">_", "F", "D", "i" };
static unsigned icon_color[ICON_N] = { 0x3E7BD6u, 0x2F8F6Du, 0x8A6AD6u, 0xC28A3Eu };
static int ICON_X = 28, ICON_Y0 = TB + 28, ICON_DY = 108, ICON_S = 76;

#define MENU_N 6
/* b42：第四个入口换成本机浏览器——它是第一方能上网的程序，比演示程序有说服力 */
static const char *menu_label[MENU_N] = { "打开终端", "文件列表", "系统信息", "Quiddre 浏览器",
                                          "重新启动", "关机" };
static int MENU_W = 232, MENU_ITEM = 38;

/* 桌面右键菜单 */
#define CTX_N 4
static const char *ctx_label[CTX_N] = { "打开终端", "文件列表", "系统信息", "刷新桌面" };
static int CTX_W = 168;
static int CTX_H = 14 + CTX_N * 34;
static int g_ctx_hover = -1;

/* 光标族 15 态，热点永远是 (cx,cy) */
enum {
    CUR_NORMAL, CUR_HELP, CUR_BG, CUR_BUSY, CUR_PRECISE, CUR_TEXT,
    CUR_HAND, CUR_NO, CUR_VSIZE, CUR_HSIZE, CUR_D1, CUR_D2,
    CUR_MOVE, CUR_ALT, CUR_LINK, CUR_KINDS
};
static int g_cur_kind = CUR_NORMAL;
static int g_cur_force = -1;        /* 临时覆盖（不可用/忙） */
static int g_cur_hold;              /* 覆盖剩余帧数（帧率无关的粗计时） */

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
static int focused_win(void);

/* Alt+Tab：从当前焦点往后找一个真正开着的窗口叫起来 */
static void cycle_win(void) {
    int cur = focused_win();
    for (int step = 1; step <= NWIN; step++) {
        int i = (cur + step + NWIN) % NWIN;
        if (wins[i].shown) {
            wins[i].min = 0;
            raise_win(i);
            return;
        }
    }
}

/* b44：焦点窗口如果是活着的应用窗口，返回它的输入写端；否则 -1。 */
static int app_focus(void) {
    int f = focused_win();
    if (f >= WIN_APP1 && f <= WIN_APP2 && wins[f].kind == 2 && wins[f].tid >= 0) {
        return f;
    }
    return -1;
}

static int app_focus_in(void) {
    int f = app_focus();
    return f < 0 ? -1 : wins[f].in;
}

/* 点击点是否落在那个窗口的客户区里 */
static int app_hit(int wi, int px, int py) {
    if (wi < 0) {
        return 0;
    }
    struct win *w = &wins[wi];
    int top = w->y + 39; /* 标题栏 38px + 一条线 */
    return px >= w->x && px < w->x + w->w && py >= top && py < w->y + w->h;
}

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
    int n = fs_call(QK_FS_LIST, 0, 0, 0, lbuf, (int)sizeof(lbuf));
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
    if (fs_call(QK_FS_INFO, 0, 0, 0, 0, 0) >= 0) {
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
        int n = fs_call(QK_FS_READ, nm, off, 1000, fbuf, (int)sizeof(fbuf));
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
            if ((unsigned char)ch < 32) {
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
    int rc = fs_call2(QK_FS_WRITE, nm, 0, len, (unsigned int)g_admin, txt, 0, 0);
    if (rc == 0) {
        term_out("已写入", term_cols() * FONT_W);
    } else if (rc == -13) {
        term_out("没有写盘权限", term_cols() * FONT_W);
        g_cur_force = CUR_NO;
        g_cur_hold = 55;
    } else if (rc == -30) {
        term_out("这张盘是只读的（VMware 下用的是 ISO 内存盘）", term_cols() * FONT_W);
        g_cur_force = CUR_NO;
        g_cur_hold = 55;
    } else {
        term_out("写入失败", term_cols() * FONT_W);
    }
}

static void cmd_rm(const char *nm) {
    if (!nm[0]) {
        term_out("用法：rm 文件名", term_cols() * FONT_W);
        return;
    }
    int rc = fs_call2(QK_FS_DEL, nm, 0, 0, (unsigned int)g_admin, 0, 0, 0);
    term_out(rc == 0 ? "已删除" : (rc == -13 ? "没有删除权限" : "删除失败"), term_cols() * FONT_W);
    if (rc != 0) {
        g_cur_force = CUR_NO;
        g_cur_hold = 55;
    }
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
        int n = fs_call(QK_FS_READ, nm, (unsigned int)off, 2000, g_img + off, 2000);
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
    long t = sys_spawn_image2(g_img, (unsigned)total, args, nm);
    if (t < 0) {
        term_out("内核拒绝加载", term_cols() * FONT_W);
        g_cur_force = CUR_NO;
        g_cur_hold = 55;
        return;
    }
    g_cur_force = CUR_BUSY;
    g_cur_hold = 55;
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
    if (fs_call(QK_FS_INFO, 0, 0, 0, 0, 0) < 0) {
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
    if (w->in >= 0) {
        sys_close(w->in);
        w->in = -1;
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
        int n = fs_call(QK_FS_READ, imgname, (unsigned int)off, 2000, g_img + off, 2000);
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
    long t = sys_spawn_image2(g_img, (unsigned)total, svc, svc);
    w->tid = (int)t;

    /* b44：应用起来之后会把自己的输入管道注册成 "<svc>.in"，这边连上去拿写端。
       程序注册得比 spawn 返回晚几毫秒，所以给点时间重试。 */
    if (t >= 0) {
        char inn[24];
        int q = 0;
        for (; svc[q]; q++) inn[q] = svc[q];
        inn[q++] = '.';
        inn[q++] = 'i';
        inn[q++] = 'n';
        inn[q] = 0;
        for (int i = 0; i < 120 && w->in < 0; i++) {
            int fd = (int)sys_connect(inn);
            if (fd >= 0) {
                w->in = fd;
                sys_set_nonblock(w->in, 1);
                break;
            }
            sys_sleep(10);
        }
    }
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
        term_out("Quiddre VEK OS 0.3  桌面版", mw);
        term_out("内核 QK 0.3 (Foundation)，界面跑在 ring 3", mw);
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

/* ================= b27：Quiddre Shell 外观层 =================
 * 照着 2026-12-12 那份旧设计稿移植：细轨道顶栏、环状核心、悬浮 Dock、圆角玻璃窗口。
 * 全部是 ring3 用户态的自绘像素，内核没动一行。
 */

/* 单像素混合：a=255 就是直接覆盖 */
static void blend_px(int x, int y, unsigned c, int a) {
    if (x < gcx0 || y < gcy0 || x >= gcx1 || y >= gcy1) {
        return;
    }
    if (a <= 0) {
        return;
    }
    c = lc(c);
    unsigned *p = cv + (unsigned long)y * W + x;
    if (a >= 255) {
        *p = c;
        return;
    }
    unsigned d = *p;
    unsigned dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF, db = d & 0xFF;
    unsigned sr = (c >> 16) & 0xFF, sg = (c >> 8) & 0xFF, sb = c & 0xFF;
    unsigned ia = (unsigned)(255 - a);
    dr = (dr * ia + sr * (unsigned)a) / 255;
    dg = (dg * ia + sg * (unsigned)a) / 255;
    db = (db * ia + sb * (unsigned)a) / 255;
    *p = (dr << 16) | (dg << 8) | db;
}

/* 圆角矩形半透明填充：玻璃面板就靠它 */
static void blend_round(int x, int y, int w, int h, int r, unsigned c, int a) {
    if (w <= 0 || h <= 0) {
        return;
    }
    if (r > w / 2) { r = w / 2; }
    if (r > h / 2) { r = h / 2; }
    if (r < 0) { r = 0; }
    c = lc(c);
    unsigned sr = (c >> 16) & 0xFF, sg = (c >> 8) & 0xFF, sb = c & 0xFF;
    unsigned ia = (unsigned)(255 - a);
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        if (yy < gcy0 || yy >= gcy1) {
            continue;
        }
        int l = x, rt = x + w - 1;
        int inset = 0;
        if (j < r) {
            inset = r - j - 1;
        } else if (j >= h - r) {
            inset = j - (h - r);
        }
        if (inset > 0) {
            int dx = 0;
            while ((dx + 1) * (dx + 1) + inset * inset <= r * r) {
                dx++;
            }
            l = x + (r - 1 - dx);
            rt = x + w - (r - dx);
        }
        if (l < gcx0) { l = gcx0; }
        if (rt >= gcx1) { rt = gcx1 - 1; }
        unsigned *row = cv + (unsigned long)yy * W;
        for (int i = l; i <= rt; i++) {
            unsigned d = row[i];
            unsigned dr = (d >> 16) & 0xFF, dg = (d >> 8) & 0xFF, db = d & 0xFF;
            dr = (dr * ia + sr * (unsigned)a) / 255;
            dg = (dg * ia + sg * (unsigned)a) / 255;
            db = (db * ia + sb * (unsigned)a) / 255;
            row[i] = (dr << 16) | (dg << 8) | db;
        }
    }
}

/* 圆角描边（1px 也做混合，压不住背景） */
static void blend_round_stroke(int x, int y, int w, int h, int r, unsigned c, int a, int th) {
    if (w <= 0 || h <= 0 || a <= 0) {
        return;
    }
    if (r > w / 2) { r = w / 2; }
    if (r > h / 2) { r = h / 2; }
    for (int j = 0; j < h; j++) {
        int yy = y + j;
        if (yy < gcy0 || yy >= gcy1) {
            continue;
        }
        int l = x, rt = x + w - 1;
        int inset = 0;
        if (j < r) {
            inset = r - j - 1;
        } else if (j >= h - r) {
            inset = j - (h - r);
        }
        if (inset > 0) {
            int dx = 0;
            while ((dx + 1) * (dx + 1) + inset * inset <= r * r) {
                dx++;
            }
            l = x + (r - 1 - dx);
            rt = x + w - (r - dx);
        }
        for (int t = 0; t < th; t++) {
            blend_px(l + t, yy, c, a);
            blend_px(rt - t, yy, c, a);
        }
        if (j < th || j >= h - th) {
            for (int i = l; i <= rt; i++) {
                blend_px(i, yy, c, a);
            }
        }
    }
}

/* 实心圆（不带抗锯齿，但小而暗，看不出来） */
static void disk_fill(int ox, int oy, int r, unsigned c) {
    for (int j = -r; j <= r; j++) {
        for (int i = -r; i <= r; i++) {
            if (i * i + j * j <= r * r) {
                blend_px(ox + i, oy + j, c, 255);
            }
        }
    }
}

/* 柔和发光点：外圈衰减 + 内芯实心 */
static void draw_glow(int x, int y, int r, unsigned c) {
    int R = r * 4;
    for (int j = -R; j <= R; j++) {
        for (int i = -R; i <= R; i++) {
            int d2 = i * i + j * j;
            if (d2 > R * R) {
                continue;
            }
            int a = 80 - (d2 * 80) / (R * R);
            if (a > 0) {
                blend_px(x + i, y + j, c, a);
            }
        }
    }
    for (int j = -r; j <= r; j++) {
        for (int i = -r; i <= r; i++) {
            if (i * i + j * j <= r * r) {
                blend_px(x + i, y + j, 0xEAF4FFu, 235);
            }
        }
    }
}

/* 圆环：中点画圆，重复 th 圈做粗细 */
static void draw_ring(int ox, int oy, int r, int th, unsigned c, int a) {
    for (int k = 0; k < th; k++) {
        int rr = r - k;
        if (rr < 1) {
            break;
        }
        int x = rr, y = 0, err = 1 - rr;
        while (x >= y) {
            blend_px(ox + x, oy + y, c, a);
            blend_px(ox + y, oy + x, c, a);
            blend_px(ox - y, oy + x, c, a);
            blend_px(ox - x, oy + y, c, a);
            blend_px(ox - x, oy - y, c, a);
            blend_px(ox - y, oy - x, c, a);
            blend_px(ox + y, oy - x, c, a);
            blend_px(ox + x, oy - y, c, a);
            y++;
            if (err < 0) {
                err += 2 * y + 1;
            } else {
                x--;
                err += 2 * (y - x) + 1;
            }
        }
    }
}

/* 带字距的字符串（品牌铭牌用），返回实际宽度 */
static int draw_tracked(int x, int y, const char *s, unsigned c, int sp) {
    char one[2];
    one[1] = 0;
    int x0 = x;
    while (*s) {
        one[0] = *s++;
        draw_text(x, y, one, c);
        x += 8 + sp;
    }
    if (x == x0) {
        return 0;
    }
    return x - sp - x0;
}

/* ---------------- 壁纸：深蓝径向光 + 淡网格 + 星点 ---------------- */

/* 壁纸主题：设置面板里可切，颜色只是三档渐变的端点 */
#define THEME_N 12
static const char *theme_name[THEME_N] = {
    "深空", "深海", "极夜", "暖褐", "青瓷", "紫夜", "玫瑰", "石墨",
    "云白", "米灰", "淡青", "薄雾"
};
/* 后四套是浅色：壁纸反过来用亮端点，同时把整个 UI 切到浅色模式 */
static const int theme_light[THEME_N] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1 };
/* 六档配色都沿用原来那套算法：中心偏左 26%、三档径向渐变、边缘压到近黑。
   只换端点颜色，不改形状——所以每一档跟原来的深空是同一个"长相"。 */
static const unsigned theme_near[THEME_N] = {
    0x14263Fu, 0x0C3340u, 0x221838u, 0x32241Bu, 0x14302Eu, 0x281A42u, 0x371A26u, 0x212932u,
    0xFFFFFFu, 0xFDFAF4u, 0xF6FDFDu, 0xFFFAFCu
};
static const unsigned theme_mid[THEME_N] = {
    0x0A1526u, 0x061A22u, 0x110C22u, 0x1A100Bu, 0x091A18u, 0x130D24u, 0x1C0C13u, 0x111820u,
    0xEDF2F9u, 0xF0E8DAu, 0xE0F0EFu, 0xF3E4EAu
};
static const unsigned theme_far[THEME_N] = {
    0x03060Bu, 0x02070Au, 0x040309u, 0x070302u, 0x020605u, 0x040309u, 0x070305u, 0x04070Au,
    0xB8C8DCu, 0xC9BAA4u, 0xAECDCBu, 0xCFB6C2u
};
static int g_theme = 8;   /* 开机默认浅色·云白 */
static int g_grid_on = 1;

/* ---------------- 设置持久化：盘末尾一个扇区 ---------------- */
/* 文本格式 "CFG1 <theme> <grid> <light>"，跨版本、跨是否格式化都稳 */
static void cfg_save(void) {
    if (!g_admin) {
        return;
    }
    char b[40];
    int n = 0;
    const char *t = "CFG1 ";
    while (*t) b[n++] = *t++;
    if (g_theme >= 10) {
        b[n++] = (char)('0' + (g_theme / 10));
    }
    b[n++] = (char)('0' + (g_theme % 10));
    b[n++] = ' ';
    b[n++] = (char)('0' + (g_grid_on ? 1 : 0));
    b[n++] = ' ';
    b[n++] = (char)('0' + (g_light ? 1 : 0));
    b[n++] = ' ';
    b[n++] = (char)('0' + (PSC / 100));
    b[n++] = (char)('0' + ((PSC / 10) % 10));
    b[n++] = (char)('0' + (PSC % 10));
    b[n] = 0;
    int rc = fs_call2(QK_FS_CFG, b, 1, 0, (unsigned int)g_admin, 0, 0, 0);
    printf("[dsk] cfg save '%s' rc=%d\n", b, rc);
}

static int cfg_num(const char **pp) {
    int v = 0;
    while (**pp >= '0' && **pp <= '9') {
        v = v * 10 + (**pp - '0');
        (*pp)++;
    }
    return v;
}

static int cfg_load(void) {
    char b[40];
    for (int i = 0; i < 40; i++) b[i] = 0;
    int n = fs_call2(QK_FS_CFG, 0, 0, 0, 0, 0, b, 32);
    if (n < 6) {
        return 0;   /* 盘还没就绪，或者本来就没配置 */
    }
    if (!(b[0] == 'C' && b[1] == 'F' && b[2] == 'G' && b[3] == '1')) {
        return 2;   /* 盘能读，只是从来没存过配置 */
    }
    const char *p = b + 5;
    int t = cfg_num(&p);
    if (*p == ' ') p++;
    int gd = cfg_num(&p);
    if (*p == ' ') p++;
    int lt = cfg_num(&p);
    if (t >= 0 && t < THEME_N) {
        g_theme = t;
        g_light = theme_light[t];
        if (lt == 0 || lt == 1) {
            g_light = lt;
        }
    }
    if (*p == ' ') p++;
    int sc = cfg_num(&p);
    if (sc == 100 || sc == 125 || sc == 150) {
        PSC = sc;
    }
    g_grid_on = gd ? 1 : 0;
    printf("[dsk] cfg loaded theme=%d grid=%d light=%d scale=%d\n", g_theme, g_grid_on, g_light, PSC);
    return 1;
}

/* b116：改缩放 = 重算逻辑尺寸 + 窗口按比例搬，不做重新布局。
   物理屏不变，只是桌面可用的逻辑空间变小，元素相对就变大了。 */
/* 终端窗口是"贴着右上角"的，尺寸跟着屏幕算，切档后必须重排，否则直接出屏 */
static void layout_term(void) {
    struct win *t = &wins[WIN_TERM];
    int ww = 620;
    if (ww > W / 2) {
        ww = W / 2;
    }
    t->w = ww;
    t->h = H - TASKBAR - TB - 52;
    if (t->h < 200) {
        t->h = 200;
    }
    t->x = W - ww - 44;
    if (t->x < 8) {
        t->x = 8;
    }
    t->y = TB + 34;
    if (t->y + t->h > H - TASKBAR - 8) {
        t->y = H - TASKBAR - 8 - t->h;
    }
    if (t->y < TB + 6) {
        t->y = TB + 6;
    }
}

static void apply_scale(void) {
    int ow = W, oh = H;
    W = (PW * 100) / PSC;
    H = (PH * 100) / PSC;
    if (W < 640) {
        W = 640;
    }
    if (H < 400) {
        H = 400;
    }
    if (ow < 1 || oh < 1) {
        return;
    }
    for (int i = 0; i < NWIN; i++) {
        struct win *w = &wins[i];
        /* 尺寸一律不动。窗口内容是按逻辑像素排的，箱子不变小就不会溢出；
           缩放的效果来自"同一块逻辑面积在物理上变大"。 */
        w->x = w->x * W / ow;
        w->y = w->y * H / oh;
        if (w->maxed) {
            w->x = 0;
            w->y = TB;
            w->w = W;
            w->h = H - TASKBAR - TB;
        }
        if (w->w > W - 8) {
            w->w = W - 8;
        }
        if (w->h > H - TASKBAR - TB - 8) {
            w->h = H - TASKBAR - TB - 8;
        }
        if (w->h < 120) {
            w->h = 120;
        }
        if (w->x < 6) {
            w->x = 6;
        }
        if (w->x + w->w > W - 6) {
            w->x = W - 6 - w->w;
        }
        if (w->y < TB + 4) {
            w->y = TB + 4;
        }
        if (w->y + w->h > H - TASKBAR - 4) {
            w->y = H - TASKBAR - 4 - w->h;
        }
        if (w->y < TB + 4) {
            w->y = TB + 4;
        }
    }
    layout_term();
    gcx0 = 0;
    gcy0 = 0;
    gcx1 = W;
    gcy1 = H;
    cx = cx * W / ow;
    cy = cy * H / oh;
}

static void set_scale(int s) {
    if (s == PSC) {
        return;
    }
    PSC = s;
    apply_scale();
    printf("[dsk] scale=%d logical %dx%d\n", PSC, W, H);
    cfg_save();
}


static void wall_paint(void);
static void draw_wallpaper(void) {
    /* b117：壁纸只算一次，之后每帧只把本次重画的矩形从缓存搬进画布。
       原来每帧 100 多万像素都要重算一遍径向渐变，鼠标一动就整屏重算。 */
    if (!g_wall) {
        wall_paint();
        return;
    }
    int key = ((g_theme * 8 + (g_grid_on ? 1 : 0)) * 4099) + W * 7 + H;
    if (key != g_wall_key) {
        unsigned *sv = cv;
        int ax0 = gcx0, ay0 = gcy0, ax1 = gcx1, ay1 = gcy1;
        cv = g_wall;
        gcx0 = 0;
        gcy0 = 0;
        gcx1 = W;
        gcy1 = H;
        wall_paint();
        cv = sv;
        gcx0 = ax0;
        gcy0 = ay0;
        gcx1 = ax1;
        gcy1 = ay1;
        g_wall_key = key;
    }
    int x0 = gcx0 < 0 ? 0 : gcx0, x1 = gcx1 > W ? W : gcx1;
    int y0 = gcy0 < 0 ? 0 : gcy0, y1 = gcy1 > H ? H : gcy1;
    if (x1 <= x0 || y1 <= y0) {
        return;
    }
    for (int y = y0; y < y1; y++) {
        memcpy(cv + (unsigned long)y * W + x0, g_wall + (unsigned long)y * W + x0,
               (size_t)(x1 - x0) * 4);
    }
}

static void wall_paint(void) {
    int gx = (W * 26) / 100, gy = H / 2;
    int th = (g_theme >= 0 && g_theme < THEME_N) ? g_theme : 0;
    const unsigned near_c = theme_near[th], mid_c = theme_mid[th], far_c = theme_far[th];
    for (int y = 0; y < H; y++) {
        unsigned *row = cv + (unsigned long)y * W;
        int dy = y - gy;
        if (dy < 0) { dy = -dy; }
        int vy = (dy * 255) / (H / 2 > 0 ? H / 2 : 1);
        if (vy > 255) { vy = 255; }
        for (int x = 0; x < W; x++) {
            int dx = x - gx;
            if (dx < 0) { dx = -dx; }
            int vx = (dx * 255) / (W / 2 > 0 ? W / 2 : 1);
            if (vx > 235) { vx = 235; }
            int t = (vx * 3 + vy * 2) / 5;
            if (t < 110) {
                row[x] = mix(near_c, mid_c, (t * 255) / 110);
            } else {
                row[x] = mix(mid_c, far_c, ((t - 110) * 255) / 145);
            }
        }
    }
    /* 网格：72px 一格，几乎看不见，只是让画面有尺度 */
    if (g_grid_on)
    for (int x = 36; x < W; x += 72) {
        for (int y = 0; y < H; y++) {
            blend_px(x, y, 0x78B4FFu, 5);
        }
    }
    if (g_grid_on)
    for (int y = 36; y < H; y += 72) {
        for (int x = 0; x < W; x++) {
            blend_px(x, y, 0x78B4FFu, 5);
        }
    }
    /* 星点 */
    static const short st[12][2] = {
        { 12, 22 }, { 78, 16 }, { 62, 76 }, { 32, 84 }, { 88, 58 }, { 46, 10 },
        { 16, 62 }, { 70, 34 }, { 8, 44 }, { 52, 64 }, { 92, 26 }, { 40, 92 }
    };
    for (int i = 0; i < 12; i++) {
        int sx = (st[i][0] * W) / 100, sy = (st[i][1] * H) / 100;
        blend_px(sx, sy, 0xC8E1FFu, 110);
        blend_px(sx, sy - 1, 0xC8E1FFu, 44);
        blend_px(sx + 1, sy, 0xC8E1FFu, 44);
        blend_px(sx - 1, sy, 0xC8E1FFu, 30);
    }
}

/* 顶栏：一条细轨道，不是功能栏。左边一颗节点 + 拉宽字距的铭牌，右边时间与表盘 */
static void draw_topbar(void) {
    int mid = TB / 2;
    draw_glow(22, mid, 3, C_ACCENT);
    int bw = draw_tracked(42, 11, "QUIDDRE OS", 0x8AA6C2u, 5);

    /* 轨道主线：从铭牌右端起，往右渐隐 */
    int x0 = 42 + bw + 16;
    int x1 = W - 178;
    int span = x1 - x0;
    if (span > 0) {
        for (int x = x0; x < x1; x++) {
            int t = ((x - x0) * 255) / span;
            int a = 108 - (t * 96) / 255;
            if (a > 0) {
                blend_px(x, mid, 0x5AA9FFu, a);
            }
        }
        /* 刻度：短线，比主线更淡 */
        for (int x = x0; x < x1; x += 17) {
            for (int k = -2; k <= 1; k++) {
                blend_px(x, mid + k, 0x78B4FFu, 20);
            }
        }
    }

    /* 右侧：时间 / 日期 / 环形表盘 */
    char t[8], d[16];
    clock_str(t);
    date_str(d);
    int tw = text_width(t);
    int tx = W - 62 - tw;
    draw_text(tx, 3, t, 0xE6EDF7u);
    if (d[0]) {
        draw_text(tx + 1, 20, d, 0x7E92ADu);
    }
    int rx = W - 30, ry = mid;
    draw_ring(rx, ry, 10, 1, 0x78AAFFu, 78);
    draw_ring(rx, ry, 7, 1, 0x78AAFFu, 26);
    /* 表盘上的一个亮点，顺时针挪，像秒针 */
    {
        static const short cx8[8] = { 0, 7, 10, 7, 0, -7, -10, -7 };
        static const short sy8[8] = { -10, -7, 0, 7, 10, 7, 0, -7 };
        int k = (int)(g_clock % 8u);
        for (int j = -1; j <= 1; j++) {
            for (int i = -1; i <= 1; i++) {
                blend_px(rx + cx8[k] + i, ry + sy8[k] + j, 0xBFE6FFu, 210);
            }
        }
    }
}

/* ---------------- 绘制：图标 ---------------- */

/* ---------------- 绘制：环状核心 + 悬浮 Dock ---------------- */

static int CORE_X(void) { return (W * 26) / 100; }
static int CORE_Y(void) { return H / 2; }

/* Dock：底部居中一小截，不横贯全屏 */
static int DOCK_S(void) { return 54; }
static int DOCK_GAP(void) { return 14; }
static int DOCK_Y(void) { return H - 104; }
static int dock_total(void) { return 28 + 6 * DOCK_S() + 5 * DOCK_GAP(); }
static int dock_x0(void) { return (W - dock_total()) / 2; }
static int dock_btn_x(int i) { return dock_x0() + 14 + i * (DOCK_S() + DOCK_GAP()); }
static int dock_btn_y(void) { return DOCK_Y(); }

#define DOCK_N 6
static const char *dock_label[9] = { "终端", "文件", "演示", "设置", "应用", "电源", "任务", "记事本", "应用" };

/* 六个按钮里的图形：都用几何笔画，不依赖图标字体 */
static void dock_glyph(int i, int cx, int cy, unsigned c) {
    switch (i) {
    case 0: /* 终端：> _ */
        draw_text(cx - 9, cy - 8, ">", c);
        fill_rect(cx + 2, cy + 6, 8, 2, c);
        break;
    case 1: /* 文件夹 */
        fill_rect(cx - 11, cy - 8, 10, 2, c);
        fill_rect(cx - 11, cy - 6, 22, 2, c);
        fill_rect(cx - 11, cy - 4, 22, 13, c);
        fill_rect(cx - 9, cy - 2, 18, 9, 0x0F1B2Eu);
        break;
    case 2: /* 播放三角 */
        for (int j = -9; j <= 9; j++) {
            int hw = 10 - ((j < 0 ? -j : j) * 10) / 10;
            fill_rect(cx - 4, cy + j, hw, 1, c);
        }
        break;
    case 3: { /* 设置：齿轮 */
        static const short gx8[8] = { 0, 7, 10, 7, 0, -7, -10, -7 };
        static const short gy8[8] = { -10, -7, 0, 7, 10, 7, 0, -7 };
        for (int a = 0; a < 8; a++) {
            fill_rect(cx + gx8[a] - 1, cy + gy8[a] - 1, 3, 3, c);
        }
        draw_ring(cx, cy, 7, 2, c, 235);
        break;
    }
    case 4: /* 应用：3x3 网格 */
        for (int a = 0; a < 3; a++) {
            for (int b = 0; b < 3; b++) {
                fill_rect(cx - 10 + a * 8, cy - 10 + b * 8, 5, 5, c);
            }
        }
        break;
    case 6: /* 任务：三条横线 + 圆点 */
        draw_ring(cx - 6, cy - 6, 2, 1, c, 235);
        fill_rect(cx - 2, cy - 7, 11, 2, c);
        draw_ring(cx - 6, cy, 2, 1, c, 235);
        fill_rect(cx - 2, cy - 1, 11, 2, c);
        draw_ring(cx - 6, cy + 6, 2, 1, c, 235);
        fill_rect(cx - 2, cy + 5, 11, 2, c);
        break;
    case 7: /* 记事本：纸 + 三道线 */
        fill_rect(cx - 8, cy - 11, 16, 22, c);
        fill_rect(cx - 6, cy - 9, 12, 18, 0x0F1B2Eu);
        fill_rect(cx - 4, cy - 6, 8, 1, c);
        fill_rect(cx - 4, cy - 2, 8, 1, c);
        fill_rect(cx - 4, cy + 2, 6, 1, c);
        break;
    case 8: /* 应用商店：四块拼起来的方块 */
        fill_rect(cx - 10, cy - 10, 8, 8, c);
        fill_rect(cx + 2, cy - 10, 8, 8, c);
        fill_rect(cx - 10, cy + 2, 8, 8, c);
        fill_rect(cx + 2, cy + 2, 8, 8, c);
        break;
    default: /* 电源 */
        draw_ring(cx, cy + 1, 9, 2, c, 235);
        fill_rect(cx - 1, cy - 12, 2, 9, c);
        break;
    }
}

static void draw_core(void) {
    int ox = CORE_X(), oy = CORE_Y();
    static const short tc[12][2] = {
        { 1000, 0 }, { 866, 500 }, { 500, 866 }, { 0, 1000 },
        { -500, 866 }, { -866, 500 }, { -1000, 0 }, { -866, -500 },
        { -500, -866 }, { 0, -1000 }, { 500, -866 }, { 866, -500 }
    };
    /* 外发光 */
    draw_ring(ox, oy, 46, 2, 0x5AA9FFu, 7);
    draw_ring(ox, oy, 38, 1, 0x5AA9FFu, 15);
    /* 双环 */
    draw_ring(ox, oy, 96, 1, 0x5AA9FFu, g_core_open ? 52 : 26);
    draw_ring(ox, oy, 74, 1, 0x5AA9FFu, 15);
    /* 环上刻度 */
    for (int k = 0; k < 12; k++) {
        for (int s = 0; s < 4; s++) {
            int r = 84 + s;
            blend_px(ox + (tc[k][0] * r) / 1000, oy + (tc[k][1] * r) / 1000, 0x78B4FFu, 42);
        }
    }
    /* 核心球：由内到外的蓝白光 */
    int R = g_core_hot ? 27 : 26;
    for (int j = -R; j <= R; j++) {
        for (int i = -R; i <= R; i++) {
            int d2 = i * i + j * j;
            if (d2 > R * R) {
                continue;
            }
            int d = 255 - (d2 * 255) / (R * R);
            blend_px(ox + i, oy + j, mix(0x2E6BB0u, 0xD8F0FFu, d), 240);
        }
    }
    /* 高光 */
    for (int j = -7; j <= 5; j++) {
        for (int i = -8; i <= 4; i++) {
            if (i * i + j * j <= 34) {
                blend_px(ox + i - 3, oy + j - 6, 0xFFFFFFu, 60);
            }
        }
    }
    if (!g_core_open) {
        const char *h = "点击展开";
        int hw = text_width(h);
        draw_text(ox - hw / 2, oy + 118, h, 0x6C8199u);
    }
}

/* 环上 8 个节点：45 度一格，正上起顺时针 */
static const int ORB_COS[8] = { 0, 707, 1000, 707, 0, -707, -1000, -707 };
static const int ORB_SIN[8] = { -1000, -707, 0, 707, 1000, 707, 0, -707 };
static const int ORB_APP[8] = { 0, 1, 2, 3, 5, 6, 7, 8 };

static void orbit_pos(int i, int *px, int *py) {
    int R = 148;
    *px = CORE_X() + (ORB_COS[i] * R) / 1000;
    *py = CORE_Y() + (ORB_SIN[i] * R) / 1000;
}

static void draw_orbit(void) {
    if (!g_core_open) {
        return;
    }
    for (int i = 0; i < 8; i++) {
        int px, py;
        orbit_pos(i, &px, &py);
        /* 从核心引一条淡线过来 */
        int sx = CORE_X(), sy = CORE_Y();
        for (int s = 100; s <= 130; s++) {
            int qx = sx + ((px - sx) * s) / 148;
            int qy = sy + ((py - sy) * s) / 148;
            blend_px(qx, qy, 0x5AA9FFu, 26);
        }
        int hot = (g_core_hover == i);
        int r = hot ? 29 : 26;
        for (int j = -r; j <= r; j++) {
            for (int k = -r; k <= r; k++) {
                if (k * k + j * j <= r * r) {
                    blend_px(px + k, py + j, hot ? 0x1E3557u : 0x12233Au, 214);
                }
            }
        }
        draw_ring(px, py, r, 1, hot ? 0x7FE3FFu : 0x78AAFFu, hot ? 130 : 44);
        dock_glyph(ORB_APP[i], px, py, hot ? 0xEAF4FFu : 0xB6CBD9u);
        if (hot) {
            int lw = text_width(dock_label[ORB_APP[i]]);
            draw_text(px - lw / 2, py + r + 6, dock_label[ORB_APP[i]], 0xE6EDF7u);
        }
    }
}

/* ---------------- 绘制：窗口 ---------------- */

/* 端口底座：深底 + 彩色细环，符号用同色描出来 */
static void port_base(int cx, int cy, unsigned c) {
    for (int j = -5; j <= 5; j++) {
        for (int i = -5; i <= 5; i++) {
            if (i * i + j * j <= 25) {
                blend_px(cx + i, cy + j, 0x0B1524u, 215);
            }
        }
    }
    draw_ring(cx, cy, 5, 1, c, 225);
}

/* 端口：深底 + 淡蓝细边 + 冷白符号，hover 才亮；关闭才转红。不是红绿灯 */
static void port_pill(int px, int py, int kind, int maxed, int hot) {
    unsigned edge = hot ? (kind == 2 ? 0xFF6E6Eu : 0x8CC8FFu) : 0x78AAFFu;
    int ea = hot ? 175 : 66;
    unsigned fill = hot ? (kind == 2 ? 0x2A1414u : 0x1A2C48u) : 0x0E1828u;
    for (int j = -9; j <= 9; j++) {
        for (int i = -9; i <= 9; i++) {
            if (i * i + j * j <= 81) {
                blend_px(px + i, py + j, fill, 232);
            }
        }
    }
    draw_ring(px, py, 9, 1, edge, ea);
    unsigned sym = (hot && kind == 2) ? 0xFF8A8Au : 0xCFE3FBu;
    if (kind == 0) {
        fill_rect(px - 5, py, 11, 1, sym);
    } else if (kind == 1) {
        if (maxed) {
            fill_rect(px - 5, py - 5, 6, 1, sym);
            fill_rect(px - 5, py - 5, 1, 6, sym);
            fill_rect(px - 1, py + 4, 6, 1, sym);
            fill_rect(px + 4, py - 1, 1, 6, sym);
            fill_rect(px, py - 1, 5, 1, sym);
            fill_rect(px, py - 1, 1, 5, sym);
        } else {
            fill_rect(px - 5, py - 5, 11, 1, sym);
            fill_rect(px - 5, py + 5, 11, 1, sym);
            fill_rect(px - 5, py - 5, 1, 11, sym);
            fill_rect(px + 5, py - 5, 1, 11, sym);
        }
    } else {
        for (int d = 0; d < 8; d++) {
            fill_rect(px - 4 + d, py - 4 + d, 1, 1, sym);
            fill_rect(px + 4 - d, py - 4 + d, 1, 1, sym);
        }
    }
}

static void draw_window_frame(struct win *w, int focused) {
    int r = 14;
    /* 软投影：三层外扩，压一点黑 */
    unsigned sh = g_light ? 0x7C90A8u : 0x000000u;
    blend_round(w->x - 7, w->y - 5, w->w + 14, w->h + 16, r + 7, sh, g_light ? 11 : 14);
    blend_round(w->x - 4, w->y - 3, w->w + 8, w->h + 10, r + 4, sh, g_light ? 16 : 20);

    /* 玻璃底色 */
    blend_round(w->x, w->y, w->w, w->h, r, 0x101A2Cu, 214);

    /* 标题条：顶部圆角 + 直边补齐 */
    blend_round(w->x, w->y, w->w, 28, r, 0x16243Cu, 238);
    blend_rect(w->x, w->y + 26, w->w, 12, 0x16243Cu, 238);
    blend_rect(w->x + 16, w->y + 38, w->w - 32, 1, 0x78AAFFu, focused ? 54 : 30);

    /* 1px 冷蓝描边 */
    blend_round_stroke(w->x, w->y, w->w, w->h, r,
                       0x5AA9FFu, focused ? 86 : 36, 1);

    /* 标题：左边一根竖条 + 文字 */
    fill_rect(w->x + 18, w->y + 12, 3, 14, w->accent);
    draw_text(w->x + 28, w->y + 11, w->title, focused ? 0xE6EDF7u : 0xA2B5CBu);

    /* 右上三端口：圆点，中间带极细符号 */
    int bx = w->x + w->w - 26;
    int by = w->y + 19;
    /* 平时只留一个环；鼠标进标题栏才展开三个端口（旧稿的 hull:hover 行为） */
    int on_title = (cx >= w->x && cx < w->x + w->w && cy >= w->y && cy < w->y + 38);
    if (!on_title) {
        draw_ring(bx + 4, by, 9, 1, 0x78B4FFu, 140);
        for (int j = -3; j <= 3; j++) {
            for (int i = -3; i <= 3; i++) {
                if (i * i + j * j <= 9) {
                    blend_px(bx + 4 + i, by + j, C_ACCENT, 205);
                }
            }
        }
    } else {
        int p0 = bx - 40, p1 = bx - 18, p2 = bx + 4;
        int d0 = (cx - p0) * (cx - p0) + (cy - by) * (cy - by);
        int d1 = (cx - p1) * (cx - p1) + (cy - by) * (cy - by);
        int d2 = (cx - p2) * (cx - p2) + (cy - by) * (cy - by);
        port_pill(p0, by, 0, 0, d0 <= 121);
        port_pill(p1, by, 1, w->maxed, d1 <= 121);
        port_pill(p2, by, 2, 0, d2 <= 121);
    }

    /* 右下角缩放手柄：三道斜线 */
    for (int k = 0; k < 3; k++) {
        for (int d = 0; d < 6 - k * 2; d++) {
            blend_px(w->x + w->w - 12 + d + k * 2, w->y + w->h - 6 - d, 0x78AAFFu, 60);
        }
    }
}

static void draw_terminal(struct win *w) {
    int pad = 16;
    int x = w->x + pad;
    int y0 = w->y + 50;
    int lineh = 20;
    int inx = w->x + pad;
    int iny = w->y + w->h - 34;

    blend_round(w->x + 1, w->y + 39, w->w - 2, w->h - 40, 12, 0x070C15u, 214);
    blend_rect(w->x + 16, w->y + 39, w->w - 32, 1, 0x78AAFFu, 40);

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
    /* 拼音缓冲还没上屏，跟在光标后面先显示出来 */
    if (plen > 0) {
        char pb[26];
        int pn = 0;
        for (; pn < plen && pn < 20; pn++) pb[pn] = pbuf[pn];
        pb[pn] = 0;
        px = draw_text(px, iny, pb, C_ACCENT);
    }
    /* 光标：细竖条 */
    fill_rect(px + 1, iny, 2, 16, C_ACCENT);
    /* 候选条只在终端是焦点窗口时画，别和应用态的浮动候选条同时出现两份 */
    if (focused_win() == WIN_TERM) {
        draw_ime(inx, iny - 34, w->x + w->w - pad, w->w - 2 * pad);
    }
}

/* ---------------- 文件管理器 ----------------
 * b35：真正图形化的文件列表。左边磁盘名字与统计，中间卡片网格，
 * 点一下选中并预览内容，双击 .qe 直接跑起来。QFS 是平铺的，没有目录层级。 */
#define FILES_MAX 96
#define FCELL_W 118
#define FCELL_H 100
static struct { char name[40]; unsigned size; } fents[FILES_MAX];
static int fn;
static int fsel = -1;
static int fpage;
static int fedit;          /* 正在改名 */
static int fnew;           /* 这次是新建，第一次敲字就把预填名整体换掉 */
static char fnam[40];
static int fcur;
static unsigned long long fdel_ns;   /* 删除确认的时间戳，0 表示未武装 */
static char ftip[64];      /* 工具条上的一行反馈 */
static char fprev[1600];
static int fprevn;
static int floaded;
static unsigned long long fclick_ns;
static int fclick_idx = -1;

static int g_fs_rc; /* 最近一次文件操作的结果，失败提示就靠它分辨原因 */

static void files_load(void) {
    fn = 0;
    fsel = -1;
    fpage = 0;
    fprevn = 0;
    floaded = 1;
    int n = fs_call(QK_FS_LIST, 0, 0, 0, lbuf, (int)sizeof(lbuf));
    g_fs_rc = n;
    if (n <= 0) {
        return;
    }
    int i = 0;
    while (i < n && fn < FILES_MAX) {
        char nm[40];
        int k = 0;
        while (i < n && lbuf[i] != ' ' && lbuf[i] != '\n' && k < 39) {
            nm[k++] = lbuf[i++];
        }
        nm[k] = 0;
        unsigned sz = 0;
        if (i < n && lbuf[i] == ' ') {
            i++;
            while (i < n && lbuf[i] >= '0' && lbuf[i] <= '9') {
                sz = sz * 10u + (unsigned)(lbuf[i] - '0');
                i++;
            }
        }
        while (i < n && lbuf[i] != '\n') i++;
        if (i < n) i++;
        if (!nm[0]) continue;
        for (int q = 0; q <= k; q++) fents[fn].name[q] = nm[q];
        fents[fn].size = sz;
        fn++;
    }
}

static void files_preview(int idx) {
    fprevn = 0;
    fprev[0] = 0;
    if (idx < 0 || idx >= fn) {
        return;
    }
    int n = fs_call(QK_FS_READ, fents[idx].name, 0, 1400, fprev, (int)sizeof(fprev) - 1);
    if (n > 0) {
        int bin = 0;
        for (int i = 0; i < n && i < 200; i++) {
            if (fprev[i] == 0) { bin = 1; break; }
        }
        if (bin) {
            fprevn = 0;
            return;
        }
        fprevn = n;
        fprev[n] = 0;
    }
}

static int files_cols(int w) {
    int c = (w - 26 + 12) / (FCELL_W + 12);
    return c < 1 ? 1 : c;
}

/* 一屏能放多少张卡：翻页、新建后定位都要用同一份算法 */
static int files_per(struct win *w) {
    int pad = 14;
    int inner = w->w - 2 * pad;
    int gridy = w->y + 48 + 42;
    int prevh = (w->h > 420) ? 104 : 66;
    int gridh = w->y + w->h - 12 - prevh - gridy;
    int cols = files_cols(inner);
    int rows = gridh / FCELL_H;
    if (rows < 1) rows = 1;
    return cols * rows;
}

/* 按扩展名给卡片上色，纯视觉约定，不参与逻辑 */
static unsigned files_tone(const char *nm) {
    int i = 0, dot = -1;
    while (nm[i]) {
        if (nm[i] == '.') dot = i;
        i++;
    }
    if (dot >= 0) {
        const char *e = nm + dot + 1;
        if (e[0] == 'q' && e[1] == 'e') return 0x8A6AD6u;
        if (e[0] == 't' && e[1] == 'x' && e[2] == 't') return 0x2F8F6Du;
    }
    return 0x3E7BD6u;
}


static int fs_rename(const char *oldn, const char *newn);
static int fs_erase(const char *nm);
static int fnam_eq(const char *a, const char *b);

/* 文件管理器工具条上的小按钮：k=0 刷新 1 删除 2 改名 3 新建 */
static int fbtn_x(struct win *w, int k) {
    return w->x + w->w - 14 - 52 - k * 60;
}

static void fbtn(int x, int y, int wd, const char *t, int hot, unsigned edge) {
    round_fill(x, y, wd, 22, 7, hot ? 0x1A2C48u : 0x16263Cu);
    round_stroke(x, y, wd, 22, 7, edge, 1);
    int tw = text_width(t);
    draw_text(x + (wd - tw) / 2, y + 3, t, hot ? 0xF2F8FFu : 0xB8C6DAu);
}

static void ftip_set(const char *t) {
    int q = 0;
    while (t[q] && q < 63) {
        ftip[q] = t[q];
        q++;
    }
    ftip[q] = 0;
}

/* 改名提交：只动目录项，不搬数据 */
static void files_rename_commit(void) {
    if (!fedit) {
        return;
    }
    fedit = 0;
    fnew = 0;
    if (fsel < 0 || fsel >= fn || !fnam[0]) {
        ftip_set("名字不能为空");
        return;
    }
    for (int i = 0; fnam[i]; i++) {
        if (fnam[i] == ' ' || fnam[i] == '/' || fnam[i] == '\\') {
            ftip_set("名字里不能有空格或斜杠");
            return;
        }
    }
    char oldn[40];
    int k = 0;
    while (fents[fsel].name[k] && k < 39) {
        oldn[k] = fents[fsel].name[k];
        k++;
    }
    oldn[k] = 0;
    if (fnam_eq(oldn, fnam)) {
        ftip_set("");
        return;
    }
    int rc = fs_rename(oldn, fnam);
    if (rc == 0) {
        files_load();
        for (int j = 0; j < fn; j++) {
            if (fnam_eq(fents[j].name, fnam)) {
                int per = files_per(&wins[WIN_FILES]);
                fsel = j;
                fpage = per > 0 ? j / per : 0;
                files_preview(j);
                break;
            }
        }
        ftip_set("已改名");
    } else if (rc == -6) {
        ftip_set("这个名字已经有了");
    } else if (rc == -30) {
        ftip_set("这张盘是只读的，改不了");
    } else {
        ftip_set("改名失败");
    }
}

static void files_del_now(void) {
    if (fsel < 0 || fsel >= fn) {
        return;
    }
    int rc = fs_erase(fents[fsel].name);
    fdel_ns = 0;
    if (rc == 0) {
        files_load();
        fsel = -1;
        fprevn = 0;
        ftip_set("已删除");
    } else if (rc == -30) {
        ftip_set("这张盘是只读的，删不了");
    } else {
        ftip_set("删除失败");
    }
}

static void draw_files(struct win *w) {
    if (!floaded) {
        files_load();
    }
    int pad = 14;
    int x0 = w->x + pad;
    int top = w->y + 48;
    int inner = w->w - 2 * pad;

    /* 工具条：左边是路径/改名输入框，右边四个动作 */
    round_fill(x0, top, inner, 30, 9, 0x0E1828u);
    if (fedit) {
        round_fill(x0 + 10, top + 4, 372, 22, 7, 0x0A1526u);
        round_stroke(x0 + 10, top + 4, 372, 22, 7, C_ACCENT, 1);
        draw_text(x0 + 18, top + 7, fnam, 0xF2F8FFu);
        int cw2 = text_width(fnam);
        fill_rect(x0 + 18 + cw2 + 1, top + 7, 1, 15, 0x7FE3FFu);
        draw_text(x0 + 392, top + 7, "回车确认  Esc 取消", 0x7E93ACu);
        if (focused_win() == WIN_FILES) {
            draw_ime(x0 + 10, top + 30, x0 + 382, inner - 30);
        }
    } else {
        draw_text(x0 + 12, top + 7, "QFS 根目录", 0xB8C6DAu);
        {
            char b[24];
            int k = 0;
            char num[12];
            utoa10((unsigned)fn, num);
            for (int q = 0; num[q]; q++) b[k++] = num[q];
            for (const char *p = " 个文件"; *p; p++) b[k++] = *p;
            b[k] = 0;
            draw_text(x0 + 96, top + 7, b, 0x7E93ACu);
        }
        if (ftip[0]) {
            draw_text(x0 + 178, top + 7, ftip, 0x7FA8C8u);
        }
    }
    if (!fedit) {
        fbtn(fbtn_x(w, 3), top + 4, 52, "新建", 0, 0x4E7FA8u);
        fbtn(fbtn_x(w, 2), top + 4, 52, "改名", fsel >= 0, 0x4E7FA8u);
        fbtn(fbtn_x(w, 1), top + 4, 52, fdel_ns ? "确认" : "删除", fsel >= 0,
             fdel_ns ? 0xFF6E6Eu : 0x4E7FA8u);
        fbtn(fbtn_x(w, 0), top + 4, 52, "刷新", 0, 0x4E7FA8u);
    }

    /* 卡片网格 */
    int cols = files_cols(inner);
    int gridy = top + 42;
    int prevh = (w->h > 420) ? 104 : 66;
    int gridh = w->y + w->h - 12 - prevh - gridy;
    int rows = gridh / FCELL_H;
    if (rows < 1) rows = 1;
    int per = cols * rows;
    if (per < 1) per = 1;

    int total_pages = (fn + per - 1) / per;
    if (total_pages < 1) total_pages = 1;
    if (fpage >= total_pages) fpage = total_pages - 1;

    for (int i = 0; i < per; i++) {
        int idx = fpage * per + i;
        if (idx >= fn) break;
        int r = i / cols, c = i % cols;
        int bx = x0 + c * (FCELL_W + 12);
        int by = gridy + r * FCELL_H;
        int on = (idx == fsel);
        round_fill(bx, by, FCELL_W, FCELL_H - 14, 10, on ? 0x182B4Cu : 0x101B2Cu);
        if (on) {
            round_stroke(bx, by, FCELL_W, FCELL_H - 14, 10, C_ACCENT, 1);
        }
        unsigned tone = files_tone(fents[idx].name);
        int ic = FCELL_W / 2 - 22;
        round_fill(bx + ic, by + 10, 44, 44, 11, tone);
        {
            const char *nm = fents[idx].name;
            const char *e = nm;
            while (*e) e++;
            while (e > nm && e[-1] != '.') e--;
            char mark[2];
            mark[0] = (e > nm && e[-1] == '.') ? *e : 'F';
            if (mark[0] >= 'a' && mark[0] <= 'z') mark[0] = (char)(mark[0] - 'a' + 'A');
            mark[1] = 0;
            if (mark[0] < 32 || mark[0] > 126) mark[0] = 'F';
            draw_text(bx + ic + 16, by + 22, mark, 0xF2F8FFu);
        }
        /* 名字：超宽就截断 */
        {
            char nm[26];
            int k = 0, px = 0;
            const char *p = fents[idx].name;
            while (*p && k < 24) {
                unsigned int cp = 0;
                int n = utf8_next(p, &cp);
                int cw = (cp < 0x80) ? FONT_W : CJK_W;
                if (px + cw > FCELL_W - 12) break;
                for (int q = 0; q < n && k < 25; q++) nm[k++] = p[q];
                px += cw;
                p += n;
            }
            nm[k] = 0;
            draw_text(bx + (FCELL_W - px) / 2, by + 60, nm, on ? 0xEAF2FFu : 0xB8C6DAu);
        }
        {
            char b[24];
            int k = 0;
            char num[12];
            utoa10(fents[idx].size, num);
            for (int q = 0; num[q]; q++) b[k++] = num[q];
            b[k++] = ' ';
            b[k++] = 'B';
            b[k] = 0;
            int bw = text_width(b);
            draw_text(bx + (FCELL_W - bw) / 2, by + 78, b, 0x6B7F97u);
        }
    }

    /* 预览区：从最后一行网格下面一直铺到窗口底 */
    int py = gridy + rows * FCELL_H - 6;
    int ph = w->y + w->h - 12 - py;
    if (ph < 64) {
        py = w->y + w->h - 12 - 64;
        ph = 64;
    }
    round_fill(x0, py, inner, ph, 10, 0x0C1626u);
    if (fsel >= 0 && fsel < fn) {
        draw_text(x0 + 12, py + 9, fents[fsel].name, C_ACCENT);
        /* 打开按钮：双击之外的第二条路，触屏/远程桌面也顺手 */
        int bwx = x0 + inner - 80;
        round_fill(bwx, py + 5, 68, 24, 8, 0x1C3358u);
        round_stroke(bwx, py + 5, 68, 24, 8, 0x5AA9FFu, 1);
        draw_text(bwx + 14, py + 9, "打开", 0xCFE3FBu);
        int ly = py + 33;
        int li = 0;
        while (li < fprevn && ly < py + ph - 16) {
            char line[120];
            int k = 0;
            while (li < fprevn && fprev[li] != '\n' && k < 110) {
                char ch = fprev[li++];
                if ((unsigned char)ch < 32 && ch != '\t') ch = ' ';
                line[k++] = ch;
            }
            if (li < fprevn && fprev[li] == '\n') li++;
            line[k] = 0;
            draw_text(x0 + 12, ly, line, 0xA8BBD2u);
            ly += 19;
        }
        if (fprevn == 0) {
            draw_text(x0 + 12, py + 33, "（没有可预览的文本，双击可以运行）", 0x667A92u);
        }
    } else {
        draw_text(x0 + 12, py + 9, "点一个文件看内容", 0x667A92u);
    }

    /* 翻页：‹ 1/3 › */
    if (total_pages > 1) {
        int cx2 = w->x + w->w - 150;
        int cy2 = py - 32;
        round_fill(cx2, cy2, 30, 22, 7, (fpage > 0) ? 0x1C3358u : 0x131E2Eu);
        draw_text(cx2 + 9, cy2 + 3, "<", (fpage > 0) ? 0xCFE3FBu : 0x4A5B72u);
        round_fill(cx2 + 92, cy2, 30, 22, 7,
                   (fpage + 1 < total_pages) ? 0x1C3358u : 0x131E2Eu);
        draw_text(cx2 + 99, cy2 + 3, ">",
                  (fpage + 1 < total_pages) ? 0xCFE3FBu : 0x4A5B72u);
        char b[16];
        int k = 0;
        char num[8];
        utoa10((unsigned)(fpage + 1), num);
        for (int q = 0; num[q]; q++) b[k++] = num[q];
        b[k++] = '/';
        utoa10((unsigned)total_pages, num);
        for (int q = 0; num[q]; q++) b[k++] = num[q];
        b[k] = 0;
        int bw = text_width(b);
        draw_text(cx2 + 61 - bw / 2, cy2 + 3, b, 0x7E93ACu);
    }
}

static int fs_rename(const char *oldn, const char *newn) {
    int l = 0;
    while (newn[l] && l < 39) l++;
    return fs_call2(QK_FS_RENAME, oldn, 0, (unsigned)l, (unsigned int)g_admin, newn, 0, 0);
}

static int fs_make(const char *nm) {
    return fs_call2(QK_FS_WRITE, nm, 0, 1, (unsigned int)g_admin, "\n", 0, 0);
}

static int fs_erase(const char *nm) {
    return fs_call2(QK_FS_DEL, nm, 0, 0, (unsigned int)g_admin, 0, 0, 0);
}

static int fnam_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

/* 新建：找一个没被占用的 newN.txt */
static void files_new(void) {
    char nm[40];
    for (int i = 1; i < 100; i++) {
        int k = 0;
        const char *p = "new";
        while (*p) nm[k++] = *p++;
        char d[4];
        int m = 0, v = i;
        if (v >= 10) d[m++] = (char)('0' + v / 10);
        d[m++] = (char)('0' + v % 10);
        for (int q = 0; q < m; q++) nm[k++] = d[q];
        const char *e = ".txt";
        while (*e) nm[k++] = *e++;
        nm[k] = 0;
        int used = 0;
        for (int j = 0; j < fn; j++) {
            if (fnam_eq(fents[j].name, nm)) {
                used = 1;
                break;
            }
        }
        if (used) {
            continue;
        }
        int rc = fs_make(nm);
        if (rc == 0) {
            files_load();
            for (int j = 0; j < fn; j++) {
                if (fnam_eq(fents[j].name, nm)) {
                    int per = files_per(&wins[WIN_FILES]);
                    fsel = j;
                    fpage = per > 0 ? j / per : 0;
                    files_preview(j);
                    break;
                }
            }
            /* 建完直接进改名，省得再去点一次 */
            int k2 = 0;
            while (nm[k2] && k2 < 38) {
                fnam[k2] = nm[k2];
                k2++;
            }
            fnam[k2] = 0;
            fcur = k2;
            fedit = 1;
            {
                const char *t = "已新建，改个名字按回车";
                int q = 0;
                while (t[q] && q < 63) {
                    ftip[q] = t[q];
                    q++;
                }
                ftip[q] = 0;
            }
        } else if (rc == -30) {
            const char *t = "盘还没格式化好，再等几秒点一次";
            int q = 0;
            while (t[q] && q < 63) {
                ftip[q] = t[q];
                q++;
            }
            ftip[q] = 0;
        } else if (rc == -4) {
            const char *t = "盘上没有空间了";
            int q = 0;
            while (t[q] && q < 63) {
                ftip[q] = t[q];
                q++;
            }
            ftip[q] = 0;
        } else {
            const char *t = "新建失败";
            int q = 0;
            while (t[q] && q < 63) {
                ftip[q] = t[q];
                q++;
            }
            ftip[q] = 0;
        }
        return;
    }
}

static void files_run(int idx) {
    if (idx < 0 || idx >= fn) {
        return;
    }
    char nm[40];
    int i = 0;
    while (fents[idx].name[i] && i < 39) { nm[i] = fents[idx].name[i]; i++; }
    nm[i] = 0;
    puts("[dsk] files_run ");
    puts(nm);
    puts("\n");
    long r = app_launch(WIN_APP2, nm, nm);
    if (r <= 0) {
        puts("[dsk] launch failed\n");
    }
}

/* 网格坐标反查条目：单击选中并预览，连点两下 .qe 直接运行 */
static void files_click(struct win *w, int x, int y) {
    int pad = 14;
    int x0 = w->x + pad;
    int inner = w->w - 2 * pad;
    int gridy = w->y + 48 + 42;
    int prevh = (w->h > 420) ? 104 : 66;
    int gridh = w->y + w->h - 12 - prevh - gridy;
    int cols = files_cols(inner);
    int rows = gridh / FCELL_H;
    if (rows < 1) rows = 1;
    int per = cols * rows;
    {
        int py = gridy + rows * FCELL_H - 6;
        int ph = w->y + w->h - 12 - py;
        if (ph < 64) {
            py = w->y + w->h - 12 - 64;
            ph = 64;
        }
        if (fsel >= 0 && x >= x0 + inner - 80 && x < x0 + inner - 12 &&
            y >= py + 5 && y < py + 29) {
            files_run(fsel);
            return;
        }
        /* 翻页箭头 */
        int total_pages = (fn + per - 1) / per;
        if (total_pages < 1) total_pages = 1;
        if (total_pages > 1) {
            int cx2 = w->x + w->w - 150;
            int cy2 = py - 32;
            if (y >= cy2 && y < cy2 + 22) {
                if (x >= cx2 && x < cx2 + 30 && fpage > 0) {
                    fpage--;
                    fsel = -1;
                    fprevn = 0;
                    return;
                }
                if (x >= cx2 + 92 && x < cx2 + 122 && fpage + 1 < total_pages) {
                    fpage++;
                    fsel = -1;
                    fprevn = 0;
                    return;
                }
            }
        }
    }
    /* 工具条：新建 / 改名 / 删除 / 刷新 */
    if (!fedit && y >= w->y + 48 + 4 && y < w->y + 48 + 26) {
        for (int k = 0; k < 4; k++) {
            int bx = fbtn_x(w, k);
            if (x < bx || x >= bx + 52) {
                continue;
            }
            if (k == 0) {
                fdel_ns = 0;
                files_load();
                ftip_set("");
            } else if (k == 3) {
                fdel_ns = 0;
                files_new();
                fnew = 1;
            } else if (k == 2) {
                if (fsel >= 0 && fsel < fn) {
                    int q = 0;
                    while (fents[fsel].name[q] && q < 38) {
                        fnam[q] = fents[fsel].name[q];
                        q++;
                    }
                    fnam[q] = 0;
                    fcur = q;
                    fedit = 1;
                    fnew = 0;
                    fdel_ns = 0;
                    ftip_set("改名：输完按回车");
                }
            } else {
                if (fsel >= 0 && fsel < fn) {
                    if (fdel_ns) {
                        fdel_ns = 0;
                        files_del_now();
                    } else {
                        fdel_ns = 1;
                        ftip_set("再点一次删除，点别处取消");
                    }
                }
            }
            return;
        }
    }
    if (y < gridy) {
        return;
    }
    int c = (x - x0) / (FCELL_W + 12);
    int r = (y - gridy) / FCELL_H;
    if (c < 0 || c >= cols || r < 0 || r >= rows) {
        return;
    }
    if ((x - x0) - c * (FCELL_W + 12) >= FCELL_W) return;
    if ((y - gridy) - r * FCELL_H >= FCELL_H - 14) return;
    int idx = fpage * per + r * cols + c;
    if (idx >= fn) {
        return;
    }
    unsigned long long now = (unsigned long long)sys_clock();
    if (fclick_idx == idx && now - fclick_ns < 550000000ull) {
        fclick_idx = -1;
        const char *nm = fents[idx].name;
        int l = 0;
        while (nm[l]) l++;
        if (l > 3 && nm[l - 3] == '.' && nm[l - 2] == 'q' && nm[l - 1] == 'e') {
            files_run(idx);
        } else if (l > 3 && nm[l - 3] == 't' && nm[l - 2] == 'x' && nm[l - 1] == 't') {
            open_edit(nm);
        } else if (l > 3 && nm[l - 3] == 'm' && nm[l - 2] == 'd' && nm[l - 1] == '.') {
            open_edit(nm);
        } else {
            files_preview(idx);
        }
        return;
    }
    fclick_idx = idx;
    fclick_ns = now;
    fsel = idx;
    files_preview(idx);
}

/* ---------------- 顶栏日历 ---------------- */
static int dim_of(int y, int m) {
    static const int dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) {
        return 29;
    }
    if (m < 1 || m > 12) {
        return 31;
    }
    return dm[m - 1];
}

static int dow_of(int y, int m, int d) {
    static const int t[12] = { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
    if (m < 3) {
        y -= 1;
    }
    int w = (y + y / 4 - y / 100 + y / 400 + t[m - 1] + d) % 7;
    return w < 0 ? w + 7 : w;
}

#define CAL_W 300
#define CAL_H 302

static int cal_px(void) { return W - CAL_W - 16; }
static int cal_py(void) { return TB + 8; }

static void cal_sync(void) {
    int v[7];
    if (sys_time(v) >= 0) {
        g_cal_y = v[0];
        g_cal_m = v[1];
    } else if (g_cal_y == 0) {
        g_cal_y = 2026;
        g_cal_m = 12;
    }
    if (g_cal_m < 1) g_cal_m = 1;
    if (g_cal_m > 12) g_cal_m = 12;
}

static void draw_calendar(void) {
    int px = cal_px(), py = cal_py();
    round_fill(px, py, CAL_W, CAL_H, 14, 0x0E1828u);
    round_stroke(px, py, CAL_W, CAL_H, 14, 0x4E7FA8u, 1);

    int v[7];
    int today_y = 0, today_m = 0, today_d = 0;
    if (sys_time(v) >= 0) {
        today_y = v[0];
        today_m = v[1];
        today_d = v[2];
    }

    /* 头部：年 月 + 翻月 */
    char hb[24];
    int k = 0;
    char num[8];
    utoa10((unsigned)g_cal_y, num);
    for (int q = 0; num[q]; q++) hb[k++] = num[q];
    const char *p = " 年 ";
    while (*p) hb[k++] = *p++;
    utoa10((unsigned)g_cal_m, num);
    for (int q = 0; num[q]; q++) hb[k++] = num[q];
    const char *p2 = " 月";
    while (*p2) hb[k++] = *p2++;
    hb[k] = 0;
    draw_text(px + 18, py + 14, hb, 0xE6EDF7u);

    int lx = px + CAL_W - 74, rx = px + CAL_W - 34;
    round_fill(lx, py + 10, 30, 24, 8, 0x1A2A42u);
    draw_text(lx + 9, py + 14, "<", 0xCFE3FBu);
    round_fill(rx, py + 10, 30, 24, 8, 0x1A2A42u);
    draw_text(rx + 9, py + 14, ">", 0xCFE3FBu);

    /* 星期表头 */
    static const char *wd[7] = { "日", "一", "二", "三", "四", "五", "六" };
    int gx0 = px + 14;
    int cw = (CAL_W - 28) / 7;
    for (int i = 0; i < 7; i++) {
        int tw = text_width(wd[i]);
        draw_text(gx0 + i * cw + (cw - tw) / 2, py + 48, wd[i],
                  (i == 0 || i == 6) ? 0x7E93ACu : 0x9FB4CBu);
    }
    for (int x = gx0; x < gx0 + cw * 7; x += 2) {
        blend_px(x, py + 68, 0x78B4FFu, 40);
    }

    /* 日期格 */
    int first = dow_of(g_cal_y, g_cal_m, 1);
    int nd = dim_of(g_cal_y, g_cal_m);
    int cy0 = py + 74;
    int chh = 28;
    g_cal_hot = -1;
    if (cx >= gx0 && cx < gx0 + cw * 7 && cy >= cy0 && cy < cy0 + 6 * chh) {
        int c0 = (cx - gx0) / cw, r0 = (cy - cy0) / chh;
        int d0 = r0 * 7 + c0 - first + 1;
        if (d0 >= 1 && d0 <= nd) {
            g_cal_hot = d0;
        }
    }
    for (int d = 1; d <= nd; d++) {
        int idx = first + d - 1;
        int c = idx % 7, r = idx / 7;
        int cx2 = gx0 + c * cw;
        int cy2 = cy0 + r * chh;
        int is_today = (g_cal_y == today_y && g_cal_m == today_m && d == today_d);
        if (is_today) {
            round_fill(cx2 + 4, cy2, cw - 8, chh - 4, 8, 0x2E6FD0u);
        } else if (g_cal_hot == d) {
            round_fill(cx2 + 4, cy2, cw - 8, chh - 4, 8, 0x17273Fu);
        }
        char dn[8];
        utoa10((unsigned)d, dn);
        int nw = text_width(dn);
        unsigned col = is_today ? 0xFFFFFFu : ((c == 0 || c == 6) ? 0x8FA5BDu : 0xC7D6E8u);
        draw_text(cx2 + (cw - nw) / 2, cy2 + 5, dn, col);
    }

    /* 底部：今天 */
    if (today_y) {
        char fb[48];
        int n = 0;
        const char *p3 = "今天 ";
        while (*p3) fb[n++] = *p3++;
        utoa10((unsigned)today_y, num);
        for (int q = 0; num[q]; q++) fb[n++] = num[q];
        fb[n++] = '-';
        if (today_m < 10) fb[n++] = '0';
        utoa10((unsigned)today_m, num);
        for (int q = 0; num[q]; q++) fb[n++] = num[q];
        fb[n++] = '-';
        if (today_d < 10) fb[n++] = '0';
        utoa10((unsigned)today_d, num);
        for (int q = 0; num[q]; q++) fb[n++] = num[q];
        fb[n] = 0;
        draw_text(px + 18, py + CAL_H - 30, fb, 0x7E93ACu);
        static const char *wkn[7] = { "周日", "周一", "周二", "周三", "周四", "周五", "周六" };
        draw_text(px + CAL_W - 66, py + CAL_H - 30, wkn[dow_of(today_y, today_m, today_d)],
                  0x7E93ACu);
    }
}

/* 返回 1 表示这次点击被日历吃掉了 */
static int cal_click(int x, int y) {
    int px = cal_px(), py = cal_py();
    if (x < px || x >= px + CAL_W || y < py || y >= py + CAL_H) {
        return 0;
    }
    int lx = px + CAL_W - 74, rx = px + CAL_W - 34;
    if (y >= py + 10 && y < py + 34) {
        if (x >= lx && x < lx + 30) {
            if (--g_cal_m < 1) {
                g_cal_m = 12;
                g_cal_y--;
            }
            return 1;
        }
        if (x >= rx && x < rx + 30) {
            if (++g_cal_m > 12) {
                g_cal_m = 1;
                g_cal_y++;
            }
            return 1;
        }
    }
    return 1;   /* 点在面板里但没点中按钮：吃掉，别穿透到桌面 */
}

/* ---------------- 设置面板 ----------------
 * b36：壁纸主题、桌面网格、关于本机。纯 ring3 自绘，没有外部配置依赖。 */
#define SET_COLS 4

/* 色卡就是壁纸的缩略：同一套径向渐变、同一个中心位置、同样压到近黑的边缘。
   以前这里是上下线性渐变，跟真壁纸不是一个长相，才会出现"预览暗、切过去亮"。 */
static void paint_card(int bx, int by, int cw, int ch, int th) {
    int hx = (cw * 26) / 100;
    int hrx = cw / 2 > 0 ? cw / 2 : 1;
    int hry = ch / 2 > 0 ? ch / 2 : 1;
    for (int r = 0; r < ch; r++) {
        int dyy = r - ch / 2;
        if (dyy < 0) dyy = -dyy;
        int vy = (dyy * 255) / hry;
        if (vy > 255) vy = 255;
        int dyr = r < ch - 1 - r ? r : ch - 1 - r;
        for (int q = 0; q < cw; q++) {
            int dxx = q - hx;
            if (dxx < 0) dxx = -dxx;
            int vx = (dxx * 255) / hrx;
            if (vx > 235) vx = 235;
            int t = (vx * 3 + vy * 2) / 5;
            unsigned c;
            if (t < 110) {
                c = mix(theme_near[th], theme_mid[th], (t * 255) / 110);
            } else {
                c = mix(theme_mid[th], theme_far[th], ((t - 110) * 255) / 145);
            }
            int dxc = q < cw - 1 - q ? q : cw - 1 - q;
            if (dxc < 9 && dyr < 9 &&
                (9 - dxc) * (9 - dxc) + (9 - dyr) * (9 - dyr) > 81) {
                continue;
            }
            int px = bx + q, py = by + r;
            if (px < gcx0 || px >= gcx1 || py < gcy0 || py >= gcy1) {
                continue;
            }
            cv[(unsigned long)py * W + px] = c;
        }
    }
}

static int set_card_w(int inner) {
    int cw = (inner - (SET_COLS - 1) * 10) / SET_COLS;
    return cw < 40 ? 40 : cw;
}

static int set_row_y(struct win *w, int i) {
    int chh = 74;
    return w->y + 52 + 24 + (i / SET_COLS) * (chh + 36);
}


/* ================= 记事本 ================= */

#define ED_MAXLINES 260
static char ed_name[40];
static char ed_buf[4096];
static int ed_len, ed_cur, ed_dirty;
static char ed_msg[48];
static int ed_ls[ED_MAXLINES], ed_le[ED_MAXLINES], ed_ln;

static void ed_msg_set(const char *t) {
    int k = 0;
    while (t[k] && k < 47) {
        ed_msg[k] = t[k];
        k++;
    }
    ed_msg[k] = 0;
}

static void ed_wrap(int maxw) {
    ed_ln = 0;
    int i = 0, ls = 0, px = 0;
    while (ed_ln < ED_MAXLINES) {
        if (i >= ed_len) {
            ed_ls[ed_ln] = ls;
            ed_le[ed_ln] = ed_len;
            ed_ln++;
            break;
        }
        unsigned cp = 0;
        int n = utf8_next(ed_buf + i, &cp);
        if (cp == '\n') {
            ed_ls[ed_ln] = ls;
            ed_le[ed_ln] = i;
            ed_ln++;
            i++;
            ls = i;
            px = 0;
            continue;
        }
        int cw = (cp < 0x80) ? FONT_W : CJK_W;
        if (px + cw > maxw && i > ls) {
            ed_ls[ed_ln] = ls;
            ed_le[ed_ln] = i;
            ed_ln++;
            ls = i;
            px = 0;
            continue;
        }
        px += cw;
        i += n;
    }
}

static void draw_span(int x, int y, int ls, int le, unsigned fg) {
    int i = ls;
    while (i < le) {
        unsigned cp = 0;
        int n = utf8_next(ed_buf + i, &cp);
        if (cp == '\t') {
            x += FONT_W * 4;
            i += n;
            continue;
        }
        if (cp < 0x80) {
            if (cp != ' ' && cp >= FONT_FIRST && cp < FONT_LAST) {
                glyph_ascii(x, y, cp, fg);
            }
            x += FONT_W;
        } else {
            const unsigned char *g = cjk_find(cp);
            if (g) {
                glyph_cjk(x, y, g, fg);
            } else {
                round_stroke(x + 2, y + 2, 12, 12, 2, fg, 1);
            }
            x += CJK_W;
        }
        i += n;
    }
}

static void set_title(struct win *w, const char *p1, const char *p2) {
    int k = 0;
    for (int i = 0; p1 && p1[i] && k < 46; i++) w->title[k++] = p1[i];
    for (int i = 0; p2 && p2[i] && k < 46; i++) w->title[k++] = p2[i];
    w->title[k] = 0;
}

static void open_edit(const char *nm) {
    struct win *w = &wins[WIN_EDIT];
    int k = 0;
    while (nm && nm[k] && k < 39) {
        ed_name[k] = nm[k];
        k++;
    }
    ed_name[k] = 0;
    ed_len = 0;
    ed_cur = 0;
    ed_dirty = 0;
    ed_msg_set("");
    if (!ed_name[0]) {
        const char *d = "note.txt";
        k = 0;
        while (d[k] && k < 39) {
            ed_name[k] = d[k];
            k++;
        }
        ed_name[k] = 0;
    }
    if (ed_name[0]) {
        int n = fs_call(QK_FS_READ, ed_name, 0, 4000, ed_buf, 4000);
        if (n > 0) {
            ed_len = n;
            ed_cur = n;
        }
    }
    if (ed_len >= 4000) {
        ed_len = 3999;
        ed_msg_set("文件太大，只载入前 4000 字节");
    }
    set_title(w, "记事本 · ", ed_name);
    w->shown = 1;
    w->min = 0;
    w->maxed = 0;
    w->kind = 5;
    w->accent = 0xC08A3Eu;
    w->buf = 0;
    w->tid = -1;
    w->tty = -1;
    if (w->w < 300) {
        w->x = W / 2 - 330;
        w->y = TB + 40;
        w->w = 660;
        w->h = 470;
    }
    raise_win(WIN_EDIT);
}

static void ed_save(void) {
    if (!ed_name[0]) {
        ed_msg_set("先给文件起个名字");
        return;
    }
    int rc = fs_call2(QK_FS_WRITE, ed_name, 0, (unsigned)ed_len, (unsigned int)g_admin, ed_buf, 0, 0);
    if (rc == 0) {
        ed_dirty = 0;
        ed_msg_set("已保存");
        floaded = 0;
    } else if (rc == -30) {
        ed_msg_set("这张盘是只读的，存不了");
    } else if (rc == -4) {
        ed_msg_set("盘上没有空间了");
    } else {
        char b[32];
        int j = 0;
        const char *t = "保存失败 ";
        while (*t) b[j++] = *t++;
        char num[8];
        int m = 0, v = -rc;
        if (v == 0) num[m++] = '0';
        while (v > 0 && m < 6) {
            num[m++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (m > 0) b[j++] = num[--m];
        b[j] = 0;
        ed_msg_set(b);
    }
}

static void draw_editor(struct win *w) {
    int pad = 16;
    int x0 = w->x + pad;
    int y0 = w->y + 46;
    int lh = FONT_H + 4;
    int maxw = w->w - 2 * pad;
    int bot = w->y + w->h - 46;
    int rows = (bot - y0) / lh;
    if (rows < 1) {
        rows = 1;
    }
    blend_round(w->x + 1, w->y + 39, w->w - 2, w->h - 40, 12, 0x070C15u, 214);
    blend_rect(w->x + 16, w->y + 39, w->w - 32, 1, 0x78AAFFu, 40);

    ed_wrap(maxw);
    int start = ed_ln > rows ? ed_ln - rows : 0;
    unsigned fg = C_TEXT;
    for (int i = 0; i < rows && start + i < ed_ln; i++) {
        int yy = y0 + i * lh;
        draw_span(x0, yy, ed_ls[start + i], ed_le[start + i], fg);
    }

    /* 光标：算在最后一行末尾（编辑只从尾部追加，行号跟着走） */
    if (focused_win() == WIN_EDIT && ed_ln > 0) {
        int li = ed_ln - 1;
        int disp = li - start;
        if (disp >= 0 && disp < rows) {
            int px = 0;
            int i = ed_ls[li];
            while (i < ed_cur) {
                unsigned cp = 0;
                int n = utf8_next(ed_buf + i, &cp);
                if (cp == '\t') px += FONT_W * 4;
                else px += (cp < 0x80) ? FONT_W : CJK_W;
                i += n;
            }
            if (px > maxw) px = maxw;
            fill_rect(x0 + px, y0 + disp * lh, 1, FONT_H, 0x2E7BD6u);
        }
    }

    /* 底部：状态 + 保存按钮 */
    int sy = bot + 6;
    fill_rect(w->x + 1, sy - 8, w->w - 2, 1, C_LINE);
    char b[48];
    int k = 0;
    const char *st = ed_dirty ? "未保存 · " : "已保存 · ";
    while (*st && k < 20) b[k++] = *st++;
    char num[12];
    int m = 0, v = ed_len;
    if (v == 0) num[m++] = '0';
    while (v > 0 && m < 10) {
        num[m++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (m > 0) b[k++] = num[--m];
    const char *u = " 字节";
    while (*u && k < 40) b[k++] = *u++;
    b[k] = 0;
    draw_text(x0, sy, b, C_TEXT_DIM);
    if (ed_msg[0]) {
        draw_text(x0 + 150, sy, ed_msg, 0x7FA8C8u);
    }
    {
        int bx2 = w->x + w->w - 104;
        round_fill(bx2, sy - 5, 88, 24, 7, 0x2F8F6Du);
        draw_text(bx2 + 26, sy, "保存", 0xF2F8FFu);
    }
}

/* ================= 任务管理器 ================= */

static char tk_buf[2048];
static int tk_n;

static void tk_load(void) {
    int n = (int)sys_tasks(tk_buf, (int)sizeof(tk_buf));
    tk_n = n > 0 ? n : 0;
}

static void open_tasks(void) {
    struct win *w = &wins[WIN_TASK];
    w->shown = 1;
    w->min = 0;
    w->maxed = 0;
    w->kind = 6;
    w->accent = 0x2E7BD6u;
    w->tid = -1;
    w->tty = -1;
    set_title(w, "任务管理器", "");
    if (w->w < 300) {
        w->x = W / 2 - 250;
        w->y = TB + 60;
        w->w = 520;
        w->h = 400;
    }
    raise_win(WIN_TASK);
}

static void draw_tasks(struct win *w) {
    int x0 = w->x + 18;
    int y0 = w->y + 48;
    int lh = 26;
    blend_round(w->x + 1, w->y + 39, w->w - 2, w->h - 40, 12, 0x070C15u, 214);
    draw_text(x0, y0 - 16, "任务", C_TEXT_DIM);
    draw_text(x0 + 150, y0 - 16, "状态", C_TEXT_DIM);
    draw_text(w->x + w->w - 90, y0 - 16, "操作", C_TEXT_DIM);
    tk_load();
    int rows = (w->y + w->h - 16 - y0) / lh;
    if (rows < 1) rows = 1;
    int i = 0, r = 0;
    char line[96];
    while (i < tk_n && r < rows) {
        int j = 0;
        while (i < tk_n && tk_buf[i] != '\n' && j < 90) line[j++] = tk_buf[i++];
        if (i < tk_n) i++;
        line[j] = 0;
        if (!line[0]) continue;
        int tid = line[0] - '0';
        char nm[32];
        int k = 0, p = 2;
        while (line[p] && line[p] != ' ' && k < 24) nm[k++] = line[p++];
        nm[k] = 0;
        while (line[p] == ' ') p++;
        char stt[24];
        k = 0;
        while (line[p] && line[p] != ' ' && k < 20) stt[k++] = line[p++];
        stt[k] = 0;
        int yy = y0 + r * lh;
        if (r % 2 == 0) {
            blend_rect(w->x + 10, yy - 4, w->w - 20, lh - 2, 0x0C1626u, 150);
        }
        char b[40];
        int q = 0;
        b[q++] = (char)('0' + tid % 10);
        b[q++] = ' ';
        for (int t = 0; nm[t] && q < 30; t++) {
            if ((unsigned char)nm[t] < 0x80) b[q++] = nm[t];
        }
        b[q] = 0;
        draw_text(x0, yy, b, C_TEXT);
        draw_text(x0 + 150, yy, stt, C_TEXT_DIM);
        round_fill(w->x + w->w - 92, yy - 3, 62, 20, 6, 0x8E3B39u);
        draw_text(w->x + w->w - 76, yy, "结束", 0xFFE7E4u);
        r++;
    }
}

static void tasks_click(struct win *w, int x, int y) {
    int x0 = w->x + 18;
    int y0 = w->y + 48;
    int lh = 26;
    if (y < y0 - 6) return;
    int r = (y - y0) / lh;
    if (x < w->x + w->w - 96 || x > w->x + w->w - 24) return;
    (void)x0;
    tk_load();
    int i = 0, n = 0;
    while (i < tk_n) {
        if (tk_buf[i] == '0' || (tk_buf[i] >= '1' && tk_buf[i] <= '9')) {
            if (n == r) {
                int tid = tk_buf[i] - '0';
                if (tid > 0) {
                    sys_kill(tid, 9);
                }
                return;
            }
            n++;
        }
        while (i < tk_n && tk_buf[i] != '\n') i++;
        if (i < tk_n) i++;
    }
}

/* ================= 应用（从盘装、从盘跑） ================= */

#define AP_MAX 40
static char ap_nm[AP_MAX][40];
static unsigned ap_sz[AP_MAX];
static int ap_cnt, ap_sel;
static char ap_msg[48];
static char ap_buf[8192];

static int is_qe(const char *nm) {
    int l = 0;
    while (nm[l]) l++;
    return (l > 3 && nm[l - 3] == '.' && nm[l - 2] == 'q' && nm[l - 1] == 'e');
}

static void ap_load(void) {
    ap_cnt = 0;
    ap_sel = -1;
    int n = (int)sys_readdir(ap_buf, (int)sizeof(ap_buf));
    if (n <= 0) return;
    int i = 0;
    while (i < n && ap_cnt < AP_MAX) {
        char nm[40];
        int k = 0;
        while (i < n && ap_buf[i] != ' ' && ap_buf[i] != '\n' && k < 39) nm[k++] = ap_buf[i++];
        nm[k] = 0;
        unsigned sz = 0;
        if (i < n && ap_buf[i] == ' ') {
            i++;
            while (i < n && ap_buf[i] >= '0' && ap_buf[i] <= '9') {
                sz = sz * 10u + (unsigned)(ap_buf[i] - '0');
                i++;
            }
        }
        while (i < n && ap_buf[i] != '\n') i++;
        if (i < n) i++;
        if (!nm[0] || !is_qe(nm)) continue;
        int q = 0;
        while (nm[q] && q < 39) {
            ap_nm[ap_cnt][q] = nm[q];
            q++;
        }
        ap_nm[ap_cnt][q] = 0;
        ap_sz[ap_cnt] = sz;
        ap_cnt++;
    }
}

static int ap_on_disk(const char *nm) {
    char rb[2048];
    int n = fs_call(QK_FS_LIST, 0, 0, 0, rb, (int)sizeof(rb));
    if (n <= 0) return 0;
    int i = 0;
    while (i < n) {
        char one[40];
        int k = 0;
        while (i < n && rb[i] != ' ' && rb[i] != '\n' && k < 39) one[k++] = rb[i++];
        one[k] = 0;
        while (i < n && rb[i] != '\n') i++;
        if (i < n) i++;
        int j = 0;
        while (one[j] && nm[j] && one[j] == nm[j]) j++;
        if (one[j] == 0 && nm[j] == 0) return 1;
    }
    return 0;
}

static int ap_launch(const char *nm) {
    int total = 0;
    for (int off = 0; off + 2000 <= (int)sizeof(g_img); off += 2000) {
        int n = fs_call(QK_FS_READ, nm, (unsigned)off, 2000, g_img + off, 2000);
        if (n <= 0) break;
        total += n;
        if (n < 2000) break;
    }
    if (total <= 0) {
        long n = sys_blob(nm, g_img, (unsigned)sizeof(g_img));
        if (n > 0) total = (int)n;
    }
    if (total <= 0) return -1;
    return (int)sys_spawn_image(g_img, (unsigned)total, "");
}

static void ap_install(int idx) {
    if (idx < 0 || idx >= ap_cnt) return;
    long n = sys_blob(ap_nm[idx], g_img, (unsigned)sizeof(g_img));
    if (n <= 0) {
        ed_msg_set("");
        const char *t = "内核里没有这个程序";
        int q = 0;
        while (t[q] && q < 47) {
            ap_msg[q] = t[q];
            q++;
        }
        ap_msg[q] = 0;
        return;
    }
    int rc = fs_call2(QK_FS_WRITE, ap_nm[idx], 0, (unsigned)n, (unsigned int)g_admin, g_img, 0, 0);
    if (rc == 0) {
        const char *t = "已装进盘里，以后从盘启动";
        int q = 0;
        while (t[q] && q < 47) {
            ap_msg[q] = t[q];
            q++;
        }
        ap_msg[q] = 0;
    } else if (rc == -30) {
        const char *t = "这张盘写不进去";
        int q = 0;
        while (t[q] && q < 47) {
            ap_msg[q] = t[q];
            q++;
        }
        ap_msg[q] = 0;
    } else {
        const char *t = "安装失败";
        int q = 0;
        while (t[q] && q < 47) {
            ap_msg[q] = t[q];
            q++;
        }
        ap_msg[q] = 0;
    }
}

static void open_apps(void) {
    struct win *w = &wins[WIN_APPS];
    w->shown = 1;
    w->min = 0;
    w->maxed = 0;
    w->kind = 7;
    w->accent = 0x8A6AD6u;
    w->tid = -1;
    w->tty = -1;
    set_title(w, "应用", "");
    if (w->w < 300) {
        w->x = W / 2 - 300;
        w->y = TB + 30;
        w->w = 600;
        w->h = 500;
    }
    raise_win(WIN_APPS);
}

static void draw_apps(struct win *w) {
    int x0 = w->x + 18;
    int y0 = w->y + 50;
    int lh = 36;
    blend_round(w->x + 1, w->y + 39, w->w - 2, w->h - 40, 12, 0x070C15u, 214);
    draw_text(x0, y0 - 18, "厂里自带的程序：装进数据盘，就能从盘上启动", C_TEXT_DIM);
    ap_load();
    int rows = (w->y + w->h - 44 - y0) / lh;
    if (rows < 1) rows = 1;
    for (int i = 0; i < ap_cnt && i < rows; i++) {
        int yy = y0 + i * lh;
        if (i == ap_sel) {
            blend_round(w->x + 10, yy - 5, w->w - 20, lh - 4, 8, 0x142138u, 220);
        }
        fill_rect(x0, yy, 18, 18, ap_on_disk(ap_nm[i]) ? 0x2F8F6Du : 0x4E7FA8u);
        draw_text(x0 + 2, yy + 1, ap_on_disk(ap_nm[i]) ? "Q" : "o", 0xF2F8FFu);
        draw_text(x0 + 28, yy + 1, ap_nm[i], C_TEXT);
        char sz[16];
        int k = 0;
        unsigned v = ap_sz[i] / 1024u;
        char num[8];
        int m = 0;
        if (v == 0) num[m++] = '0';
        while (v > 0 && m < 7) {
            num[m++] = (char)('0' + v % 10u);
            v /= 10u;
        }
        while (m > 0) sz[k++] = num[--m];
        sz[k++] = 'K';
        sz[k] = 0;
        draw_text(w->x + w->w - 250, yy + 1, sz, C_TEXT_DIM);
        int on = ap_on_disk(ap_nm[i]);
        round_fill(w->x + w->w - 200, yy - 2, 84, 24, 7, on ? 0x2F8F6Du : 0x4E7FA8u);
        draw_text(w->x + w->w - 182, yy + 1, on ? "运行" : "安装", 0xF2F8FFu);
        if (!on) {
            round_fill(w->x + w->w - 110, yy - 2, 84, 24, 7, 0x8A6AD6u);
            draw_text(w->x + w->w - 90, yy + 1, "直接跑", 0xF2F8FFu);
        }
    }
    if (ap_cnt == 0) {
        draw_text(x0, y0, "内核里没有可装的程序", C_TEXT_DIM);
    }
    if (ap_msg[0]) {
        draw_text(x0, w->y + w->h - 30, ap_msg, 0x7FA8C8u);
    }
}

static void apps_click(struct win *w, int x, int y) {
    int x0 = w->x + 18;
    int y0 = w->y + 50;
    int lh = 36;
    if (y < y0 - 6) return;
    int r = (y - y0) / lh;
    ap_load();
    if (r < 0 || r >= ap_cnt) return;
    ap_sel = r;
    if (x >= w->x + w->w - 98 && x <= w->x + w->w - 18) {
        ap_launch(ap_nm[r]);
        return;
    }
    if (x >= w->x + w->w - 200 && x <= w->x + w->w - 110) {
        if (ap_on_disk(ap_nm[r])) {
            ap_launch(ap_nm[r]);
        } else {
            ap_install(r);
        }
        return;
    }
    (void)x0;
}

/* ---------------- 设置面板（b116：分页 + 缩放档 + 高度自适应） ---------------- */

static int g_set_tab = 0;   /* 0 外观 / 1 系统 */

static int set_x0(struct win *w) { return w->x + 18; }
static int set_inner(struct win *w) { return w->w - 36; }
static int set_top(struct win *w) { return w->y + 76; }

/* 壁纸网格的行高按窗口剩余高度算，画和点共用这一份，才不会错位 */
static void set_grid(struct win *w, int *cols, int *ch, int *wy) {
    int wx = set_top(w) + 34;
    int avail = w->y + w->h - 10 - (wx + 26) - 92;
    if (avail < 90) {
        avail = 90;
    }
    int c2 = 4, r2 = 3;
    int chh = (avail - (r2 - 1) * 30) / r2;
    if (chh < 40) {
        c2 = 6;
        r2 = 2;
        chh = (avail - 30) / r2;
    }
    if (chh > 74) {
        chh = 74;
    }
    if (chh < 24) {
        chh = 24;
    }
    *cols = c2;
    *ch = chh;
    *wy = wx;
}

static int set_grid_dy(struct win *w) {
    int cols, ch, wy;
    set_grid(w, &cols, &ch, &wy);
    return wy + 26 + ((THEME_N + cols - 1) / cols) * (ch + 30) + 8;
}

static void draw_setting(struct win *w) {
    int x0 = set_x0(w);
    int inner = set_inner(w);

    /* 页签 */
    {
        static const char *nm[2] = {"外观", "系统"};
        for (int i = 0; i < 2; i++) {
            int bx = x0 + i * 92;
            int on = (g_set_tab == i);
            round_fill(bx, w->y + 44, 84, 26, 9, on ? 0x2E6FD0u : 0x1A2637u);
            round_stroke(bx, w->y + 44, 84, 26, 9, on ? C_ACCENT : 0x3A4E66u, 1);
            int tw = text_width(nm[i]);
            draw_text(bx + (84 - tw) / 2, w->y + 49, nm[i], on ? 0xF2F8FFu : 0x9FB3C9u);
        }
    }

    if (g_set_tab == 0) {
        int top = set_top(w);
        draw_text(x0, top, "界面缩放", 0x7E93ACu);
        {
            static const int scv[3] = {100, 125, 150};
            static const char *scl[3] = {"100%", "125%", "150%"};
            for (int i = 0; i < 3; i++) {
                int px = x0 + inner - 3 * 62 + i * 62;
                int on = (PSC == scv[i]);
                round_fill(px, top - 5, 54, 24, 8, on ? 0x2E6FD0u : 0x1A2637u);
                round_stroke(px, top - 5, 54, 24, 8, on ? C_ACCENT : 0x3A4E66u, 1);
                int tw = text_width(scl[i]);
                draw_text(px + (54 - tw) / 2, top + 1, scl[i], on ? 0xF2F8FFu : 0x9FB3C9u);
            }
        }
        int cols, ch, wy;
        set_grid(w, &cols, &ch, &wy);
        draw_text(x0, wy, "壁纸", 0x7E93ACu);
        int cw = (inner - (cols - 1) * 10) / cols;
        for (int i = 0; i < THEME_N; i++) {
            int bx = x0 + (i % cols) * (cw + 10);
            int by = wy + 26 + (i / cols) * (ch + 30);
            paint_card(bx, by, cw, ch, i);
            round_stroke(bx, by, cw, ch, 10, (i == g_theme) ? C_ACCENT : 0x2B3F58u, 1);
            if (i == g_theme) {
                round_stroke(bx + 1, by + 1, cw - 2, ch - 2, 9, C_ACCENT, 1);
            }
            int nw = text_width(theme_name[i]);
            draw_text(bx + (cw - nw) / 2, by + ch + 4, theme_name[i],
                      (i == g_theme) ? 0xE6EDF7u : 0x7E93ACu);
        }
        int dy = set_grid_dy(w);
        draw_text(x0, dy, "桌面", 0x7E93ACu);
        int sy = dy + 24;
        draw_text(x0, sy + 3, "显示桌面网格", 0xC7D6E8u);
        {
            int swx = x0 + inner - 46;
            round_fill(swx, sy, 46, 24, 12, g_grid_on ? 0x2E6FD0u : 0x1A2637u);
            round_stroke(swx, sy, 46, 24, 12, g_grid_on ? C_ACCENT : 0x3A4E66u, 1);
            int kx = g_grid_on ? swx + 24 : swx + 3;
            round_fill(kx, sy + 3, 18, 18, 9, g_grid_on ? 0xF2F8FFu : 0x7E93ACu);
        }
        return;
    }

    /* 系统页 */
    int ly = set_top(w);
    draw_text(x0, ly, "系统：Quiddre VEK OS 0.3", 0xA8BBD2u);
    draw_text(x0, ly + 22, "内核：QK 0.2 Basis（自研微内核）", 0xA8BBD2u);
    {
        char b[72];
        int k = 0;
        const char *p = "分辨率：";
        while (*p) b[k++] = *p++;
        char num[12];
        utoa10((unsigned)W, num);
        for (int q = 0; num[q]; q++) b[k++] = num[q];
        b[k++] = ' ';
        b[k++] = 'x';
        b[k++] = ' ';
        utoa10((unsigned)H, num);
        for (int q = 0; num[q]; q++) b[k++] = num[q];
        int md[36];
        int n = (int)sys_modes_info(md, 12);
        if (n > 0) {
            const char *p2 = " / 可选 ";
            while (*p2) b[k++] = *p2++;
            utoa10((unsigned)n, num);
            for (int q = 0; num[q]; q++) b[k++] = num[q];
            const char *p3 = " 种";
            while (*p3) b[k++] = *p3++;
        }
        b[k] = 0;
        draw_text(x0, ly + 44, b, 0xA8BBD2u);
    }
    {
        char b[64];
        int k = 0;
        const char *p = "缩放：";
        while (*p) b[k++] = *p++;
        char num[12];
        utoa10((unsigned)PSC, num);
        for (int q = 0; num[q]; q++) b[k++] = num[q];
        const char *p2 = "%  /  逻辑 ";
        while (*p2) b[k++] = *p2++;
        utoa10((unsigned)W, num);
        for (int q = 0; num[q]; q++) b[k++] = num[q];
        b[k++] = ' ';
        b[k++] = 'x';
        b[k++] = ' ';
        utoa10((unsigned)H, num);
        for (int q = 0; num[q]; q++) b[k++] = num[q];
        b[k] = 0;
        draw_text(x0, ly + 66, b, 0xA8BBD2u);
    }
    {
        char b[48];
        int k = 0;
        const char *p = "磁盘：QFS ";
        while (*p) b[k++] = *p++;
        char num[12];
        utoa10((unsigned)g_last.files, num);
        for (int q = 0; num[q]; q++) b[k++] = num[q];
        const char *p2 = " 个文件";
        while (*p2) b[k++] = *p2++;
        b[k] = 0;
        draw_text(x0, ly + 88, b, 0xA8BBD2u);
    }
    {
        int n = (int)sys_tasks(lbuf, (int)sizeof(lbuf));
        int cnt = 0;
        for (int i = 0; i < n; i++) {
            if (lbuf[i] == '\n') {
                cnt++;
            }
        }
        char b[48];
        int k = 0;
        const char *p = "任务：";
        while (*p) b[k++] = *p++;
        char num[12];
        utoa10((unsigned)cnt, num);
        for (int q = 0; num[q]; q++) b[k++] = num[q];
        const char *p2 = " 个（含本桌面）";
        while (*p2) b[k++] = *p2++;
        b[k] = 0;
        draw_text(x0, ly + 110, b, 0xA8BBD2u);
    }
    {
        int ei[15];
        if ((int)sys_edid_info(ei) == 0 && ei[0]) {
            char b[64];
            int k = 0;
            const char *p = "显示器：";
            while (*p) b[k++] = *p++;
            const char *nm = (const char *)&ei[10];
            for (int q = 0; q < 13 && nm[q]; q++) b[k++] = nm[q];
            char num[12];
            const char *p2 = "  ";
            while (*p2) b[k++] = *p2++;
            utoa10((unsigned)ei[1], num);
            for (int q = 0; num[q]; q++) b[k++] = num[q];
            b[k++] = ' ';
            b[k++] = 'x';
            b[k++] = ' ';
            utoa10((unsigned)ei[2], num);
            for (int q = 0; num[q]; q++) b[k++] = num[q];
            const char *p3 = " mm";
            while (*p3) b[k++] = *p3++;
            if (ei[9] > 0) {
                const char *p4 = " / ";
                while (*p4) b[k++] = *p4++;
                utoa10((unsigned)ei[9], num);
                for (int q = 0; num[q]; q++) b[k++] = num[q];
                const char *p5 = " ppi";
                while (*p5) b[k++] = *p5++;
            }
            b[k] = 0;
            draw_text(x0, ly + 132, b, 0xA8BBD2u);
        }
    }
}

static void set_click(struct win *w, int x, int y) {
    int x0 = set_x0(w);
    int inner = set_inner(w);

    if (y >= w->y + 42 && y < w->y + 74) {
        for (int i = 0; i < 2; i++) {
            int bx = x0 + i * 92;
            if (x >= bx && x < bx + 84) {
                g_set_tab = i;
                return;
            }
        }
    }
    if (g_set_tab != 0) {
        return;
    }
    int top = set_top(w);
    if (y >= top - 8 && y < top + 22) {
        static const int scv[3] = {100, 125, 150};
        for (int i = 0; i < 3; i++) {
            int px = x0 + inner - 3 * 62 + i * 62;
            if (x >= px && x < px + 54) {
                set_scale(scv[i]);
                return;
            }
        }
    }
    int cols, ch, wy;
    set_grid(w, &cols, &ch, &wy);
    int cw = (inner - (cols - 1) * 10) / cols;
    for (int i = 0; i < THEME_N; i++) {
        int bx = x0 + (i % cols) * (cw + 10);
        int by = wy + 26 + (i / cols) * (ch + 30);
        if (x >= bx && x < bx + cw && y >= by && y < by + ch + 18) {
            g_theme = i;
            g_light = theme_light[i];
            printf("[dsk] theme=%d light=%d\n", i, g_light);
            cfg_save();
            return;
        }
    }
    int dy = set_grid_dy(w);
    int sy = dy + 24;
    if (y >= sy - 4 && y < sy + 28) {
        int swx = x0 + inner - 46;
        if (x >= swx - 8 && x <= swx + 56) {
            g_grid_on = !g_grid_on;
            cfg_save();
            return;
        }
    }
}

static void open_set(void) {
    g_fresh_i = 3;
    g_fresh_t = sys_clock();
    struct win *w = &wins[WIN_SET];
    w->shown = 1;
    w->min = 0;
    w->maxed = 0;
    w->kind = 4;
    w->accent = 0xC28A3Eu;
    if (!w->w) {
        w->x = 110;
        w->y = TB + 14;
        w->w = 552;
        w->h = H - TASKBAR - 8 - w->y;
        if (w->h < 380) w->h = 380;
        if (w->x + w->w > W - 8) w->x = W - 8 - w->w;
    }
    {
        const char *t = "设置";
        int i = 0;
        while (t[i]) { w->title[i] = t[i]; i++; }
        w->title[i] = 0;
    }
    fs_call(QK_FS_INFO, 0, 0, 0, 0, 0);
    raise_win(WIN_SET);
    g_menu = 0;
}

/* 应用窗口：标题栏下面这一块全归进程所有，它写什么就滚什么 */
static void draw_app(struct win *w) {
    int pad = 16;
    int x = w->x + pad;
    int y0 = w->y + 50;
    int lineh = 20;

    blend_round(w->x + 1, w->y + 39, w->w - 2, w->h - 40, 12, 0x070C15u, 214);
    blend_rect(w->x + 16, w->y + 39, w->w - 32, 1, 0x78AAFFu, 40);

    int rows = (w->y + w->h - 14 - y0) / lineh;
    if (rows < 1) {
        rows = 1;
    }
    int save = CB;
    CB = w->buf;
    int start = tcount > rows ? tcount - rows : 0;
    for (int i = 0; i < rows && start + i < tcount; i++) {
        draw_rich(x, y0 + i * lineh, w->w - 2 * pad, tline[start + i], C_TEXT, lineh);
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

    struct { const char *k; char v[44]; unsigned c; } rows[12];
    int n = 0;
    int k;
    const char *s1 = "Quiddre VEK OS 0.3";
    const char *s2 = "QK 0.3 (Foundation)";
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
    rows[n].k = "刷新";
    k = 0;
    {
        char nb[12];
        utoa10((unsigned)g_fps, nb);
        k = sput(rows[n].v, k, nb);
        k = sput(rows[n].v, k, " fps / ");
        utoa10((unsigned)g_render_us, nb);
        k = sput(rows[n].v, k, nb);
        k = sput(rows[n].v, k, " us");
        rows[n].v[k] = 0;
    }
    rows[n].c = C_TEXT;
    n++;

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
    if (fs_call(QK_FS_INFO, 0, 0, 0, 0, 0) >= 0) {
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

/* Dock：底部居中一小截，鼠标经过上浮，运行中的程序下面有一点 */
static void draw_dock(void) {
    int s = DOCK_S();
    int y = DOCK_Y();
    int x0 = dock_x0();
    int tot = dock_total();

    /* 胶囊底座：玻璃 + 一圈极淡描边 */
    blend_round(x0 - 8, y - 10, tot + 16, s + 20, (s + 20) / 2, 0x0B1524u, 150);
    blend_round(x0 - 8, y - 10, tot + 16, (s + 20) / 2, (s + 20) / 4, 0x2A4468u, 30);
    blend_round_stroke(x0 - 8, y - 10, tot + 16, s + 20, (s + 20) / 2, 0x78AAFFu, 36, 1);

    for (int i = 0; i < DOCK_N; i++) {
        int bx = dock_btn_x(i);
        int cx0 = bx + s / 2;
        int cy0 = y + s / 2 - (g_dock_hover == i ? 3 : 0);
        int r = s / 2;
        for (int j = -r; j <= r; j++) {
            for (int k = -r; k <= r; k++) {
                int d2 = k * k + j * j;
                if (d2 > r * r) {
                    continue;
                }
                int a = 150 + (d2 * 58) / (r * r);
                blend_px(cx0 + k, cy0 + j, g_dock_hover == i ? 0x1C3157u : 0x121F33u, a);
            }
        }
        draw_ring(cx0, cy0, r, 1, g_dock_hover == i ? 0x7FE3FFu : 0x78AAFFu,
                  g_dock_hover == i ? 120 : 34);
        /* 顶部一圈高光 */
        for (int k = -12; k <= 12; k++) {
            int j = -(r - 4) + (k * k) / 60;
            blend_px(cx0 + k, cy0 + j, 0xBFE6FFu, 40);
        }
        dock_glyph(i, cx0, cy0, g_dock_hover == i ? 0xEAF4FFu : 0xBDD2E6u);

        int run = 0, rmin = 0;
        if (i == 0) {
            run = wins[WIN_TERM].shown;
            rmin = wins[WIN_TERM].min;
        } else if (i == 1) {
            run = wins[WIN_FILES].shown;
            rmin = wins[WIN_FILES].min;
        } else if (i == 2) {
            run = wins[WIN_APP1].shown || wins[WIN_APP2].shown;
            rmin = wins[WIN_APP1].shown ? wins[WIN_APP1].min : wins[WIN_APP2].min;
        } else if (i == 3) {
            run = wins[WIN_SET].shown;
            rmin = wins[WIN_SET].min;
        }
        if (run) {
            fill_rect(cx0 - 2, y + s + 6, 5, 3, rmin ? 0x3D6E92u : 0x7FE3FFu);
        }
    }

    const char *cr = "(C) 2026 Quiddre (LZM). All Rights Reserved.";
    int cw = text_width(cr);
    int cxp = (W - cw) / 2;
    draw_text(cxp, H - 20, cr, 0x4E6478u);
    /* b121：帧率常驻在版权行右边，好不好看数字说话（0 表示还没统计出来） */
    if (g_fps > 0) {
        char fb[24];
        char nb[12];
        int k = 0;
        const char *lb = "fps ";
        for (int i = 0; lb[i]; i++) {
            fb[k++] = lb[i];
        }
        utoa10((unsigned)g_fps, nb);
        for (int i = 0; nb[i]; i++) {
            fb[k++] = nb[i];
        }
        fb[k++] = ' ';
        fb[k++] = '/';
        fb[k++] = ' ';
        utoa10((unsigned)(g_render_us / 1000), nb);
        for (int i = 0; nb[i]; i++) {
            fb[k++] = nb[i];
        }
        const char *ms = "ms";
        for (int i = 0; ms[i]; i++) {
            fb[k++] = ms[i];
        }
        fb[k] = 0;
        draw_text(cxp + cw + 16, H - 20, fb, 0x4E6478u);
    }
}

/* 电源菜单：Dock 最右那颗按下去才出来 */
static void draw_power_menu(void) {
    if (!g_power) {
        return;
    }
    int w = 194, h = 92;
    int x = W - w - 44;
    int y = H - 150 - h;
    blend_round(x - 6, y - 4, w + 12, h + 14, 16, 0x000000u, 34);
    blend_round(x, y, w, h, 12, 0x121E32u, 238);
    blend_round_stroke(x, y, w, h, 12, 0x78AAFFu, 62, 1);
    const char *it[2] = { "重新启动", "关机" };
    for (int i = 0; i < 2; i++) {
        int iy = y + 10 + i * 38;
        if (g_power_hover == i) {
            blend_round(x + 6, iy, w - 12, 32, 8, 0x1B3157u, 210);
        }
        fill_rect(x + 18, iy + 12, 8, 8, i == 1 ? 0xD45A50u : 0xE0B05Fu);
        draw_text(x + 36, iy + 8, it[i], i == 1 ? 0xE7C9C5u : 0xDCE7F7u);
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

/* 造型：柳叶形彗核（尖端就是落点）+ 三条锥形羽尾。
 * 全部 1/8 像素定点运算，不用浮点、不用三角函数。
 * 配色自动切：落点背景偏暗用浅色版（白核），偏亮用深色版（墨核）。
 */

#define CUR_FP   8          /* 1/8 像素 */
#define CUR_NECK 104        /* 彗核沿轴长 13px */
#define CUR_HALF 22         /* 彗核最大半宽 2.75px */

/* 柳叶半宽剖面：t=0..1 均分 64 段，归一化到 0..255 */
static const unsigned char CUR_PROF[65] = {
      0,  28,  46,  60,  73,  85,  96, 106, 116, 125, 134, 142, 150,
    157, 164, 171, 177, 183, 189, 195, 200, 205, 210, 214, 219, 223,
    227, 230, 234, 237, 240, 242, 245, 247, 249, 250, 252, 253, 254,
    255, 255, 255, 255, 254, 253, 252, 251, 249, 246, 243, 240, 236,
    232, 227, 222, 215, 208, 200, 190, 179, 165, 149, 128,  98,   0,
};

static int g_cur_pale = -1;     /* -1 未定 / 1 浅色版 / 0 深色版 */

/* 取背景亮度，0..255 */
static int cur_lum(int x, int y) {
    if (x < gcx0 || y < gcy0 || x >= gcx1 || y >= gcy1) {
        return 24;
    }
    unsigned p = cv[(unsigned long)y * W + x];
    return (int)(((p >> 16) & 0xFF) * 299 + ((p >> 8) & 0xFF) * 587 + (p & 0xFF) * 114) / 1000;
}

/* 柳叶判定：0 外面 / 1 描边圈 / 2 主体。X Y 是相对落点的 1/8 像素坐标 */
static int cur_blade(int X, int Y, int L, int Hw, int pad) {
    int u = (181 * (X + Y)) >> 8;       /* 沿 45° 轴的距离 */
    int v = (181 * (Y - X)) >> 8;       /* 垂直于轴的距离 */
    if (u < -pad || u > L + pad) {
        return 0;
    }
    int t = (L > 0) ? (u * 64) / L : 0;
    if (t < 0) {
        t = 0;
    }
    if (t > 64) {
        t = 64;
    }
    int w = (Hw * CUR_PROF[t]) / 255;
    if (v < 0) {
        v = -v;
    }
    if (v <= w) {
        return 2;
    }
    if (v <= w + pad) {
        return 1;
    }
    return 0;
}

/* ---------- 光标族：公共件 ---------- */

struct cur_pal {
    unsigned edge;      /* 描边 */
    unsigned body;      /* 主体 */
    unsigned accent;    /* 点色 */
    int      a_edge;    /* 描边透明度 */
};

#define CUR_AB(v) ((v) < 0 ? -(v) : (v))

static void cur_line(int x1, int y1, int x2, int y2, unsigned c, int a) {
    int dx = CUR_AB(x2 - x1), dy = CUR_AB(y2 - y1);
    int sx = (x1 < x2) ? 1 : -1, sy = (y1 < y2) ? 1 : -1;
    int err = dx - dy;
    for (;;) {
        blend_px(x1, y1, c, a);
        if (x1 == x2 && y1 == y2) {
            break;
        }
        int e2 = err * 2;
        if (e2 > -dy) { err -= dy; x1 += sx; }
        if (e2 < dx) { err += dx; y1 += sy; }
    }
}

/* w<=1 细线；w=2 双列，按主方向错开 */
static void cur_bar(int x1, int y1, int x2, int y2, int w, unsigned c, int a) {
    if (w <= 1) {
        cur_line(x1, y1, x2, y2, c, a);
        return;
    }
    int dx = CUR_AB(x2 - x1), dy = CUR_AB(y2 - y1);
    cur_line(x1, y1, x2, y2, c, a);
    if (dx >= dy) {
        cur_line(x1, y1 + 1, x2, y2 + 1, c, a);
    } else {
        cur_line(x1 + 1, y1, x2 + 1, y2, c, a);
    }
}

/* 带描边的条 */
static void cur_bar2(int x1, int y1, int x2, int y2, int w, struct cur_pal *p) {
    cur_bar(x1, y1, x2, y2, w + 2, p->edge, p->a_edge);
    cur_bar(x1, y1, x2, y2, w, p->body, 255);
}

static void cur_disc(int ox, int oy, int r, unsigned c, int a) {
    if (r <= 0) {
        blend_px(ox, oy, c, a);
        return;
    }
    for (int j = -r; j <= r; j++) {
        for (int i = -r; i <= r; i++) {
            if (i * i + j * j <= r * r) {
                blend_px(ox + i, oy + j, c, a);
            }
        }
    }
}

static void cur_ring(int ox, int oy, int r, int th, struct cur_pal *p, unsigned c) {
    for (int j = -r - 1; j <= r + 1; j++) {
        for (int i = -r - 1; i <= r + 1; i++) {
            int d2 = i * i + j * j;
            if (d2 <= (r + 1) * (r + 1) && d2 >= (r - th) * (r - th)) {
                blend_px(ox + i, oy + j, c, 255);
            }
        }
    }
    (void)p;
}

static void cur_fill_tri(int x0, int y0, int x1, int y1, int x2, int y2, unsigned c, int a) {
    int xs[3], ys[3];
    xs[0] = x0; ys[0] = y0;
    xs[1] = x1; ys[1] = y1;
    xs[2] = x2; ys[2] = y2;
    int miny = ys[0], maxy = ys[0];
    for (int k = 1; k < 3; k++) {
        if (ys[k] < miny) { miny = ys[k]; }
        if (ys[k] > maxy) { maxy = ys[k]; }
    }
    for (int y = miny; y <= maxy; y++) {
        int l = 32767, r = -32768;
        for (int k = 0; k < 3; k++) {
            int k2 = (k + 1) % 3;
            int ya = ys[k], yb = ys[k2], xa = xs[k], xb = xs[k2];
            if (ya == yb) {
                if (y == ya) {
                    if (xa < l) { l = xa; }
                    if (xa > r) { r = xa; }
                    if (xb < l) { l = xb; }
                    if (xb > r) { r = xb; }
                }
                continue;
            }
            if ((y >= ya && y <= yb) || (y >= yb && y <= ya)) {
                int xx = xa + (xb - xa) * (y - ya) / (yb - ya);
                if (xx < l) { l = xx; }
                if (xx > r) { r = xx; }
            }
        }
        for (int x = l; x <= r; x++) {
            blend_px(x, y, c, a);
        }
    }
}

/* 箭头：tip 尖端，ux uy 是 ×100 的方向单位向量 */
static void cur_arrow(int tx, int ty, int ux, int uy, int len, int half, struct cur_pal *p) {
    int bx = tx - ux * len / 100, by = ty - uy * len / 100;
    int nx = -uy, ny = ux;
    int p1x = bx + nx * half / 100, p1y = by + ny * half / 100;
    int p2x = bx - nx * half / 100, p2y = by - ny * half / 100;
    /* 描边用放大一号的三角 */
    int ex = tx + ux * 2 / 100, ey = ty + uy * 2 / 100;
    int b2x = bx - ux * 2 / 100, b2y = by - uy * 2 / 100;
    cur_fill_tri(ex, ey,
                 b2x + nx * (half + 2) / 100, b2y + ny * (half + 2) / 100,
                 b2x - nx * (half + 2) / 100, b2y - ny * (half + 2) / 100,
                 p->edge, p->a_edge);
    cur_fill_tri(tx, ty, p1x, p1y, p2x, p2y, p->body, 255);
}

/* 断口圆：跳掉两个八分圆 */
static void cur_arc(int ox, int oy, int r, int skip, int w, unsigned c, int a) {
    for (int pass = 0; pass < w; pass++) {
        int rr = r - pass;
        int x = 0, y = rr, d = 3 - 2 * rr;
        while (x <= y) {
            int pts[8][2];
            pts[0][0] = x;  pts[0][1] = y;
            pts[1][0] = y;  pts[1][1] = x;
            pts[2][0] = y;  pts[2][1] = -x;
            pts[3][0] = x;  pts[3][1] = -y;
            pts[4][0] = -x; pts[4][1] = -y;
            pts[5][0] = -y; pts[5][1] = -x;
            pts[6][0] = -y; pts[6][1] = x;
            pts[7][0] = -x; pts[7][1] = y;
            for (int k = 0; k < 8; k++) {
                if (k == skip || k == (skip + 1) % 8) {
                    continue;
                }
                blend_px(ox + pts[k][0], oy + pts[k][1], c, a);
            }
            if (d < 0) {
                d += 4 * x + 6;
            } else {
                d += 4 * (x - y) + 10;
                y--;
            }
            x++;
        }
    }
}

/* ---------- 光标族：各个形态 ---------- */

/* 彗星本体：hx hy 相对落点，ntail 尾羽数 */
static void cur_comet(int hx, int hy, struct cur_pal *p, int ntail) {
    static const int tl[3][6] = {
        { 54,  54, 146, 146, 13, 2 },
        { 54,  54, 136,  88, 10, 2 },
        { 54,  54,  88, 136, 10, 2 },
    };
    for (int j = -2; j <= 24; j++) {
        for (int i = -2; i <= 24; i++) {
            int cov = 0, al = 0;
            for (int sy = 0; sy < 2; sy++) {
                for (int sx = 0; sx < 2; sx++) {
                    int X = i * CUR_FP + sx * 4 + 2;
                    int Y = j * CUR_FP + sy * 4 + 2;
                    int hit = 0, ba = 0;
                    for (int k = 0; k < ntail; k++) {
                        int ax = tl[k][0], ay = tl[k][1];
                        int wx = tl[k][2] - ax, wy = tl[k][3] - ay;
                        int len2 = wx * wx + wy * wy;
                        int tc = ((X - ax) * wx + (Y - ay) * wy) * 1024 / len2;
                        if (tc < 0) { tc = 0; }
                        if (tc > 1024) { tc = 1024; }
                        int qx = ax + wx * tc / 1024;
                        int qy = ay + wy * tc / 1024;
                        int ddx = X - qx, ddy = Y - qy;
                        int r = tl[k][4] + (tl[k][5] - tl[k][4]) * tc / 1024;
                        if (ddx * ddx + ddy * ddy <= r * r) {
                            int a = 235 * (1024 - tc * 3 / 4) / 1024;
                            if (a > ba) { ba = a; }
                            hit = 1;
                        }
                    }
                    if (hit) {
                        cov++;
                        if (ba > al) { al = ba; }
                    }
                }
            }
            if (cov) {
                blend_px(cx + hx + i, cy + hy + j, p->accent, al);
            }
        }
    }

    for (int j = -3; j <= 21; j++) {
        for (int i = -3; i <= 21; i++) {
            int ce = 0, cf = 0;
            for (int sy = 0; sy < 2; sy++) {
                for (int sx = 0; sx < 2; sx++) {
                    int X = i * CUR_FP + sx * 4 + 2;
                    int Y = j * CUR_FP + sy * 4 + 2;
                    int m = cur_blade(X, Y, CUR_NECK, CUR_HALF, CUR_FP);
                    if (m == 2) { cf++; } else if (m == 1) { ce++; }
                }
            }
            if (ce) {
                blend_px(cx + hx + i, cy + hy + j, p->edge, p->a_edge * ce / 4);
            }
            if (cf) {
                blend_px(cx + hx + i, cy + hy + j, p->body, 255 * cf / 4);
            }
        }
    }

    for (int j = -1; j <= 18; j++) {
        for (int i = -1; i <= 18; i++) {
            int cf = 0;
            for (int sy = 0; sy < 2; sy++) {
                for (int sx = 0; sx < 2; sx++) {
                    int X = i * CUR_FP + sx * 4 + 2 - 13;
                    int Y = j * CUR_FP + sy * 4 + 2 - 13;
                    if (cur_blade(X, Y, 58, 8, 0) == 2) { cf++; }
                }
            }
            if (cf) {
                blend_px(cx + hx + i, cy + hy + j, p->accent, 225 * cf / 4);
            }
        }
    }
}

/* 文本：光柱。竖条 3px，顶一颗亮点，底端渐隐 */
static void cur_text(int hx, int hy, struct cur_pal *p) {
    for (int k = 0; k < 24; k++) {
        int yy = hy - 12 + k;
        int a = 252 - k * 7;
        if (a < 70) { a = 70; }
        blend_px(cx + hx - 2, cy + yy, p->edge, p->a_edge);
        blend_px(cx + hx + 2, cy + yy, p->edge, p->a_edge);
        blend_px(cx + hx - 1, cy + yy, p->body, a);
        blend_px(cx + hx,     cy + yy, p->body, a);
        blend_px(cx + hx + 1, cy + yy, p->body, a);
    }
    cur_disc(cx + hx, cy + hy - 13, 2, p->accent, 90);
    cur_disc(cx + hx, cy + hy - 13, 1, p->accent, 255);
}

static void cur_shape(int kind, struct cur_pal *p) {
    int hx = 0, hy = 0, m = 15;      /* m：中心型形态的半边 */
    switch (kind) {
    case CUR_NORMAL:
        cur_comet(0, 0, p, 3);
        cur_disc(cx + 1, cy + 1, 1, p->body, 255);
        break;
    case CUR_HELP:
        cur_comet(0, 0, p, 2);
        cur_ring(cx + 16, cy + 16, 3, 1, p, p->accent);
        cur_disc(cx + 16, cy + 16, 1, p->accent, 255);
        break;
    case CUR_BG:
        cur_comet(0, 0, p, 3);
        cur_disc(cx + 15, cy + 15, 2, p->accent, 255);
        cur_disc(cx + 15, cy + 15, 1, p->body, 255);
        break;
    case CUR_BUSY:
        cur_comet(0, 0, p, 1);
        cur_arc(cx + 22, cy + 22, 6, 1, 2, p->edge, 170);
        cur_arc(cx + 22, cy + 22, 5, 1, 1, p->body, 255);
        cur_disc(cx + 26, cy + 26, 2, p->accent, 255);
        break;
    case CUR_PRECISE:
        for (int k = 0; k < 4; k++) {
            int ux = (k == 0) - (k == 2);
            int uy = (k == 1) - (k == 3);
            cur_bar2(cx + m + ux * 4, cy + m + uy * 4,
                     cx + m + ux * 11, cy + m + uy * 11, 1, p);
        }
        cur_disc(cx + m, cy + m, 1, p->accent, 255);
        break;
    case CUR_TEXT:
        cur_text(0, 0, p);
        break;
    case CUR_HAND: {
        /* 笔：细长柳叶沿 45° + 笔帽环 */
        for (int j = -1; j <= 21; j++) {
            for (int i = -1; i <= 21; i++) {
                int ce = 0, cf = 0;
                for (int sy = 0; sy < 2; sy++) {
                    for (int sx = 0; sx < 2; sx++) {
                        int X = i * CUR_FP + sx * 4 + 2;
                        int Y = j * CUR_FP + sy * 4 + 2;
                        int mm = cur_blade(X, Y, 152, 17, CUR_FP);
                        if (mm == 2) { cf++; } else if (mm == 1) { ce++; }
                    }
                }
                if (ce) { blend_px(cx + i, cy + j, p->edge, p->a_edge * ce / 4); }
                if (cf) { blend_px(cx + i, cy + j, p->body, 255 * cf / 4); }
            }
        }
        cur_ring(cx + 15, cy + 15, 2, 1, p, p->accent);
        break;
    }
    case CUR_NO:
        cur_comet(0, 0, p, 2);
        cur_bar2(cx - 1, cy + 21, cx + 21, cy - 1, 2, p);
        for (int k = 0; k < 23; k++) {
            blend_px(cx - 1 + k, cy + 21 - k, 0xF0706C, 210);
            blend_px(cx + k, cy + 21 - k, 0xF0706C, 210);
        }
        break;
    case CUR_VSIZE:
        cur_bar2(cx + m, cy + m - 9, cx + m, cy + m + 9, 1, p);
        cur_arrow(cx + m, cy + m - 12, 0, -100, 5, 4, p);
        cur_arrow(cx + m, cy + m + 12, 0, 100, 5, 4, p);
        break;
    case CUR_HSIZE:
        cur_bar2(cx + m - 9, cy + m, cx + m + 9, cy + m, 1, p);
        cur_arrow(cx + m - 12, cy + m, -100, 0, 5, 4, p);
        cur_arrow(cx + m + 12, cy + m, 100, 0, 5, 4, p);
        break;
    case CUR_D1:
        cur_bar2(cx + m - 6, cy + m - 6, cx + m + 6, cy + m + 6, 1, p);
        cur_arrow(cx + m - 9, cy + m - 9, -71, -71, 5, 4, p);
        cur_arrow(cx + m + 9, cy + m + 9, 71, 71, 5, 4, p);
        break;
    case CUR_D2:
        cur_bar2(cx + m - 6, cy + m + 6, cx + m + 6, cy + m - 6, 1, p);
        cur_arrow(cx + m - 9, cy + m + 9, -71, 71, 5, 4, p);
        cur_arrow(cx + m + 9, cy + m - 9, 71, -71, 5, 4, p);
        break;
    case CUR_MOVE:
        cur_bar2(cx + m, cy + m - 8, cx + m, cy + m + 8, 1, p);
        cur_bar2(cx + m - 8, cy + m, cx + m + 8, cy + m, 1, p);
        cur_arrow(cx + m, cy + m - 12, 0, -100, 5, 4, p);
        cur_arrow(cx + m, cy + m + 12, 0, 100, 5, 4, p);
        cur_arrow(cx + m - 12, cy + m, -100, 0, 5, 4, p);
        cur_arrow(cx + m + 12, cy + m, 100, 0, 5, 4, p);
        cur_disc(cx + m, cy + m, 1, p->accent, 255);
        break;
    case CUR_ALT:
        cur_bar2(cx + m, cy + 9, cx + m, cy + 22, 1, p);
        cur_arrow(cx + m, cy + 3, 0, -100, 6, 5, p);
        cur_bar2(cx + m - 5, cy + 24, cx + m + 5, cy + 24, 1, p);
        break;
    case CUR_LINK:
        /* 手：掌 + 食指 + 拇指，全部圆角块 */
        blend_round(cx + 7, cy + 12, 11, 12, 3, p->edge, p->a_edge);
        blend_round(cx + 8, cy + 13, 9, 10, 2, p->body, 255);
        blend_round(cx + 9, cy + 2, 4, 14, 2, p->edge, p->a_edge);
        blend_round(cx + 10, cy + 3, 2, 12, 1, p->body, 255);
        blend_round(cx + 4, cy + 14, 5, 4, 2, p->edge, p->a_edge);
        blend_round(cx + 5, cy + 15, 3, 2, 1, p->body, 255);
        cur_disc(cx + 11, cy + 4, 1, p->accent, 255);
        break;
    }
}

/* 按场景挑形态 */
static int cur_pick(void) {
    if (g_cur_force >= 0) {
        return g_cur_force;
    }
    if (g_rsz) {
        return CUR_D1;
    }
    if (g_drag) {
        return CUR_MOVE;
    }
    /* 先看最上层窗口的右下缩放柄 */
    for (int k = 0; k < NWIN; k++) {
        int i = order[k];
        struct win *w = &wins[i];
        if (!w->shown || w->min) {
            continue;
        }
        if (cx >= w->x + w->w - 18 && cx <= w->x + w->w &&
            cy >= w->y + w->h - 18 && cy <= w->y + w->h) {
            return CUR_D1;
        }
        break;      /* 只看最上层那个窗口 */
    }
    if (g_dock_hover >= 0 || g_core_hover >= 0 || g_core_hot) {
        return CUR_LINK;
    }
    struct win *tw = &wins[WIN_TERM];
    if (tw->shown && !tw->min && cx > tw->x && cx < tw->x + tw->w &&
        cy > tw->y + 30 && cy < tw->y + tw->h) {
        return CUR_TEXT;
    }
    return g_cur_kind;
}

static void draw_cursor(void) {
    int kind = cur_pick();
    int lum = (cur_lum(cx + 7, cy + 7) + cur_lum(cx + 13, cy + 13)) / 2;
    if (g_cur_pale < 0) {
        g_cur_pale = (lum < 128);
    } else if (g_cur_pale && lum > 152) {
        g_cur_pale = 0;
    } else if (!g_cur_pale && lum < 104) {
        g_cur_pale = 1;
    }

    struct cur_pal p;
    if (g_cur_pale) {
        p.edge = 0x040A14; p.a_edge = 255;
        p.body = 0xF0F7FF;
        p.accent = 0x6CBDFF;
    } else {
        p.edge = 0xE8F1FC; p.a_edge = 130;
        p.body = 0x111E34;
        p.accent = 0x1A5496;
    }

    int save = g_light;
    g_light = 0;    /* 光标自己按落点亮度选深浅，别再被整屏翻一次 */
    if (kind == CUR_TEXT) {
        cur_text(0, 0, &p);
        g_light = save;
        return;
    }
    cur_shape(kind, &p);
    g_light = save;
}

/* ---------------- 整屏 ---------------- */

static void blit(void) {
    /* b117：只搬本帧重画的那一块，不再整屏放大。 */
    int px0 = (gcx0 * PW) / W, px1 = (gcx1 * PW) / W;
    int py0 = (gcy0 * PH) / H, py1 = (gcy1 * PH) / H;
    if (px0 < 0) { px0 = 0; }
    if (py0 < 0) { py0 = 0; }
    if (px1 > PW) { px1 = PW; }
    if (py1 > PH) { py1 = PH; }
    if (px1 <= px0 || py1 <= py0) {
        return;
    }
    int x0 = gcx0 < 0 ? 0 : gcx0, x1 = gcx1 > W ? W : gcx1;
    if (PSC == 100 || W == PW) {
        if (x1 <= x0) {
            return;
        }
        for (int y = py0; y < py1; y++) {
            int sy = (y * H) / PH;
            unsigned char *d = (unsigned char *)base + (unsigned long)y * PT * 4 + (size_t)x0 * 4;
            unsigned char *s = (unsigned char *)(cv + (unsigned long)sy * W + x0);
            memcpy(d, s, (size_t)(x1 - x0) * 4);
        }
    } else {
        static int col[4096];
        int cwid = px1 - px0;
        for (int i = 0; i < cwid; i++) {
            int sx = ((px0 + i) * W) / PW;
            if (sx >= W) { sx = W - 1; }
            if (sx < 0) { sx = 0; }
            col[i] = sx;
        }
        for (int y = py0; y < py1; y++) {
            int sy = (y * H) / PH;
            if (sy >= H) { sy = H - 1; }
            unsigned *sp = cv + (unsigned long)sy * W;
            unsigned *dp = (unsigned *)((unsigned char *)base + (unsigned long)y * PT * 4);
            for (int i = 0; i < cwid; i++) {
                dp[px0 + i] = sp[col[i]];
            }
        }
    }
    if (g_hw) {
        sys_disp_flush(px0, py0, px1 - px0, py1 - py0);
    }
}

/* b121：按脏矩形重画。
   以前只要键盘、应用输出、悬停、时钟任何一样动了就整屏重画（1280x800 全刷），
   打字和鼠标划过时就能感到一顿一顿的。现在把"变了的地方"记成矩形，
   只重画那一块；有别的窗口压着、或者拿不准，就老老实实退回整屏。 */
static int g_pdw[4];
static int g_pdwn;
static int g_pr_x0, g_pr_y0, g_pr_x1, g_pr_y1;
static int g_pa;

static void pd_all(void) {
    g_pa = 1;
}

static void pd_win(int i) {
    if (g_pa || i < 0 || i >= NWIN) {
        return;
    }
    for (int k = 0; k < g_pdwn; k++) {
        if (g_pdw[k] == i) {
            return;
        }
    }
    if (g_pdwn >= 4) {
        g_pa = 1;
        return;
    }
    g_pdw[g_pdwn++] = i;
}

static void pd_rect(int x0, int y0, int x1, int y1) {
    if (g_pa || x1 <= x0 || y1 <= y0) {
        return;
    }
    if (g_pr_x1 <= g_pr_x0) {
        g_pr_x0 = x0;
        g_pr_y0 = y0;
        g_pr_x1 = x1;
        g_pr_y1 = y1;
        return;
    }
    if (x0 < g_pr_x0) g_pr_x0 = x0;
    if (y0 < g_pr_y0) g_pr_y0 = y0;
    if (x1 > g_pr_x1) g_pr_x1 = x1;
    if (y1 > g_pr_y1) g_pr_y1 = y1;
}

/* b121：帧率自测。每 2 秒往内核日志打一行，好不好看数字说话 */
static unsigned long long st_since;
static unsigned long long st_sf_ns;
static unsigned long long st_sp_ns;
static int st_frames;
static int st_full;
static int st_part;

static void pd_clear(void) {
    g_pdwn = 0;
    g_pr_x0 = 0;
    g_pr_y0 = 0;
    g_pr_x1 = 0;
    g_pr_y1 = 0;
    g_pa = 0;
}

/* 算出这一轮该刷的那一块。返回 0 表示只能整屏 */
static int pd_bounds(int *bx0, int *by0, int *bx1, int *by1) {
    if (g_pa) {
        return 0;
    }
    if (g_pdwn == 0 && g_pr_x1 <= g_pr_x0) {
        return 0;
    }
    int x0 = 1 << 20, y0 = 1 << 20, x1 = -1, y1 = -1;
    for (int k = 0; k < g_pdwn; k++) {
        struct win *w = &wins[g_pdw[k]];
        if (!w->shown || w->min) {
            return 0;
        }
        int ax0 = w->x - 22, ay0 = w->y - 22;
        int ax1 = w->x + w->w + 22, ay1 = w->y + w->h + 22;
        if (ax0 < x0) x0 = ax0;
        if (ay0 < y0) y0 = ay0;
        if (ax1 > x1) x1 = ax1;
        if (ay1 > y1) y1 = ay1;
    }
    if (g_pr_x1 > g_pr_x0) {
        if (g_pr_x0 < x0) x0 = g_pr_x0;
        if (g_pr_y0 < y0) y0 = g_pr_y0;
        if (g_pr_x1 > x1) x1 = g_pr_x1;
        if (g_pr_y1 > y1) y1 = g_pr_y1;
    }
    if (x1 <= x0 || y1 <= y0) {
        return 0;
    }
    /* b121：这里本来有道"别的窗口压着就整屏"的保险，其实多余：
       render 从壁纸开始自底向上画，只刷这块时被压住的窗口会按原层次
       重画一遍，像素照样对。去掉后，"终端 + 浏览器互相叠着"这种最常见的
       桌面布局也能走局部重画。 */
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > W) x1 = W;
    if (y1 > H) y1 = H;
    /* b122：顶栏的时钟、底下的 Dock、最下面那行版权（还带着 fps 数字）
       是每帧都按当前时间/状态重画的常驻界面。脏区只要碰到这三条，
       就按整条宽来，否则局部重画会把上一帧的数字和图标留在旁边。 */
    if (y0 < TB + 12) {
        y0 = 0;
        x0 = 0;
        x1 = W;
    }
    if (y1 > H - TASKBAR - 26) {
        y1 = H;
        x0 = 0;
        x1 = W;
    }
    if (x1 <= x0 || y1 <= y0) {
        return 0;
    }
    *bx0 = x0;
    *by0 = y0;
    *bx1 = x1;
    *by1 = y1;
    return 1;
}

/* ---------------- 画布浮层（QK 0.3 / B.L. 1.9.7 起） ----------------
 * QK 0.3 的屏幕归 dsk.qe，内核不再合成旧内核 GUI 里的 App 窗口，
 * 于是 .qe 里开了画布、画了东西，桌面上一片空白。内核 87 号让屏幕属主
 * 把别人的画布整块抄出来、88 号把「谁开着画布」列出来，这里贴成卡片。
 * 最多同时贴 SV_MAX 块，标题条能按住拖。 */
#define SV_MAX 3
#define SV_MAXW 1280  /* 一行最多的像素 */
#define SV_BUF 524288 /* 每块缓冲 2 MiB 像素（524288 × 4 B），跟内核 SURF_MAX_PGS=512 对齐 */
#define SV_POSN 24

struct svcard {
    int tid;
    int w, h;    /* 画布声明的尺寸 */
    int rows;    /* 这一帧真正抓到的行数 */
    int x, y;    /* 画布像素左上角 */
};

static unsigned *g_sv_px[SV_MAX]; /* 每块 2 MiB，用 mmap 现要：放 BSS 里 6 MiB 太占进程映像 */
static int g_sv_shared[SV_MAX];   /* 这块缓冲已经换成谁的画布（tid+1，0 = 还没换） */
static int sv_px_fail;
static struct svcard g_sv[SV_MAX];
static int g_sv_n;
static int g_sv_tick;
static int g_svdrag = -1;
static int g_svdrag_dx, g_svdrag_dy;
static int g_svpos[SV_POSN][3]; /* tid, x, y —— 摆过的位置记着，别每帧重排 */
static int g_svmin[SV_POSN];    /* 收进任务栏的画布 tid+1，0 表示空；[0] 是最新收起来的 */
static int g_svmin_w[SV_POSN];  /* 跟着胶囊一起记尺寸，收起后也知道它多大 */
static int g_svmin_h[SV_POSN];
static int g_svmin_hover = -1;  /* 鼠标停在第几个胶囊上 */
static int g_sv_down_tid;   /* 按下时投给了哪块画布（0 = 没投） */
static int g_sv_down_ox;    /* 那块卡片当时的屏幕原点，移动/松开折局部坐标要用 */
static int g_sv_down_oy;
static char g_svlist[256];

static int sv_is_min(int tid) {
    for (int i = 0; i < SV_POSN; i++) {
        if (g_svmin[i] == tid + 1) {
            return 1;
        }
    }
    return 0;
}

/* 新收起来的插到最前面：任务栏上按「最近动过的」排 */
static void sv_min_add(int tid, int w, int h) {
    for (int i = SV_POSN - 1; i > 0; i--) {
        g_svmin[i] = g_svmin[i - 1];
        g_svmin_w[i] = g_svmin_w[i - 1];
        g_svmin_h[i] = g_svmin_h[i - 1];
    }
    g_svmin[0] = tid + 1;
    g_svmin_w[0] = w;
    g_svmin_h[0] = h;
}

static void sv_min_del(int tid) {
    for (int i = 0; i < SV_POSN; i++) {
        if (g_svmin[i] == tid + 1) {
            g_svmin[i] = 0;
            g_svmin_w[i] = 0;
            g_svmin_h[i] = 0;
        }
    }
}

/* 任务没了，胶囊也跟着走 */
static void sv_min_gc(const int *seen, int nseen) {
    for (int i = 0; i < SV_POSN; i++) {
        if (!g_svmin[i]) {
            continue;
        }
        int tid = g_svmin[i] - 1;
        int ok = 0;
        for (int j = 0; j < nseen; j++) {
            if (seen[j] == tid) {
                ok = 1;
                break;
            }
        }
        if (!ok) {
            g_svmin[i] = 0;
            g_svmin_w[i] = 0;
            g_svmin_h[i] = 0;
        }
    }
}

static unsigned *sv_buf(int i, int tid) {
    if (i < 0 || i >= SV_MAX) {
        return 0;
    }
    if (!g_sv_px[i] && !sv_px_fail) {
        void *p = sys_mmap((unsigned long)(SV_BUF * 4), 3);
        if (!p || (long)p < 0) {
            sv_px_fail = 1;
            return 0;
        }
        g_sv_px[i] = (unsigned *)p;
    }
    /* 1.9.9：这块缓冲别当拷贝用了，直接换成那块画布的物理页（93 号），
       这样我写进去的像素画布程序自己也看得见 —— 事件就这么送过去 */
    if (g_sv_px[i] && tid >= 0 && g_sv_shared[i] != tid + 1) {
        long n = sys_surface_share(tid, (unsigned long)g_sv_px[i]);
        if (n > 0) {
            g_sv_shared[i] = tid + 1;
        }
    }
    return g_sv_px[i];
}

/* 事件投递：91 号那条 syscall 通道在真机上只有第一次灵，所以同时往画布的
 * 最后一个像素写一份（编码 kind<<22 | x<<11 | y，x/y 都 < 2048），
 * 画布程序自己读那个像素，完全不走内核回写。 */
static void sv_post(int tid, int kind, int x, int y) {
    sys_evt_post(tid, kind, x, y);
    if (x < 0 || y < 0 || x > 2047 || y > 2047) {
        return;
    }
    for (int i = 0; i < g_sv_n; i++) {
        if (g_sv[i].tid != tid || g_sv_shared[i] != tid + 1 || !g_sv_px[i]) {
            continue;
        }
        int cells = g_sv[i].w * g_sv[i].h;
        if (cells <= 0 || cells > SV_BUF) {
            continue;
        }
        g_sv_px[i][cells - 1] = (unsigned)((kind << 22) | ((x & 0x7FF) << 11) | (y & 0x7FF));
        break;
    }
}

static void blit_surface_px(const unsigned *px, int w, int h, int dx, int dy) {
    for (int j = 0; j < h; j++) {
        int sy = dy + j;
        if (sy < gcy0 || sy >= gcy1) {
            continue;
        }
        unsigned *row = cv + (unsigned long)sy * W;
        const unsigned *src = px + (unsigned long)j * w;
        for (int i = 0; i < w; i++) {
            int sx = dx + i;
            if (sx < gcx0 || sx >= gcx1) {
                continue;
            }
            row[sx] = src[i];
        }
    }
}

/* 一行 "tid w h" → 三个数；没有数字了就返回 0 */
static int sv_parse(const char *s, int *tid, int *w, int *h) {
    int v[3], k = 0;
    v[0] = v[1] = v[2] = 0;
    while (*s == ' ' || *s == '\n') {
        s++;
    }
    if (!*s) {
        return 0;
    }
    while (*s && k < 3) {
        if (*s >= '0' && *s <= '9') {
            v[k] = v[k] * 10 + (*s - '0');
            s++;
        } else if (*s == ' ') {
            k++;
            s++;
        } else {
            s++;
        }
    }
    if (k == 0) {
        return 0;
    }
    *tid = v[0];
    *w = v[1];
    *h = v[2];
    return 1;
}

static int sv_pos_get(int tid, int *x, int *y) {
    for (int i = 0; i < SV_POSN; i++) {
        if (g_svpos[i][0] == tid + 1) {
            *x = g_svpos[i][1];
            *y = g_svpos[i][2];
            return 1;
        }
    }
    return 0;
}

static void sv_pos_set(int tid, int x, int y) {
    for (int i = 0; i < SV_POSN; i++) {
        if (g_svpos[i][0] == tid + 1) {
            g_svpos[i][1] = x;
            g_svpos[i][2] = y;
            return;
        }
    }
    for (int i = 0; i < SV_POSN; i++) {
        if (g_svpos[i][0] == 0) {
            g_svpos[i][0] = tid + 1;
            g_svpos[i][1] = x;
            g_svpos[i][2] = y;
            return;
        }
    }
}

/* 宽卡片别跑出屏幕、别钻到 Dock 底下 */
static void sv_clamp_card(struct svcard *c) {
    if (c->x + c->w > W - 24) {
        c->x = W - 24 - c->w;
    }
    if (c->x < 8) {
        c->x = 8;
    }
    if (c->y + c->h + 40 > H - TASKBAR - 12) {
        c->y = H - TASKBAR - 12 - c->h;
    }
    if (c->y < TB + 46) {
        c->y = TB + 46;
    }
}

/* 新卡片从左往右排，一行放不下就换行；拖过的按记录位置还原 */
static void sv_place(struct svcard *c, int idx) {
    int x, y;
    if (sv_pos_get(c->tid, &x, &y)) {
        c->x = x;
        c->y = y;
        sv_clamp_card(c); /* 屏幕缩放改过以后，记下的位置也要重新收进可视区 */
        return;
    }
    int bx = 40;
    int by = TB + 46;
    for (int i = 0; i < idx; i++) {
        int right = g_sv[i].x + g_sv[i].w + 30;
        if (right + c->w > W - 24) {
            int maxb = 0;
            for (int j = 0; j <= i; j++) {
                if (g_sv[j].y + g_sv[j].h > maxb) {
                    maxb = g_sv[j].y + g_sv[j].h;
                }
            }
            by = maxb + 40;
            bx = 40;
            break;
        }
        bx = right;
        by = g_sv[i].y;
    }
    c->x = bx;
    c->y = by;
    sv_clamp_card(c);
    sv_pos_set(c->tid, c->x, c->y);
}

static void draw_one_surface(int idx) {
    struct svcard *c = &g_sv[idx];
    if (c->tid < 0 || c->w <= 0 || c->h <= 0) {
        return;
    }
    int pad = 10;
    int bar = 30;
    int w = c->w;
    int h = c->rows > 0 ? c->rows : c->h;
    round_fill(c->x - pad, c->y - bar - pad, w + pad * 2, h + bar + pad * 2, 14, 0xF4F7FB);
    round_fill(c->x - pad, c->y - bar - pad, w + pad * 2, bar, 14, 0xE6EEF7);
    round_stroke(c->x - pad, c->y - bar - pad, w + pad * 2, h + bar + pad * 2, 14, 0xC6D4E3, 1);
    char num[16];
    char sz[16];
    char sz2[16];
    utoa10((unsigned)c->tid, num);
    utoa10((unsigned)c->w, sz);
    utoa10((unsigned)c->h, sz2);
    int ty = c->y - bar - pad + 7;
    int tx = draw_text(c->x, ty, "画布 任务 ", 0x30414F);
    tx = draw_text(tx, ty, num, 0x30414F);
    if (w + pad * 2 >= 250) {
        tx = draw_text(tx, ty, "  ", 0x30414F);
        tx = draw_text(tx, ty, sz, 0x30414F);
        tx = draw_text(tx, ty, "x", 0x30414F);
        tx = draw_text(tx, ty, sz2, 0x30414F);
        if (c->rows > 0 && c->rows < c->h) {
            char rn[16];
            char hn[16];
            utoa10((unsigned)c->rows, rn);
            utoa10((unsigned)c->h, hn);
            tx = draw_text(tx, ty, "  (只贴 ", 0x7A8896);
            tx = draw_text(tx, ty, rn, 0x7A8896);
            tx = draw_text(tx, ty, "/", 0x7A8896);
            tx = draw_text(tx, ty, hn, 0x7A8896);
            draw_text(tx, ty, "行)", 0x7A8896);
        }
    }
    /* 标题条右端两个钮：— 收进任务栏，× 关掉这块画布 */
    {
        int bw = 20;
        int byy = c->y - bar - pad + 5;
        int bx = c->x + c->w + pad - bw - 4;
        int mx = bx - (bw + 6);
        if (bx > tx + 6) {
            round_fill(bx, byy, bw, bw, 6, 0xE8B4B4);
            for (int k = 0; k < 9; k++) {
                fill_rect(bx + 6 + k, byy + 6 + k, 2, 2, 0xFFFFFF);
                fill_rect(bx + 13 - k, byy + 6 + k, 2, 2, 0xFFFFFF);
            }
        }
        if (mx > tx + 6) {
            round_fill(mx, byy, bw, bw, 6, 0xCBD8E6);
            fill_rect(mx + 5, byy + 9, 10, 2, 0x3E5163);
        }
    }
    /* 画布本体：程序画的像素原样贴，不跟桌面主题混 */
    unsigned *buf = sv_buf(idx, g_sv[idx].tid);
    if (c->rows > 0 && buf) {
        blit_surface_px(buf, c->w, c->rows, c->x, c->y);
    }
}

static void draw_surfaces(void) {
    int n = (int)sys_surface_list(g_svlist, (int)sizeof(g_svlist) - 1);
    if (n <= 0) {
        g_sv_n = 0;
        for (int i = 0; i < SV_MAX; i++) {
            g_sv[i].tid = -1;
        }
        sv_min_gc(0, 0);
        return;
    }
    g_svlist[n] = 0;
    int seen[SV_MAX];
    int nseen = 0;
    int used = 0;
    const char *p = g_svlist;
    while (*p && used < SV_MAX) {
        int tid, w, h;
        if (!sv_parse(p, &tid, &w, &h)) {
            break;
        }
        while (*p && *p != '\n') {
            p++;
        }
        if (*p == '\n') {
            p++;
        }
        if (w <= 0 || h <= 0 || w > SV_MAXW) {
            continue; /* 太宽的不贴（缓冲装不下一行） */
        }
        if (nseen < SV_MAX) {
            seen[nseen++] = tid;
        }
        if (sv_is_min(tid)) {
            continue; /* 收在任务栏里，不占桌面 */
        }
        struct svcard *c = &g_sv[used];
        c->tid = tid;
        c->w = w;
        c->h = h;
        if (c->tid != tid) {
            c->rows = 0; /* 换了任务才清行数，抓过的像素留着，免得隔帧闪黑 */
        }
        sv_place(c, used);
        used++;
    }
    /* 每两帧才抓一次像素：一块 300 KB，太勤会把桌面拖慢；
     * 位置先算，抓完再画，拖动的卡片当帧就能到位 */
    if (g_svdrag >= 0 || (g_sv_tick++ & 1) == 0) {
        for (int i = 0; i < used; i++) {
            unsigned *buf = sv_buf(i, g_sv[i].tid);
            if (!buf) {
                continue;
            }
            if (g_sv_shared[i] == g_sv[i].tid + 1) {
                g_sv[i].rows = g_sv[i].h; /* 共享映射，像素就在手边，不用再拷 */
                continue;
            }
            unsigned long long r = (unsigned long long)sys_surface_grab(g_sv[i].tid, buf, (int)(SV_BUF * 4u));
            int rows = (int)(r & 0xFFFF);
            int gw = (int)((r >> 16) & 0xFFFF);
            int gh = (int)((r >> 32) & 0xFFFF);
            if (rows > 0) {
                g_sv[i].rows = rows;
                if (gw > 0 && gw != g_sv[i].w) {
                    g_sv[i].w = gw; /* 内核说的宽才是真宽，行宽按它算 */
                }
                if (gh > 0 && gh != g_sv[i].h) {
                    g_sv[i].h = gh;
                }
            }
        }
    }
    for (int i = 0; i < used; i++) {
        draw_one_surface(i);
    }
    g_sv_n = used;
    sv_min_gc(seen, nseen);
}

/* 点 ×：把这张卡片关掉 —— 先 sys_kill 对应任务，杀不动（权限/已退出）就只在本端隐藏 */
static void sv_close_card(int idx) {
    struct svcard *c = &g_sv[idx];
    int tid = c->tid;
    if (tid >= 0) {
        (void)sys_kill(tid, 9);
    }
    for (int i = 0; i < SV_POSN; i++) {
        if (g_svpos[i][0] == tid + 1) {
            g_svpos[i][0] = 0;
        }
    }
    c->tid = -1;
    c->rows = 0;
    if (g_svdrag == idx) {
        g_svdrag = -1;
    }
    g_sv_tick = 0;
    pd_rect(c->x - 24, c->y - 48, c->x + c->w + 24, c->y + c->h + 24);
}

/* 任务栏上方的「收起来的画布」小胶囊：点一下放回桌面 */
#define SV_CHIP_W 168
#define SV_CHIP_H 26
#define SV_CHIP_GAP 8

static int sv_chip_x0(int n) {
    int tot = n * SV_CHIP_W + (n - 1) * SV_CHIP_GAP;
    int x = (W - tot) / 2;
    return x < 8 ? 8 : x;
}

static int sv_chip_y0(void) { return DOCK_Y() - SV_CHIP_H - 12; }

static int sv_chip_count(void) {
    int n = 0;
    for (int i = 0; i < SV_POSN; i++) {
        if (g_svmin[i]) {
            n++;
        }
    }
    return n;
}

static void draw_min_chips(void) {
    int n = sv_chip_count();
    if (n <= 0) {
        return;
    }
    int x = sv_chip_x0(n);
    int y = sv_chip_y0();
    int k = 0;
    for (int i = 0; i < SV_POSN; i++) {
        if (!g_svmin[i]) {
            continue;
        }
        int bx = x + k * (SV_CHIP_W + SV_CHIP_GAP);
        int hot = (g_svmin_hover == i);
        blend_round(bx, y + (hot ? -2 : 0), SV_CHIP_W, SV_CHIP_H, SV_CHIP_H / 2,
                    hot ? 0x1C3157u : 0x121F33u, hot ? 190 : 165);
        blend_round_stroke(bx, y + (hot ? -2 : 0), SV_CHIP_W, SV_CHIP_H, SV_CHIP_H / 2,
                           0x78AAFFu, hot ? 120 : 45, 1);
        char num[16];
        utoa10((unsigned)(g_svmin[i] - 1), num);
        int tx = bx + 12;
        int ty = y + (hot ? -2 : 0) + 5;
        tx = draw_text(tx, ty, "画布 ", 0xBDD2E6u);
        tx = draw_text(tx, ty, num, 0xEAF4FFu);
        if (g_svmin_w[i] > 0 && g_svmin_h[i] > 0) {
            char dim[24];
            int k2 = 0;
            utoa10((unsigned)g_svmin_w[i], dim);
            while (dim[k2]) {
                k2++;
            }
            dim[k2++] = 'x';
            char hh[16];
            utoa10((unsigned)g_svmin_h[i], hh);
            for (int q = 0; hh[q]; q++) {
                dim[k2++] = hh[q];
            }
            dim[k2] = 0;
            draw_text(tx + 6, ty, dim, 0x8FA6BCu);
        }
        /* 右端一个小 × ：不用先放回桌面，直接关掉任务 */
        {
            int dx = bx + SV_CHIP_W - 21;
            int dyy = y + (hot ? -2 : 0) + (SV_CHIP_H - 16) / 2;
            round_fill(dx, dyy, 16, 16, 8, 0xE8B4B4);
            for (int q = 0; q < 10; q++) {
                fill_rect(dx + 3 + q, dyy + 3 + q, 1, 1, 0xFFFFFF);
                fill_rect(dx + 12 - q, dyy + 3 + q, 1, 1, 0xFFFFFF);
            }
        }
        k++;
    }
}

/* 胶囊右端 22 px 是关闭区：返回槽位，命中不到返回 -1 */
static int sv_hit_chip_close(int x, int y) {
    int n = sv_chip_count();
    if (n <= 0) {
        return -1;
    }
    int x0 = sv_chip_x0(n);
    int y0 = sv_chip_y0();
    if (y < y0 - 4 || y > y0 + SV_CHIP_H + 2) {
        return -1;
    }
    for (int k = 0; k < n; k++) {
        int bx = x0 + k * (SV_CHIP_W + SV_CHIP_GAP);
        if (x >= bx + SV_CHIP_W - 22 && x < bx + SV_CHIP_W) {
            int idx = 0;
            for (int i = 0; i < SV_POSN; i++) {
                if (!g_svmin[i]) {
                    continue;
                }
                if (idx == k) {
                    return i;
                }
                idx++;
            }
        }
    }
    return -1;
}

static int sv_hit_chip(int x, int y) {
    int n = sv_chip_count();
    if (n <= 0) {
        return -1;
    }
    int x0 = sv_chip_x0(n);
    int y0 = sv_chip_y0();
    if (y < y0 - 4 || y > y0 + SV_CHIP_H + 2) {
        return -1;
    }
    for (int k = 0; k < n; k++) {
        int bx = x0 + k * (SV_CHIP_W + SV_CHIP_GAP);
        if (x >= bx && x < bx + SV_CHIP_W) {
            /* 找到第 k 个非空槽 */
            int idx = 0;
            for (int i = 0; i < SV_POSN; i++) {
                if (!g_svmin[i]) {
                    continue;
                }
                if (idx == k) {
                    return i;
                }
                idx++;
            }
        }
    }
    return -1;
}

static void sv_chip_hover(int x, int y) {
    int h = -1;
    int before = g_svmin_hover;
    int idx = sv_hit_chip(x, y);
    if (idx >= 0) {
        h = idx;
    }
    if (before != h) {
        g_svmin_hover = h;
        int n = sv_chip_count();
        if (n > 0) {
            int x0 = sv_chip_x0(n);
            pd_rect(x0 - 12, sv_chip_y0() - 12, x0 + n * (SV_CHIP_W + SV_CHIP_GAP) + 12,
                    sv_chip_y0() + SV_CHIP_H + 12);
        }
    }
}

static void sv_min_restore(int slot) {
    if (slot < 0 || slot >= SV_POSN || !g_svmin[slot]) {
        return;
    }
    int tid = g_svmin[slot] - 1;
    g_svmin[slot] = 0;
    g_svmin_w[slot] = 0;
    g_svmin_h[slot] = 0;
    g_svmin_hover = -1;
    sv_min_del(tid);
    g_sv_tick = 0;
    pd_rect(0, 0, W, H);
}

static int sv_hit_min(int x, int y) {
    for (int i = 0; i < g_sv_n; i++) {
        struct svcard *c = &g_sv[i];
        if (c->tid < 0) {
            continue;
        }
        /* — 在 × 左边 26 px，命中区同样放大一圈 */
        if (x >= c->x + c->w - 66 && x <= c->x + c->w - 14 &&
            y >= c->y - 44 && y <= c->y + 4) {
            return i;
        }
    }
    return -1;
}

static int sv_hit_close(int x, int y) {
    for (int i = 0; i < g_sv_n; i++) {
        struct svcard *c = &g_sv[i];
        if (c->tid < 0) {
            continue;
        }
        /* 按钮本身 20x20，命中区放到标题条右端一小块 —— 鼠标在 QEMU 里差几像素也点得中 */
        if (x >= c->x + c->w - 40 && x <= c->x + c->w + 24 &&
            y >= c->y - 44 && y <= c->y + 4) {
            return i;
        }
    }
    return -1;
}

/* 鼠标按下：点在某张卡片的标题条上就开始拖 */
static int sv_hit_title(int x, int y) {
    for (int i = 0; i < g_sv_n; i++) {
        struct svcard *c = &g_sv[i];
        if (x >= c->x - 10 && x <= c->x + c->w + 10 && y >= c->y - 40 && y < c->y - 4) {
            return i;
        }
    }
    return -1;
}

static void render(void) {
    if (g_cur_force >= 0 && --g_cur_hold <= 0) {
        g_cur_force = -1;
    }
    draw_wallpaper();
    /* 桌面层：核心在窗口下面，窗口是"浮在桌面上"的 */
    draw_core();
    for (int k = 0; k < NWIN; k++) {
        int i = order[k];
        struct win *wd = &wins[i];
        if (!wd->shown || wd->min) {
            continue;
        }
        /* b121：不在裁剪区里的窗口连排版都不做。终端一窗 80 行 × 100 字，
           以前每帧都白算一遍，这是打字发涩的主因。 */
        if (wd->x - 24 >= gcx1 || wd->x + wd->w + 24 <= gcx0 ||
            wd->y - 24 >= gcy1 || wd->y + wd->h + 24 <= gcy0) {
            continue;
        }
        draw_window_frame(&wins[i], focused_win() == i);
        if (i == WIN_TERM) {
            draw_terminal(&wins[i]);
        } else if (wins[i].kind == 2) {
            draw_app(&wins[i]);
        } else if (wins[i].kind == 3) {
            draw_files(&wins[i]);
        } else if (wins[i].kind == 4) {
            draw_setting(&wins[i]);
        } else if (wins[i].kind == 5) {
            draw_editor(&wins[i]);
        } else if (wins[i].kind == 6) {
            draw_tasks(&wins[i]);
        } else if (wins[i].kind == 7) {
            draw_apps(&wins[i]);
        } else {
            draw_syswin(&wins[i]);
        }
    }
    draw_surfaces(); /* 别人开的画布贴在最上面一层 */
    draw_topbar();
    draw_dock();
    draw_min_chips();
    draw_orbit();
    draw_ctxmenu();
    draw_power_menu();
    if (g_cal) {
        draw_calendar();
    }
    /* b119：应用窗口打字时的候选条，浮在 Dock 上方居中，不跟应用抢行缓冲 */
    if (g_ime_on && plen > 0 && app_focus_in() >= 0) {
        int iw = 340;
        if (iw > W - 80) {
            iw = W - 80;
        }
        int ix = (W - iw) / 2;
        draw_ime(ix, H - TASKBAR - 48, ix + iw, iw);
    }
    draw_cursor();
    blit();
}

/* ---------------- 交互 ---------------- */

static void open_term(void) {
    g_fresh_i = 0;
    g_fresh_t = sys_clock();
    wins[WIN_TERM].shown = 1;
    wins[WIN_TERM].min = 0;
    raise_win(WIN_TERM);
    g_menu = 0;
}

static void open_files(void) {
    g_fresh_i = 1;
    g_fresh_t = sys_clock();
    struct win *w = &wins[WIN_FILES];
    w->shown = 1;
    w->min = 0;
    w->maxed = 0;
    w->kind = 3;
    w->accent = 0x2F8F6Du;
    if (!w->w || w->w < 300) {
        w->x = 54;
        w->y = TB + 30;
        w->w = 780;
        w->h = 500;
        if (w->x + w->w > W - 16) w->x = W - 16 - w->w;
        if (w->y + w->h > H - TASKBAR - 16) w->h = H - TASKBAR - 16 - w->y;
    }
    {
        const char *t = "文件";
        int i = 0;
        while (t[i]) { w->title[i] = t[i]; i++; }
        w->title[i] = 0;
    }
    files_load();
    raise_win(WIN_FILES);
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
        open_files();
        break;
    case 2:
        open_sys();
        break;
    case 3:
        app_launch(WIN_APP1, "qbrowser.qe", "Quiddre 浏览器");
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
    int dy0 = DOCK_Y();

    /* 1.9.9：这里**不能**清 g_sv_down_tid。鼠标抖动会多送一次按下边缘，
       那一下就进了这里，把「按下时投给了哪块画布」抹掉，松手于是投不出去。
       只有点中画布内容区才重新记（下面 c->tid 那段），别的按下不动它。 */

    /* 0. 任务栏上方的画布胶囊：右端 × 直接关掉任务，其余部位点一下就放回桌面 */
    {
        int cx = sv_hit_chip_close(x, y);
        if (cx >= 0) {
            int tid = g_svmin[cx] - 1;
            sys_kill(tid, 9);
            g_svmin[cx] = 0;
            g_svmin_w[cx] = 0;
            g_svmin_h[cx] = 0;
            g_svmin_hover = -1;
            g_sv_tick = 0;
            sv_min_del(tid);
            pd_rect(0, 0, W, H);
            return;
        }
        int chip = sv_hit_chip(x, y);
        if (chip >= 0) {
            sv_min_restore(chip);
            return;
        }
    }

    /* 0. 日历面板最大：点在面板里就归它，点外面先收起再继续 */
    if (g_cal) {
        if (cal_click(x, y)) {
            return;
        }
        g_cal = 0;
    }
    /* 画布卡片：— 收进任务栏、× 关掉、标题条开始拖（浮层在窗口之上，先判它） */
    {
        int mi = sv_hit_min(x, y);
        if (mi >= 0) {
            int tid = g_sv[mi].tid;
            sv_min_add(tid, g_sv[mi].w, g_sv[mi].h);
            g_sv[mi].tid = -1;
            g_sv_n = 0; /* 下一帧重排，卡片就收起来了 */
            g_sv_tick = 0;
            pd_rect(0, 0, W, H);
            return;
        }
        int ci = sv_hit_close(x, y);
        if (ci >= 0) {
            sv_close_card(ci);
            return;
        }
        int hi = sv_hit_title(x, y);
        if (hi >= 0) {
            g_svdrag = hi;
            g_svdrag_dx = x - g_sv[hi].x;
            g_svdrag_dy = y - g_sv[hi].y;
            return;
        }
        /* 落在卡片内容区：把点击折成画布局部坐标，投给这块画布的主人 */
        for (int i = 0; i < g_sv_n; i++) {
            struct svcard *c = &g_sv[i];
            if (c->tid <= 0) {
                continue;
            }
            if (x >= c->x && x < c->x + c->w && y >= c->y && y < c->y + c->h) {
                sv_post(c->tid, 1, x - c->x, y - c->y);
                g_sv_down_tid = c->tid;
                g_sv_down_ox = c->x;
                g_sv_down_oy = c->y;
                return;
            }
        }
    }
    /* 顶栏右半段（时间/日期/表盘）是日历按钮 */
    if (y < TB && x >= W - 170) {
        g_cal = 1;
        cal_sync();
        g_power = 0;
        g_core_open = 0;
        g_ctx = 0;
        return;
    }

    /* 1. 桌面右键菜单优先：点在菜单里就选，点在外面就关掉 */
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

    /* 2. 电源菜单 */
    if (g_power) {
        int pw = 194, ph = 92;
        int px = W - pw - 44, py = H - 150 - ph;
        if (x >= px && x < px + pw && y >= py && y < py + ph) {
            int iy = y - py - 10;
            int idx = iy / 38;
            if (iy >= 0 && idx >= 0 && idx < 2) {
                g_power = 0;
                sys_power(idx == 0 ? 1 : 0);
            }
            return;
        }
        g_power = 0;
    }

    /* 3. 环状启动器 */
    if (g_core_open) {
        for (int i = 0; i < 8; i++) {
            int px, py;
            orbit_pos(i, &px, &py);
            int dx = x - px, dy = y - py;
            if (dx * dx + dy * dy <= 34 * 34) {
                int app = ORB_APP[i];
                g_core_open = 0;
                if (app == 0) {
                    open_term();
                } else if (app == 1) {
                    open_files();
                } else if (app == 2) {
                    app_launch(WIN_APP1, "qbrowser.qe", "Quiddre 浏览器");
                } else if (app == 3) {
                    open_set();
                } else if (app == 5) {
                    sys_power(0);
                } else if (app == 6) {
                    open_tasks();
                } else if (app == 7) {
                    open_edit("");
                } else {
                    open_apps();
                }
                return;
            }
        }
        {
            int dx = x - CORE_X(), dy = y - CORE_Y();
            if (dx * dx + dy * dy <= 44 * 44) {
                g_core_open = 0;
                return;
            }
        }
        g_core_open = 0;
        /* 点在别处就收起，继续按普通点击处理 */
    }

    /* 4. 核心球 */
    {
        int dx = x - CORE_X(), dy = y - CORE_Y();
        if (dx * dx + dy * dy <= 34 * 34) {
            g_core_open = !g_core_open;
            g_power = 0;
            return;
        }
    }

    /* 5. Dock */
    if (y >= dy0 - 10 && y < dy0 + DOCK_S() + 12) {
        for (int i = 0; i < DOCK_N; i++) {
            int bx = dock_btn_x(i);
            if (x >= bx && x < bx + DOCK_S()) {
                /* b117：双击打开。第一下已经把窗口开出来了，1.6 秒内的第二下
                   一律吞掉，不然会把刚开的窗口又切成最小化。 */
                unsigned long long t = sys_clock();
                if (g_fresh_i == i && t - g_fresh_t < 1600000000ull) {
                    g_fresh_i = -1;
                    g_dock_press = i;
                    return;
                }
                g_dock_press = i;
                if (i == 0) {
                    if (wins[WIN_TERM].shown && !wins[WIN_TERM].min && focused_win() == WIN_TERM) {
                        wins[WIN_TERM].min = 1;
                    } else {
                        open_term();
                    }
                } else if (i == 1) {
                    if (wins[WIN_FILES].shown && !wins[WIN_FILES].min && focused_win() == WIN_FILES) {
                        wins[WIN_FILES].min = 1;
                    } else {
                        open_files();
                    }
                } else if (i == 2) {
                    if (wins[WIN_APP1].shown) {
                        if (focused_win() == WIN_APP1 && !wins[WIN_APP1].min) {
                            wins[WIN_APP1].min = 1;
                        } else {
                            wins[WIN_APP1].min = 0;
                            raise_win(WIN_APP1);
                        }
                    } else {
                        app_launch(WIN_APP1, "qbrowser.qe", "Quiddre 浏览器");
                        g_fresh_i = 2;
                        g_fresh_t = sys_clock();
                    }
                } else if (i == 3) {
                    if (wins[WIN_SET].shown && !wins[WIN_SET].min && focused_win() == WIN_SET) {
                        wins[WIN_SET].min = 1;
                    } else {
                        open_set();
                    }
                } else if (i == 4) {
                    g_core_open = !g_core_open;
                } else {
                    g_power = !g_power;
                }
                return;
            }
        }
        return;
    }

    /* 6. 窗口：标题栏拖动 / 三端口 / 右下缩放 */
    for (int k = NWIN - 1; k >= 0; k--) {
        int i = order[k];
        struct win *w = &wins[i];
        if (!w->shown) {
            continue;
        }
        if (hit_title(w, x, y)) {
            raise_win(i);
            int bx = w->x + w->w - 26;
            if (x >= bx - 52 && x <= bx + 16 && y >= w->y + 6 && y <= w->y + 32) {
                if (x >= bx - 6) {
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
                } else if (x >= bx - 30) {
                    toggle_max(i);
                } else {
                    w->min = 1;
                }
                return;
            }
            g_drag = i + 1;
            drag_dx = x - w->x;
            drag_dy = y - w->y;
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
            {
                int e = 7;
                int bits = 0;
                if (x >= w->x + w->w - e) bits |= 1;
                if (x <= w->x + e) bits |= 4;
                if (y >= w->y + w->h - e) bits |= 2;
                if (y <= w->y + 38 + e && y >= w->y + 38) bits |= 8;
                if (bits && !w->maxed) {
                    raise_win(i);
                    g_rsz = i + 1;
                    g_rsz_dir = bits;
                    rsz_px = x;
                    rsz_py = y;
                    rsz_x0 = w->x;
                    rsz_y0 = w->y;
                    rsz_w0 = w->w;
                    rsz_h0 = w->h;
                    rsz_dx = w->w - (x - w->x);
                    rsz_dy = w->h - (y - w->y);
                    return;
                }
            }
            raise_win(i);
            if (w->kind == 3) {
                files_click(w, x, y);
            } else if (w->kind == 4) {
                set_click(w, x, y);
            } else if (w->kind == 5) {
                int sy = w->y + w->h - 46 + 6;
                if (x >= w->x + w->w - 104 && x <= w->x + w->w - 16 &&
                    y >= sy - 8 && y <= sy + 22) {
                    ed_save();
                }
            } else if (w->kind == 6) {
                tasks_click(w, x, y);
            } else if (w->kind == 7) {
                apps_click(w, x, y);
            }
            return;
        }
    }
}

/* 右键：桌面空白弹菜单，窗口上就是"抬到最前" */
static void handle_right(int x, int y) {
    g_power = 0;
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
    g_core_hover = -1;
    g_dock_hover = -1;
    g_ctx_hover = -1;
    g_power_hover = -1;
    g_core_hot = 0;

    if (g_ctx && cx >= g_ctx_x && cx < g_ctx_x + CTX_W && cy >= g_ctx_y &&
        cy < g_ctx_y + CTX_H) {
        int iy = cy - g_ctx_y - 7;
        int idx = iy / 34;
        if (iy >= 0 && idx >= 0 && idx < CTX_N) {
            g_ctx_hover = idx;
        }
    }

    if (g_power) {
        int pw = 194, ph = 92;
        int px = W - pw - 44, py = H - 150 - ph;
        if (cx >= px && cx < px + pw && cy >= py && cy < py + ph) {
            int iy = cy - py - 10;
            int idx = iy / 38;
            if (iy >= 0 && idx >= 0 && idx < 2) {
                g_power_hover = idx;
            }
        }
    }

    if (g_core_open) {
        for (int i = 0; i < 8; i++) {
            int px, py;
            orbit_pos(i, &px, &py);
            int dx = cx - px, dy = cy - py;
            if (dx * dx + dy * dy <= 36 * 36) {
                g_core_hover = i;
            }
        }
    }

    {
        int dx = cx - CORE_X(), dy = cy - CORE_Y();
        if (dx * dx + dy * dy <= 34 * 34) {
            g_core_hot = 1;
        }
    }

    if (cy >= DOCK_Y() - 10 && cy < DOCK_Y() + DOCK_S() + 12) {
        for (int i = 0; i < DOCK_N; i++) {
            int bx = dock_btn_x(i);
            if (cx >= bx && cx < bx + DOCK_S()) {
                g_dock_hover = i;
            }
        }
    }
}

/* ---------------- main ---------------- */

/* b131：开机自检。引导器命令行带 qk.selftest 时，桌面起来后自己把这四支
 * 自证程序依次跑一遍，每支的返回码和总账都打到终端（同时走串口），
 * 真机上不用键盘也能拿到回归结果。 */
static const char *g_st_names[4] = { "mtest", "cowtest", "fdtest", "extest" };
static int g_st_idx = -1;
static int g_st_pass;
static int g_st_fail;

static void st_start_next(void) {
    if (g_st_idx < 0 || g_st_idx >= 4) {
        return;
    }
    char b[64];
    int j = 0;
    const char *p = "自检 ";
    while (*p) {
        b[j++] = *p++;
    }
    char n[8];
    utoa10((unsigned)(g_st_idx + 1), n);
    for (int q = 0; n[q]; q++) {
        b[j++] = n[q];
    }
    b[j++] = '/';
    b[j++] = '4';
    b[j++] = ' ';
    const char *nm = g_st_names[g_st_idx];
    for (int q = 0; nm[q]; q++) {
        b[j++] = nm[q];
    }
    b[j++] = '.';
    b[j++] = '.';
    b[j++] = '.';
    b[j] = 0;
    term_out(b, term_cols() * FONT_W);
    printf("[dsk] 自检启动：%s\n", nm);
    cmd_run(nm);
}

int main(void) {
    struct screen_info si;
    if (sys_screen_map(&si) < 0) {
        puts("[dsk] no screen\n");
        return 1;
    }
    PW = si.w;
    PH = si.h;
    PT = si.pitch_px;
    OF = si.off_px;
    base = (unsigned *)(SCR_VA + (unsigned long)OF * 4);
    /* 先按 1:1 占位，画布按物理上限一次分够；真正的逻辑尺寸等读完配置再算
       （fsd 这会儿可能还没登记完，cfg_load 必须放在拿 admin key 之后） */
    W = PW;
    H = PH;
    cv = (unsigned *)sys_mmap((unsigned long)(PW * PH * 4 + 4096), 3);
    if (!cv) {
        puts("[dsk] no canvas\n");
        return 1;
    }

    {
        /* 问内核：显存是不是已经被显卡驱动接手了 */
        int di[6];   /* 内核写的是 int[6]，用 long 读会整段错位 */
        if (sys_disp_info(di) == 0) {
            g_hw = di[3];
            printf("[dsk] disp_info hw=%d %dx%d\n", di[3], di[0], di[1]);
        }
    }
    g_admin = (unsigned long)sys_fs_key();
    g_cfg_ok = cfg_load();
    if (PSC != 100 && PSC != 125 && PSC != 150) {
        PSC = 100;
    }
    W = (PW * 100) / PSC;
    H = (PH * 100) / PSC;
    if (W < 640) {
        W = 640;
    }
    if (H < 400) {
        H = 400;
    }
    printf("[dsk] scr %dx%d pt=%d of=%d sc=%d logical %dx%d\n", PW, PH, PT, OF, PSC, W, H);
    g_wall = (unsigned *)sys_mmap((unsigned long)(PW * PH * 4 + 4096), 3);
    gcx0 = 0;
    gcy0 = 0;
    gcx1 = W;
    gcy1 = H;

    for (int i = 0; i < NWIN; i++) {
        wins[i].shown = 0;
        wins[i].tid = -1;
        wins[i].tty = -1;
        wins[i].in = -1;
        wins[i].kind = 0;
        wins[i].buf = i;
    }
    wins[WIN_SYS].kind = 1;
    wins[WIN_APP1].kind = 2;
    wins[WIN_APP2].kind = 2;

    layout_term();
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

    wins[WIN_SYS].x = W - 392;
    wins[WIN_SYS].y = TB + 34;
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
    wins[WIN_SYS].shown = 0; /* b27：桌面先留干净，点 Dock 的 i 再开 */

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

    term_push("Quiddre VEK OS 0.3  ·  Quiddre Shell");
    term_push("内核 QK 0.3 (Foundation)，这一层只是 ring 3 的一个普通进程");
    term_push("点中间的核心或底部 Dock 打开程序，右键桌面看菜单");

    render();
    int dirty = 1;
    int rec[4];
    unsigned long last_clock = 0;
    prox_init();
    /* b131：自检开关来自引导器命令行（内核把它挂成环境变量） */
    if (getenv("QK_SELFTEST")) {
        g_st_idx = 0;
        g_st_pass = 0;
        g_st_fail = 0;
        printf("[dsk] 自检模式：命令行带了 qk.selftest\n");
        st_start_next();
    }
    while (!g_quit) {
        int changed = 0;
        /* b122：只敲字不动内容时，终端只刷输入行那一横条 */
        int tc0 = tcount;
        int ink_line = 0;
        int did_draw = 0;
        prox_poll();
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
            pd_win(WIN_TERM);
            /* b131：自检收账——一个程序一个程序往下推，最后打总账 */
            if (g_st_idx >= 0) {
                if (code == 0) {
                    g_st_pass++;
                } else {
                    g_st_fail++;
                }
                printf("[dsk] 自检结果：%s 返回码 %d\n", g_st_names[g_st_idx], code);
                g_st_idx++;
                if (g_st_idx < 4) {
                    st_start_next();
                } else {
                    g_st_idx = -1;
                    int all = g_st_pass;
                    printf("[dsk] 自检总账：%d/4 通过，%d 失败\n", all, g_st_fail);
                    char t[64];
                    int j2 = 0;
                    const char *p3 = "自检总账：";
                    while (*p3) {
                        t[j2++] = *p3++;
                    }
                    char n2[8];
                    utoa10((unsigned)all, n2);
                    for (int q = 0; n2[q]; q++) {
                        t[j2++] = n2[q];
                    }
                    t[j2++] = '/';
                    t[j2++] = '4';
                    const char *p4 = " 通过";
                    while (*p4) {
                        t[j2++] = *p4++;
                    }
                    t[j2] = 0;
                    term_push(t);
                    /* b132：自检模式跑完就自己关机，宿主机读串口日志判定 */
                    if (g_st_fail == 0) {
                        printf("[dsk] 自检结束，关机（退出码 0）\n");
                        sys_power(0);
                    } else {
                        printf("[dsk] 自检结束，留机待查（有失败）\n");
                    }
                }
            }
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
                pd_win(wi);
            }
        }

        /* b117：本轮默认只动光标。只要键盘、应用输出、点击、拖动、悬停、时钟
           任何一样变了，就退成全屏重画，绝不漏画。 */
        int only_cursor = 1;
        int ox0 = cx, oy0 = cy;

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
                pd_win(WIN_TERM);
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
                /* b44：焦点落在应用窗口上，键就归它。Alt+Tab 留给桌面自己。 */
                if (ch != 0x18) {
                    int afd = app_focus_in();
                    if (afd >= 0) {
                        if (ch == 0x1F) { /* Ctrl+Space 开关中文，应用里也得响应 */
                            g_ime_on = !g_ime_on;
                            g_ime = g_ime_on;
                            plen = 0;
                            pcn = 0;
                            pbuf[0] = 0;
                            changed = 1;
                            continue;
                        }
                        if (app_ime_feed(afd, ch)) {
                            changed = 1;
                            continue;
                        }
                        if (sys_write(afd, &ch, 1) == 1) {
                            changed = 1;
                        }
                        continue;
                    }
                }
                if (fedit && focused_win() == WIN_FILES) {
                    if (ch == 0x18) {
                        cycle_win();
                    } else if (ch == '\n' || ch == '\r') {
                        if (g_ime && plen > 0 && pcn > 0) {
                            ime_commit_buf(fnam, &fcur, 36, ppage * 9 < pcn ? ppage * 9 : 0);
                        } else {
                            files_rename_commit();
                        }
                    } else if (ch == 27) {
                        fedit = 0;
                        fnew = 0;
                        plen = 0;
                        pcn = 0;
                        pbuf[0] = 0;
                        ftip_set("已取消");
                    } else if (ch == 8 || ch == 127) {
                        if (plen > 0) {
                            plen--;
                            pbuf[plen] = 0;
                            ppage = 0;
                            py_lookup();
                        } else if (fcur > 0) {
                            fcur--;
                            while (fcur > 0 && ((unsigned char)fnam[fcur] & 0xC0) == 0x80) fcur--;
                            fnam[fcur] = 0;
                        }
                    } else if (g_ime && ch >= 'a' && ch <= 'z' && plen < 20) {
                        pbuf[plen++] = ch;
                        pbuf[plen] = 0;
                        ppage = 0;
                        py_lookup();
                    } else if (g_ime && ch == ' ') {
                        if (plen > 0 && pcn > 0) {
                            if (fnew) { fcur = 0; fnam[0] = 0; fnew = 0; }
                            ime_commit_buf(fnam, &fcur, 36, ppage * 9 < pcn ? ppage * 9 : 0);
                        } else if (plen > 0) {
                            for (int i = 0; i < plen && fcur < 36; i++) fnam[fcur++] = pbuf[i];
                            fnam[fcur] = 0;
                            plen = 0;
                            pbuf[0] = 0;
                        } else if (fcur < 36) {
                            fnam[fcur++] = ' ';
                            fnam[fcur] = 0;
                        }
                    } else if (g_ime && ch >= '1' && ch <= '9' && pcn > 0) {
                        int k = ppage * 9 + (ch - '1');
                        if (k < pcn) {
                            if (fnew) { fcur = 0; fnam[0] = 0; fnew = 0; }
                            ime_commit_buf(fnam, &fcur, 36, k);
                        }
                    } else if (g_ime && (ch == 0x11 || ch == 0x12) && pcn > 0) {
                        int pages = (pcn + 8) / 9;
                        if (pages > 1) ppage = (ppage + (ch == 0x11 ? 1 : pages - 1)) % pages;
                    } else if (ch >= 32 && ch < 127 && fcur < 36) {
                        if (fnew) {
                            fcur = 0;
                            fnam[0] = 0;
                            fnew = 0;
                        }
                        fnam[fcur++] = ch;
                        fnam[fcur] = 0;
                    }
                    /* b122：这个分支一直是 continue 走的，漏了 changed，
                       在文件管理器里改名打不出字来（屏幕等别的事件才刷） */
                    changed = 1;
                    continue;
                }
                if (focused_win() == WIN_EDIT) {
                    if (ch == 0x18) {
                        cycle_win();
                    } else if (ch == 27) {
                        plen = 0;
                        pcn = 0;
                        pbuf[0] = 0;
                        wins[WIN_EDIT].shown = 0;
                    } else if (ch == '\n' || ch == '\r') {
                        if (g_ime && plen > 0 && pcn > 0) {
                            ime_commit_buf(ed_buf, &ed_len, 4000, ppage * 9 < pcn ? ppage * 9 : 0);
                            ed_dirty = 1;
                        } else if (plen > 0) {
                            for (int i = 0; i < plen && ed_len < 3999; i++) ed_buf[ed_len++] = pbuf[i];
                            ed_buf[ed_len] = 0;
                            plen = 0;
                            pbuf[0] = 0;
                            ed_dirty = 1;
                        } else if (ed_len < 3999) {
                            ed_buf[ed_len++] = '\n';
                            ed_buf[ed_len] = 0;
                            ed_cur = ed_len;
                            ed_dirty = 1;
                        }
                    } else if (ch == 8 || ch == 127) {
                        if (plen > 0) {
                            plen--;
                            pbuf[plen] = 0;
                            ppage = 0;
                            py_lookup();
                        } else if (ed_len > 0) {
                            ed_len--;
                            while (ed_len > 0 && ((unsigned char)ed_buf[ed_len] & 0xC0) == 0x80) ed_len--;
                            ed_buf[ed_len] = 0;
                            ed_cur = ed_len;
                            ed_dirty = 1;
                        }
                    } else if (g_ime && ch >= 'a' && ch <= 'z' && plen < 20) {
                        pbuf[plen++] = ch;
                        pbuf[plen] = 0;
                        ppage = 0;
                        py_lookup();
                    } else if (g_ime && ch == ' ') {
                        if (plen > 0 && pcn > 0) {
                            ime_commit_buf(ed_buf, &ed_len, 4000, ppage * 9 < pcn ? ppage * 9 : 0);
                            ed_dirty = 1;
                        } else if (plen > 0) {
                            for (int i = 0; i < plen && ed_len < 3999; i++) ed_buf[ed_len++] = pbuf[i];
                            ed_buf[ed_len] = 0;
                            plen = 0;
                            pbuf[0] = 0;
                            ed_dirty = 1;
                        } else if (ed_len < 3999) {
                            ed_buf[ed_len++] = ' ';
                            ed_buf[ed_len] = 0;
                            ed_dirty = 1;
                        }
                    } else if (g_ime && ch >= '1' && ch <= '9' && pcn > 0) {
                        int k = ppage * 9 + (ch - '1');
                        if (k < pcn) {
                            ime_commit_buf(ed_buf, &ed_len, 4000, k);
                            ed_dirty = 1;
                        }
                    } else if (g_ime && (ch == 0x11 || ch == 0x12) && pcn > 0) {
                        int pages = (pcn + 8) / 9;
                        if (pages > 1) ppage = (ppage + (ch == 0x11 ? 1 : pages - 1)) % pages;
                    } else if (ch >= 32 && ch < 127 && ed_len < 3999) {
                        ed_buf[ed_len++] = ch;
                        ed_buf[ed_len] = 0;
                        ed_cur = ed_len;
                        ed_dirty = 1;
                    }
                    /* b122：同上，编辑器里打字以前根本不触发重画 */
                    changed = 1;
                    continue;
                }
                if (ch == 0x18) {
                    cycle_win();
                } else if (ch == 0x1F) {
                    g_ime_on = !g_ime_on;
                    g_ime = g_ime_on;
                    plen = 0;
                    pcn = 0;
                    pbuf[0] = 0;
                } else if (ch == '\n' || ch == '\r') {
                    if (plen > 0) {
                        plen = 0;
                        pcn = 0;
                        pbuf[0] = 0;
                    }
                    run_line();
                } else if (ch == 27) {
                    plen = 0;
                    pcn = 0;
                    pbuf[0] = 0;
                } else if (ch == 8 || ch == 127) {
                    if (plen > 0) {
                        plen--;
                        pbuf[plen] = 0;
                        ppage = 0;
                        py_lookup();
                    } else {
                        tinput_back();
                    }
                } else if ((ch == 0x11 || ch == 0x12) && g_ime && pcn > 0) {
                    int pages = (pcn + 8) / 9;
                    if (pages > 1) {
                        ppage = (ppage + (ch == 0x11 ? 1 : pages - 1)) % pages;
                    }
                } else if (g_ime && ch == ' ') {
                    if (plen > 0 && pcn > 0) {
                        ime_commit(ppage * 9 < pcn ? ppage * 9 : 0);
                    } else if (plen > 0) {
                        /* 没有候选就把拼音原样落上去，别吞键 */
                        for (int i = 0; i < plen && tlen < 86; i++) tinput[tlen++] = pbuf[i];
                        tinput[tlen] = 0;
                        plen = 0;
                        pbuf[0] = 0;
                    } else if (tlen < 86) {
                        tinput[tlen++] = ' ';
                        tinput[tlen] = 0;
                    }
                } else if (g_ime && ch >= '1' && ch <= '9' && pcn > 0) {
                    int k = ppage * 9 + (ch - '1');
                    if (k < pcn) {
                        ime_commit(k);
                    }
                } else if (g_ime && ch >= 'A' && ch <= 'Z' && tlen < 86) {
                    /* 中文态按住 Shift 打字 = 走 ASCII，终端命令不用切输入法 */
                    tinput[tlen++] = (char)(ch - 'A' + 'a');
                    tinput[tlen] = 0;
                } else if (g_ime && ch >= 'a' && ch <= 'z' && plen >= 20) {
                    /* 拼音缓冲满了就丢掉这个键，别把它漏进命令行 */
                } else if (g_ime && ch >= 'a' && ch <= 'z') {
                    pbuf[plen++] = ch;
                    pbuf[plen] = 0;
                    ppage = 0;
                    py_lookup();
                } else if (ch >= 32 && ch < 127 && tlen < 86) {
                    tinput[tlen++] = ch;
                    tinput[tlen] = 0;
                }
                /* b122：走到底的都是命令行这一路的输入，先当"只动输入行"，
                   真往屏幕上推了新行（tcount 变了）再由下面自动降级 */
                ink_line = 1;
                changed = 1;
            }
        }

        /* 鼠标：一批事件里可能有"按下"又有"抬起"。
           以前只看最后一条，重绘慢的那一下就把整次点击吞了——
           双击、点按钮偶发失灵就是这么来的。现在逐条看边沿。 */
        if (changed || dirty) {
            /* b121：这些变化通常只影响焦点窗口，别整屏重画。
               b122：终端里敲字连整个窗口都不用刷——输入行 + 候选条就占
               窗口底下那一横条，把这条刷了像素就是对。 */
            int fw = focused_win();
            if (ink_line && tc0 == tcount && fw == WIN_TERM &&
                wins[WIN_TERM].shown && !wins[WIN_TERM].min) {
                struct win *tw = &wins[WIN_TERM];
                int b0 = tw->y + tw->h - 96;
                if (b0 < 0) {
                    b0 = 0;
                }
                pd_rect(tw->x + 1, b0, tw->x + tw->w, tw->y + tw->h + 4);
            } else if (fw >= 0 && fw < NWIN && wins[fw].shown && !wins[fw].min) {
                pd_win(fw);
            } else {
                pd_all();
            }
            if (g_ime_on && plen > 0) {
                int iw = 340;
                if (iw > W - 80) {
                    iw = W - 80;
                }
                int ix = (W - iw) / 2;
                pd_rect(ix - 20, H - TASKBAR - 58, ix + iw + 20, H - TASKBAR - 18);
            }
            only_cursor = 0;
        }
        int press_edge = 0, right_edge = 0, release_edge = 0;
        int epx = cx, epy = cy;
        int rpx = cx, rpy = cy;
        static int mv_last_x = -1, mv_last_y = -1;
        if (mfd >= 0) {
            for (;;) {
                int n = (int)sys_read(mfd, rec, sizeof(rec));
                if (n < 16) {
                    break;
                }
                if (rec[0] == 3) {
                    /* 滚轮：给应用发一个四字节小包；坐标同样要折算成逻辑 */
                    int wpx = (rec[2] * 100) / PSC;
                    int wpy = (rec[3] * 100) / PSC;
                    /* 1.9.10：滚轮落在画布卡片里，先投给这块画布（kind 4，x=方向 1 上 2 下） */
                    {
                        int wheeldir = (rec[1] > 0) ? 1 : 2;
                        int hit = 0;
                        for (int i = 0; i < g_sv_n; i++) {
                            struct svcard *wc = &g_sv[i];
                            if (wc->tid <= 0) {
                                continue;
                            }
                            if (wpx >= wc->x && wpx < wc->x + wc->w &&
                                wpy >= wc->y && wpy < wc->y + wc->h) {
                                sv_post(wc->tid, 4, wheeldir, 0);
                                changed = 1;
                                hit = 1;
                                break;
                            }
                        }
                        if (hit) {
                            continue;
                        }
                    }
                    int afd = app_focus_in();
                    if (afd >= 0 &&
                        app_hit(app_focus(), wpx, wpy)) {
                        char wb[4];
                        wb[0] = 0x03;
                        wb[1] = (char)(rec[1] & 0xFF);
                        wb[2] = (char)(rec[1] >> 8);
                        wb[3] = 0;
                        if (sys_write(afd, wb, 4) == 4) {
                            changed = 1;
                        }
                    }
                    continue;
                }
                if (rec[0] == 2) {
                    int nb = rec[3] & 7;
                    /* 内核报的是物理像素，桌面画在逻辑坐标上，先折算再进命中测试 */
                    int ptx = (rec[1] * 100) / PSC;
                    int pty = (rec[2] * 100) / PSC;
                    if (ptx < 0) ptx = 0;
                    if (pty < 0) pty = 0;
                    if (ptx >= W) ptx = W - 1;
                    if (pty >= H) pty = H - 1;
                    if ((nb & 1) && !(cbtn & 1)) {
                        press_edge = 1;
                        epx = ptx;
                        epy = pty;
                    }
                    if ((nb & 6) && !(cbtn & 6)) {
                        right_edge = 1;
                        epx = ptx;
                        epy = pty;
                    }
                    /* 1.9.9：左键抬起，若按下时落在画布内容区，投 kind 2 松手 */
                    if (!(nb & 1) && (cbtn & 1)) {
                        release_edge = 1;
                        rpx = ptx;
                        rpy = pty;
                    }
                    /* 1.9.9：按住左键在画布里划，投 kind 3 拖动（挪了才投） */
                    if ((nb & 1) && g_sv_down_tid > 0 &&
                        (ptx != mv_last_x || pty != mv_last_y)) {
                        sv_post(g_sv_down_tid, 3, ptx - g_sv_down_ox,
                                     pty - g_sv_down_oy);
                        mv_last_x = ptx;
                        mv_last_y = pty;
                    }
                    if (!(nb & 1)) {
                        mv_last_x = -1;
                        mv_last_y = -1;
                    }
                    cx = ptx;
                    cy = pty;
                    cbtn = nb;
                    changed = 1;
                }
            }
        }

        if (press_edge) {
            int afd = app_focus_in();
            int aw = app_focus();
            if (afd >= 0 && app_hit(aw, epx, epy)) {
                /* 点在应用窗口里：这一次按下归应用，桌面不当成点图标/点按钮 */
                char mb[6];
                mb[0] = 0x02;
                mb[1] = (char)(epx & 0xFF);
                mb[2] = (char)(epx >> 8);
                mb[3] = (char)(epy & 0xFF);
                mb[4] = (char)(epy >> 8);
                mb[5] = 1;
                if (sys_write(afd, mb, 6) == 6) {
                    changed = 1;
                }
            } else {
                handle_click(epx, epy);
                changed = 1;
            }
        }
        if (right_edge) {
            int afd = app_focus_in();
            int aw = app_focus();
            if (afd >= 0 && app_hit(aw, epx, epy)) {
                char mb[6];
                mb[0] = 0x02;
                mb[1] = (char)(epx & 0xFF);
                mb[2] = (char)(epx >> 8);
                mb[3] = (char)(epy & 0xFF);
                mb[4] = (char)(epy >> 8);
                mb[5] = 2;
                if (sys_write(afd, mb, 6) == 6) {
                    changed = 1;
                }
            } else {
                handle_right(epx, epy);
                changed = 1;
            }
        }
        if (release_edge) {
            if (g_sv_down_tid > 0) {
                sv_post(g_sv_down_tid, 2, rpx - g_sv_down_ox, rpy - g_sv_down_oy);
                g_sv_down_tid = 0;
            }
            only_cursor = 0;
        }
        if (press_edge || right_edge) {
            only_cursor = 0;
        }
        if (g_drag && (cbtn & 1)) {
            struct win *w = &wins[g_drag - 1];
            int mo_x = w->x, mo_y = w->y, mo_w = w->w, mo_h = w->h; /* b122：拖动前的位置 */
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
            /* b122：拖窗口就是"旧的这块补回来、新的这块画上去"，
               不必把 1280x800 整个重排一遍 */
            pd_rect(mo_x - 24, mo_y - 24, mo_x + mo_w + 24, mo_y + mo_h + 24);
            pd_rect(w->x - 24, w->y - 24, w->x + w->w + 24, w->y + w->h + 24);
            changed = 1;
        }
        if (g_rsz && (cbtn & 1)) {
            struct win *w = &wins[g_rsz - 1];
            int mo_x = w->x, mo_y = w->y, mo_w = w->w, mo_h = w->h; /* b122：缩放前的框 */
            int dx = cx - rsz_px;
            int dy = cy - rsz_py;
            int nx = rsz_x0, ny = rsz_y0, nw = rsz_w0, nh = rsz_h0;
            if (g_rsz_dir & 1) nw = rsz_w0 + dx;
            if (g_rsz_dir & 4) { nw = rsz_w0 - dx; nx = rsz_x0 + dx; }
            if (g_rsz_dir & 2) nh = rsz_h0 + dy;
            if (g_rsz_dir & 8) { nh = rsz_h0 - dy; ny = rsz_y0 + dy; }
            if (nw < 260) {
                if (g_rsz_dir & 4) nx = rsz_x0 + rsz_w0 - 260;
                nw = 260;
            }
            if (nh < 170) {
                if (g_rsz_dir & 8) ny = rsz_y0 + rsz_h0 - 170;
                nh = 170;
            }
            if (nx + nw > W - 4) nw = W - 4 - nx;
            if (ny + nh > H - TASKBAR - 4) nh = H - TASKBAR - 4 - ny;
            if (nx < 4) { nw += nx - 4; nx = 4; if (nw < 260) nw = 260; }
            if (ny < TB + 4) { nh += ny - (TB + 4); ny = TB + 4; if (nh < 170) nh = 170; }
            w->x = nx;
            w->y = ny;
            w->w = nw;
            w->h = nh;
            w->maxed = 0;
            pd_rect(mo_x - 24, mo_y - 24, mo_x + mo_w + 24, mo_y + mo_h + 24);
            pd_rect(w->x - 24, w->y - 24, w->x + w->w + 24, w->y + w->h + 24);
            changed = 1;
        }
        if (g_svdrag >= 0 && (cbtn & 1)) {
            struct svcard *c = &g_sv[g_svdrag];
            int ox = c->x, oy = c->y;
            c->x = cx - g_svdrag_dx;
            c->y = cy - g_svdrag_dy;
            if (c->x < 8) {
                c->x = 8;
            }
            if (c->x > W - 80) {
                c->x = W - 80;
            }
            if (c->y < TB + 46) {
                c->y = TB + 46;
            }
            if (c->y > H - TASKBAR - 40) {
                c->y = H - TASKBAR - 40;
            }
            sv_pos_set(c->tid, c->x, c->y);
            pd_rect(ox - 24, oy - 48, ox + c->w + 24, oy + c->h + 24);
            pd_rect(c->x - 24, c->y - 48, c->x + c->w + 24, c->y + c->h + 24);
            (void)ox;
            (void)oy;
            changed = 1;
        }
        if (!(cbtn & 1)) {
            g_drag = 0;
            g_rsz = 0;
            if (g_svdrag >= 0) {
                g_sv_tick = 0; /* 松手后下一帧立刻重抓，拖到的位置不会留旧像素 */
                int sx = g_sv[g_svdrag].x, sy = g_sv[g_svdrag].y;
                pd_rect(sx - 24, sy - 48, sx + g_sv[g_svdrag].w + 24, sy + g_sv[g_svdrag].h + 24);
            }
            g_svdrag = -1;
        }
        if (g_drag || g_rsz || g_svdrag >= 0) {
            only_cursor = 0;
        }
        prev_btn = cbtn;

        int hov_core = g_core_hover, hov_dock = g_dock_hover, hov_ctx = g_ctx_hover;
        int hov_hot = g_core_hot, hov_pw = g_power_hover;
        update_hover();
        if (hov_core != g_core_hover || hov_dock != g_dock_hover || hov_ctx != g_ctx_hover ||
            hov_hot != g_core_hot || hov_pw != g_power_hover) {
            changed = 1;
            only_cursor = 0;
        }

        /* 时间走字 */
        unsigned long now = sys_clock() / 1000000000ull;
        if (now != last_clock) {
            last_clock = now;
            g_clock = (unsigned)now;
            changed = 1; /* 时钟走一格就得重画，不然顶栏时间停在开机那一刻 */
            pd_rect(W - 220, 0, W, TB + 10);
            only_cursor = 0;
        }

        /* 盘探测比桌面启动慢的时候，配置会在开机后几百毫秒才读得到。
           这里补读一次，读到了就立刻换档、整屏重排。 */
        if (!g_cfg_ok) {
            static int retry;
            if (++retry >= 8) {
                retry = 0;
                int rr = cfg_load();
                if (rr > 0) {
                    g_cfg_ok = 1;
                    if (PSC != 100) {
                        apply_scale();
                        layout_term();
                    }
                    changed = 1;
                    only_cursor = 0;
                }
            }
        }

        if (changed || dirty) {
            /* b122：这一帧如果光标也挪了，光标新旧两块也得进脏区，
               否则局部重画会把人家的残影留在屏幕上 */
            if (cx != ox0 || cy != oy0) {
                pd_rect(cx - 20, cy - 22, cx + 42, cy + 42);
                pd_rect(ox0 - 20, oy0 - 22, ox0 + 42, oy0 + 42);
            }
            int bx0 = 0, by0 = 0, bx1 = 0, by1 = 0;
            int pd_ok = pd_bounds(&bx0, &by0, &bx1, &by1);
            if (pd_ok) {
                /* b122：这里以前有个致命的覆盖——pd_bounds 好不容易算出局部
                   区域，下面那句"没走光标路径就整屏"又把它盖回全屏，于是
                   局部重画从来没真生效过（数字上还看着像是快了一倍，其实
                   量的是同一件事）。现在局部成功就直接用这块，不再动它。 */
                gcx0 = bx0;
                gcy0 = by0;
                gcx1 = bx1;
                gcy1 = by1;
                only_cursor = 0;
            } else {
                if (only_cursor) {
                    /* 只把光标旧位置和新位置两小块重画一遍。
                       b122：光标不是从落点向右下长 34x38 的一个方块——彗星尾羽、
                       I 形光标上方那颗蓝点、帮助形态的环都长在落点之外，
                       以前上面的部分全被切在裁剪区外面，鼠标划过就留下一串残影。 */
                    int x0 = (ox0 < cx ? ox0 : cx) - 20;
                    int y0 = (oy0 < cy ? oy0 : cy) - 22;
                    int x1 = (ox0 > cx ? ox0 : cx) + 42;
                    int y1 = (oy0 > cy ? oy0 : cy) + 42;
                    if (x0 < 0) { x0 = 0; }
                    if (y0 < 0) { y0 = 0; }
                    if (x1 > W) { x1 = W; }
                    if (y1 > H) { y1 = H; }
                    if (x1 > x0 && y1 > y0) {
                        gcx0 = x0;
                        gcy0 = y0;
                        gcx1 = x1;
                        gcy1 = y1;
                    } else {
                        only_cursor = 0;
                    }
                }
                if (!only_cursor) {
                    gcx0 = 0;
                    gcy0 = 0;
                    gcx1 = W;
                    gcy1 = H;
                }
            }
            /* 1.9.9：桌面上一块画布在的时候，别走「只重画光标两小块」的省劲。
               画布里的像素是程序自己写进那块缓冲的，dsk 不知道它脏了；
               只有整屏重绘才把新画的东西贴上屏。 */
            if (only_cursor && g_sv_n > 0) {
                only_cursor = 0;
            }
            unsigned long long rt0 = sys_clock();
            render();
            did_draw = 1;
            unsigned long long rt1 = sys_clock();
            st_frames++;
            if (pd_ok) {
                st_part++;
                st_sp_ns += rt1 - rt0;
            } else {
                st_full++;
                st_sf_ns += rt1 - rt0;
            }
            if (st_since == 0) {
                st_since = rt1;
            } else if (rt1 - st_since >= 2000000000ull) {
                unsigned long long el = rt1 - st_since;
                int fps = (int)((unsigned long long)st_frames * 1000000000ull / el);
                int fa = st_full ? (int)(st_sf_ns / st_full / 1000ull) : 0;
                int pa = st_part ? (int)(st_sp_ns / st_part / 1000ull) : 0;
                g_fps = fps;
                g_render_us = st_frames ? (int)((st_sf_ns + st_sp_ns) / st_frames / 1000ull) : 0;
                printf("[dsk] fps=%d full=%d(%dus) part=%d(%dus)\n", fps, st_full, fa, st_part, pa);
                st_since = rt1;
                st_sf_ns = 0;
                st_sp_ns = 0;
                st_frames = 0;
                st_full = 0;
                st_part = 0;
            }
            dirty = 0;
            pd_clear();
        }
        /* b122：刚画过帧说明人正在动它，少睡一点把延迟让出来；闲着就多睡省电 */
        sys_sleep(did_draw ? 4 : 12);
    }
    return 0;
}

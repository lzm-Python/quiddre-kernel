/* MONO 第二阶段样本：真窗口 + 消息循环（Windows x64 / MSVC ABI，无 CRT）
 *
 * 这个文件由 tools/winpe/build.sh 用 clang --target=x86_64-pc-windows-msvc 编，
 * lld-link 链成 window.exe（/subsystem:windows /entry:start）。
 * 它干的事和任何 Win32 图形程序一样：
 *   RegisterClassA -> CreateWindowExA -> ShowWindow -> GetMessageA 循环
 *   -> DispatchMessageA -> 自己的 WndProc 处理 WM_PAINT / WM_LBUTTONDOWN
 *
 * 画字走 GDI 极小集（GetDC / TextOutA / SetTextColor / FillRect），
 * 坐标都是客户区坐标——MONO 那边已经把画布顶部 26 行的标题条让出来了。
 */
typedef unsigned UINT;
typedef unsigned long long WPARAM;
typedef long long LPARAM;
typedef long long LRESULT;

__declspec(dllimport) int RegisterClassA(void *wc);
__declspec(dllimport) void *CreateWindowExA(unsigned ex, const char *cls, const char *title,
                                            unsigned style, int x, int y, int w, int h,
                                            void *parent, void *menu, void *inst, void *param);
__declspec(dllimport) int ShowWindow(void *hwnd, int cmd);
__declspec(dllimport) int UpdateWindow(void *hwnd);
__declspec(dllimport) int GetMessageA(void *msg, void *hwnd, unsigned lo, unsigned hi);
__declspec(dllimport) int TranslateMessage(void *msg);
__declspec(dllimport) LRESULT DispatchMessageA(void *msg);
__declspec(dllimport) LRESULT DefWindowProcA(void *hwnd, UINT msg, WPARAM wp, LPARAM lp);
__declspec(dllimport) void PostQuitMessage(int code);
__declspec(dllimport) void *GetDC(void *hwnd);
__declspec(dllimport) int ReleaseDC(void *hwnd, void *dc);
__declspec(dllimport) int TextOutA(void *dc, int x, int y, const char *s, int n);
__declspec(dllimport) unsigned SetTextColor(void *dc, unsigned c);
__declspec(dllimport) void *CreateSolidBrush(unsigned c);
__declspec(dllimport) int FillRect(void *dc, const void *rc, void *br);
__declspec(dllimport) int InvalidateRect(void *hwnd, const void *rc, int erase);
__declspec(dllimport) int GetClientRect(void *hwnd, void *rc);

typedef struct { int left, top, right, bottom; } RECT;   /* 真 Win32 的 RECT 是 32 位 LONG */
typedef struct {
    void *hwnd;
    UINT msg;
    int pad;
    WPARAM wp;
    LPARAM lp;
    UINT time;
    int pad2;
    int px, py;
} MSG;
typedef struct {
    UINT style;
    int pad;
    void *proc;          /* WNDPROC 在 x64 上偏移 8，MONO 就是从这里取的 */
    int cls_extra, wnd_extra;
    void *inst, *icon, *cursor, *bg, *menu;
    const char *cls;
} WC;

static int g_clicks;
static char g_line[40];

static int slen(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

static void num2str(int v, char *o) {
    char t[16];
    int i = 0;
    if (v == 0) t[i++] = '0';
    while (v > 0) { t[i++] = (char)('0' + v % 10); v /= 10; }
    int k = 0;
    while (i > 0) o[k++] = t[--i];
    o[k] = 0;
}

static void build_line(void) {
    const char *p = "clicks: ";
    int i = 0;
    while (p[i]) { g_line[i] = p[i]; i++; }
    g_line[i] = 0;
    num2str(g_clicks, g_line + i);
}

static LRESULT WndProc(void *hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == 0x000F) {                       /* WM_PAINT */
        void *dc = GetDC(hwnd);
        const char *t1 = "Quiddre VEK OS 0.3 / MONO user32";
        const char *t2 = "this is a real PE: clang + lld-link";
        SetTextColor(dc, 0x1F2430);
        TextOutA(dc, 14, 12, t1, slen(t1));
        SetTextColor(dc, 0x5A6672);
        TextOutA(dc, 14, 32, t2, slen(t2));
        RECT r;
        r.left = 14; r.top = 62; r.right = 158; r.bottom = 100;
        void *br = CreateSolidBrush(0xDCE6F8);
        FillRect(dc, &r, br);
        RECT b;
        b.left = 14; b.top = 62; b.right = 16; b.bottom = 100;
        void *edge = CreateSolidBrush(0x2F6FE0);
        FillRect(dc, &b, edge);
        SetTextColor(dc, 0x1550C8);
        TextOutA(dc, 30, 74, "CLICK ME", 8);
        SetTextColor(dc, 0x1F2430);
        TextOutA(dc, 14, 116, g_line, slen(g_line));
        ReleaseDC(hwnd, dc);
        return 0;
    }
    if (msg == 0x0201) {                       /* WM_LBUTTONDOWN */
        int x = (int)(lp & 0xFFFF);
        int y = (int)((lp >> 16) & 0xFFFF);
        /* 点在按钮上才计数，别的地方只当没点到 */
        if (x >= 14 && x < 158 && y >= 62 && y < 100) {
            g_clicks++;
            build_line();
            InvalidateRect(hwnd, 0, 1);         /* 要 MONO 再来一条 WM_PAINT */
        }
        return 0;
    }
    if (msg == 0x0010) {                       /* WM_CLOSE */
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcA(hwnd, msg, wp, lp);
}

void start(void) {
    g_clicks = 0;
    build_line();
    WC wc;
    char *p = (char *)&wc;
    for (unsigned i = 0; i < sizeof(wc); i++) p[i] = 0;
    wc.proc = (void *)WndProc;
    RegisterClassA(&wc);
    void *h = CreateWindowExA(0, "MonoWindow", "MONO window demo", 0,
                              32, 32, 460, 300, 0, 0, 0, 0);
    if (!h) {
        return;
    }
    ShowWindow(h, 1);
    UpdateWindow(h);
    MSG m;
    while (GetMessageA(&m, 0, 0, 0)) {
        TranslateMessage(&m);
        DispatchMessageA(&m);
    }
}

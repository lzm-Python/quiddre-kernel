/* 造 user32.dll / gdi32.dll 的导入库用的空壳；真正实现在 mono.c 的桩表里。
 * b169：窗口程序 window.exe 静态导入这些名字，lld-link 必须在这里找到导出。
 */
typedef unsigned long long u64;
__declspec(dllexport) int RegisterClassA(void *wc) { (void)wc; return 1; }
__declspec(dllexport) void *CreateWindowExA(unsigned ex, const char *cls, const char *title,
                                            unsigned style, int x, int y, int w, int h,
                                            void *p, void *m, void *i, void *pa) {
    (void)ex; (void)cls; (void)title; (void)style; (void)x; (void)y; (void)w; (void)h;
    (void)p; (void)m; (void)i; (void)pa; return (void *)1;
}
__declspec(dllexport) int ShowWindow(void *h, int c) { (void)h; (void)c; return 1; }
__declspec(dllexport) int UpdateWindow(void *h) { (void)h; return 1; }
__declspec(dllexport) int GetMessageA(void *m, void *h, unsigned lo, unsigned hi) {
    (void)m; (void)h; (void)lo; (void)hi; return 0;
}
__declspec(dllexport) int PeekMessageA(void *m, void *h, unsigned lo, unsigned hi, unsigned r) {
    (void)m; (void)h; (void)lo; (void)hi; (void)r; return 0;
}
__declspec(dllexport) int TranslateMessage(void *m) { (void)m; return 0; }
__declspec(dllexport) long long DispatchMessageA(void *m) { (void)m; return 0; }
__declspec(dllexport) long long DefWindowProcA(void *h, unsigned m, u64 w, long long l) {
    (void)h; (void)m; (void)w; (void)l; return 0;
}
__declspec(dllexport) void PostQuitMessage(int c) { (void)c; }
__declspec(dllexport) int DestroyWindow(void *h) { (void)h; return 1; }
__declspec(dllexport) int InvalidateRect(void *h, const void *r, int e) {
    (void)h; (void)r; (void)e; return 1;
}
__declspec(dllexport) int GetClientRect(void *h, void *r) { (void)h; (void)r; return 1; }
__declspec(dllexport) void *GetDC(void *h) { (void)h; return (void *)1; }
__declspec(dllexport) int ReleaseDC(void *h, void *dc) { (void)h; (void)dc; return 1; }
__declspec(dllexport) void *BeginPaint(void *h, void *ps) { (void)h; (void)ps; return (void *)1; }
__declspec(dllexport) int EndPaint(void *h, void *ps) { (void)h; (void)ps; return 1; }
__declspec(dllexport) unsigned SetTextColor(void *dc, unsigned c) { (void)dc; return c; }
__declspec(dllexport) int SetBkMode(void *dc, int m) { (void)dc; (void)m; return 1; }
__declspec(dllexport) int TextOutA(void *dc, int x, int y, const char *s, int n) {
    (void)dc; (void)x; (void)y; (void)s; (void)n; return 1;
}
__declspec(dllexport) void *CreateSolidBrush(unsigned c) { return (void *)(u64)c; }
__declspec(dllexport) int DeleteObject(void *o) { (void)o; return 1; }
__declspec(dllexport) int FillRect(void *dc, const void *r, void *b) {
    (void)dc; (void)r; (void)b; return 1;
}

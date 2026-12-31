/* 只为造导入库用的空壳 kernel32.dll：真正实现在 mono.c 的桩表里。
 * 这些导出名决定了 hello.exe 的 ILT/IAT 内容，别随手动。
 */
__declspec(dllexport) void *GetStdHandle(int w) { (void)w; return (void *)1; }
__declspec(dllexport) int WriteFile(void *h, const void *b, unsigned n, unsigned *w, void *o) {
    (void)h; (void)b; (void)n; (void)o; if (w) *w = 0; return 1;
}
__declspec(dllexport) void ExitProcess(int c) { (void)c; }
__declspec(dllexport) void *GetProcessHeap(void) { return (void *)1; }
__declspec(dllexport) void *HeapAlloc(void *h, unsigned f, unsigned long long s) { (void)h; (void)f; (void)s; return 0; }
__declspec(dllexport) void *GetModuleHandleA(const char *n) { (void)n; return 0; }
__declspec(dllexport) void *GetModuleHandleW(const unsigned short *n) { (void)n; return 0; }
__declspec(dllexport) char *GetCommandLineA(void) { return 0; }

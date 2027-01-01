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

__declspec(dllexport) void *CreateFileA(const char *n, unsigned a, unsigned sh, void *sa,
                                       unsigned d, unsigned f, void *t) {
    (void)n; (void)a; (void)sh; (void)sa; (void)d; (void)f; (void)t; return (void *)-1;
}
__declspec(dllexport) int ReadFile(void *h, void *b, unsigned n, unsigned *r, void *o) {
    (void)h; (void)b; (void)n; (void)o; if (r) *r = 0; return 0;
}
__declspec(dllexport) int CloseHandle(void *h) { (void)h; return 1; }
__declspec(dllexport) unsigned GetFileSize(void *h, unsigned *hi) {
    (void)h; if (hi) *hi = 0; return 0;
}
__declspec(dllexport) unsigned GetLastError(void) { return 0; }
__declspec(dllexport) void SetLastError(unsigned e) { (void)e; }
__declspec(dllexport) int HeapFree(void *h, unsigned f, void *p) { (void)h; (void)f; (void)p; return 1; }
__declspec(dllexport) unsigned SetFilePointer(void *h, long lo, long *hi, unsigned m) {
    (void)h; (void)hi; (void)m; return (unsigned)lo;
}
__declspec(dllexport) void *LoadLibraryA(const char *n) { (void)n; return 0; }
__declspec(dllexport) void *GetProcAddress(void *h, const char *n) { (void)h; (void)n; return 0; }
__declspec(dllexport) int FreeLibrary(void *h) { (void)h; return 1; }
__declspec(dllexport) int MessageBoxA(void *w, const char *t, const char *c, unsigned ty) {
    (void)w; (void)t; (void)c; (void)ty; return 1;
}

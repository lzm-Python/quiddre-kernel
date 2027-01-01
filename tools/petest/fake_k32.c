/* 这份 DLL 只用来给 ld --out-implib 提供导出表，它的函数体永不执行。
 * 加一个名字＝加一行；import library 里就多一个 __imp_<名字>。 */
void *WriteFile(void *h, const void *b, unsigned n, unsigned *w, void *o) { (void)h;(void)b;(void)n;(void)w;(void)o; return 0; }
void *ExitProcess(int c) { (void)c; return 0; }
void *Sleep(unsigned ms) { (void)ms; return 0; }
void *GetTickCount(void) { return 0; }
void *GetStdHandle(int n) { (void)n; return 0; }
void *WriteConsoleA(void *h, const void *b, unsigned n, unsigned *w, void *r) { (void)h;(void)b;(void)n;(void)w;(void)r; return 0; }
void *VirtualAlloc(void *a, unsigned long long s, unsigned long long t, unsigned long long p) { (void)a;(void)s;(void)t;(void)p; return 0; }
void *VirtualFree(void *a, unsigned long long s, unsigned long long t) { (void)a;(void)s;(void)t; return 0; }
void *GetCommandLineA(void) { return 0; }
void *GetModuleHandleA(const char *n) { (void)n; return 0; }
void *GetLastError(void) { return 0; }
void *SetLastError(unsigned e) { (void)e; return 0; }
void *lstrlenA(const char *s) { (void)s; return 0; }
void *ExitThread(int c) { (void)c; return 0; }
void *GetProcessHeap(void) { return 0; }
void *HeapAlloc(void *h, unsigned f, unsigned long long s) { (void)h;(void)f;(void)s; return 0; }
void *HeapFree(void *h, unsigned f, void *p) { (void)h;(void)f;(void)p; return 0; }
/* b159：TLS 槽与 CRT 开局件 */
void *TlsAlloc(void) { return 0; }
void *TlsFree(unsigned i) { (void)i; return 0; }
void *TlsGetValue(unsigned i) { (void)i; return 0; }
void *TlsSetValue(unsigned i, void *v) { (void)i;(void)v; return 0; }
void *InitializeCriticalSection(void *p) { (void)p; return 0; }
void *EnterCriticalSection(void *p) { (void)p; return 0; }
void *LeaveCriticalSection(void *p) { (void)p; return 0; }
void *DeleteCriticalSection(void *p) { (void)p; return 0; }
void *GetSystemInfo(void *p) { (void)p; return 0; }
void *GetStartupInfoA(void *p) { (void)p; return 0; }
void *GetVersion(void) { return 0; }
void *GetCurrentProcess(void) { return 0; }
void *GetCurrentThread(void) { return 0; }
void *GetCurrentProcessId(void) { return 0; }
void *GetACP(void) { return 0; }
void *IsProcessorFeaturePresent(unsigned f) { (void)f; return 0; }
void *GetEnvironmentVariableA(const char *n, char *b, unsigned c) { (void)n;(void)b;(void)c; return 0; }
void *RtlLookupFunctionEntry(unsigned long long pc, unsigned long long *ib, void *h) { (void)pc;(void)ib;(void)h; return 0; }
void *RtlVirtualUnwind(long t, unsigned long long b, unsigned long long pc, void *fe,
                       unsigned long long *c, void **h, unsigned long long *e, void *cp) {
    (void)t;(void)b;(void)pc;(void)fe;(void)c;(void)h;(void)e;(void)cp; return 0;
}
/* b163：撤一串帧 */
void *RtlUnwindCtx(unsigned long long *c, unsigned long long f, unsigned long long i) {
    (void)c;(void)f;(void)i; return 0;
}

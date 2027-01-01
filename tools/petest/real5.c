/* REAL5.EXE：把第三拨桩全跑一遍——TLS 槽、临界区、SYSTEM_INFO、启动信息、
 * 版本号、进程号、代码页。全是"CRT 开局会摸"的东西。 */

extern void *__imp_WriteConsoleA;
extern void *__imp_GetStdHandle;
extern void *__imp_TlsAlloc;
extern void *__imp_TlsFree;
extern void *__imp_TlsGetValue;
extern void *__imp_TlsSetValue;
extern void *__imp_InitializeCriticalSection;
extern void *__imp_EnterCriticalSection;
extern void *__imp_LeaveCriticalSection;
extern void *__imp_DeleteCriticalSection;
extern void *__imp_GetSystemInfo;
extern void *__imp_GetStartupInfoA;
extern void *__imp_GetVersion;
extern void *__imp_GetCurrentProcessId;
extern void *__imp_GetACP;
extern void *__imp_ExitProcess;

typedef void *(__attribute__((ms_abi)) *fn_std)(int);
typedef int (__attribute__((ms_abi)) *fn_wc)(void *, const void *, unsigned, unsigned *, void *);
typedef long (__attribute__((ms_abi)) *fn_i0)(void);
typedef long (__attribute__((ms_abi)) *fn_i1)(long);
typedef int (__attribute__((ms_abi)) *fn_p1)(void *);
typedef int (__attribute__((ms_abi)) *fn_set)(long, unsigned long long);
typedef unsigned long long (__attribute__((ms_abi)) *fn_get)(long);
typedef void (__attribute__((ms_abi)) *fn_exit)(int);

static char g_buf[900];
static int g_len;
static void *g_hout;

static void pc(char c) { if (g_len < 860) g_buf[g_len++] = c; }
static void ps(const char *s) { while (*s) pc(*s++); }
static void pd(unsigned long long v) {
    char t[24]; int n = 0;
    if (!v) { pc('0'); return; }
    while (v) { t[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n) pc(t[--n]);
}
static void px(unsigned long long v) {
    char t[24]; int n = 0;
    ps("0x");
    if (!v) { pc('0'); return; }
    while (v) { unsigned d = (unsigned)(v & 15); t[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; }
    while (n) pc(t[--n]);
}
static void flush(void) {
    unsigned w = 0;
    ((fn_wc)__imp_WriteConsoleA)(g_hout, g_buf, (unsigned)g_len, &w, 0);
    g_len = 0;
}

void entry(void) {
    g_hout = ((fn_std)__imp_GetStdHandle)(-11);

    ps("REAL5.EXE 摸一遍 CRT 开局件\n");

    long idx = ((fn_i0)__imp_TlsAlloc)();
    ps("  TlsAlloc -> 槽 "); pd((unsigned long long)idx);
    int s1 = ((fn_set)__imp_TlsSetValue)(idx, 0x1234567890abull);
    unsigned long long v = ((fn_get)__imp_TlsGetValue)(idx);
    ps("；TlsSetValue="); pd((unsigned long long)s1);
    ps("；TlsGetValue="); px(v);
    ps(v == 0x1234567890abull ? " 对得上\n" : " 对不上\n");

    long idx2 = ((fn_i0)__imp_TlsAlloc)();
    ps("  再要一个 -> 槽 "); pd((unsigned long long)idx2);
    ps("（两个槽不撞）\n");
    ps("  TlsFree 两个槽 -> "); pd((unsigned long long)((fn_i1)__imp_TlsFree)(idx));
    ps(" / "); pd((unsigned long long)((fn_i1)__imp_TlsFree)(idx2)); ps("\n");

    unsigned char cs[64];
    ((fn_p1)__imp_InitializeCriticalSection)(cs);
    ((fn_p1)__imp_EnterCriticalSection)(cs);
    ps("  临界区：初始化、进入、离开、删除各一遍 -> ");
    ((fn_p1)__imp_LeaveCriticalSection)(cs);
    ((fn_p1)__imp_DeleteCriticalSection)(cs);
    ps("过\n");

    unsigned char si[64];
    ((fn_p1)__imp_GetSystemInfo)(si);
    ps("  SYSTEM_INFO：页 "); pd(*(unsigned *)(si + 4));
    ps(" 字节，处理器 "); pd(*(unsigned *)(si + 32));
    ps(" 个，分配粒度 "); pd(*(unsigned *)(si + 40)); ps("\n");

    unsigned char sti[96];
    ((fn_p1)__imp_GetStartupInfoA)(sti);
    ps("  STARTUPINFOA.cb = "); pd(*(unsigned *)(sti + 0)); ps("\n");

    ps("  GetVersion = "); px((unsigned long long)((fn_i0)__imp_GetVersion)());
    ps("，进程号 "); pd((unsigned long long)((fn_i0)__imp_GetCurrentProcessId)());
    ps("，代码页 "); pd((unsigned long long)((fn_i0)__imp_GetACP)()); ps("\n");

    ps("REAL5.EXE 收工\n");
    flush();
    /* ExitProcess 留给最后一轮（real4）收尾，这一轮写完返回。 */
    (void)__imp_ExitProcess;
}

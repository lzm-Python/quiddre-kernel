/* REAL4.EXE：一整套 KERNEL32 桩的第一次联调。
 * 它不是自检样本，是"一个正常 Win32 小程序会做的事"：拿标准输出句柄、
 * 看时钟、睡一会儿、要一页内存写读校验、问自己装在哪、问命令行。
 * 全程走 IAT（__imp_* 取槽 + ms_abi 微软约定调），最后由 ExitProcess 收工。 */

extern void *__imp_WriteConsoleA;
extern void *__imp_GetStdHandle;
extern void *__imp_Sleep;
extern void *__imp_GetTickCount;
extern void *__imp_VirtualAlloc;
extern void *__imp_VirtualFree;
extern void *__imp_GetModuleHandleA;
extern void *__imp_GetCommandLineA;
extern void *__imp_lstrlenA;
extern void *__imp_ExitProcess;

typedef void *(__attribute__((ms_abi)) *fn_std)(int);
typedef void *(__attribute__((ms_abi)) *fn_wc)(void *, const void *, unsigned, unsigned *, void *);
typedef void (__attribute__((ms_abi)) *fn_sleep)(unsigned);
typedef unsigned (__attribute__((ms_abi)) *fn_tick)(void);
typedef void *(__attribute__((ms_abi)) *fn_valloc)(void *, unsigned long long, unsigned long long, unsigned long long);
typedef unsigned (__attribute__((ms_abi)) *fn_vfree)(void *, unsigned long long, unsigned long long);
typedef void *(__attribute__((ms_abi)) *fn_mod)(const char *);
typedef char *(__attribute__((ms_abi)) *fn_cmd)(void);
typedef int (__attribute__((ms_abi)) *fn_strlen)(const char *);
typedef void (__attribute__((ms_abi)) *fn_exit)(int);

static char g_buf[1400];
static int g_len;

static void pc(char c) {
    if (g_len < 1300) {
        g_buf[g_len++] = c;
    }
}
static void ps(const char *s) {
    while (*s) pc(*s++);
}
static void pd(unsigned long long v) {
    char t[24];
    int n = 0;
    if (!v) {
        pc('0');
        return;
    }
    while (v) {
        t[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n) pc(t[--n]);
}
static void px(unsigned long long v) {
    char t[24];
    int n = 0;
    ps("0x");
    if (!v) {
        pc('0');
        return;
    }
    while (v) {
        unsigned d = (unsigned)(v & 15);
        t[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v >>= 4;
    }
    while (n) pc(t[--n]);
}
static void flush(void *hout) {
    unsigned w = 0;
    ((fn_wc)__imp_WriteConsoleA)(hout, g_buf, (unsigned)g_len, &w, 0);
    g_len = 0;
}

void entry(void) {
    void *hout = ((fn_std)__imp_GetStdHandle)(-11);

    ps("REAL4.EXE 走 IAT 调了一整套 KERNEL32 桩\n");
    flush(hout);

    unsigned long long t1 = (unsigned long long)((fn_tick)__imp_GetTickCount)();
    ((fn_sleep)__imp_Sleep)(30);
    unsigned long long t2 = (unsigned long long)((fn_tick)__imp_GetTickCount)();
    ps("  Sleep(30) 之前 "); pd(t1);
    ps(" ms，之后 "); pd(t2);
    ps(" ms，差 "); pd(t2 - t1); ps(" ms\n");

    void *p = ((fn_valloc)__imp_VirtualAlloc)(0, 4096, 0x3000, 4);
    ps("  VirtualAlloc 一页 -> "); px((unsigned long long)p); ps("\n");
    if (p) {
        volatile unsigned long long *q = (volatile unsigned long long *)p;
        *q = 0x514B4D4F4E4Full;
        unsigned long long back = *q;
        ps("  写 0x514b4d4f4e4f 读回 "); px(back);
        ps(back == 0x514B4D4F4E4Full ? " 校验过\n" : " 对不上\n");
        flush(hout);
        ((fn_vfree)__imp_VirtualFree)(p, 4096, 0x8000);
        ps("  VirtualFree 还掉了\n");
    } else {
        ps("  VirtualAlloc 没给页\n");
    }

    void *base = ((fn_mod)__imp_GetModuleHandleA)(0);
    ps("  GetModuleHandleA(0) = "); px((unsigned long long)base); ps("\n");

    char *cmd = ((fn_cmd)__imp_GetCommandLineA)();
    ps("  GetCommandLineA = \""); ps(cmd ? cmd : "(null)"); ps("\"\n");
    ps("  lstrlenA 量的长度 = "); pd((unsigned long long)((fn_strlen)__imp_lstrlenA)(cmd ? cmd : ""));
    ps("\n");

    ps("REAL4.EXE 收工\n");
    flush(hout);
    ((fn_exit)__imp_ExitProcess)(0);
    for (;;) {}
}

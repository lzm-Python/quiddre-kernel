/* REAL6.EXE：自己按 PE 头找 TLS 目录，验证 mono 有没有把 TLS 块摆对。
 * 不依赖任何链接期符号——目录、raw、索引槽全是 tools/mktls.py 在链接后挂上去的，
 * 所以这段代码就是"真程序会做的事"：读自己的 PE 头，取数据目录第 9 项。 */

extern void *__imp_WriteConsoleA;
extern void *__imp_GetStdHandle;
extern void *__imp_GetModuleHandleA;
extern void *__imp_TlsGetValue;

typedef void *(__attribute__((ms_abi)) *fn_std)(int);
typedef int (__attribute__((ms_abi)) *fn_wc)(void *, const void *, unsigned, unsigned *, void *);
typedef void *(__attribute__((ms_abi)) *fn_mod)(const char *);
typedef unsigned long long (__attribute__((ms_abi)) *fn_get)(long);

static char g_buf[700];
static int g_len;
static void *g_hout;

static void pc(char c) { if (g_len < 660) g_buf[g_len++] = c; }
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
    unsigned char *base = (unsigned char *)((fn_mod)__imp_GetModuleHandleA)(0);

    ps("REAL6.EXE 找自己的 TLS 目录\n");

    unsigned lfanew = *(unsigned *)(base + 0x3C);
    unsigned char *opt = base + lfanew + 24;
    unsigned tls_rva = *(unsigned *)(opt + 112 + 9 * 8);
    if (!tls_rva) {
        ps("  PE 头里没有 TLS 目录\n");
        flush();
        return;
    }

    unsigned char *td = base + tls_rva;
    unsigned long long s0 = *(unsigned long long *)(td + 0);
    unsigned long long e0 = *(unsigned long long *)(td + 8);
    unsigned long long pidx = *(unsigned long long *)(td + 16);
    unsigned long long pcb = *(unsigned long long *)(td + 24);
    unsigned zero = *(unsigned *)(td + 32);

    ps("  目录 RVA "); px(tls_rva);
    ps("：raw "); pd(e0 - s0);
    ps(" 字节，零填 "); pd(zero);
    ps("，回调 "); px(pcb); ps("\n");

    unsigned idx = *(unsigned *)pidx;
    ps("  AddressOfIndex 里写着 "); pd(idx); ps("（mono 填的槽号）\n");

    unsigned long long blk = ((fn_get)__imp_TlsGetValue)(idx);
    ps("  TlsGetValue("); pd(idx); ps(") = "); px(blk); ps("\n");
    if (blk) {
        unsigned long long m_img = *(unsigned long long *)s0;
        unsigned long long m_blk = *(unsigned long long *)blk;
        ps("  镜像 raw 首 8 字节 "); px(m_img);
        ps("，块首 8 字节 "); px(m_blk);
        ps(m_img == m_blk ? " 一致\n" : " 不一致\n");
        unsigned char *tail = (unsigned char *)blk + (e0 - s0);
        int nz = 0;
        for (unsigned i = 0; i < zero && i < 64; i++) if (tail[i]) nz++;
        ps("  零填区 "); pd(zero); ps(" 字节，非零 ");
        pd((unsigned long long)nz); ps(" 个\n");
    } else {
        ps("  拿不到 TLS 块\n");
    }

    ps("REAL6.EXE 收工\n");
    flush();
}

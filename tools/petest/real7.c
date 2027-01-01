/* REAL7.EXE：查一张异常表（.pdata），看 mono 认不认。
 * 表本身是链接之后由 tools/mkpdata.py 挂的——gcc 在 Linux 上产的是 .eh_frame，
 * ld -m i386pep 不替你翻成 Windows 的 .pdata/UNWIND_INFO。
 * 这段代码做的是真程序会做的事：拿自己的函数地址去问 RtlLookupFunctionEntry。 */

extern void *__imp_WriteConsoleA;
extern void *__imp_GetStdHandle;
extern void *__imp_GetModuleHandleA;
extern void *__imp_RtlLookupFunctionEntry;

typedef void *(__attribute__((ms_abi)) *fn_std)(int);
typedef int (__attribute__((ms_abi)) *fn_wc)(void *, const void *, unsigned, unsigned *, void *);
typedef void *(__attribute__((ms_abi)) *fn_mod)(const char *);
typedef void *(__attribute__((ms_abi)) *fn_lfe)(unsigned long long, unsigned long long *, void *);

static char g_buf[1400];
static int g_len;
static void *g_hout;

static void flush(void) {
    unsigned w = 0;
    ((fn_wc)__imp_WriteConsoleA)(g_hout, g_buf, (unsigned)g_len, &w, 0);
    g_len = 0;
}
static void pc(char c) { if (g_len < 1340) g_buf[g_len++] = c; }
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

/* 表里这一条要盖住的函数。给它单独一个段：顶层 asm 标签会被 gcc 排到 .text 开头，
 * 靠"符号标记函数末尾"这条路走不通；独占一个段就没有歧义——段起止就是函数起止。 */
__attribute__((section(".qkfn"), noinline, used, noclone)) int qk_probe(int x) {
    return x * 3 + 7;
}

/* 处理器占位：UNWIND_INFO 里要一个 handler RVA，mono 不调用它。 */
__attribute__((noinline, used, noclone)) int qk_handler(unsigned code, void *frame) {
    (void)code; (void)frame;
    return 1;
}

void entry(void) {
    g_hout = ((fn_std)__imp_GetStdHandle)(-11);
    (void)((fn_mod)__imp_GetModuleHandleA)(0);

    ps("REAL7.EXE 找自己的展开信息\n");
    int r = qk_probe(5);
    ps("  qk_probe(5) = "); pd((unsigned long long)r); ps("\n");

    unsigned long long base = 0;
    unsigned long long pcv = (unsigned long long)&qk_probe;
    unsigned *rf = (unsigned *)((fn_lfe)__imp_RtlLookupFunctionEntry)(pcv, &base, 0);
    if (!rf) {
        ps("  查表回 0：mono 没认这张表\n");
        flush();
        return;
    }
    ps("  qk_probe 在 "); px(pcv); ps("，查表拿到 ");
    px((unsigned long long)rf); ps("\n");
    ps("  ImageBase "); px(base); ps("\n");
    ps("  RUNTIME_FUNCTION：Begin "); px(rf[0]);
    ps(" End "); px(rf[1]); ps(" Unwind "); px(rf[2]); ps("\n");

    unsigned char *ui = (unsigned char *)(base + rf[2]);
    unsigned ver = ui[0] & 7;
    unsigned flags = ui[0] >> 3;
    ps("  UNWIND_INFO 版本 "); pd(ver);
    ps("，标志 "); pd(flags);
    ps("，有处理器 "); pd(flags & 1);
    ps("，展开码 "); pd(ui[2]); ps(" 条，序言 "); pd(ui[1]); ps(" 字节\n");
    ps(ver == 1 ? "  版本对上\n" : "  版本不对\n");

    unsigned h = *(unsigned *)(ui + 4);
    ps("  处理器 RVA "); px(h); ps("\n");
    ps("  范围 "); px(rf[1] - rf[0]); ps(" 字节（qk_probe 本体）\n");

    /* 表外的地址：qk_handler 不在表里，应当查不到。 */
    unsigned long long b2 = 0;
    void *rf2 = ((fn_lfe)__imp_RtlLookupFunctionEntry)((unsigned long long)&qk_handler, &b2, 0);
    ps("  表外地址 "); px((unsigned long long)&qk_handler);
    ps(" 查表回 "); px((unsigned long long)rf2);
    ps(rf2 ? "（不该有）\n" : "（对，没有）\n");

    ps("REAL7.EXE 收工\n");
    flush();
}

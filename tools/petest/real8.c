/* REAL8.EXE：真的展开一帧。
 * 拿着自己的函数地址去问 RtlLookupFunctionEntry，再把 CONTEXT 交给
 * RtlVirtualUnwind，看它能不能按 .xdata 里的展开码把非易失寄存器从栈上找回来、
 * 把 Rsp 退到调用者的位置、把 Rip 摆成返回地址。
 *
 * 表还是链接后由 tools/mkpdata.py 挂的：序言在下面手写的汇编里，
 * 展开码在 mkpdata.py 里一一对应（改一处必须改另一处）。 */

extern void *__imp_WriteConsoleA;
extern void *__imp_GetStdHandle;
extern void *__imp_GetModuleHandleA;
extern void *__imp_RtlLookupFunctionEntry;
extern void *__imp_RtlVirtualUnwind;

typedef void *(__attribute__((ms_abi)) *fn_std)(int);
typedef int (__attribute__((ms_abi)) *fn_wc)(void *, const void *, unsigned, unsigned *, void *);
typedef void *(__attribute__((ms_abi)) *fn_mod)(const char *);
typedef void *(__attribute__((ms_abi)) *fn_lfe)(unsigned long long, unsigned long long *, void *);
typedef void *(__attribute__((ms_abi)) *fn_vu)(long, unsigned long long, unsigned long long,
                                               void *, unsigned long long *, void **,
                                               unsigned long long *, void *);

#define CTX_RAX 0x78
#define CTX_RBX 0x90
#define CTX_RSP 0x98
#define CTX_RBP 0xa0
#define CTX_RSI 0xa8
#define CTX_RDI 0xb0
#define CTX_RIP 0xf8

#define MAGIC 0x5a5a5a5a5a5a5a5aull

static char g_buf[1400];
static int g_len;
static void *g_hout;
static unsigned char g_ctx[1232];
static unsigned char g_stack[512] __attribute__((aligned(16)));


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

static char g_obuf[1024];
static unsigned g_oi;
static void oc(const char *t) { while (*t && g_oi < sizeof g_obuf - 64) g_obuf[g_oi++] = *t++; }
static void ocx(unsigned long long v)
{
    oc("0x");
    for (int k = 60; k >= 0; k -= 4) {
        int d = (int)((v >> k) & 0xf);
        if (g_oi < sizeof g_obuf - 8) g_obuf[g_oi++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
}
/* 一次系统调用整块写出：逐字符写会被别的进程的日志插进来、还会丢。 */
/* QK 的 sys_write：rax=1, rdi=fd, rsi=缓冲, rdx=长度，int $0x80。
 * 走整块写，逐字符写会被别的进程的日志插进来、还会丢。 */
static long wblk(long fd, const void *b, long n)
{
    register long rax __asm__("rax") = 1;
    __asm__ volatile("int $0x80" : "+a"(rax) : "D"(fd), "S"(b), "d"(n)
                     : "memory", "rcx", "r11");
    return rax;
}
static void oflush(void) { if (g_oi) wblk(1, g_obuf, (long)g_oi); g_oi = 0; }
static unsigned long long rd(unsigned o) { return *(unsigned long long *)(g_ctx + o); }
static void wr(unsigned o, unsigned long long v) { *(unsigned long long *)(g_ctx + o) = v; }

/* 快照：qk_framed 把自己的现场填进来，好在外面构造 CONTEXT。 */
struct snap {
    unsigned long long pc;
    unsigned long long rsp;
    unsigned long long rbp;
    unsigned long long saved_rbx;
    unsigned long long saved_rsi;
    unsigned long long saved_rdi;
};

/* 序言必须与 mkpdata.py 的 QK_FRAMED_CODES 一一对应：
 *   push rbp / mov rsp,rbp / sub rsp,0x40 / push rbx / push rsi / push rdi */
__attribute__((naked, noinline, used, section(".qkfn2"))) void qk_framed(void *snap) {
    __asm__(
        "push %rbp\n\t"
        "mov %rsp, %rbp\n\t"
        "sub $0x40, %rsp\n\t"
        "push %rbx\n\t"
        "push %rsi\n\t"
        "push %rdi\n\t"
        ".globl qk_framed_mid\n\t"
        "qk_framed_mid:\n\t"
        "lea qk_framed_mid(%rip), %rax\n\t"
        "mov %rax, 0(%rdi)\n\t"          /* snap->pc  */
        "mov %rsp, 8(%rdi)\n\t"          /* snap->rsp */
        "mov %rbp, 16(%rdi)\n\t"         /* snap->rbp */
        "mov -0x48(%rbp), %rax\n\t"      /* rbp-0x40-8  保存的 rbx */
        "mov %rax, 24(%rdi)\n\t"
        "mov -0x50(%rbp), %rax\n\t"      /* rbp-0x40-16 保存的 rsi */
        "mov %rax, 32(%rdi)\n\t"
        "mov -0x58(%rbp), %rax\n\t"      /* rbp-0x40-24 保存的 rdi */
        "mov %rax, 40(%rdi)\n\t"
        /* 把当前三个寄存器涂成魔数：展开如果真从栈上读，读回来的就不是它 */
        "movabs $0x5a5a5a5a5a5a5a5a, %rbx\n\t"
        "movabs $0x5a5a5a5a5a5a5a5a, %rsi\n\t"
        "movabs $0x5a5a5a5a5a5a5a5a, %rdi\n\t"
        "pop %rdi\n\t"
        "pop %rsi\n\t"
        "pop %rbx\n\t"
        "mov %rbp, %rsp\n\t"
        "pop %rbp\n\t"
        "ret\n\t"
    );
}

void entry(void) {
    g_hout = ((fn_std)__imp_GetStdHandle)(-11);
    unsigned long long base = (unsigned long long)((fn_mod)__imp_GetModuleHandleA)(0);

    ps("REAL8.EXE 真的展开一帧\n");
    flush();

    struct snap s;
    unsigned long long sp_before = 0, sp_after = 0;
    __asm__ __volatile__("mov %%rsp, %0" : "=r"(sp_before));
    ps("  要进 qk_framed 了，snap 在 ");
    px((unsigned long long)&s);
    ps("，进去前 rsp "); px(sp_before); ps("\n");
    flush();
    qk_framed(&s);
    __asm__ __volatile__("mov %%rsp, %0" : "=r"(sp_after));
    ps("  qk_framed 回来了\n");
    flush();

    ps("  qk_framed 在 "); px(s.pc); ps("，帧内 rsp ");
    px(s.rsp); ps("，rbp "); px(s.rbp); ps("\n");
    ps("  保存的 rbx/rsi/rdi = "); px(s.saved_rbx); ps(" / ");
    px(s.saved_rsi); ps(" / "); px(s.saved_rdi); ps("\n");
    flush();
    ps("  帧底往上：+0x50 "); px(*(unsigned long long *)(s.rsp + 0x50));
    ps(" +0x58 "); px(*(unsigned long long *)(s.rsp + 0x58));
    ps(" +0x60 "); px(*(unsigned long long *)(s.rsp + 0x60)); ps("\n");
    ps("  返回地址 "); px(*(unsigned long long *)s.rsp);
    ps("，调用前 rsp "); px(sp_before);
    ps("，返回后 rsp "); px(sp_after); ps("\n");
    flush();

    unsigned long long ib = 0;
    unsigned *rf = (unsigned *)((fn_lfe)__imp_RtlLookupFunctionEntry)(s.pc, &ib, 0);
    if (!rf) {
        ps("  查表回 0：路上没认出这张表\n");
        flush();
        return;
    }
    flush();
    ps("  查表：Begin "); px(rf[0]); ps(" End "); px(rf[1]);
    ps(" Unwind "); px(rf[2]); ps("\n");
    flush();
    unsigned char *ui = (unsigned char *)(base + rf[2]);
    ps("  UNWIND_INFO：序言 "); pd(ui[1]); ps(" 字节，展开码 ");
    pd(ui[2]); ps(" 条，帧寄存器 "); pd((unsigned)(ui[3] & 0xf));
    ps("，帧偏移 "); pd((unsigned)(ui[3] >> 4)); ps("\n");
    for (unsigned i = 0; i < 12 && i < ui[2]; i++) {
        unsigned c = *(unsigned short *)(ui + 4 + i * 2);
        ps("    码 "); pd(i); ps("：偏移 "); pd((unsigned)(c & 0xff));
        ps(" 动作 "); pd((unsigned)((c >> 8) & 0xf));
        ps(" 信息 "); pd((unsigned)((c >> 12) & 0xf)); ps("\n");
    }

    /* 拿一块自己的假栈来摆帧：真实栈有红区、又会被编译器复用，来回踩，
     * 展开读到的就不是我们摆的内容了。假栈完全受控。
     *
     * 摆法照 qk_framed 的序言：R 处放返回地址，R-8 放旧 rbp，
     * R-0x50/-0x58/-0x60 放保存的 rbx/rsi/rdi，帧内 rsp = R-0x60。 */
    unsigned long long R = (unsigned long long)(g_stack + 384);
    unsigned long long *q;
    q = (unsigned long long *)R;        *q = 0xaabbccddull;   /* 返回地址 */
    q = (unsigned long long *)(R - 8);  *q = 0x1111111111111111ull;  /* 旧 rbp */
    q = (unsigned long long *)(R - 0x50); *q = 0x2222222222222222ull; /* rbx */
    q = (unsigned long long *)(R - 0x58); *q = 0x3333333333333333ull; /* rsi */
    q = (unsigned long long *)(R - 0x60); *q = 0x4444444444444444ull; /* rdi */

    for (unsigned i = 0; i < 1232; i++) g_ctx[i] = 0;
    wr(CTX_RSP, R - 0x60);
    wr(CTX_RBP, R - 8);
    wr(CTX_RBX, MAGIC);
    wr(CTX_RSI, MAGIC);
    wr(CTX_RDI, MAGIC);

    void *hd = 0;
    unsigned long long ef = 0;
    ((fn_vu)__imp_RtlVirtualUnwind)(0, base, s.pc, rf, (unsigned long long *)g_ctx, &hd, &ef, 0);

    /* 一次 write 把结论全打出去：多段 write 会和 mono 的日志交错、被串口吃掉。 */
    oc("  假栈 R "); ocx(R); oc("\n  展开后 Rip  "); ocx(rd(CTX_RIP));
    oc("\n  展开后 Rsp  "); ocx(rd(CTX_RSP));
    oc("  EstablisherFrame "); ocx(ef);
    oc("\n  寄存器 rbx "); ocx(rd(CTX_RBX));
    oc(" rsi "); ocx(rd(CTX_RSI));
    oc(" rdi "); ocx(rd(CTX_RDI));
    oc(rd(CTX_RIP) == 0xaabbccddull ? "\n  Rip 取到栈上的返回地址（对）"
                                    : "\n  Rip 没取到返回地址（错）");
    oc(rd(CTX_RSP) == R + 8 ? "\n  Rsp 退到调用者栈顶（对）"
                            : "\n  Rsp 没退到调用者栈顶（错）");
    oc((rd(CTX_RBX) == 0x2222222222222222ull && rd(CTX_RSI) == 0x3333333333333333ull &&
        rd(CTX_RDI) == 0x4444444444444444ull)
           ? "\n  三个非易失寄存器按展开码从栈上找回（对）"
           : "\n  三个非易失寄存器没找回（错）");
    oc(ef == R + 8 ? "\n  EstablisherFrame 也对（对）" : "\n  EstablisherFrame 不对（错）");
    oc("\n");
    oflush();

    ps("REAL8.EXE 收工\n");
    flush();
}
